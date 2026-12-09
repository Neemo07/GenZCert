#pragma once

#include "common/config/certification_config.hpp"
#include "common/db/connection_string.hpp"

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
  certification_server = 0,
  certification_database = 1,
  certification_auth = 2,
  certification_user = 3,
  certification_password = 4,
  certification_options = 5,
  odbc_driver = 6,
  billing_ip = 7,
  billing_port = 8,
  billing_server = 9,
  billing_database = 10,
  billing_auth = 11,
  billing_user = 12,
  billing_password = 13,
  billing_options = 14,
  billing_odbc_driver = 15,
  whitelist_hosts = 16,
  whitelist_ips = 17,
  count = 18,
};

/// The two SQL connections the form edits.
enum class SqlTarget : int { certification = 0, billing = 1 };

/// Fields that make up one SQL connection block, in draw order.
struct SqlFields final {
  Field server;
  Field database;
  Field auth;
  Field user;
  Field password;
  Field options;
};

[[nodiscard]] constexpr SqlFields sql_fields(SqlTarget target) noexcept {
  return target == SqlTarget::certification
             ? SqlFields{Field::certification_server, Field::certification_database,
                         Field::certification_auth,   Field::certification_user,
                         Field::certification_password, Field::certification_options}
             : SqlFields{Field::billing_server, Field::billing_database, Field::billing_auth,
                         Field::billing_user,   Field::billing_password,  Field::billing_options};
}

/// True for the fields that hold a choice (`windows` / `sql` / `remote`) instead
/// of typed text. The window draws them as buttons.
[[nodiscard]] constexpr bool is_auth_field(Field field) noexcept {
  return field == Field::certification_auth || field == Field::billing_auth;
}

/// True for the password fields, which the window masks.
[[nodiscard]] constexpr bool is_password_field(Field field) noexcept {
  return field == Field::certification_password || field == Field::billing_password;
}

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
  /// One SQL connection as typed. `auth` is `windows`, `sql` or `remote`; the
  /// connection string the server reads is built from these, so the operator
  /// never has to write one. `options` keeps any other `Key=Value` pairs.
  struct SqlBlock final {
    std::string server;
    std::string database;
    std::string auth = "sql";
    std::string user;
    std::string password;
    std::string options;
  };

  SqlBlock certification;
  std::string odbc_driver;
  std::string billing_ip;
  std::string billing_port;
  SqlBlock billing;
  std::string billing_odbc_driver;
  std::string whitelist_hosts;
  std::string whitelist_ips;

  /// Seeds the form from a parsed configuration. An absent optional driver
  /// becomes an empty field, which `to_config` turns back into "absent".
  [[nodiscard]] static ConfigForm from_config(
      const config::CertificationConfig& configuration);

  /// The .NET connection string for one block, built from its fields.
  [[nodiscard]] std::string connection_string(SqlTarget target) const;

  /// Authentication mode of one block (`auth` text, `sql` when unrecognised).
  [[nodiscard]] common::db::SqlAuthMode auth_mode(SqlTarget target) const;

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

/// Text stored in `SqlBlock::auth` for a mode, and back. Unknown text reads as
/// `sql_login`, which is what a hand-edited file most likely meant.
[[nodiscard]] std::string auth_text(common::db::SqlAuthMode mode);
[[nodiscard]] common::db::SqlAuthMode auth_mode_from_text(std::string_view text);

/// Tables the database page can open, in the order the loader reads them.
[[nodiscard]] std::vector<std::string> certification_tables();

}  // namespace replace::editor
