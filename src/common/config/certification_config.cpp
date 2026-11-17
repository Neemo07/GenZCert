#include "common/config/certification_config.hpp"

#include "common/config/json.hpp"

#include "common/secret.hpp"

#include <charconv>
#include <fstream>
#include <sstream>
#include <string_view>
#include <utility>

namespace replace::common::config {
namespace {

[[nodiscard]] std::string_view trim(std::string_view text) noexcept {
  constexpr std::string_view kSpace = " \t\r\n";
  const std::size_t first = text.find_first_not_of(kSpace);
  if (first == std::string_view::npos) {
    return {};
  }
  const std::size_t last = text.find_last_not_of(kSpace);
  return text.substr(first, last - first + 1);
}

[[nodiscard]] const json::Value* member(const json::Value& parent, std::string_view name) {
  return parent.member(name);
}

[[nodiscard]] std::string describe(std::string_view path, const char* article = "member") {
  return std::string(article) + " '" + std::string(path) + "'";
}

/// Reveals a protected secret, turning a DPAPI failure into a `ConfigError` that
/// names the field. The secret itself never appears in the message.
[[nodiscard]] std::string reveal_secret(std::string value) {
  try {
    return secret::reveal(value);
  } catch (const secret::SecretError& error) {
    throw ConfigError(error.what());
  }
}

[[nodiscard]] std::string required_string(const json::Value& parent, std::string_view path,
                                          std::string_view name) {
  const json::Value* value = member(parent, name);
  if (value == nullptr) {
    throw ConfigError("missing required " + describe(path));
  }
  if (!value->is_string()) {
    throw ConfigError(describe(path) + " must be a string, found " +
                      json::Value::type_name(value->type));
  }
  const std::string_view text = trim(value->text);
  if (text.empty()) {
    throw ConfigError(describe(path) + " is empty");
  }
  return std::string(text);
}

[[nodiscard]] std::optional<std::string> optional_string(const json::Value& parent,
                                                        std::string_view path,
                                                        std::string_view name) {
  const json::Value* value = member(parent, name);
  if (value == nullptr) {
    return std::nullopt;
  }
  if (!value->is_string()) {
    throw ConfigError(describe(path) + " must be a string, found " +
                      json::Value::type_name(value->type));
  }
  const std::string_view text = trim(value->text);
  if (text.empty()) {
    return std::nullopt;
  }
  return std::string(text);
}

[[nodiscard]] std::vector<std::string> string_array(const json::Value& parent,
                                                    std::string_view path,
                                                    std::string_view name) {
  std::vector<std::string> values;
  const json::Value* value = member(parent, name);
  if (value == nullptr) {
    return values;
  }
  if (!value->is_array()) {
    throw ConfigError(describe(path) + " must be an array of strings, found " +
                      json::Value::type_name(value->type));
  }
  for (const json::Value& entry : value->elements) {
    if (!entry.is_string()) {
      throw ConfigError(describe(path) + " must contain only strings, found " +
                        json::Value::type_name(entry.type));
    }
    std::string text(trim(entry.text));
    if (text.empty()) {
      throw ConfigError(describe(path) + " contains an empty entry");
    }
    values.push_back(std::move(text));
  }
  return values;
}

/// Reveals every entry of a stored array (PRD D-24). The billing endpoint and its
/// whitelist are protected on disk too, so the process only ever holds plaintext.
[[nodiscard]] std::vector<std::string> reveal_list(std::vector<std::string> values) {
  for (std::string& value : values) {
    value = reveal_secret(std::move(value));
  }
  return values;
}

[[nodiscard]] std::uint16_t parse_port(const json::Value& billing) {
  const json::Value* value = member(billing, "Port");
  if (value == nullptr) {
    throw ConfigError("missing required member 'Billing/Port'");
  }
  if (!value->is_number()) {
    throw ConfigError(describe("Billing/Port") + " must be a number, found " +
                      json::Value::type_name(value->type));
  }
  // The original read a string attribute; the JSON form requires an integer
  // literal, so `1.0` and `1e3` are rejected instead of silently rounded.
  const std::string_view text = value->text;
  std::uint32_t port = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), port);
  if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || port > 0xFFFFU) {
    throw ConfigError("member 'Billing/Port' is not an unsigned 16-bit integer");
  }
  return static_cast<std::uint16_t>(port);
}

}  // namespace

CertificationConfig parse_config(std::string_view document) {
  json::Value root;
  try {
    root = json::parse(document);
  } catch (const json::JsonError& error) {
    throw ConfigError(std::string("malformed configuration: ") + error.what());
  }

  if (!root.is_object()) {
    throw ConfigError(std::string("configuration root must be a JSON object, found ") +
                      json::Value::type_name(root.type));
  }

  CertificationConfig config;
  // Secrets are stored protected (PRD D-24), so a value is revealed here and the
  // rest of the process only ever holds plaintext. A failed decryption names the
  // cause instead of the value, which stays out of every message.
  config.certification_connection_string = reveal_secret(
      required_string(root, "CertificationConnectionString", "CertificationConnectionString"));
  config.odbc_driver = optional_string(root, "OdbcDriver", "OdbcDriver");

  const json::Value* billing = member(root, "Billing");
  if (billing == nullptr) {
    throw ConfigError("missing required member 'Billing'");
  }
  if (!billing->is_object()) {
    throw ConfigError(describe("Billing") + " must be an object, found " +
                      json::Value::type_name(billing->type));
  }

  config.billing.ip = reveal_secret(required_string(*billing, "Billing/IP", "IP"));
  config.billing.port = parse_port(*billing);
  config.billing.connection_string = reveal_secret(
      required_string(*billing, "Billing/ConnectionString", "ConnectionString"));
  config.billing.whitelist_hosts =
      reveal_list(string_array(*billing, "Billing/WhitelistHosts", "WhitelistHosts"));
  config.billing.whitelist_ips =
      reveal_list(string_array(*billing, "Billing/WhitelistIPs", "WhitelistIPs"));
  config.billing.odbc_driver = optional_string(*billing, "Billing/OdbcDriver", "OdbcDriver");

  return config;
}

CertificationConfig load_config(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    throw ConfigError("cannot open configuration file: " + path.string());
  }
  std::ostringstream contents;
  contents << stream.rdbuf();
  if (stream.bad()) {
    throw ConfigError("cannot read configuration file: " + path.string());
  }
  return parse_config(contents.str());
}

}  // namespace replace::common::config