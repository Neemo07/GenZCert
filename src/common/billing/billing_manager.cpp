#include "common/billing/billing_manager.hpp"

#include "common/db/connection_string.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <array>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace replace::common::billing {
namespace {

using Ipv4 = std::array<std::uint8_t, 4>;

/// .NET `ToLower()` over the ASCII range; the configured paths are ASCII, and
/// leaving other bytes alone keeps CP1252 text intact.
[[nodiscard]] std::string ascii_lower(std::string_view text) {
  std::string lowered(text);
  for (char& value : lowered) {
    if (value >= 'A' && value <= 'Z') {
      value = static_cast<char>(value - 'A' + 'a');
    }
  }
  return lowered;
}

[[nodiscard]] bool parse_ipv4(std::string_view text, Ipv4& address) {
  const std::string copy(text);
  in_addr parsed{};
  if (::inet_pton(AF_INET, copy.c_str(), &parsed) != 1) {
    return false;
  }
  std::memcpy(address.data(), &parsed, address.size());
  return true;
}

/// `Dns.GetHostAddresses(host)`, limited to the IPv4 answers this listener can
/// observe. A resolution failure is logged and skipped instead of taking the
/// worker down (PRD D-7).
[[nodiscard]] std::vector<Ipv4> resolve_host(std::string_view host, Logger& logger) {
  std::vector<Ipv4> addresses;

  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  addrinfo* result = nullptr;
  const std::string name(host);
  const int status = ::getaddrinfo(name.c_str(), nullptr, &hints, &result);
  if (status != 0) {
    logger.warn("Whitelist host could not be resolved: " + name);
    return addresses;
  }

  for (const addrinfo* entry = result; entry != nullptr; entry = entry->ai_next) {
    if (entry->ai_family != AF_INET || entry->ai_addr == nullptr) {
      continue;
    }
    const auto* address = reinterpret_cast<const sockaddr_in*>(entry->ai_addr);
    Ipv4 bytes{};
    std::memcpy(bytes.data(), &address->sin_addr, bytes.size());
    addresses.push_back(bytes);
  }

  ::freeaddrinfo(result);
  return addresses;
}

/// The base of `FilteredHttpHandler`: whitelist first, path second, so a denied
/// client receives 403 even for a path no handler owns.
class FilteredHttpHandler : public IHttpHandler {
 public:
  explicit FilteredHttpHandler(BillingManager& manager) : manager_(manager) {}

  [[nodiscard]] bool handle(const HttpRequest& request, std::string& body) final {
    if (!manager_.is_client_allowed(request.client_ip)) {
      throw AccessDenied();
    }
    return route(request, body);
  }

 protected:
  [[nodiscard]] virtual bool route(const HttpRequest& request, std::string& body) = 0;

  BillingManager& manager_;
};

class ServerStateHandler final : public FilteredHttpHandler {
 public:
  using FilteredHttpHandler::FilteredHttpHandler;

 protected:
  [[nodiscard]] bool route(const HttpRequest& request, std::string& body) override {
    if (ascii_lower(request.path) != "/billing_serverstate.asp") {
      return false;
    }
    body = "1";
    return true;
  }
};

class SilkDataCallHandler final : public FilteredHttpHandler {
 public:
  using FilteredHttpHandler::FilteredHttpHandler;

 protected:
  [[nodiscard]] bool route(const HttpRequest& request, std::string& body) override {
    if (ascii_lower(request.path) != "/billing_silkdatacall.asp") {
      return false;
    }

    const std::string jid_text = request.query_value("JID");
    std::int32_t jid = 0;
    if (!try_parse_int(jid_text, jid)) {
      // Port of `Caller.GetMemberName()` in the original warning: the caller was
      // `Handle`.
      manager_.logger().warn("Handle: Invalid JID format");
      body = "-2";
      return true;
    }

    const SilkData data = manager_.get_silk_data(jid);
    body = "1:" + std::to_string(data.silk_own) + "," + std::to_string(data.silk_gift) + "," +
           std::to_string(data.mileage) + "," + silk_checksum(jid, data);
    return true;
  }
};

}  // namespace

