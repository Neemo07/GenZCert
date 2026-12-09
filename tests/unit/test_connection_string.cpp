#include "common/db/connection_string.hpp"
#include "test_framework.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace {

using replace::common::db::map_connection_string;
using replace::common::db::redact_connection_string;
using replace::common::db::to_odbc_string;

/// The connection-string value operators keep verbatim from the old config.
constexpr std::string_view kOriginal =
    "Data Source=192.168.178.16;Initial Catalog=SRO_CERTIFICATION;User ID=sa;Password=123456";

[[nodiscard]] std::string value_of(const replace::common::db::ConnectionStringMapping& mapping,
                                  std::string_view key) {
  for (const auto& entry : mapping.entries) {
    if (entry.key == key) {
      return entry.value;
    }
  }
  return "<missing>";
}

[[nodiscard]] bool has_key(const replace::common::db::ConnectionStringMapping& mapping,
                           std::string_view key) {
  for (const auto& entry : mapping.entries) {
    if (entry.key == key) {
      return true;
    }
  }
  return false;
}

TEST_CASE("Connection string maps every known .NET key") {
  const auto mapping = map_connection_string(kOriginal);

  CHECK_EQ(std::string("192.168.178.16"), value_of(mapping, "SERVER"));
  CHECK_EQ(std::string("SRO_CERTIFICATION"), value_of(mapping, "DATABASE"));
  CHECK_EQ(std::string("sa"), value_of(mapping, "UID"));
  CHECK_EQ(std::string("123456"), value_of(mapping, "PWD"));
  CHECK(mapping.warnings.empty());

  // Input order is preserved, with the encryption default appended.
  CHECK_EQ(std::size_t{5}, mapping.entries.size());
  CHECK_EQ(std::string("SERVER"), mapping.entries[0].key);
  CHECK_EQ(std::string("Encrypt"), mapping.entries[4].key);
}

TEST_CASE("Connection string keys are case and separator insensitive") {
  const auto mapping = map_connection_string(
      "data source=srv;INITIAL catalog=db;user_id=u;PASSWORD=p;trusted_connection=yes");

  CHECK_EQ(std::string("srv"), value_of(mapping, "SERVER"));
  CHECK_EQ(std::string("db"), value_of(mapping, "DATABASE"));
  CHECK_EQ(std::string("u"), value_of(mapping, "UID"));
  CHECK_EQ(std::string("p"), value_of(mapping, "PWD"));
  CHECK_EQ(std::string("Yes"), value_of(mapping, "Trusted_Connection"));
}

TEST_CASE("Integrated security and Trusted_Connection are the same key") {
  const auto integrated = map_connection_string("Integrated Security=SSPI");
  CHECK_EQ(std::string("Yes"), value_of(integrated, "Trusted_Connection"));

  const auto trusted = map_connection_string("Trusted_Connection=TRUE");
  CHECK_EQ(std::string("Yes"), value_of(trusted, "Trusted_Connection"));

  const auto explicit_no = map_connection_string("Integrated Security=False");
  CHECK_EQ(std::string("No"), value_of(explicit_no, "Trusted_Connection"));

  // A repeated key keeps its first position and takes its last value.
  const auto repeated = map_connection_string("Integrated Security=true;Trusted_Connection=no");
  CHECK_EQ(std::size_t{2}, repeated.entries.size());
  CHECK_EQ(std::string("Trusted_Connection"), repeated.entries[0].key);
  CHECK_EQ(std::string("No"), repeated.entries[0].value);
}

TEST_CASE("Connection string adds the legacy encryption default") {
  const auto mapping = map_connection_string("Data Source=srv");
  CHECK_EQ(std::string("No"), value_of(mapping, "Encrypt"));

  // An explicit request wins, in either spelling.
  const auto encrypted = map_connection_string("Data Source=srv;Encrypt=true");
  CHECK_EQ(std::string("Yes"), value_of(encrypted, "Encrypt"));
}

TEST_CASE("Connection string drops unknown keys with a warning that carries no value") {
  const auto mapping = map_connection_string(
      "Data Source=srv;Password=secret;Connect Timeout=30;MultiSubnetFailover=True");

  CHECK(!has_key(mapping, "Connect Timeout"));
  CHECK(!has_key(mapping, "MultiSubnetFailover"));
  CHECK_EQ(std::size_t{2}, mapping.warnings.size());
  CHECK_EQ(std::string("ignored unsupported connection string key 'Connect Timeout'"),
           mapping.warnings[0]);

  // Secrets must not leak through a warning.
  for (const std::string& warning : mapping.warnings) {
    CHECK(warning.find("secret") == std::string::npos);
  }
}

