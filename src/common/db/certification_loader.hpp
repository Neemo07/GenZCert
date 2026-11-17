#pragma once

#include "common/certification_manager.hpp"
#include "common/db/odbc.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace replace::common::db {

/// Reads the nine certification tables with the exact `SELECT` column order of
/// the original `CertificationManager.Load` (PRD FR-4). SQL `NULL` leaves the
/// field at its default, matching `Helper.Load`'s `DBNull` skip.
///
/// Throws `OdbcError` when a query fails and `CertificationError` when a value
/// cannot be represented by its field type; the caller treats both as fatal
/// startup errors (PRD FR-3, D-6).
[[nodiscard]] CertificationData load_certification_data(OdbcConnection& connection);

/// `IShardStore` backed by the live certification connection.
class OdbcShardStore final : public IShardStore {
 public:
  /// `connection` must outlive the store.
  explicit OdbcShardStore(OdbcConnection& connection) : connection_(&connection) {}

  [[nodiscard]] bool update_name(std::uint16_t shard_id, std::string_view name) override;
  [[nodiscard]] bool update_max_user(std::uint16_t shard_id, std::int16_t max_user) override;

 private:
  OdbcConnection* connection_;
};

/// The loaded graph together with the connection its shard updates write to.
/// Owns both, in the order the destructor needs: the manager (and its shard
/// store) references the connection, so it is declared first and destroyed last.
class CertificationDatabase final {
 public:
  CertificationDatabase() = default;
  CertificationDatabase(const CertificationDatabase&) = delete;
  CertificationDatabase& operator=(const CertificationDatabase&) = delete;
  CertificationDatabase(CertificationDatabase&&) = delete;
  CertificationDatabase& operator=(CertificationDatabase&&) = delete;
  ~CertificationDatabase() = default;

  /// Opens the connection (configured driver, else the fallback list) and loads
  /// the graph. `net_connection_string` uses the .NET keyword spelling and is
  /// mapped to ODBC. An empty `configured_driver` selects the fallback list.
  ///
  /// The connection string itself is never logged; a mapped failure reports the
  /// driver diagnostics only.
  void open(std::string_view net_connection_string, std::string_view configured_driver);

  /// Re-reads the configuration and the nine tables over a fresh connection and
  /// replaces the loaded graph in place, so the protocol server keeps serving.
  /// Throws like `open` on any failure, and in that case nothing changes: the old
  /// connection and graph stay live.
  void reload(std::string_view net_connection_string, std::string_view configured_driver);

  [[nodiscard]] bool is_open() const noexcept { return connection_.is_open(); }
  [[nodiscard]] CertificationManager& manager() noexcept { return *manager_; }
  [[nodiscard]] const CertificationManager& manager() const noexcept { return *manager_; }
  [[nodiscard]] OdbcConnection& connection() noexcept { return connection_; }

 private:
  OdbcConnection connection_;
  std::shared_ptr<OdbcShardStore> shard_store_;
  std::unique_ptr<CertificationManager> manager_;
};

}  // namespace replace::common::db
