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

ConfigForm ConfigForm::from_config(const CertificationConfig& configuration) {
  ConfigForm form;
  form.certification_connection_string = configuration.certification_connection_string;
  form.odbc_driver = configuration.odbc_driver.value_or(std::string{});
  form.billing_ip = configuration.billing.ip;
  form.billing_port = std::to_string(configuration.billing.port);
  form.billing_connection_string = configuration.billing.connection_string;
  form.billing_odbc_driver = configuration.billing.odbc_driver.value_or(std::string{});
  form.whitelist_hosts = join_list(configuration.billing.whitelist_hosts);
  form.whitelist_ips = join_list(configuration.billing.whitelist_ips);
  return form;
}

const std::string& ConfigForm::text(Field field) const {
  switch (field) {
    case Field::certification_connection_string:
      return certification_connection_string;
    case Field::odbc_driver:
      return odbc_driver;
    case Field::billing_ip:
      return billing_ip;
    case Field::billing_port:
      return billing_port;
    case Field::billing_connection_string:
      return billing_connection_string;
    case Field::billing_odbc_driver:
      return billing_odbc_driver;
    case Field::whitelist_hosts:
      return whitelist_hosts;
    case Field::whitelist_ips:
      return whitelist_ips;
    case Field::count:
      break;
  }
  return certification_connection_string;
}

void ConfigForm::set_text(Field field, std::string_view value) {
  switch (field) {
    case Field::certification_connection_string:
      certification_connection_string.assign(value);
      return;
    case Field::odbc_driver:
      odbc_driver.assign(value);
      return;
    case Field::billing_ip:
      billing_ip.assign(value);
      return;
    case Field::billing_port:
      billing_port.assign(value);
      return;
    case Field::billing_connection_string:
      billing_connection_string.assign(value);
      return;
    case Field::billing_odbc_driver:
      billing_odbc_driver.assign(value);
      return;
    case Field::whitelist_hosts:
      whitelist_hosts.assign(value);
      return;
    case Field::whitelist_ips:
      whitelist_ips.assign(value);
      return;
    case Field::count:
      return;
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
  if (trim(certification_connection_string).empty()) {
    return FormError{Field::certification_connection_string,
                     "CertificationConnectionString is required"};
  }
  if (trim(billing_ip).empty()) {
    return FormError{Field::billing_ip, "Billing/IP is required"};
  }
  if (parse_port(billing_port) == std::nullopt) {
    return FormError{Field::billing_port, "Billing/Port must be 1-65535"};
  }
  if (trim(billing_connection_string).empty()) {
    return FormError{Field::billing_connection_string,
                     "Billing/ConnectionString is required"};
  }
  return std::nullopt;
}

CertificationConfig ConfigForm::to_config() const {
  const std::optional<FormError> problem = validate();
  if (problem.has_value()) {
    throw ConfigError(problem->message);
  }

  CertificationConfig configuration;
  configuration.certification_connection_string =
      std::string(trim(certification_connection_string));
  if (!trim(odbc_driver).empty()) {
    configuration.odbc_driver = std::string(trim(odbc_driver));
  }
  configuration.billing.ip = std::string(trim(billing_ip));
  // `validate` already rejected anything `parse_port` cannot read, so the
  // dereference is safe and stays here instead of a second format check.
  configuration.billing.port = *parse_port(billing_port);
  configuration.billing.connection_string = std::string(trim(billing_connection_string));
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
