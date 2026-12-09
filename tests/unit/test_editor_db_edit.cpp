#include "common/redact.hpp"
#include "editor/editor_db_edit.hpp"
#include "editor/editor_model.hpp"
#include "test_framework.hpp"

#include <string>
#include <vector>

namespace {

using replace::editor::delete_row;
using replace::editor::delete_statement;
using replace::editor::DeleteRequest;
using replace::editor::InsertRequest;
using replace::editor::insert_row;
using replace::editor::insert_statement;
using replace::editor::is_null_text;
using replace::editor::MaintenanceAction;
using replace::editor::MaintenanceRequest;
using replace::editor::maintenance_action_name;
using replace::editor::maintenance_statement;
using replace::editor::RowWriteRequest;
using replace::editor::row_form_locked_column;
using replace::editor::run_maintenance;
using replace::editor::TableSpec;
using replace::editor::table_spec;
using replace::editor::update_statement;
using replace::editor::write_row;

}  // namespace

TEST_CASE("Every table the editor opens has a key to identify a row") {
  for (const std::string& name : replace::editor::certification_tables()) {
    const TableSpec spec = table_spec(name);
    CHECK(spec.name == name);
    CHECK(!spec.key_columns.empty());
    // The shipped `database/SRO_CERTIFICATION.sql` declares `nID` as the primary
    // key of every table but the composite one, so a spec naming anything else
    // would leave every cell editable and every write pointing at a column that
    // does not exist.
    if (name != "FarmContent") {
      CHECK_EQ(spec.key_columns[0], std::string("nID"));
    }
  }

  // FarmContent is the one composite key, and it must keep both parts.
  const TableSpec farm_content = table_spec("FarmContent");
  CHECK_EQ(farm_content.key_columns.size(), std::size_t{2});
  CHECK_EQ(farm_content.key_columns[0], std::string("FarmID"));
  CHECK_EQ(farm_content.key_columns[1], std::string("ContentID"));
}

TEST_CASE("An unknown table has no key, so it cannot be written") {
  const TableSpec spec = table_spec("NotATable");
  CHECK(spec.key_columns.empty());

  const std::vector<std::string> columns{"nID", "Name"};
  CHECK(update_statement(spec, "Name", columns) == std::nullopt);
}

TEST_CASE("An update statement parameterises the value and the key") {
  const TableSpec spec = table_spec("ServerBody");
  const std::vector<std::string> columns{"nID", "ModuleType"};
  const std::optional<std::string> sql = update_statement(spec, "ModuleType", columns);
  CHECK(sql.has_value());
  CHECK_EQ(*sql, std::string("UPDATE [ServerBody] SET [ModuleType] = ? WHERE [nID] = ?"));
}

TEST_CASE("A composite key produces two equality terms") {
  const TableSpec spec = table_spec("FarmContent");
  const std::vector<std::string> columns{"FarmID", "ContentID", "Extra"};
  const std::optional<std::string> sql = update_statement(spec, "Extra", columns);
  CHECK(sql.has_value());
  CHECK_EQ(*sql,
           std::string("UPDATE [FarmContent] SET [Extra] = ? WHERE [FarmID] = ? AND [ContentID] = ?"));
}

TEST_CASE("Key columns are not editable") {
  const TableSpec spec = table_spec("Shard");
  const std::vector<std::string> columns{"nID", "nMaxUser"};
  CHECK(update_statement(spec, "nID", columns) == std::nullopt);
  CHECK(update_statement(spec, "nMaxUser", columns).has_value());
}

TEST_CASE("An edit locks a key column and an insert does not") {
  // Changing a key is a delete plus an insert, so an update never names one. An
  // insert must name it: the schema's keys are plain NOT NULL integers with no
  // identity, so locking them would make those tables impossible to add to.
  const TableSpec spec = table_spec("Division");
  const std::vector<std::string> columns{"nID", "szName", "szDBConfig"};
  CHECK(row_form_locked_column(spec, columns, 0, false));
  CHECK(!row_form_locked_column(spec, columns, 1, false));
  CHECK(!row_form_locked_column(spec, columns, 0, true));
  CHECK(!row_form_locked_column(spec, columns, 1, true));

  // A composite key locks both of its parts on an edit.
  const TableSpec composite = table_spec("FarmContent");
  const std::vector<std::string> farm{"FarmID", "ContentID"};
  CHECK(row_form_locked_column(composite, farm, 0, false));
  CHECK(row_form_locked_column(composite, farm, 1, false));

  // A column the result set does not carry is not a key of it.
  CHECK(!row_form_locked_column(spec, columns, 99, false));
}

