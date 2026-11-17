#pragma once

#include "common/billing/http_server.hpp"
#include "common/billing/silk_data.hpp"
#include "common/config/certification_config.hpp"
#include "common/db/odbc.hpp"
#include "common/log.hpp"

#include <cstdint>
#include <memory>
#include <string_view>

namespace replace::common::billing {

/// Account-database lookup: the exact `_GetSilkDataForGameServer` batch of the
/// original `BillingManager.GetSilkData` (PRD FR-9). The JID is an integer that
/// has already been parsed, so interpolating it cannot inject SQL.
class SilkDataProvider final : public ISilkDataProvider {
 public:
  /// `connection` must outlive the provider.
  explicit SilkDataProvider(replace::common::db::OdbcConnection& connection)
      : connection_(&connection) {}

  [[nodiscard]] SilkData get_silk_data(std::int32_t jid) override;

 private:
  replace::common::db::OdbcConnection* connection_;
};

/// Port of `BillingManager`: the account database plus the two billing routes
/// behind the whitelist, served by `HttpServer`.
class BillingManager final {
 public:
  BillingManager(const config::BillingConfig& config, Logger& logger);
  /// Test seam: use `provider` instead of opening the account database.
  BillingManager(const config::BillingConfig& config, Logger& logger,
                 ISilkDataProvider& provider);
  BillingManager(const BillingManager&) = delete;
  BillingManager& operator=(const BillingManager&) = delete;
  BillingManager(BillingManager&&) = delete;
  BillingManager& operator=(BillingManager&&) = delete;
  ~BillingManager();

  /// Registers the routes, opens the account database when none was injected,
  /// then starts the listener. Throws on a database or bind failure.
  void load();

  void stop() noexcept;

  [[nodiscard]] const config::BillingConfig& config() const noexcept { return config_; }
  [[nodiscard]] Logger& logger() noexcept { return logger_; }

  /// Throws when the database reports a failure for `jid`.
  [[nodiscard]] SilkData get_silk_data(std::int32_t jid);

  /// Whitelist test of `FilteredHttpHandler`: resolve every `WhitelistHosts`
  /// entry, add `WhitelistIPs`, compare the client address. An empty whitelist
  /// denies everyone. A host that cannot be resolved is logged and skipped.
  [[nodiscard]] bool is_client_allowed(std::string_view client_ip);

  [[nodiscard]] std::uint16_t bound_port() const noexcept { return server_.bound_port(); }

 private:
  void open_database();

  config::BillingConfig config_;
  Logger& logger_;
  replace::common::db::OdbcConnection connection_;
  ISilkDataProvider* provider_ = nullptr;
  std::unique_ptr<ISilkDataProvider> owned_provider_;
  HttpServer server_;
  std::unique_ptr<IHttpHandler> server_state_handler_;
  std::unique_ptr<IHttpHandler> silk_data_call_handler_;
};

}  // namespace replace::common::billing
