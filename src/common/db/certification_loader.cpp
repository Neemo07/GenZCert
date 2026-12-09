#include "common/db/certification_loader.hpp"

#include "common/db/connection_string.hpp"
#include "common/log.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace replace::common::db {
namespace {

Logger& loader_logger() { return Logger::get("CertificationManager"); }

/// Column readers. Each returns the field's default when the column is SQL
/// `NULL`, which is what `Helper.Load` did by skipping `DBNull` properties.
[[nodiscard]] std::uint8_t read_u8(const OdbcStatement& row, std::size_t column) {
  return row.is_null(column) ? std::uint8_t{0} : row.uint8(column);
}

[[nodiscard]] std::uint16_t read_u16(const OdbcStatement& row, std::size_t column) {
  return row.is_null(column) ? std::uint16_t{0} : row.uint16(column);
}

[[nodiscard]] std::uint32_t read_u32(const OdbcStatement& row, std::size_t column) {
  return row.is_null(column) ? std::uint32_t{0} : row.uint32(column);
}

[[nodiscard]] std::string read_text(const OdbcStatement& row, std::size_t column) {
  return row.is_null(column) ? std::string{} : std::string(row.text(column));
}

/// `Shard.MaxUser` is a C# `short`, so a negative value is representable and
/// meaningful (the update path rejects it). Parsing straight into `uint16_t`
/// would turn a stored `-1` into a hard error instead.
[[nodiscard]] std::uint16_t read_max_user(const OdbcStatement& row, std::size_t column) {
  return row.is_null(column) ? std::uint16_t{0}
                             : static_cast<std::uint16_t>(row.int16(column));
}

/// The nine statements, in the original order and with the original column lists,
/// except for the column names: the deployed `SRO_CERTIFICATION` schema spells
/// them `nID`, `szName`, `nFarmID` and so on (PRD D-25). The order and meaning of
/// every field are unchanged, so the readers below keep their column indexes.
constexpr std::string_view kModuleSql = "SELECT nID, szName FROM Module";
constexpr std::string_view kContentSql = "SELECT nID, szName FROM Content";
constexpr std::string_view kDivisionSql = "SELECT nID, szName, szDBConfig FROM Division";
constexpr std::string_view kFarmSql = "SELECT nID, nDivisionID, szName, szDBConfig FROM Farm";
constexpr std::string_view kFarmContentSql = "SELECT nFarmID, nContentID FROM FarmContent";
// `ShardManagerID` has no column in this schema, so the field keeps its default.
// `nListenerPort` is the port the body listens on, which is `BindPort` elsewhere.
constexpr std::string_view kShardSql =
    "SELECT nID, nFarmID, nContentID, szName, szDBConfig, szLogDBConfig, nMaxUser FROM Shard";
constexpr std::string_view kMachineSql =
    "SELECT nID, nDivisionID, szName, szPublicIP, szPrivateIP FROM ServerMachine";
constexpr std::string_view kBodySql =
    "SELECT nID, nDivisionID, nFarmID, nShardID, nMachineID, nModuleID, nModuleType, "
    "nCertifierID, nListenerPort, Service FROM ServerBody";
// `nOutletID` is the body at the child end and `nInletID` the parent, which is the
// direction the maintenance procedures also use.
constexpr std::string_view kCordSql =
    "SELECT nID, nOutletID, nInletID, nBindType FROM ServerCord";

}  // namespace