TEST_CASE("A column the result set does not carry is refused") {
  const TableSpec spec = table_spec("Shard");
  const std::vector<std::string> columns{"nID", "nMaxUser"};
  CHECK(update_statement(spec, "NotAColumn", columns) == std::nullopt);
}

TEST_CASE("A cell cannot inject SQL through its column name") {
  // The column is validated against the result set, so a hostile name never
  // reaches the statement even though identifiers are bracket-quoted.
  const TableSpec spec = table_spec("Shard");
  const std::vector<std::string> columns{"nID", "nMaxUser"};
  CHECK(update_statement(spec, "nMaxUser; DROP TABLE Shard", columns) == std::nullopt);
}

TEST_CASE("The NULL sentinel is recognised exactly") {
  CHECK(is_null_text("NULL"));
  CHECK(!is_null_text("null"));
  CHECK(!is_null_text("NULLABLE"));
  CHECK(!is_null_text(""));
}

TEST_CASE("A dashboard row cannot leak a credential") {
  // The Application tab renders its rows through `redact`, so this is the
  // property that stops a connection string reaching a screenshot.
  const std::string row =
      "Data Source=DESKTOP\\SQLEXPRESS;Initial Catalog=SRO_CERTIFICATION;User ID=sa;Password=hunter2";
  const std::string shown = replace::common::redact(row);
  CHECK(shown.find("hunter2") == std::string::npos);
  CHECK(shown.find("sa") == std::string::npos);
  CHECK(shown.find("SRO_CERTIFICATION") == std::string::npos);
  CHECK(shown.find("Data Source=***") != std::string::npos);
}

TEST_CASE("An insert statement names only the filled columns") {
  // Empty cells are omitted rather than written as empty values, so an identity
  // column or one with a default keeps the server's value.
  const TableSpec spec = table_spec("Module");
  const std::optional<std::string> sql = insert_statement(spec, {"nID", "szName"});
  CHECK(sql.has_value());
  CHECK_EQ(*sql, std::string("INSERT INTO [Module] ([nID], [szName]) VALUES (?, ?)"));

  // One column is a valid row as long as the rest have defaults.
  const std::optional<std::string> single = insert_statement(spec, {"szName"});
  CHECK(single.has_value());
  CHECK_EQ(*single, std::string("INSERT INTO [Module] ([szName]) VALUES (?)"));
}

TEST_CASE("An insert into a table the editor does not know is refused") {
  // No key means the table is not one the editor opens, so adding a row would
  // also leave no way to address it afterwards.
  CHECK(insert_statement(table_spec("NotATable"), {"ID", "Name"}) == std::nullopt);
  // Nothing to insert also cannot produce a statement.
  CHECK(insert_statement(table_spec("Module"), {}) == std::nullopt);
}

TEST_CASE("An insert statement brackets a hostile column name") {
  const TableSpec spec = table_spec("Module");
  const std::optional<std::string> sql = insert_statement(spec, {"szName] ; DROP TABLE Module --"});
  CHECK(sql.has_value());
  CHECK_EQ(*sql, std::string("INSERT INTO [Module] ([szName]] ; DROP TABLE Module --]) VALUES (?)"));
}

TEST_CASE("An inconsistent insert row is refused before the driver is asked") {
  // The connection here is not open: a request that reached it would throw, so
  // returning false with a message proves the check happens first.
  replace::common::db::OdbcConnection connection;

  InsertRequest mismatched;
  mismatched.spec = table_spec("Module");
  mismatched.columns = {"nID", "szName"};
  mismatched.values = {"99"};
  const replace::editor::InsertReport size_report = insert_row(connection, mismatched);
  CHECK(!size_report.ok);
  CHECK(size_report.message.find("inconsistent") != std::string::npos);

  InsertRequest empty;
  empty.spec = table_spec("Module");
  const replace::editor::InsertReport empty_report = insert_row(connection, empty);
  CHECK(!empty_report.ok);
  CHECK(empty_report.message.find("at least one cell") != std::string::npos);

  InsertRequest unknown;
  unknown.spec = table_spec("NotATable");
  unknown.columns = {"ID"};
  unknown.values = {"1"};
  const replace::editor::InsertReport unknown_report = insert_row(connection, unknown);
  CHECK(!unknown_report.ok);
  CHECK(unknown_report.message.find("cannot be added to") != std::string::npos);
}

TEST_CASE("A whole-row update names every changed column in one statement") {
  // The row form saves through this, so one row cannot be half applied: either
  // every changed column is written or the statement is refused whole.
  const TableSpec spec = table_spec("Shard");
  const std::vector<std::string> columns{"nID", "szName", "nMaxUser"};
  const std::optional<std::string> sql =
      update_statement(spec, std::vector<std::string>{"szName", "nMaxUser"}, columns);
  CHECK(sql.has_value());
  CHECK_EQ(*sql, std::string("UPDATE [Shard] SET [szName] = ?, [nMaxUser] = ? WHERE [nID] = ?"));
}

