#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace replace::common {

/// Log levels mirroring the NLog levels used by the original server.
enum class LogLevel : std::uint8_t {
  trace = 0,
  debug = 1,
  info = 2,
  warn = 3,
  error = 4,
  fatal = 5,
};

/// Sink configuration. Defaults reproduce `NLog.config`: every level on the
/// console, Warn and above to `logs/<logger>_<yyyy-MM-dd>.log`.
struct LogOptions {
  bool console_enabled = true;
  bool file_enabled = true;
  LogLevel console_level = LogLevel::trace;
  LogLevel file_level = LogLevel::warn;
  std::filesystem::path directory = "logs";
};

/// Receives one formatted-free log line, in addition to the console and file
/// sinks. `logger` is the logger name, `message` the message plus its detail.
/// Called from whichever thread logged, never while a logging lock is held, so a
/// sink may call back into the logger's own state. A sink must stay fast: it
/// runs on the logging call's thread.
using LogSink = std::function<void(LogLevel level, std::string_view logger,
                                  std::string_view message)>;

/// Configure the process-wide sinks. Call once before the first log line;
/// later calls replace the configuration. Thread-safe.
void configure_logging(const LogOptions& options);

/// Install or clear (`{}`) the extra sink. Thread-safe.
void set_log_sink(LogSink sink);

/// Thread-safe named logger with process lifetime. The reference stays valid
/// until process exit; the name is fixed at first lookup.
class Logger final {
 public:
  /// Returns the logger registered under `name`, creating it on first use.
  [[nodiscard]] static Logger& get(std::string_view name);

  /// Prefer get(); direct construction creates an unregistered logger.
  explicit Logger(std::string name);

  Logger(const Logger&) = delete;
  Logger& operator=(const Logger&) = delete;
  Logger(Logger&&) = delete;
  Logger& operator=(Logger&&) = delete;
  ~Logger() = default;

  [[nodiscard]] std::string_view name() const noexcept { return name_; }

  /// True when `level` reaches at least one enabled sink. Cheap enough to guard
  /// expensive message construction.
  [[nodiscard]] bool is_enabled(LogLevel level) const noexcept;

  void write(LogLevel level, std::string_view message);
  void write(LogLevel level, std::string_view message, std::string_view detail);

  void trace(std::string_view message) { write(LogLevel::trace, message); }
  void debug(std::string_view message) { write(LogLevel::debug, message); }
  void info(std::string_view message) { write(LogLevel::info, message); }
  void warn(std::string_view message) { write(LogLevel::warn, message); }
  void error(std::string_view message) { write(LogLevel::error, message); }
  void fatal(std::string_view message) { write(LogLevel::fatal, message); }

  /// Message plus a detail appended after it, e.g. an exception message. The
  /// original logged `${message} ${exception:format=message}`.
  void error(std::string_view message, std::string_view detail) {
    write(LogLevel::error, message, detail);
  }
  void warn(std::string_view message, std::string_view detail) {
    write(LogLevel::warn, message, detail);
  }

 private:
  std::string name_;
};

/// Level name as printed by the original layout: `Trace`, `Debug`, ...
[[nodiscard]] std::string_view to_string(LogLevel level) noexcept;

}  // namespace replace::common