CertificationData load_certification_data(OdbcConnection& connection) {
  CertificationData data;

  {
    auto rows = connection.query(kModuleSql);
    while (rows->next()) {
      models::Module module;
      module.id = read_u8(*rows, 0);
      module.name = read_text(*rows, 1);
      data.modules.push_back(std::move(module));
    }
  }

  {
    auto rows = connection.query(kContentSql);
    while (rows->next()) {
      models::Content content;
      content.id = read_u8(*rows, 0);
      content.name = read_text(*rows, 1);
      data.contents.push_back(std::move(content));
    }
  }

  {
    auto rows = connection.query(kDivisionSql);
    while (rows->next()) {
      models::Division division;
      division.id = read_u8(*rows, 0);
      division.name = read_text(*rows, 1);
      division.db_config = read_text(*rows, 2);
      data.divisions.push_back(std::move(division));
    }
  }

  {
    auto rows = connection.query(kFarmSql);
    while (rows->next()) {
      models::Farm farm;
      farm.id = read_u8(*rows, 0);
      farm.division_id = read_u8(*rows, 1);
      farm.name = read_text(*rows, 2);
      farm.db_config = read_text(*rows, 3);
      data.farms.push_back(std::move(farm));
    }
  }

  {
    auto rows = connection.query(kFarmContentSql);
    while (rows->next()) {
      models::FarmContent farm_content;
      farm_content.farm_id = read_u8(*rows, 0);
      farm_content.content_id = read_u8(*rows, 1);
      data.farm_contents.push_back(std::move(farm_content));
    }
  }

  {
    auto rows = connection.query(kShardSql);
    while (rows->next()) {
      models::Shard shard;
      shard.id = read_u16(*rows, 0);
      shard.farm_id = read_u8(*rows, 1);
      shard.content_id = read_u8(*rows, 2);
      shard.name = read_text(*rows, 3);
      shard.db_config = read_text(*rows, 4);
      shard.log_db_config = read_text(*rows, 5);
      shard.max_user = read_max_user(*rows, 6);
      // `ShardManagerID` has no column in this schema; it keeps its default.
      data.shards.push_back(std::move(shard));
    }
  }

  {
    auto rows = connection.query(kMachineSql);
    while (rows->next()) {
      models::ServerMachine machine;
      machine.id = read_u32(*rows, 0);
      machine.division_id = read_u8(*rows, 1);
      machine.name = read_text(*rows, 2);
      machine.public_ip = read_text(*rows, 3);
      machine.private_ip = read_text(*rows, 4);
      data.machines.push_back(std::move(machine));
    }
  }

  {
    auto rows = connection.query(kBodySql);
    while (rows->next()) {
      models::ServerBody body;
      body.id = read_u16(*rows, 0);
      body.division_id = read_u8(*rows, 1);
      body.farm_id = read_u8(*rows, 2);
      body.shard_id = read_u16(*rows, 3);
      body.machine_id = read_u32(*rows, 4);
      body.module_id = read_u8(*rows, 5);
      body.module_type = read_u8(*rows, 6);
      body.certifier_id = read_u16(*rows, 7);
      body.bind_port = read_u16(*rows, 8);
      // `Service` marks the bodies that are in service; the manager drops the ones
      // it is not set on, so a preallocated slot never reaches the acknowledge, the
      // handlers, or the map (PRD D-45).
      body.service = read_u8(*rows, 9) != 0;
      // `State` is runtime-only and not selected; it keeps its default.
      data.bodies.push_back(std::move(body));
    }
  }

  {
    auto rows = connection.query(kCordSql);
    while (rows->next()) {
      models::ServerCord cord;
      cord.id = read_u32(*rows, 0);
      cord.child_id = read_u16(*rows, 1);
      cord.parent_id = read_u16(*rows, 2);
      const std::uint8_t bind_type = read_u8(*rows, 3);
      // `BindType` is a `byte`-backed enum in C#; an out-of-range value would
      // have been stored as-is, so keep only the two defined values and treat
      // anything else as public, which is what the bit pattern 0 meant.
      cord.bind_type = bind_type == 1 ? models::ServerCordBindType::private_bind
                                      : models::ServerCordBindType::public_bind;
      data.cords.push_back(std::move(cord));
    }
  }

  loader_logger().info("certification graph loaded: " + std::to_string(data.modules.size()) +
                       " modules, " + std::to_string(data.bodies.size()) + " bodies, " +
                       std::to_string(data.cords.size()) + " cords");
  return data;
}

bool OdbcShardStore::update_name(std::uint16_t shard_id, std::string_view name) {
  const OdbcParameter parameters[] = {OdbcParameter::from_text(std::string(name)),
                                      OdbcParameter::from_int16(static_cast<std::int16_t>(shard_id))};
  try {
    // Bound parameters, never interpolation: the name comes from a peer server.
    connection_->execute_update("UPDATE Shard SET szName = ? WHERE nID = ?", parameters);
    return true;
  } catch (const OdbcError& error) {
    loader_logger().error("shard name update failed", error.what());
    return false;
  }
}

bool OdbcShardStore::update_max_user(std::uint16_t shard_id, std::int16_t max_user) {
  const OdbcParameter parameters[] = {
      OdbcParameter::from_int16(max_user),
      OdbcParameter::from_int16(static_cast<std::int16_t>(shard_id))};
  try {
    connection_->execute_update("UPDATE Shard SET nMaxUser = ? WHERE nID = ?", parameters);
    return true;
  } catch (const OdbcError& error) {
    loader_logger().error("shard max-user update failed", error.what());
    return false;
  }
}

void CertificationDatabase::open(std::string_view net_connection_string,
                                 std::string_view configured_driver) {
  const ConnectionStringMapping mapping = map_connection_string(net_connection_string);
  for (const std::string& warning : mapping.warnings) {
    loader_logger().warn(warning);
  }

  const std::string driver =
      !configured_driver.empty() ? std::string(configured_driver) : mapping.driver;
  const std::string odbc_string = to_odbc_string(mapping.entries, driver);

  if (driver.empty()) {
    connection_.open(odbc_string, OdbcConnection::default_drivers());
  } else {
    connection_.open(odbc_string);
  }

  shard_store_ = std::make_shared<OdbcShardStore>(connection_);
  manager_ = std::make_unique<CertificationManager>(load_certification_data(connection_),
                                                    shard_store_);
}

void CertificationDatabase::reload(std::string_view net_connection_string,
                                   std::string_view configured_driver) {
  const ConnectionStringMapping mapping = map_connection_string(net_connection_string);
  for (const std::string& warning : mapping.warnings) {
    loader_logger().warn(warning);
  }

  const std::string driver =
      !configured_driver.empty() ? std::string(configured_driver) : mapping.driver;
  const std::string odbc_string = to_odbc_string(mapping.entries, driver);

  // A separate connection first: if it cannot be opened or the nine queries fail,
  // this throws and the open connection, the shard store, and the serving graph
  // are untouched.
  OdbcConnection fresh;
  if (driver.empty()) {
    fresh.open(odbc_string, OdbcConnection::default_drivers());
  } else {
    fresh.open(odbc_string);
  }
  CertificationData data = load_certification_data(fresh);

  // In place, so `shard_store_` and the protocol server keep addressing the same
  // objects: the store points at `&connection_`, whose address survives the move
  // assignment above, and the manager is the object the server references.
  if (!manager_) {
    manager_ = std::make_unique<CertificationManager>(std::move(data), shard_store_);
  } else {
    manager_->reload(std::move(data));
  }
  connection_ = std::move(fresh);
}

}  // namespace replace::common::db