SilkData SilkDataProvider::get_silk_data(std::int32_t jid) {
  std::string sql =
      "DECLARE @ReturnValue int DECLARE @SilkOwn int DECLARE @SilkGift int DECLARE @Mileage int "
      "EXEC @ReturnValue = _GetSilkDataForGameServer ";
  sql += std::to_string(jid);
  sql += ", @SilkOwn OUTPUT, @SilkGift OUTPUT, @Mileage OUTPUT ";
  sql += "SELECT @ReturnValue, @SilkOwn, @SilkGift, @Mileage";

  const std::unique_ptr<replace::common::db::OdbcStatement> reader = connection_->query(sql);
  if (!reader->next()) {
    throw std::runtime_error("Error reading value");
  }
  if (reader->int32(0) != 0) {
    throw std::runtime_error("Error getting value");
  }

  SilkData data;
  data.silk_own = reader->int32(1);
  data.silk_gift = reader->int32(2);
  data.mileage = reader->int32(3);
  return data;
}

BillingManager::BillingManager(const config::BillingConfig& config, Logger& logger)
    : config_(config), logger_(logger), server_(config.ip, config.port, logger) {}

BillingManager::BillingManager(const config::BillingConfig& config, Logger& logger,
                               ISilkDataProvider& provider)
    : config_(config), logger_(logger), provider_(&provider), server_(config.ip, config.port, logger) {}

BillingManager::~BillingManager() { stop(); }

void BillingManager::load() {
  // Original order: prefixes, handlers, database, listen (PRD FR-9).
  server_state_handler_ = std::make_unique<ServerStateHandler>(*this);
  silk_data_call_handler_ = std::make_unique<SilkDataCallHandler>(*this);
  server_.add_handler(*server_state_handler_);
  server_.add_handler(*silk_data_call_handler_);

  if (provider_ == nullptr) {
    open_database();
    owned_provider_ = std::make_unique<SilkDataProvider>(connection_);
    provider_ = owned_provider_.get();
  }

  server_.start();
  logger_.info("Billing listening on http://" + config_.ip + ":" +
               std::to_string(bound_port()) + "/");
}

void BillingManager::stop() noexcept { server_.stop(); }

void BillingManager::open_database() {
  const replace::common::db::ConnectionStringMapping mapping =
      replace::common::db::map_connection_string(config_.connection_string);
  for (const std::string& warning : mapping.warnings) {
    logger_.warn(warning);
  }

  const std::string driver =
      config_.odbc_driver.has_value() ? *config_.odbc_driver : mapping.driver;
  const std::string odbc_string = replace::common::db::to_odbc_string(mapping.entries, driver);

  if (driver.empty()) {
    connection_.open(odbc_string, replace::common::db::OdbcConnection::default_drivers());
  } else {
    connection_.open(odbc_string);
  }
}

SilkData BillingManager::get_silk_data(std::int32_t jid) {
  return provider_->get_silk_data(jid);
}

bool BillingManager::is_client_allowed(std::string_view client_ip) {
  Ipv4 client{};
  if (!parse_ipv4(client_ip, client)) {
    return false;
  }

  for (const std::string& host : config_.whitelist_hosts) {
    for (const Ipv4& address : resolve_host(host, logger_)) {
      if (address == client) {
        return true;
      }
    }
  }

  for (const std::string& text : config_.whitelist_ips) {
    Ipv4 address{};
    if (!parse_ipv4(text, address)) {
      // `IPAddress.Parse` threw here; the configuration is at fault, so report
      // it without denying the other entries.
      logger_.warn("WhitelistIPs entry is not an IPv4 address");
      continue;
    }
    if (address == client) {
      return true;
    }
  }

  return false;
}

}  // namespace replace::common::billing