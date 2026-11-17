#include "common/config/certification_config.hpp"
#include "common/config/certification_config_writer.hpp"
#include "common/config/json.hpp"
#include "test_framework.hpp"

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace {

using replace::common::config::CertificationConfig;
using replace::common::config::ConfigError;
using replace::common::config::load_config;
using replace::common::config::parse_config;
using replace::common::config::to_json_document;
using replace::common::json::JsonError;

constexpr std::string_view kMinimal = R"({
  "CertificationConnectionString": "Data Source=db;Initial Catalog=c;User ID=u;Password=p",
  "Billing": {
    "IP": "127.0.0.1",
    "Port": 8080,
    "ConnectionString": "Data Source=acct;Initial Catalog=a;User ID=u;Password=p"
  }
})";

[[nodiscard]] std::string with_bom(std::string_view text) {
  return "\xEF\xBB\xBF" + std::string(text);
}

/// Writes `text` to a unique temp file and removes it when the test ends.
class TempConfig final {
 public:
  explicit TempConfig(std::string_view text) {
    path_ = std::filesystem::temp_directory_path() /
            ("genzcert-config-test-" + std::to_string(++counter_) + ".json");
    std::ofstream stream(path_, std::ios::binary);
    stream << text;
  }

  ~TempConfig() {
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

 private:
  static inline int counter_ = 0;
  std::filesystem::path path_;
};

}  // namespace

TEST_CASE("Config parses the minimal JSON document") {
  const auto config = parse_config(kMinimal);

  CHECK_EQ(std::string("Data Source=db;Initial Catalog=c;User ID=u;Password=p"),
           config.certification_connection_string);
  CHECK_EQ(std::string("127.0.0.1"), config.billing.ip);
  CHECK_EQ(std::uint16_t{8080}, config.billing.port);
  CHECK_EQ(std::string("Data Source=acct;Initial Catalog=a;User ID=u;Password=p"),
           config.billing.connection_string);
  CHECK_EQ(std::size_t{0}, config.billing.whitelist_hosts.size());
  CHECK_EQ(std::size_t{0}, config.billing.whitelist_ips.size());
  CHECK(!config.odbc_driver.has_value());
  CHECK(!config.billing.odbc_driver.has_value());
}

TEST_CASE("Config accepts a UTF-8 BOM and reads whitelist entries in order") {
  const std::string document = with_bom(R"({
  "CertificationConnectionString": "cs",
  "OdbcDriver": "ODBC Driver 18 for SQL Server",
  "Billing": {
    "IP": "10.0.0.5",
    "Port": 1,
    "ConnectionString": "acs",
    "OdbcDriver": "ODBC Driver 17 for SQL Server",
    "WhitelistHosts": ["localhost", "example.test"],
    "WhitelistIPs": ["127.0.0.1", "192.0.2.7"]
  }
})");

  const auto config = parse_config(document);

  CHECK_EQ(std::string("ODBC Driver 18 for SQL Server"), config.odbc_driver.value());
  CHECK_EQ(std::string("ODBC Driver 17 for SQL Server"), config.billing.odbc_driver.value());
  CHECK_EQ(std::string("10.0.0.5"), config.billing.ip);
  CHECK_EQ(std::uint16_t{1}, config.billing.port);
  CHECK_EQ(std::size_t{2}, config.billing.whitelist_hosts.size());
  CHECK_EQ(std::string("localhost"), config.billing.whitelist_hosts[0]);
  CHECK_EQ(std::string("example.test"), config.billing.whitelist_hosts[1]);
  CHECK_EQ(std::size_t{2}, config.billing.whitelist_ips.size());
  CHECK_EQ(std::string("192.0.2.7"), config.billing.whitelist_ips[1]);
}

TEST_CASE("Config ignores unknown members like the original serializer") {
  const auto config = parse_config(R"({
  "UnknownRoot": 1,
  "CertificationConnectionString": "cs",
  "Billing": {
    "IP": "1.2.3.4",
    "Port": 2,
    "ConnectionString": "acs",
    "UnknownNested": [1, 2, 3]
  }
})");
  CHECK_EQ(std::uint16_t{2}, config.billing.port);
}

