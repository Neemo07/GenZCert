#include "editor/editor_model.hpp"

#include "common/config/certification_config.hpp"
#include "common/config/certification_config_writer.hpp"
#include "test_framework.hpp"

#include <filesystem>
#include <fstream>
#include <ostream>
#include <sstream>
#include <string>

namespace replace::editor {

/// `CHECK_EQ` renders its operands through `to_text`, which needs a stream
/// operator. It lives in `replace::editor` so argument-dependent lookup finds it:
/// an anonymous-namespace overload is invisible to ADL, which MinGW rejects.
std::ostream& operator<<(std::ostream& stream, Field field) {
  return stream << static_cast<int>(field);
}

}  // namespace replace::editor

namespace {

using replace::common::config::CertificationConfig;
using replace::common::config::ConfigError;
using replace::editor::ConfigForm;
using replace::editor::Field;
using replace::editor::FormError;
using replace::editor::join_list;
using replace::editor::split_list;

[[nodiscard]] CertificationConfig sample_config() {
  CertificationConfig configuration;
  configuration.certification_connection_string =
      "Data Source=db;Initial Catalog=SRO_CERTIFICATION;User ID=u;Password=p";
  configuration.odbc_driver = std::string("ODBC Driver 18 for SQL Server");
  configuration.billing.ip = "127.0.0.1";
  configuration.billing.port = 8080;
  configuration.billing.connection_string =
      "Data Source=acct;Initial Catalog=SRO_VT_ACCOUNT;User ID=u;Password=p";
  configuration.billing.whitelist_hosts = {"localhost", "silk.example"};
  configuration.billing.whitelist_ips = {"127.0.0.1"};
  return configuration;
}

}  // namespace

TEST_CASE("Editor form round-trips a configuration through text") {
  const CertificationConfig original = sample_config();
  const ConfigForm form = ConfigForm::from_config(original);
  const CertificationConfig rebuilt = form.to_config();

  CHECK_EQ(original.certification_connection_string,
           rebuilt.certification_connection_string);
  CHECK_EQ(*original.odbc_driver, *rebuilt.odbc_driver);
  CHECK_EQ(original.billing.ip, rebuilt.billing.ip);
  CHECK_EQ(original.billing.port, rebuilt.billing.port);
  CHECK_EQ(original.billing.connection_string, rebuilt.billing.connection_string);
  CHECK_EQ(original.billing.whitelist_hosts.size(),
           rebuilt.billing.whitelist_hosts.size());
  CHECK_EQ(original.billing.whitelist_hosts[1], rebuilt.billing.whitelist_hosts[1]);
  CHECK_EQ(original.billing.whitelist_ips.size(), rebuilt.billing.whitelist_ips.size());
}

TEST_CASE("Editor form treats an empty driver as absent") {
  CertificationConfig original = sample_config();
  original.odbc_driver.reset();
  original.billing.odbc_driver.reset();

  const ConfigForm form = ConfigForm::from_config(original);
  CHECK(form.odbc_driver.empty());
  CHECK(form.billing_odbc_driver.empty());

  const CertificationConfig rebuilt = form.to_config();
  // Absent, not an empty string: the loader distinguishes the two.
  CHECK_EQ(rebuilt.odbc_driver.has_value(), false);
  CHECK_EQ(rebuilt.billing.odbc_driver.has_value(), false);
}

TEST_CASE("Editor form reports the first invalid field in draw order") {
  ConfigForm form = ConfigForm::from_config(sample_config());

  form.set_text(Field::certification_server, "");
  const std::optional<FormError> missing_string = form.validate();
  CHECK(missing_string.has_value());
  CHECK_EQ(missing_string->field, Field::certification_server);

  form = ConfigForm::from_config(sample_config());
  form.set_text(Field::billing_port, "0");
  const std::optional<FormError> zero_port = form.validate();
  CHECK(zero_port.has_value());
  CHECK_EQ(zero_port->field, Field::billing_port);

  form.set_text(Field::billing_port, "65536");
  CHECK(form.validate().has_value());

  form.set_text(Field::billing_port, "8080abc");
  CHECK(form.validate().has_value());

  form.set_text(Field::billing_port, " 8080 ");
  CHECK_EQ(form.validate().has_value(), false);
}

TEST_CASE("Editor form refuses to build a configuration that would not validate") {
  ConfigForm form = ConfigForm::from_config(sample_config());
  form.set_text(Field::billing_database, "");
  CHECK_THROWS_AS(form.to_config(), ConfigError);
}

TEST_CASE("Editor form compares by field, not by file formatting") {
  const ConfigForm left = ConfigForm::from_config(sample_config());
  ConfigForm right = ConfigForm::from_config(sample_config());
  CHECK(left.same_as(right));

  right.set_text(Field::billing_ip, "10.0.0.1");
  CHECK_EQ(left.same_as(right), false);

  // Whitespace is a real edit as far as the footer is concerned, because saving
  // writes the trimmed form and the file then differs.
  ConfigForm padded = ConfigForm::from_config(sample_config());
  padded.set_text(Field::billing_ip, " 127.0.0.1 ");
  CHECK_EQ(left.same_as(padded), false);
}