TEST_CASE("A whole-row update refuses a key column and a column it does not carry") {
  const TableSpec spec = table_spec("Shard");
  const std::vector<std::string> columns{"nID", "szName", "nMaxUser"};

  // Writing the key would move the row out from under everything that points at it.
  CHECK(update_statement(spec, std::vector<std::string>{"nID", "szName"}, columns) ==
        std::nullopt);
  CHECK(update_statement(spec, std::vector<std::string>{"NotAColumn"}, columns) ==
        std::nullopt);
  // An empty set is not a statement, so the form reports "No change." instead.
  CHECK(update_statement(spec, std::vector<std::string>{}, columns) == std::nullopt);
}

TEST_CASE("A delete names the whole key and nothing else") {
  const TableSpec shard = table_spec("Shard");
  const std::optional<std::string> single = delete_statement(shard);
  CHECK(single.has_value());
  CHECK_EQ(*single, std::string("DELETE FROM [Shard] WHERE [nID] = ?"));

  // A composite key keeps both parts, so a delete cannot take more than one row.
  const std::optional<std::string> composite = delete_statement(table_spec("FarmContent"));
  CHECK(composite.has_value());
  CHECK_EQ(*composite,
           std::string("DELETE FROM [FarmContent] WHERE [FarmID] = ? AND [ContentID] = ?"));

  // Without a key a delete would empty the table, so there is no statement.
  CHECK(delete_statement(table_spec("NotATable")) == std::nullopt);
}

TEST_CASE("A delete refuses a key it cannot address before the driver is asked") {
  // The connection is not open: a request that reached it would throw, so a
  // refusal proves the check runs first.
  replace::common::db::OdbcConnection connection;

  DeleteRequest null_key;
  null_key.spec = table_spec("Shard");
  null_key.key_values = {"NULL"};
  const replace::editor::DeleteReport null_report = delete_row(connection, null_key);
  CHECK(!null_report.ok);
  CHECK(null_report.message.find("NULL") != std::string::npos);

  DeleteRequest text_key;
  text_key.spec = table_spec("Shard");
  text_key.key_values = {"1 OR 1=1"};
  const replace::editor::DeleteReport text_report = delete_row(connection, text_key);
  CHECK(!text_report.ok);
  CHECK(text_report.message.find("not a number") != std::string::npos);

  DeleteRequest partial;
  partial.spec = table_spec("FarmContent");
  partial.key_values = {"1"};
  const replace::editor::DeleteReport partial_report = delete_row(connection, partial);
  CHECK(!partial_report.ok);
  CHECK(partial_report.message.find("not fully known") != std::string::npos);

  DeleteRequest unknown;
  unknown.spec = table_spec("NotATable");
  unknown.key_values = {"1"};
  const replace::editor::DeleteReport unknown_report = delete_row(connection, unknown);
  CHECK(!unknown_report.ok);
  CHECK(unknown_report.message.find("cannot be deleted from") != std::string::npos);
}

TEST_CASE("A whole-row write refuses a half-built request") {
  // The connection is not open, so only the checks before the driver ran. Each of
  // these is a request the form could build only by losing a column, and writing
  // one would silently drop a value the operator typed.
  replace::common::db::OdbcConnection connection;
  const std::vector<std::string> columns{"nID", "szName", "nMaxUser"};

  RowWriteRequest short_values;
  short_values.spec = table_spec("Shard");
  short_values.columns = columns;
  short_values.set_columns = {"szName", "nMaxUser"};
  short_values.loaded_values = {"Shard 1"};
  short_values.new_values = {"Shard 2", "100"};
  const replace::editor::CellWriteReport short_report = write_row(connection, short_values);
  CHECK(short_report.outcome == replace::editor::WriteOutcome::rejected);
  CHECK(short_report.message.find("inconsistent") != std::string::npos);

  RowWriteRequest key_column;
  key_column.spec = table_spec("Shard");
  key_column.columns = columns;
  key_column.set_columns = {"nID"};
  key_column.loaded_values = {"1"};
  key_column.new_values = {"2"};
  CHECK(write_row(connection, key_column).outcome == replace::editor::WriteOutcome::rejected);

  RowWriteRequest unaddressable;
  unaddressable.spec = table_spec("Shard");
  unaddressable.columns = columns;
  unaddressable.set_columns = {"szName"};
  unaddressable.loaded_values = {"Shard 1"};
  unaddressable.new_values = {"Shard 2"};
  unaddressable.key_values = {"one"};
  const replace::editor::CellWriteReport key_report = write_row(connection, unaddressable);
  CHECK(key_report.outcome == replace::editor::WriteOutcome::rejected);
  CHECK(key_report.message.find("not a number") != std::string::npos);
}