TEST_CASE("Config rejects missing and mistyped required members") {
  // Missing CertificationConnectionString.
  CHECK_THROWS_AS(parse_config(R"({"Billing": {"IP": "1.2.3.4", "Port": 1,
      "ConnectionString": "a"}})"),
                  ConfigError);
  // Missing Billing.
  CHECK_THROWS_AS(parse_config(R"({"CertificationConnectionString": "cs"})"), ConfigError);
  // Missing Billing/IP and Billing/ConnectionString.
  CHECK_THROWS_AS(parse_config(R"({"CertificationConnectionString": "cs",
      "Billing": {"Port": 1}})"),
                  ConfigError);
  CHECK_THROWS_AS(parse_config(R"({"CertificationConnectionString": "cs",
      "Billing": {"IP": "1.2.3.4", "Port": 1}})"),
                  ConfigError);
  // Wrong container types.
  CHECK_THROWS_AS(parse_config("[]"), ConfigError);
  CHECK_THROWS_AS(parse_config(R"({"CertificationConnectionString": "cs", "Billing": []})"),
                  ConfigError);
  CHECK_THROWS_AS(parse_config(R"({"CertificationConnectionString": "cs",
      "Billing": {"IP": "1.2.3.4", "Port": 1, "ConnectionString": "a",
                  "WhitelistHosts": "localhost"}})"),
                  ConfigError);
  CHECK_THROWS_AS(parse_config(R"({"CertificationConnectionString": "cs",
      "Billing": {"IP": "1.2.3.4", "Port": 1, "ConnectionString": "a",
                  "WhitelistIPs": [1]}})"),
                  ConfigError);
  // Empty required values.
  CHECK_THROWS_AS(parse_config(R"({"CertificationConnectionString": "  ",
      "Billing": {"IP": "1.2.3.4", "Port": 1, "ConnectionString": "a"}})"),
                  ConfigError);
}

TEST_CASE("Config rejects a duplicate member name") {
  CHECK_THROWS_AS(parse_config(R"({"CertificationConnectionString": "a",
    "CertificationConnectionString": "b",
    "Billing": {"IP": "1.2.3.4", "Port": 1, "ConnectionString": "c"}})"),
                  ConfigError);
}

TEST_CASE("Config rejects a port that is not an unsigned 16-bit integer") {
  const auto document = [](std::string_view port) {
    return R"({"CertificationConnectionString": "cs",
      "Billing": {"IP": "1.2.3.4", "Port": )" +
           std::string(port) + R"(, "ConnectionString": "c"}})";
  };

  const auto expect_rejected = [&document](std::string_view port) {
    try {
      static_cast<void>(parse_config(document(port)));
    } catch (const ConfigError&) {
      return true;
    }
    return false;
  };

  CHECK(expect_rejected("65536"));
  CHECK(expect_rejected("-1"));
  CHECK(expect_rejected("1.5"));
  CHECK(expect_rejected("1e3"));
  CHECK(expect_rejected("\"8080\""));
  CHECK(expect_rejected("true"));
  CHECK(!expect_rejected("65535"));
  CHECK(!expect_rejected("0"));
}

TEST_CASE("Config rejects a malformed document with a byte offset") {
  bool has_offset = false;
  try {
    static_cast<void>(parse_config(R"({"CertificationConnectionString": "cs",)"));
  } catch (const ConfigError& error) {
    has_offset = std::string_view(error.what()).find("byte") != std::string_view::npos;
  }
  CHECK(has_offset);
}

TEST_CASE("Config decodes JSON escapes in string values") {
  const auto config = parse_config(R"({
  "CertificationConnectionString": "a\u0026b",
  "Billing": {"IP": "127.0.0.1", "Port": 2, "ConnectionString": "c\nside"}
})");
  CHECK_EQ(std::string("a&b"), config.certification_connection_string);
  CHECK_EQ(std::string("c\nside"), config.billing.connection_string);
}

TEST_CASE("Json parser rejects malformed documents") {
  CHECK_THROWS_AS(replace::common::json::parse("{"), JsonError);
  CHECK_THROWS_AS(replace::common::json::parse("{} {}"), JsonError);
  CHECK_THROWS_AS(replace::common::json::parse("{\"a\": 1,}"), JsonError);
  CHECK_THROWS_AS(replace::common::json::parse("{\"a\": 1, \"a\": 2}"), JsonError);
  CHECK_THROWS_AS(replace::common::json::parse("\"raw\tcontrol\""), JsonError);
  CHECK_THROWS_AS(replace::common::json::parse("\"\\ud800\""), JsonError);
  CHECK_THROWS_AS(replace::common::json::parse("01"), JsonError);
  CHECK_THROWS_AS(replace::common::json::parse("nul"), JsonError);
  CHECK_THROWS_AS(replace::common::json::parse(""), JsonError);
}

