#include "common/db/certification_loader.hpp"
#include "common/db/connection_string.hpp"
#include "common/db/odbc.hpp"
#include "test_framework.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

using replace::common::db::CertificationDatabase;

/// Reads the opt-in connection string. Absent means the suite runs without a
/// database, which is the documented default (plan Phase 3: "skipped and
/// reported if `SRO_TEST_CONNECTION_STRING` is absent").
///
/// `_dupenv_s` over `getenv`: MSVC treats `getenv` as unsafe (C4996), and this
/// target builds with warnings as errors.
[[nodiscard]] std::string test_connection_string() {
#if defined(_MSC_VER)
  char* buffer = nullptr;
  std::size_t size = 0;
  if (_dupenv_s(&buffer, &size, "SRO_TEST_CONNECTION_STRING") != 0 || buffer == nullptr) {
    return {};
  }
  std::string value(buffer);
  std::free(buffer);
  return value;
#else
  const char* const value = std::getenv("SRO_TEST_CONNECTION_STRING");
  return value == nullptr ? std::string{} : std::string(value);
#endif
}

}  // namespace

TEST_CASE("SQL integration is skipped without SRO_TEST_CONNECTION_STRING") {
  const std::string connection_string = test_connection_string();
  if (connection_string.empty()) {
    std::cout << "[  SKIPPED ] SRO_TEST_CONNECTION_STRING is not set; no live SQL Server is "
                 "contacted\n";
    return;
  }

  // The variable is set, so this is a real assertion: the loader must read a
  // graph that satisfies the same invariants the graph tests check.
  CertificationDatabase database;
  database.open(connection_string, std::string{});

  auto& manager = database.manager();
  CHECK(!manager.modules().empty());
  CHECK(!manager.machines().empty());
  CHECK(!manager.bodies().empty());

  // The certification module must be present because `open` resolved it.
  CHECK(!manager.certification_module().name.empty());
  CHECK_EQ(manager.bodies().back().id, manager.certification_body().id);
  CHECK(manager.certification_body().state == replace::common::models::ServerBodyState::blue);

  // A shard update round-trips through the real table. The value written is the
  // one already stored, so the test leaves the database unchanged.
  if (!manager.shards().empty()) {
    const auto& shard = manager.shards().front();
    const std::string original_name = shard.name;
    CHECK(manager.update_shard_name(shard.id, original_name));
    const std::int16_t original_max_user = static_cast<std::int16_t>(shard.max_user);
    if (original_max_user > 0) {
      CHECK(manager.update_shard_max_user(shard.id, original_max_user));
    }
  }
}
