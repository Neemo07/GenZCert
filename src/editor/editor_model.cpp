#include "editor/editor_model.hpp"

#include "common/config/certification_config_writer.hpp"

#include <charconv>
#include <cstddef>
#include <fstream>
#include <system_error>
#include <utility>

namespace replace::editor {
namespace {

using config::CertificationConfig;
using config::ConfigError;
constexpr std::string_view kConfigRelative = "Config/Certification.json";

[[nodiscard]] std::string_view trim(std::string_view text) noexcept {
  constexpr std::string_view kSpace = " \t\r\n";
  const std::size_t first = text.find_first_not_of(kSpace);
  if (first == std::string_view::npos) {
    return {};
  }
  const std::size_t last = text.find_last_not_of(kSpace);
  return text.substr(first, last - first + 1);
}

/// Parses the port field. A separate function keeps `validate` and `to_config`
/// from disagreeing about what a valid port is.
[[nodiscard]] std::optional<std::uint16_t> parse_port(std::string_view text) {
  const std::string_view body = trim(text);
  if (body.empty()) {
    return std::nullopt;
  }
  std::uint32_t port = 0;
  const auto result = std::from_chars(body.data(), body.data() + body.size(), port);
  if (result.ec != std::errc{} || result.ptr != body.data() + body.size() || port == 0 ||
      port > 0xFFFFU) {
    return std::nullopt;
  }
  return static_cast<std::uint16_t>(port);
}

}  // namespace

namespace {

using common::db::SqlAuthMode;
using common::db::SqlConnectionSettings;

ConfigForm::SqlBlock block_from_string(const std::string& connection_string) {
  const SqlConnectionSettings settings = common::db::parse_sql_connection(connection_string);
  ConfigForm::SqlBlock block;
  block.server = settings.server;
  block.database = settings.database;
  block.auth = auth_text(settings.mode);
  block.user = settings.user;
  block.password = settings.password;
  block.options = settings.options;
  return block;
}

[[nodiscard]] std::string block_to_string(const ConfigForm::SqlBlock& block) {
  SqlConnectionSettings settings;
  settings.mode = auth_mode_from_text(block.auth);
  settings.server = std::string(trim(block.server));
  settings.database = std::string(trim(block.database));
  settings.user = std::string(trim(block.user));
  settings.password = block.password;
  settings.options = std::string(trim(block.options));
  return common::db::build_sql_connection(settings);
}

/// Pointer to the text a field edits. One table keeps `text` and `set_text` in
/// step, so a new field cannot be readable but not writable.
[[nodiscard]] std::string* slot(ConfigForm& form, Field field) {
  switch (field) {
    case Field::certification_server: return &form.certification.server;
    case Field::certification_database: return &form.certification.database;
    case Field::certification_auth: return &form.certification.auth;
    case Field::certification_user: return &form.certification.user;
    case Field::certification_password: return &form.certification.password;
    case Field::certification_options: return &form.certification.options;
    case Field::odbc_driver: return &form.odbc_driver;
    case Field::billing_ip: return &form.billing_ip;
    case Field::billing_port: return &form.billing_port;
    case Field::billing_server: return &form.billing.server;
    case Field::billing_database: return &form.billing.database;
    case Field::billing_auth: return &form.billing.auth;
    case Field::billing_user: return &form.billing.user;
    case Field::billing_password: return &form.billing.password;
    case Field::billing_options: return &form.billing.options;
    case Field::billing_odbc_driver: return &form.billing_odbc_driver;
    case Field::whitelist_hosts: return &form.whitelist_hosts;
    case Field::whitelist_ips: return &form.whitelist_ips;
    case Field::count: break;
  }
  return nullptr;
}

/// First problem inside one SQL block, or nothing.
[[nodiscard]] std::optional<FormError> validate_block(const ConfigForm::SqlBlock& block,
                                                      SqlTarget target, const char* name) {
  const SqlFields fields = sql_fields(target);
  if (trim(block.server).empty()) {
    return FormError{fields.server, std::string(name) + " server is required"};
  }
  if (trim(block.database).empty()) {
    return FormError{fields.database, std::string(name) + " database is required"};
  }
  if (auth_mode_from_text(block.auth) != SqlAuthMode::windows_login &&
      trim(block.user).empty()) {
    return FormError{fields.user, std::string(name) + " user is required for a SQL login"};
  }
  return std::nullopt;
}

}  // namespace

std::string auth_text(SqlAuthMode mode) {
  switch (mode) {
    case SqlAuthMode::windows_login: return "windows";
    case SqlAuthMode::remote_sql_login: return "remote";
    case SqlAuthMode::sql_login: break;
  }
  return "sql";
}

SqlAuthMode auth_mode_from_text(std::string_view text) {
  if (text == "windows") {
    return SqlAuthMode::windows_login;
  }
  if (text == "remote") {
    return SqlAuthMode::remote_sql_login;
  }
  return SqlAuthMode::sql_login;
}

ConfigForm ConfigForm::from_config(const CertificationConfig& configuration) {
  ConfigForm form;
  form.certification = block_from_string(configuration.certification_connection_string);
  form.odbc_driver = configuration.odbc_driver.value_or(std::string{});
  form.billing_ip = configuration.billing.ip;
  form.billing_port = std::to_string(configuration.billing.port);
  form.billing = block_from_string(configuration.billing.connection_string);
  form.billing_odbc_driver = configuration.billing.odbc_driver.value_or(std::string{});
  form.whitelist_hosts = join_list(configuration.billing.whitelist_hosts);
  form.whitelist_ips = join_list(configuration.billing.whitelist_ips);
  return form;
}

std::string ConfigForm::connection_string(SqlTarget target) const {
  return block_to_string(target == SqlTarget::certification ? certification : billing);
}

SqlAuthMode ConfigForm::auth_mode(SqlTarget target) const {
  return auth_mode_from_text(target == SqlTarget::certification ? certification.auth
                                                               : billing.auth);
}

const std::string& ConfigForm::text(Field field) const {
  // `slot` is non-const because `set_text` shares it; reading never modifies.
  const std::string* value = slot(const_cast<ConfigForm&>(*this), field);
  return value != nullptr ? *value : certification.server;
}

void ConfigForm::set_text(Field field, std::string_view value) {
  if (std::string* target = slot(*this, field); target != nullptr) {
    target->assign(value);
  }
}

bool ConfigForm::same_as(const ConfigForm& other) const {
  for (int index = 0; index < kFieldCount; ++index) {
    const auto field = static_cast<Field>(index);
    if (text(field) != other.text(field)) {
      return false;
    }
  }
  return true;
}

std::optional<FormError> ConfigForm::validate() const {
  // Same requirements as `parse_config`, checked in the form's own draw order so
  // the first marked row is the one nearest the top of the card.
  if (auto problem = validate_block(certification, SqlTarget::certification, "Certification")) {
    return problem;
  }
  if (trim(billing_ip).empty()) {
    return FormError{Field::billing_ip, "Billing/IP is required"};
  }
  if (parse_port(billing_port) == std::nullopt) {
    return FormError{Field::billing_port, "Billing/Port must be 1-65535"};
  }
  return validate_block(billing, SqlTarget::billing, "Billing");
}

CertificationConfig ConfigForm::to_config() const {
  const std::optional<FormError> problem = validate();
  if (problem.has_value()) {
    throw ConfigError(problem->message);
  }

  CertificationConfig configuration;
  configuration.certification_connection_string = connection_string(SqlTarget::certification);
  if (!trim(odbc_driver).empty()) {
    configuration.odbc_driver = std::string(trim(odbc_driver));
  }
  configuration.billing.ip = std::string(trim(billing_ip));
  // `validate` already rejected anything `parse_port` cannot read, so the
  // dereference is safe and stays here instead of a second format check.
  configuration.billing.port = *parse_port(billing_port);
  configuration.billing.connection_string = connection_string(SqlTarget::billing);
  if (!trim(billing_odbc_driver).empty()) {
    configuration.billing.odbc_driver = std::string(trim(billing_odbc_driver));
  }
  configuration.billing.whitelist_hosts = split_list(whitelist_hosts);
  configuration.billing.whitelist_ips = split_list(whitelist_ips);
  return configuration;
}

std::filesystem::path config_path() {
  return std::filesystem::current_path() / kConfigRelative;
}

bool write_config_file(const CertificationConfig& configuration,
                       const std::filesystem::path& path, std::string& error) {
  std::error_code code;
  std::filesystem::create_directories(path.parent_path(), code);

  const std::filesystem::path temporary = path.string() + ".tmp";
  {
    std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
    if (!stream) {
      error = "cannot write " + temporary.string();
      return false;
    }
    stream << config::to_json_document(configuration);
    if (!stream) {
      error = "write failed: " + temporary.string();
      return false;
    }
  }

  std::filesystem::rename(temporary, path, code);
  if (code) {
    // Windows refuses to rename onto an existing file, so the old one is removed
    // first. The new document is already complete on disk at that point.
    std::filesystem::remove(path, code);
    std::filesystem::rename(temporary, path, code);
    if (code) {
      error = "cannot replace " + path.string() + ": " + code.message();
      return false;
    }
  }
  return true;
}

std::vector<std::string> split_list(std::string_view text) {
  std::vector<std::string> values;
  std::string part;
  const auto flush = [&values, &part] {
    const std::string_view body = trim(part);
    if (!body.empty()) {
      values.emplace_back(body);
    }
    part.clear();
  };
  for (const char character : text) {
    if (character == ',') {
      flush();
      continue;
    }
    part.push_back(character);
  }
  flush();
  return values;
}

std::string join_list(const std::vector<std::string>& values) {
  std::string joined;
  for (std::size_t index = 0; index < values.size(); ++index) {
    if (index != 0) {
      joined += ", ";
    }
    joined += values[index];
  }
  return joined;
}

std::vector<std::string> certification_tables() {
  return {"Module",        "Content", "Division", "Farm",    "FarmContent",
          "Shard",         "ServerMachine", "ServerBody", "ServerCord"};
}

}  // namespace replace::editor