TEST_CASE("Connection string values survive quoting and embedded separators") {
  // A braced value may contain ';' and escapes '}' by doubling it.
  const auto braced = map_connection_string("Server={srv;instance};Password={a}}b}");
  CHECK_EQ(std::string("srv;instance"), value_of(braced, "SERVER"));
  CHECK_EQ(std::string("a}b"), value_of(braced, "PWD"));

  // Single and double quotes are accepted around a value too.
  const auto quoted = map_connection_string("Server='my srv';Password=\"p w\"");
  CHECK_EQ(std::string("my srv"), value_of(quoted, "SERVER"));
  CHECK_EQ(std::string("p w"), value_of(quoted, "PWD"));

  // Unquoted blanks are trimmed.
  const auto trimmed = map_connection_string("Server= srv ; Password = pw ");
  CHECK_EQ(std::string("srv"), value_of(trimmed, "SERVER"));
  CHECK_EQ(std::string("pw"), value_of(trimmed, "PWD"));
}

TEST_CASE("Connection string renders ODBC keywords with braces only when needed") {
  const auto mapping = map_connection_string(kOriginal);

  const std::string without_driver = to_odbc_string(mapping.entries, "");
  CHECK_EQ(std::string("SERVER=192.168.178.16;DATABASE=SRO_CERTIFICATION;UID=sa;PWD=123456;"
                       "Encrypt=No"),
           without_driver);

  const std::string with_driver =
      to_odbc_string(mapping.entries, "ODBC Driver 17 for SQL Server");
  CHECK_EQ(std::string("DRIVER={ODBC Driver 17 for SQL Server};SERVER=192.168.178.16;"
                       "DATABASE=SRO_CERTIFICATION;UID=sa;PWD=123456;Encrypt=No"),
           with_driver);

  // A value with a separator or a brace must be braced, and '}' doubled.
  const std::vector<replace::common::db::ConnectionStringEntry> tricky = {
      {"SERVER", "srv;name"}, {"PWD", "a}b"}};
  CHECK_EQ(std::string("SERVER={srv;name};PWD={a}}b}"), to_odbc_string(tricky, ""));
}

TEST_CASE("Connection string accepts a Driver key and keeps it out of the pairs") {
  const auto mapping = map_connection_string(
      "Driver={ODBC Driver 18 for SQL Server};Server=srv;Database=db");

  CHECK_EQ(std::string("ODBC Driver 18 for SQL Server"), mapping.driver);
  CHECK(mapping.warnings.empty());
  CHECK(!has_key(mapping, "DRIVER"));
  CHECK_EQ(std::string("srv"), value_of(mapping, "SERVER"));
}

TEST_CASE("Redacted connection string hides only password values") {
  const std::string redacted = redact_connection_string(kOriginal);
  CHECK_EQ(std::string("Data Source=192.168.178.16;Initial Catalog=SRO_CERTIFICATION;User ID=sa;"
                       "Password=***"),
           redacted);

  // A password containing ';' is still fully removed.
  const std::string sneaky = redact_connection_string("Server=srv;Password={a;b};Database=db");
  CHECK(sneaky.find("a;b") == std::string::npos);
  CHECK(sneaky.find("Database=db") != std::string::npos);
}

}  // namespace

TEST_CASE("SQL connection settings parse the three login types") {
  using replace::common::db::SqlAuthMode;
  using replace::common::db::parse_sql_connection;

  const auto windows =
      parse_sql_connection("Data Source=.;Initial Catalog=D;Integrated Security=SSPI");
  CHECK(windows.mode == SqlAuthMode::windows_login);
  CHECK(windows.user.empty());

  const auto sql = parse_sql_connection("Server=h;Database=D;User Id=u;Password=p");
  CHECK(sql.mode == SqlAuthMode::sql_login);
  CHECK_EQ(sql.user, std::string("u"));

  const auto remote =
      parse_sql_connection("Data Source=1.2.3.4,1433;Initial Catalog=D;User ID=u;Password=p;"
                           "Encrypt=Yes;TrustServerCertificate=Yes");
  CHECK(remote.mode == SqlAuthMode::remote_sql_login);
  CHECK(remote.options.empty());
}

TEST_CASE("SQL connection settings round-trip values that need quoting") {
  using replace::common::db::SqlAuthMode;
  using replace::common::db::SqlConnectionSettings;
  using replace::common::db::build_sql_connection;
  using replace::common::db::parse_sql_connection;

  SqlConnectionSettings settings;
  settings.mode = SqlAuthMode::sql_login;
  settings.server = "host,1433";
  settings.database = "SRO_VT_ACCOUNT";
  settings.user = "sa";
  settings.password = "a;b=c\"d'e";
  const SqlConnectionSettings back = parse_sql_connection(build_sql_connection(settings));
  CHECK_EQ(back.password, settings.password);
  CHECK_EQ(back.server, settings.server);
  CHECK(back.mode == SqlAuthMode::sql_login);

  // The mapped ODBC string carries the same credentials.
  const auto mapping = replace::common::db::map_connection_string(build_sql_connection(settings));
  bool found = false;
  for (const auto& entry : mapping.entries) {
    if (entry.key == "PWD") {
      found = true;
      CHECK_EQ(entry.value, settings.password);
    }
  }
  CHECK(found);
}
