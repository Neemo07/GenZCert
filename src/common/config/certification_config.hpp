#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace replace::common::config {

/// Port of `Replace.Common.Billing.Model.BillingConfig`.
struct BillingConfig final {
  std::string ip;
  std::uint16_t port = 0;
  std::string connection_string;
  std::vector<std::string> whitelist_hosts;
  std::vector<std::string> whitelist_ips;

  /// `OdbcDriver` under `Billing`; overrides driver auto-detection for the
  /// account database only.
  std::optional<std::string> odbc_driver;
};

/// Port of `Replace.Certification.Config.CertificationConfig` plus the
/// `OdbcDriver` extension (PRD FR-1).
struct CertificationConfig final {
  std::string certification_connection_string;

  /// `OdbcDriver` under the root; overrides driver auto-detection for the
  /// certification database only.
  std::optional<std::string> odbc_driver;

  BillingConfig billing;
};

/// Configuration rejection. The message names the element or attribute, never a
/// value, so a credential cannot leak through a startup error.
class ConfigError final : public std::runtime_error {
 public:
  explicit ConfigError(const std::string& message) : std::runtime_error(message) {}
};

/// Parses a `CertificationConfig` document. Missing required elements, unknown
/// duplicates, and malformed numbers are rejected.
[[nodiscard]] CertificationConfig parse_config(std::string_view document);

/// Reads and parses `path`. Throws `ConfigError` when the file cannot be read.
[[nodiscard]] CertificationConfig load_config(const std::filesystem::path& path);

}  // namespace replace::common::config
