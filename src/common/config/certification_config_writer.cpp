#include "common/config/certification_config_writer.hpp"

#include "common/secret.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace replace::common::config {
namespace {

void append_string(std::string& target, std::string_view text) {
  target.push_back('"');
  target += escape_json_string(text);
  target.push_back('"');
}

/// Protects a secret for storage. Throws `secret::SecretError` when encryption is
/// unavailable, which the caller reports instead of writing a plaintext document.
[[nodiscard]] std::string protect_secret(std::string_view text) {
  if (text.empty()) {
    return {};
  }
  return secret::protect_if_needed(text);
}

void append_string_array(std::string& target, const std::vector<std::string>& values,
                         std::string_view indent) {
  if (values.empty()) {
    target += "[]";
    return;
  }
  target += "[\n";
  for (std::size_t index = 0; index < values.size(); ++index) {
    target += indent;
    target += "  ";
    append_string(target, protect_secret(values[index]));
    target += index + 1 == values.size() ? "\n" : ",\n";
  }
  target += indent;
  target += "]";
}

}  // namespace

std::string escape_json_string(std::string_view text) {
  std::string result;
  result.reserve(text.size() + 8);
  constexpr char kHex[] = "0123456789abcdef";
  for (const char character : text) {
    const auto byte = static_cast<unsigned char>(character);
    switch (character) {
      case '"':
        result += "\\\"";
        break;
      case '\\':
        result += "\\\\";
        break;
      case '\n':
        result += "\\n";
        break;
      case '\r':
        result += "\\r";
        break;
      case '\t':
        result += "\\t";
        break;
      default:
        if (byte < 0x20U) {
          result += "\\u00";
          result.push_back(kHex[byte >> 4U]);
          result.push_back(kHex[byte & 0x0FU]);
        } else {
          result.push_back(character);
        }
        break;
    }
  }
  return result;
}

std::string to_json_document(const CertificationConfig& config) {
  std::string out;
  out.reserve(512);
  out += "{\n  \"CertificationConnectionString\": ";
  // The connection strings carry credentials and the billing endpoint and its
  // whitelist describe where money traffic goes, so every string in the document
  // is stored protected (PRD D-24). `Billing/Port` stays a number because the
  // schema types it as an integer; a port alone names no host. A value that is
  // already protected is left alone, which is what makes re-saving idempotent.
  append_string(out, protect_secret(config.certification_connection_string));
  if (config.odbc_driver.has_value() && !config.odbc_driver->empty()) {
    out += ",\n  \"OdbcDriver\": ";
    append_string(out, *config.odbc_driver);
  }
  out += ",\n  \"Billing\": {\n    \"IP\": ";
  append_string(out, protect_secret(config.billing.ip));
  out += ",\n    \"Port\": ";
  out += std::to_string(config.billing.port);
  out += ",\n    \"ConnectionString\": ";
  append_string(out, protect_secret(config.billing.connection_string));
  out += ",\n    \"WhitelistHosts\": ";
  append_string_array(out, config.billing.whitelist_hosts, "    ");
  out += ",\n    \"WhitelistIPs\": ";
  append_string_array(out, config.billing.whitelist_ips, "    ");
  if (config.billing.odbc_driver.has_value() && !config.billing.odbc_driver->empty()) {
    out += ",\n    \"OdbcDriver\": ";
    append_string(out, *config.billing.odbc_driver);
  }
  out += "\n  }\n}\n";
  return out;
}

}  // namespace replace::common::config
