#pragma once

#include "common/config/certification_config.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace replace::editor {

/// Shorthand for the configuration types, scoped to this namespace so the
/// header does not leak an alias into the global namespace.
namespace config = ::replace::common::config;

/// One editable row of the configuration form, in draw order. The count is kept
/// last so `kFieldCount` stays correct when a field is added.
enum class Field : int {
  certification_connection_string = 0,
  odbc_driver = 1,
  billing_ip = 2,
  billing_port = 3,
  billing_connection_string = 4,
  billing_odbc_driver = 5,
  whitelist_hosts = 6,
  whitelist_ips = 7,
  count = 8,
};

inline constexpr int kFieldCount = static_cast<int>(Field::count);

/// A rejected form value, with the field that caused it so the window can mark
/// the offending row instead of only showing a banner.
struct FormError final {
  Field field = Field::count;
  std::string message;
};

/// The configuration as the operator types it: every value is text, including
/// the port, so a half-typed number is representable and validation is explicit.
/// Lists are one comma-separated line each, which is what the form shows.
struct ConfigForm final {
  std::string certification_connection_string;
  std::string odbc_driver;
  std::string billing_ip;
  std::string billing_port;
  std::string billing_connection_string;
  std::string billing_odbc_driver;
  std::string whitelist_hosts;
  std::string whitelist_ips;

  /// Seeds the form from a parsed configuration. An absent optional driver
  /// becomes an empty field, which `to_config` turns back into "absent".
  [[nodiscard]] static ConfigForm from_config(
      const config::CertificationConfig& configuration);

  [[nodiscard]] const std::string& text(Field field) const;
  void set_text(Field field, std::string_view value);

  /// True when both forms hold the same text, so the window knows whether there
  /// is anything to save. Comparison is by field, not by file formatting.
  [[nodiscard]] bool same_as(const ConfigForm& other) const;

  /// First problem in draw order, or nothing when the form can be saved. A port
  /// that is not a number between 1 and 65535 is reported against its own field.
  [[nodiscard]] std::optional<FormError> validate() const;

  /// Builds the configuration the server reads. Throws `ConfigError` when
  /// `validate` would have returned a problem, so a caller that skips validation
  /// cannot save a document the server rejects.
  [[nodiscard]] config::CertificationConfig to_config() const;
};

/// `Config/Certification.json` resolved against the working directory, which is
/// the rule `GenZCert.exe` uses. The editor must not resolve it against its own
/// folder: a different launch directory would silently edit another file.
[[nodiscard]] std::filesystem::path config_path();

/// Renders `configuration` and swaps it in through a temporary file, so a failed
/// write cannot leave a truncated configuration behind. Returns false and fills
/// `error` on failure.
[[nodiscard]] bool write_config_file(const config::CertificationConfig& configuration,
                                     const std::filesystem::path& path, std::string& error);

/// Splits one comma-separated line, trimming spaces and dropping empty entries.
/// Empty entries are dropped because the configuration parser rejects them.
[[nodiscard]] std::vector<std::string> split_list(std::string_view text);

/// Joins values as `a, b`, the spelling the form shows.
[[nodiscard]] std::string join_list(const std::vector<std::string>& values);

/// Tables the database page can open, in the order the loader reads them.
[[nodiscard]] std::vector<std::string> certification_tables();

}  // namespace replace::editor
