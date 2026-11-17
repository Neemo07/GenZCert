#include "common/log.hpp"

#include "common/redact.hpp"

#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>

namespace replace::common {
namespace {

// Logging is process-global state by nature: the original uses NLog the same way.
// One mutex keeps console and file output from interleaving.
std::mutex g_mutex;
LogOptions g_options;
std::map<std::string, std::unique_ptr<Logger>, std::less<>> g_loggers;
LogSink g_sink;

std::tm to_local_time(std::time_t value) {
  std::tm local{};
#ifdef _WIN32
  localtime_s(&local, &value);
#else
  localtime_r(&value, &local);
#endif
  return local;
}

std::string format_time(const std::tm& local) {
  char buffer[16]{};
  if (std::strftime(buffer, sizeof(buffer), "%H:%M:%S", &local) == 0) {
    return "00:00:00";
  }
  return buffer;
}

std::string format_date(const std::tm& local) {
  char buffer[16]{};
  if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d", &local) == 0) {
    return "0000-00-00";
  }
  return buffer;
}

// NLog layout uses `padding=-N:fixedLength=true`: left aligned, truncated to N.
void append_field(std::string& out, std::string_view value, std::size_t width) {
  const std::size_t copied = value.size() < width ? value.size() : width;
  out.append(value.substr(0, copied));
  out.append(width - copied, ' ');
}

// Logger names become file names, so keep them path-safe.
std::string to_file_stem(std::string_view name) {
  std::string stem;
  stem.reserve(name.size());
  for (const char ch : name) {
    const bool safe = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                      (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.';
    stem.push_back(safe ? ch : '_');
  }
  return stem.empty() ? std::string("logger") : stem;
}

// CsvLayout quotes a field when it contains the delimiter, a quote or a newline.
std::string csv_field(std::string_view value) {
  const bool needs_quotes = value.find_first_of("\t\"\r\n") != std::string_view::npos;
  if (!needs_quotes) {
    return std::string(value);
  }
  std::string quoted;
  quoted.reserve(value.size() + 2);
  quoted.push_back('"');
  for (const char ch : value) {
    if (ch == '"') {
      quoted.push_back('"');
    }
    quoted.push_back(ch);
  }
  quoted.push_back('"');
  return quoted;
}

void write_console(const std::string& line) {
  std::cout.write(line.data(), static_cast<std::streamsize>(line.size()));
  std::cout.flush();
}

// The file sink keeps one open stream per logger name and date: open, append and
// close for every Warn-or-higher line dominated the cost of logging on a busy
// server. `g_mutex`, which `Logger::write` already holds around this call, is
// what makes one shared stream safe for the per-connection, billing and GUI
// threads, and is also why the cache needs no mutex of its own.
struct FileSink {
  std::filesystem::path directory;
  std::string date;
  std::ofstream stream;
};

std::map<std::string, FileSink, std::less<>> g_file_sinks;

void write_file(const std::string& stem, const std::string& date, const std::string& line) {
  FileSink& sink = g_file_sinks[stem];
  if (!sink.stream.is_open() || sink.date != date || sink.directory != g_options.directory) {
    std::error_code error;
    std::filesystem::create_directories(g_options.directory, error);
    const auto path = g_options.directory / (stem + "_" + date + ".log");
    // Closing a stream that is already closed, or that failed to open, is a no-op;
    // this is also where a date rollover and a changed directory release the old
    // handle before the new file is opened.
    sink.stream.close();
    sink.stream.clear();
    sink.stream.open(path, std::ios::binary | std::ios::app);
    sink.directory = g_options.directory;
    sink.date = date;
    if (!sink.stream) {
      return;  // Logging must never take the server down.
    }
  }
  sink.stream.write(line.data(), static_cast<std::streamsize>(line.size()));
  // Flushed per line, so a crash still keeps every line already logged, exactly
  // as the open-append-close cycle did.
  sink.stream.flush();
}

}  // namespace

std::string_view to_string(LogLevel level) noexcept {
  switch (level) {
    case LogLevel::trace:
      return "Trace";
    case LogLevel::debug:
      return "Debug";
    case LogLevel::info:
      return "Info";
    case LogLevel::warn:
      return "Warn";
    case LogLevel::error:
      return "Error";
    case LogLevel::fatal:
      return "Fatal";
  }
  return "Unknown";
}

void configure_logging(const LogOptions& options) {
  std::scoped_lock lock(g_mutex);
  g_options = options;
}

void set_log_sink(LogSink sink) {
  LogSink previous;
  {
    std::scoped_lock lock(g_mutex);
    previous = std::move(g_sink);
    g_sink = std::move(sink);
  }
  // `previous` is destroyed outside the lock: a sink may own a window handle
  // whose destructor tries to log through the same logger.
}

Logger& Logger::get(std::string_view name) {
  std::scoped_lock lock(g_mutex);
  const auto found = g_loggers.find(name);
  if (found != g_loggers.end()) {
    return *found->second;
  }
  auto logger = std::make_unique<Logger>(std::string(name));
  Logger& reference = *logger;
  g_loggers.emplace(reference.name(), std::move(logger));
  return reference;
}

Logger::Logger(std::string name) : name_(std::move(name)) {}

bool Logger::is_enabled(LogLevel level) const noexcept {
  std::scoped_lock lock(g_mutex);
  const bool console = g_options.console_enabled && level >= g_options.console_level;
  const bool file = g_options.file_enabled && level >= g_options.file_level;
  return console || file;
}

void Logger::write(LogLevel level, std::string_view message) {
  write(level, message, std::string_view{});
}

void Logger::write(LogLevel level, std::string_view message, std::string_view detail) {
  LogSink sink;
  std::string combined;
  {
    std::scoped_lock lock(g_mutex);

    // Every sink sees the same redacted text: the console, the file, and the
    // dashboard. Redacting once here is what makes "no credential reaches an
    // output" a property of the logging layer instead of a rule every caller has
    // to remember (PRD FR-11).
    const std::string safe_message = redact_noexcept(message);
    const std::string safe_detail = redact_noexcept(detail);

    const std::tm local = to_local_time(std::chrono::system_clock::to_time_t(
        std::chrono::system_clock::now()));
    const std::string stamp = format_time(local);
    const std::string_view level_text = to_string(level);

    if (g_options.console_enabled && level >= g_options.console_level) {
      std::string line;
      line.reserve(stamp.size() + name_.size() + safe_message.size() + 32);
      line.append(stamp);
      line.append("   ");
      append_field(line, name_, 16);
      line.append("  ");
      append_field(line, level_text, 5);
      line.append("   ");
      line.append(safe_message);
      if (!safe_detail.empty()) {
        line.push_back(' ');
        line.append(safe_detail);
      }
      line.push_back('\n');
      write_console(line);
    }

    if (g_options.file_enabled && level >= g_options.file_level) {
      std::string line = csv_field(stamp);
      line.push_back('\t');
      line.append(csv_field(level_text));
      line.push_back('\t');
      line.append(csv_field(safe_message));
      if (!safe_detail.empty()) {
        line.push_back('\n');
        line.append(safe_detail);
      }
      line.push_back('\n');
      write_file(to_file_stem(name_), format_date(local), line);
    }

    if (g_sink) {
      sink = g_sink;
      combined.assign(safe_message);
      if (!safe_detail.empty()) {
        combined.push_back(' ');
        combined.append(safe_detail);
      }
    }
  }

  // The sink runs outside the logging lock: the dashboard sink takes its own
  // mutex and posts a window message, and neither may happen while console and
  // file writes are serialised.
  if (sink && !combined.empty()) {
    sink(level, name_, combined);
  }
}

}  // namespace replace::common
