#include "certification/server.hpp"
#include "common/billing/billing_manager.hpp"
#include "common/config/certification_config.hpp"
#include "common/db/certification_loader.hpp"
#include "common/log.hpp"
#include "common/models/certification.hpp"
#include "common/version.hpp"
#include "gui/cluster_layout.hpp"
#include "gui/cluster_source.hpp"
#include "gui/dashboard.hpp"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace {

constexpr char kModuleName[] = "Certification";

/// How often the tick thread republishes the map. The window refreshes on its own
/// slower schedule; this only bounds how stale a snapshot can be.
constexpr std::chrono::milliseconds kPublishInterval{500};

/// Set when the window closes; the tick loop stops after its current turn.
std::atomic<bool> g_stop_requested{false};

/// Hands the certification graph to the dashboard.
///
/// `CertificationManager` is not thread-safe: the protocol handlers mutate it on
/// the tick thread (shard renames, the certifier's own body state). So the tick
/// thread is the only thread that reads it, and the window's refresh thread only
/// copies the snapshot published here. That is why the map can never disagree
/// with the handlers, and why no lock is needed around the manager itself.
class TopologySlot final {
 public:
  /// Runs on the tick thread. Never throws: a read failure keeps the previous
  /// map and only updates the reason the window reports.
  void publish(const replace::common::CertificationManager& manager) {
    replace::gui::ClusterSnapshot next;
    std::string status;
    try {
      next = replace::gui::snapshot_from_graph(manager, hidden_);
      status = next.nodes.empty() ? "the certification graph holds no service bodies" : "live";
    } catch (const std::exception& error) {
      status = std::string("topology read failed: ") + error.what();
    }

    const std::lock_guard<std::mutex> guard(mutex_);
    if (!next.nodes.empty()) {
      snapshot_ = std::move(next);
    }
    status_ = std::move(status);
  }

  /// Runs on the dashboard's refresh thread.
  [[nodiscard]] replace::gui::ClusterSnapshot read(std::string& reason) const {
    const std::lock_guard<std::mutex> guard(mutex_);
    reason = status_;
    if (!snapshot_.nodes.empty()) {
      return snapshot_;
    }
    return replace::gui::demo_snapshot();
  }

  /// Asks the tick thread to publish again on its next turn, so F5 shows the
  /// graph as it is now instead of waiting for the periodic publish.
  void request_publish() noexcept { publish_requested_.store(true, std::memory_order_relaxed); }

  /// Asks the tick thread to re-read the configuration and the database before
  /// its next publish. Only that thread touches the manager, so the reload has to
  /// be run there; the window thread just raises the flag.
  void request_reload() noexcept { reload_requested_.store(true, std::memory_order_relaxed); }

  /// Runs on the tick thread.
  [[nodiscard]] bool take_publish_request() noexcept {
    return publish_requested_.exchange(false, std::memory_order_relaxed);
  }

  /// Runs on the tick thread.
  [[nodiscard]] bool take_reload_request() noexcept {
    return reload_requested_.exchange(false, std::memory_order_relaxed);
  }

 private:
  mutable std::mutex mutex_;
  replace::gui::ClusterSnapshot snapshot_;
  std::string status_ = "waiting for the first server tick...";
  replace::gui::HiddenModules hidden_ = replace::gui::default_hidden_modules();
  std::atomic<bool> publish_requested_{false};
  std::atomic<bool> reload_requested_{false};
};