TEST_CASE("An insert can bind SQL NULL for a ticked column") {
  // A ticked NULL box must reach the driver as a NULL parameter, not as the four
  // characters, or the column would hold the word instead of a missing value.
  replace::common::db::OdbcConnection connection;

  InsertRequest request;
  request.spec = table_spec("Shard");
  request.columns = {"szName"};
  request.values = {"NULL"};
  request.nulls = {true};
  const replace::editor::InsertReport report = insert_row(connection, request);
  // The closed connection is what failed, which proves the request was accepted.
  CHECK(!report.ok);
  CHECK(report.message.find("The new row is inconsistent") == std::string::npos);
  CHECK(report.message.find("Fill in at least one cell") == std::string::npos);
  CHECK(report.message.find("cannot be added to") == std::string::npos);
}

TEST_CASE("Every maintenance action names its procedure through the call escape") {
  // The escape is what makes the driver send parameters as procedure arguments
  // instead of text spliced into a batch, so the spelling is part of the contract.
  CHECK_EQ(maintenance_statement(MaintenanceAction::agent_count),
           std::string("{call [dbo].[_UpdateAgentCount] (?)}"));
  CHECK_EQ(maintenance_statement(MaintenanceAction::shard_max_user),
           std::string("{call [dbo].[_UpdateShardMaxUser] (?, ?)}"));
  CHECK_EQ(maintenance_statement(MaintenanceAction::shard_name),
           std::string("{call [dbo].[_UpdateShardName] (?, ?)}"));
}

TEST_CASE("Each maintenance action reports itself, not a generic success line") {
  // Three buttons share one status bar. The report is what tells the operator which
  // procedure ran, so a shared sentence would make a failure unattributable.
  CHECK_EQ(maintenance_action_name(MaintenanceAction::agent_count),
           std::string("_UpdateAgentCount"));
  CHECK_EQ(maintenance_action_name(MaintenanceAction::shard_max_user),
           std::string("_UpdateShardMaxUser"));
  CHECK_EQ(maintenance_action_name(MaintenanceAction::shard_name),
           std::string("_UpdateShardName"));

  const std::string first = maintenance_action_name(MaintenanceAction::agent_count);
  const std::string second = maintenance_action_name(MaintenanceAction::shard_max_user);
  const std::string third = maintenance_action_name(MaintenanceAction::shard_name);
  CHECK(first != second);
  CHECK(second != third);
  CHECK(first != third);
}

TEST_CASE("An out-of-range maintenance request never reaches the server") {
  replace::common::db::OdbcConnection connection;

  MaintenanceRequest agents;
  agents.action = MaintenanceAction::agent_count;
  agents.agent_count = 0;
  CHECK(!run_maintenance(connection, agents).ok);
  agents.agent_count = 9;
  CHECK(!run_maintenance(connection, agents).ok);
  agents.agent_count = 8;
  const replace::editor::MaintenanceReport accepted = run_maintenance(connection, agents);
  // In range, so it was attempted: the closed connection is what failed.
  CHECK(!accepted.ok);
  CHECK(accepted.message.find("The procedure reported:") != std::string::npos);

  MaintenanceRequest max_user;
  max_user.action = MaintenanceAction::shard_max_user;
  max_user.shard_id = -1;
  max_user.max_user = 1000;
  CHECK(!run_maintenance(connection, max_user).ok);
  max_user.shard_id = 32768;
  CHECK(!run_maintenance(connection, max_user).ok);
  max_user.shard_id = 64;
  max_user.max_user = 0;
  CHECK(!run_maintenance(connection, max_user).ok);
  max_user.max_user = 32768;
  CHECK(!run_maintenance(connection, max_user).ok);

  MaintenanceRequest name;
  name.action = MaintenanceAction::shard_name;
  name.shard_id = 64;
  name.shard_name.clear();
  CHECK(!run_maintenance(connection, name).ok);
  name.shard_name = std::string(33, 'x');
  CHECK(!run_maintenance(connection, name).ok);
  // 32 bytes is the column width, so it is the last accepted length.
  name.shard_name = std::string(32, 'x');
  const replace::editor::MaintenanceReport longest = run_maintenance(connection, name);
  CHECK(!longest.ok);
  CHECK(longest.message.find("The procedure reported:") != std::string::npos);
}