TEST_CASE("Editor list fields split and join without keeping empty entries") {
  const std::vector<std::string> values = split_list("localhost, silk.example ,, 10.0.0.5 ");
  CHECK_EQ(values.size(), std::size_t{3});
  CHECK_EQ(values[0], std::string("localhost"));
  CHECK_EQ(values[1], std::string("silk.example"));
  CHECK_EQ(values[2], std::string("10.0.0.5"));

  CHECK(split_list("").empty());
  CHECK(split_list(" , , ").empty());
  CHECK_EQ(join_list(values), std::string("localhost, silk.example, 10.0.0.5"));

  // A round trip through the form and back keeps the list intact.
  CertificationConfig configuration = sample_config();
  configuration.billing.whitelist_hosts = values;
  const ConfigForm form = ConfigForm::from_config(configuration);
  const CertificationConfig rebuilt = form.to_config();
  CHECK_EQ(rebuilt.billing.whitelist_hosts.size(), values.size());
  CHECK_EQ(rebuilt.billing.whitelist_hosts[2], values[2]);
}

TEST_CASE("Editor writes a file the server's parser accepts") {
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() / "genzcert-editor-test";
  std::error_code code;
  std::filesystem::create_directories(directory, code);
  const std::filesystem::path path = directory / "Certification.json";

  std::string error;
  CHECK(replace::editor::write_config_file(sample_config(), path, error));
  CHECK(error.empty());

  // The document must parse back to the same configuration. Byte equality cannot
  // be asserted: DPAPI randomises its output, so two protections of the same
  // secret differ.
  const CertificationConfig reloaded = replace::common::config::load_config(path);
  CHECK_EQ(sample_config().certification_connection_string,
           reloaded.certification_connection_string);
  CHECK_EQ(sample_config().billing.connection_string,
           reloaded.billing.connection_string);
  CHECK_EQ(sample_config().billing.port, reloaded.billing.port);
  // The billing endpoint and whitelist are protected like the credentials, so
  // they must survive the round trip and stay unreadable on disk (PRD D-24).
  CHECK_EQ(reloaded.billing.ip, std::string("127.0.0.1"));
  CHECK_EQ(reloaded.billing.whitelist_hosts.size(), std::size_t{2});
  CHECK_EQ(reloaded.billing.whitelist_hosts[1], std::string("silk.example"));
  CHECK_EQ(reloaded.billing.whitelist_ips.size(), std::size_t{1});
  CHECK_EQ(reloaded.billing.whitelist_ips[0], std::string("127.0.0.1"));

  // The reason the secrets are protected: the password must not be readable on
  // disk. This is the security property, so it is asserted directly.
  std::ifstream stream(path, std::ios::binary);
  std::ostringstream contents;
  contents << stream.rdbuf();
  CHECK(contents.str().find("Password=p") == std::string::npos);
  CHECK(contents.str().find("silk.example") == std::string::npos);
  CHECK(contents.str().find("\"IP\": \"127.0.0.1\"") == std::string::npos);
  CHECK(contents.str().find("dpapi:") != std::string::npos);

  std::filesystem::remove_all(directory, code);
}

TEST_CASE("Editor names the nine certification tables") {
  const std::vector<std::string> tables = replace::editor::certification_tables();
  CHECK_EQ(tables.size(), std::size_t{9});
  CHECK_EQ(tables.front(), std::string("Module"));
  CHECK_EQ(tables.back(), std::string("ServerCord"));
}

TEST_CASE("Editor form splits a connection string into the login-type fields") {
  CertificationConfig configuration = sample_config();
  configuration.certification_connection_string =
      "Data Source=.\\SQLEXPRESS;Initial Catalog=SRO_CERTIFICATION;Integrated Security=True";
  configuration.billing.connection_string =
      "Data Source=1.2.3.4,1433;Initial Catalog=SRO_VT_ACCOUNT;User ID=sa;Password=p;"
      "Encrypt=True;TrustServerCertificate=True;Application Name=GenZCert";
  const ConfigForm form = ConfigForm::from_config(configuration);

  CHECK_EQ(form.text(Field::certification_auth), std::string("windows"));
  CHECK_EQ(form.text(Field::certification_server), std::string(".\\SQLEXPRESS"));
  CHECK(form.text(Field::certification_user).empty());

  CHECK_EQ(form.text(Field::billing_auth), std::string("remote"));
  CHECK_EQ(form.text(Field::billing_server), std::string("1.2.3.4,1433"));
  CHECK_EQ(form.text(Field::billing_user), std::string("sa"));
  CHECK_EQ(form.text(Field::billing_options), std::string("Application Name=GenZCert"));

  // Rebuilding keeps the mode, the credentials and the unrelated option.
  const CertificationConfig rebuilt = form.to_config();
  CHECK_EQ(rebuilt.certification_connection_string,
           configuration.certification_connection_string);
  CHECK_EQ(rebuilt.billing.connection_string, configuration.billing.connection_string);
}

TEST_CASE("Editor form switching the login type changes the connection string") {
  ConfigForm form = ConfigForm::from_config(sample_config());
  CHECK_EQ(form.text(Field::certification_auth), std::string("sql"));

  form.set_text(Field::certification_auth, "windows");
  const std::string windows = form.to_config().certification_connection_string;
  CHECK(windows.find("Integrated Security=True") != std::string::npos);
  CHECK(windows.find("Password") == std::string::npos);
  // A Windows login needs no user, so validation must not ask for one.
  form.set_text(Field::certification_user, "");
  CHECK_EQ(form.validate().has_value(), false);

  form.set_text(Field::certification_auth, "remote");
  CHECK(form.validate().has_value());
  CHECK_EQ(form.validate()->field, Field::certification_user);
  form.set_text(Field::certification_user, "sa");
  const std::string remote = form.to_config().certification_connection_string;
  CHECK(remote.find("Encrypt=True") != std::string::npos);
  CHECK(remote.find("TrustServerCertificate=True") != std::string::npos);
}