TEST_CASE("Json parser requires doubled backslashes in Windows paths") {
  const auto parsed = replace::common::json::parse(R"("C:\\SQLEXPRESS")");
  CHECK_EQ(std::string("C:\\SQLEXPRESS"), parsed.text);

  bool hint = false;
  try {
    static_cast<void>(replace::common::json::parse(R"("C:\SQLEXPRESS")"));
  } catch (const JsonError& error) {
    hint = std::string_view(error.what()).find("backslash") != std::string_view::npos;
  }
  CHECK(hint);
}

TEST_CASE("Config reports line and column for a malformed document") {
  bool located = false;
  try {
    static_cast<void>(parse_config("{\n  \"CertificationConnectionString\": \"C:\\SQLEXPRESS\"\n}"));
  } catch (const ConfigError& error) {
    const std::string_view message(error.what());
    located = message.find("line 2") != std::string_view::npos &&
              message.find("column") != std::string_view::npos;
  }
  CHECK(located);
}

TEST_CASE("Json parser rejects nesting deeper than 32 levels") {
  std::string deep;
  for (int index = 0; index < 40; ++index) {
    deep.push_back('[');
  }
  for (int index = 0; index < 40; ++index) {
    deep.push_back(']');
  }
  CHECK_THROWS_AS(replace::common::json::parse(deep), JsonError);

  std::string shallow;
  for (int index = 0; index < 30; ++index) {
    shallow.push_back('[');
  }
  for (int index = 0; index < 30; ++index) {
    shallow.push_back(']');
  }
  CHECK(replace::common::json::parse(shallow).is_array());
}

TEST_CASE("load_config reads a file and fails clearly when it is missing") {
  const TempConfig file(kMinimal);
  const auto config = load_config(file.path());
  CHECK_EQ(std::uint16_t{8080}, config.billing.port);

  const std::filesystem::path missing =
      std::filesystem::temp_directory_path() / "genzcert-config-does-not-exist.json";
  CHECK_THROWS_AS(load_config(missing), ConfigError);
}

TEST_CASE("Config writer round-trips every field through the parser") {
  CertificationConfig config;
  config.certification_connection_string =
      "Data Source=db;Initial Catalog=SRO_CERTIFICATION;User ID=u;Password=p";
  config.odbc_driver = std::string("ODBC Driver 18 for SQL Server");
  config.billing.ip = "127.0.0.1";
  config.billing.port = 8080;
  config.billing.connection_string =
      "Data Source=acct;Initial Catalog=SRO_VT_ACCOUNT;User ID=u;Password=p";
  config.billing.whitelist_hosts = {"localhost", "silk.example"};
  config.billing.whitelist_ips = {"127.0.0.1", "10.0.0.5"};
  config.billing.odbc_driver = std::string("ODBC Driver 17 for SQL Server");

  const std::string document = to_json_document(config);
  const CertificationConfig parsed = parse_config(document);

  CHECK_EQ(config.certification_connection_string, parsed.certification_connection_string);
  CHECK_EQ(*config.odbc_driver, *parsed.odbc_driver);
  CHECK_EQ(config.billing.ip, parsed.billing.ip);
  CHECK_EQ(config.billing.port, parsed.billing.port);
  CHECK_EQ(config.billing.connection_string, parsed.billing.connection_string);
  CHECK_EQ(config.billing.whitelist_hosts.size(), parsed.billing.whitelist_hosts.size());
  CHECK_EQ(config.billing.whitelist_hosts[1], parsed.billing.whitelist_hosts[1]);
  CHECK_EQ(config.billing.whitelist_ips.size(), parsed.billing.whitelist_ips.size());
  CHECK_EQ(*config.billing.odbc_driver, *parsed.billing.odbc_driver);
}

TEST_CASE("Config writer quotes values that would otherwise break the document") {
  CertificationConfig config;
  config.certification_connection_string = "Data Source=db;Password=pa\"ss\\word";
  config.billing.ip = "127.0.0.1";
  config.billing.port = 1;
  config.billing.connection_string = "Data Source=acct";

  const std::string document = to_json_document(config);
  const CertificationConfig parsed = parse_config(document);
  CHECK_EQ(config.certification_connection_string, parsed.certification_connection_string);
  CHECK_EQ(config.billing.whitelist_hosts.empty(), true);
  CHECK_EQ(config.odbc_driver.has_value(), parsed.odbc_driver.has_value());
}