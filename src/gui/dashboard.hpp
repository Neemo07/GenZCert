#pragma once

#include "gui/cluster_layout.hpp"

#include <windows.h>

#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace replace::gui {

/// Supplies the current topology. Called on the dashboard's refresh thread, so it
/// may block on I/O; it must never throw. It returns a fully validated snapshot so
/// the window only has to lay it out.
using TopologySource = std::function<ClusterSnapshot(std::string& reason)>;

/// A source that always returns the built-in demo topology.
[[nodiscard]] TopologySource demo_topology_source();

/// One line for the log panel.
struct DashboardLogLine final {
  bool warning = false;
  std::wstring text;
};

/// Everything the dashboard needs before the window opens.
struct DashboardOptions final {
  /// Live topology supply. Empty means the demo map is drawn forever.
  TopologySource topology;
  /// Reloads the process state on demand: the `Reload` entry and F5 both call it.
  /// The entry point re-reads the configuration file and the certification
  /// database and republishes the graph, so an edit that lands in the database
  /// shows up without restarting the process. Empty means the periodic refresh is
  /// the only source of new data.
  std::function<void()> reload;
  /// Startup problem, for example a missing or malformed configuration file.
  /// Shown in the log panel while the demo topology is drawn.
  std::string startup_note;
  /// How often the topology is re-read, in seconds.
  int refresh_seconds = 5;
  /// Build version, printed on the Application tab.
  std::string version;
  /// Label/value rows for the Application tab, filled by the entry point so the
  /// window never reads the configuration file itself.
  std::vector<std::pair<std::string, std::string>> application_rows;
};

/// Opens the window and runs the message loop until it closes. Returns the
/// process exit code (0 on a normal close). Must be called on the thread that
/// owns the window; the caller keeps its own work on other threads, because this
/// function only pumps messages.
[[nodiscard]] int run_dashboard(HINSTANCE instance, int show_command, DashboardOptions options);

/// Forwards a log line to the modally open dashboard, if one exists. Safe from any
/// thread, and a no-op when no window owns the sink. Used by `main.cpp` to feed the
/// server's own log into the panel.
void publish_log_line(bool warning, std::string_view text);

}  // namespace replace::gui