/// Runs the server's tick loop on its own thread so the window thread can pump
/// messages. Each turn matches the original `main` loop: one tick, then a 1 ms
/// sleep, plus the periodic map publish.
///
/// `reload_graph` runs on this thread when the window asks for a reload, because
/// this is the only thread that touches the manager the handlers serve from.
void run_tick_loop(replace::certification::CertificationServer& server,
                   const replace::common::CertificationManager& manager,
                   TopologySlot& topology, const std::function<void()>& reload_graph) {
  using clock = std::chrono::steady_clock;
  auto next_publish = clock::now();
  while (!g_stop_requested.load(std::memory_order_relaxed)) {
    server.tick();
    if (topology.take_reload_request()) {
      reload_graph();
      topology.publish(manager);
      next_publish = clock::now() + kPublishInterval;
      continue;
    }
    if (clock::now() >= next_publish || topology.take_publish_request()) {
      topology.publish(manager);
      next_publish = clock::now() + kPublishInterval;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

/// Narrow copy of this executable's full path, for the Application tab.
[[nodiscard]] std::string executable_path_string() {
  std::wstring path(MAX_PATH, L'\0');
  for (;;) {
    const DWORD written = GetModuleFileNameW(nullptr, path.data(),
                                             static_cast<DWORD>(path.size()));
    if (written == 0) {
      return {};
    }
    if (written < path.size()) {
      path.resize(written);
      break;
    }
    path.resize(path.size() * 2);
  }
  const int length = WideCharToMultiByte(CP_ACP, 0, path.data(), static_cast<int>(path.size()),
                                         nullptr, 0, nullptr, nullptr);
  if (length <= 0) {
    return {};
  }
  std::string result(static_cast<std::size_t>(length), '\0');
  WideCharToMultiByte(CP_ACP, 0, path.data(), static_cast<int>(path.size()), result.data(),
                      length, nullptr, nullptr);
  return result;
}

[[nodiscard]] int run_gui(HINSTANCE instance, int show_command,
                          replace::gui::DashboardOptions options) {
  return replace::gui::run_dashboard(instance, show_command, std::move(options));
}

[[nodiscard]] int run(HINSTANCE instance, int show_command) {
  // A GUI process has no console, so the console sink is off: every line goes to
  // the file sink and to the window's log panel (PRD FR-10, D-17).
  replace::common::LogOptions log_options;
  log_options.console_enabled = false;
  replace::common::configure_logging(log_options);
  replace::common::Logger& logger = replace::common::Logger::get(kModuleName);

  // Every log line the process writes is mirrored into the window's log panel.
  replace::common::set_log_sink([](replace::common::LogLevel level, std::string_view logger_name,
                                   std::string_view message) {
    const bool warning = level >= replace::common::LogLevel::warn;
    std::string text(logger_name);
    text.append(": ");
    text.append(message);
    replace::gui::publish_log_line(warning, text);
  });

  logger.info(std::string("GenZCert ") + std::string(replace::common::kVersion) + " starting");

  const std::filesystem::path config_path =
      std::filesystem::current_path() / "Config" / (std::string(kModuleName) + ".json");

  replace::gui::DashboardOptions options;
  // The build version belongs to the window, not to a successful startup: the
  // title and the `Application` tab must name this release even when the run
  // stops early on a configuration or database error.
  options.version = std::string(replace::common::kVersion);
  replace::common::config::CertificationConfig config;
  try {
    config = replace::common::config::load_config(config_path);
  } catch (const std::exception& error) {
    logger.error("Failed to load configuration", error.what());
    options.startup_note = std::string("configuration: ") + error.what();
    return run_gui(instance, show_command, std::move(options));
  }

  replace::common::db::CertificationDatabase database;
  try {
    database.open(config.certification_connection_string,
                  config.odbc_driver.value_or(std::string{}));
  } catch (const std::exception& error) {
    logger.error("Failed to load the certification database", error.what());
    options.startup_note = std::string("certification database: ") + error.what();
    return run_gui(instance, show_command, std::move(options));
  }

  // Original order (Program.Main): certification load, billing load, then the TCP
  // listener (PRD FR-9).
  replace::common::billing::BillingManager billing(config.billing, logger);
  try {
    billing.load();
  } catch (const std::exception& error) {
    logger.error("Failed to start billing", error.what());
    options.startup_note = std::string("billing: ") + error.what();
    return run_gui(instance, show_command, std::move(options));
  }

  replace::certification::CertificationServer server(database.manager());
  try {
    server.start();
  } catch (const std::exception& error) {
    logger.error("Failed to start the certification server", error.what());
    options.startup_note = std::string("certification server: ") + error.what();
    return run_gui(instance, show_command, std::move(options));
  }

  logger.info("Certification server started on " +
              database.manager().certification_machine().private_ip + ":" +
              std::to_string(database.manager().certification_body().bind_port));

  // Publish once before the tick thread exists, so the first frame shows the real
  // graph instead of the demo map.
  TopologySlot topology;
  topology.publish(database.manager());
  options.topology = [&topology](std::string& reason) { return topology.read(reason); };

  // Facts for the Application tab. The connection string is deliberately absent:
  // it carries credentials, and the window is a screenshot surface.
  // `Reload` (and F5): the tick thread re-reads the configuration file and the
  // database. It runs there because that thread is the only one that touches the
  // manager, and the reload replaces its rows in place.
  options.reload = [&topology] { topology.request_reload(); };
  options.application_rows = {
      {"Executable", executable_path_string()},
      {"Config file", config_path.string()},
      {"Certification",
       database.manager().certification_machine().private_ip + ":" +
           std::to_string(database.manager().certification_body().bind_port)},
      {"Billing", config.billing.ip + ":" + std::to_string(config.billing.port)},
  };

  // The bind endpoint as it was when the listener came up. A reload can change it
  // in the database, and the socket cannot follow without a restart.
  const std::string bound_endpoint = database.manager().certification_machine().private_ip + ":" +
                                     std::to_string(database.manager().certification_body().bind_port);

  const auto reload_graph = [&database, &config_path, &bound_endpoint, &logger] {
    try {
      // The file may have been corrected since startup, which is half the reason
      // an operator presses Reload.
      const replace::common::config::CertificationConfig fresh =
          replace::common::config::load_config(config_path);
      database.reload(fresh.certification_connection_string,
                      fresh.odbc_driver.value_or(std::string{}));
      const std::string endpoint = database.manager().certification_machine().private_ip + ":" +
                                   std::to_string(database.manager().certification_body().bind_port);
      logger.info("certification graph reloaded: " +
                  std::to_string(database.manager().modules().size()) + " modules, " +
                  std::to_string(database.manager().bodies().size()) + " bodies, " +
                  std::to_string(database.manager().cords().size()) + " cords");
      if (endpoint != bound_endpoint) {
        // The listener is already bound; the reloaded graph would advertise a
        // different address than the one being served.
        logger.warn("the reloaded graph binds " + endpoint +
                    " but this process is listening on " + bound_endpoint +
                    "; restart GenZCert to move the listener");
      }
    } catch (const std::exception& error) {
      // The previous graph is still being served, so this is reported, not fatal.
      logger.error("reload failed; the previous graph is still in service", error.what());
    }
  };

  std::thread tick_thread([&server, &database, &topology, &reload_graph] {
    run_tick_loop(server, database.manager(), topology, reload_graph);
  });

  const int exit_code = run_gui(instance, show_command, std::move(options));

  // The window is gone: stop the loop, then the transports, in the original order.
  g_stop_requested.store(true, std::memory_order_relaxed);
  if (tick_thread.joinable()) {
    tick_thread.join();
  }

  database.manager().mutable_certification_body().state =
      replace::common::models::ServerBodyState::exit;
  server.stop();
  billing.stop();
  return exit_code;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE /*previous*/, PWSTR /*command_line*/,
                    int show_command) {
  try {
    return run(instance, show_command);
  } catch (const std::exception& error) {
    replace::common::Logger::get(kModuleName).error("Unhandled startup error", error.what());
    replace::gui::publish_log_line(true, std::string("startup failed: ") + error.what());
    return EXIT_FAILURE;
  }
}
