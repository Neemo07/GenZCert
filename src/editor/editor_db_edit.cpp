#include "editor/editor_db_edit.hpp"

#include "common/db/connection_string.hpp"

#include <algorithm>
#include <memory>
#include <utility>

namespace replace::editor {
namespace {

/// Brackets an identifier so a column named with a reserved word or a space still
/// parses. `]` is escaped by doubling, which is what T-SQL requires.
[[nodiscard]] std::string quote_identifier(std::string_view name) {
  std::string quoted;
  quoted.reserve(name.size() + 2);
  quoted.push_back('[');
  for (const char character : name) {
    if (character == ']') {
      quoted += "]]";
      continue;
    }
    quoted.push_back(character);
  }
  quoted.push_back(']');
  return quoted;
}

[[nodiscard]] bool contains(const std::vector<std::string>& values,
                           std::string_view wanted) {
  return std::any_of(values.begin(), values.end(),
                     [wanted](const std::string& value) { return value == wanted; });
}

}  // namespace

void open_browse_connection(replace::common::db::OdbcConnection& connection,
                            std::string_view net_connection_string,
                            std::string_view configured_driver) {
  const replace::common::db::ConnectionStringMapping mapping =
      replace::common::db::map_connection_string(net_connection_string);
  const std::string driver =
      !configured_driver.empty() ? std::string(configured_driver) : mapping.driver;
  const std::string odbc_string =
      replace::common::db::to_odbc_string(mapping.entries, driver);
  if (driver.empty()) {
    connection.open(odbc_string, replace::common::db::OdbcConnection::default_drivers());
  } else {
    connection.open(odbc_string);
  }
}

TableSpec table_spec(std::string_view name) {
  // Keys as the schema declares them. `FarmContent` is keyed by its two ids and
  // every other table by `nID`; `ServerCord` is a graph edge, so its key is its own
  // id rather than the pair it connects.
  if (name == "Module" || name == "Content" || name == "Division" || name == "Farm" ||
      name == "Shard" || name == "ServerMachine" || name == "ServerBody" ||
      name == "ServerCord") {
    return TableSpec{std::string(name), {"nID"}};
  }
  if (name == "FarmContent") {
    return TableSpec{std::string(name), {"FarmID", "ContentID"}};
  }
  return TableSpec{std::string(name), {}};
}

std::optional<std::string> update_statement(const TableSpec& spec,
                                            std::string_view column,
                                            const std::vector<std::string>& columns) {
  if (spec.key_columns.empty() || !contains(columns, column)) {
    return std::nullopt;
  }
  // The key columns themselves are not editable: changing a primary key is a
  // different operation (delete, then insert) and would silently break any row
  // that references it.
  if (contains(spec.key_columns, column)) {
    return std::nullopt;
  }

  std::string sql = "UPDATE " + quote_identifier(spec.name) + " SET " +
                    quote_identifier(column) + " = ?";
  sql += " WHERE ";
  for (std::size_t index = 0; index < spec.key_columns.size(); ++index) {
    if (index != 0) {
      sql += " AND ";
    }
    sql += quote_identifier(spec.key_columns[index]) + " = ?";
  }
  return sql;
}

bool is_null_text(std::string_view text) { return text == "NULL"; }

CellWriteReport write_cell(replace::common::db::OdbcConnection& connection,
                          const CellWriteRequest& request) {
  using replace::common::db::OdbcError;
  using replace::common::db::OdbcParameter;

  const std::optional<std::string> sql =
      update_statement(request.spec, request.column_index < request.columns.size()
                                          ? request.columns[request.column_index]
                                          : std::string_view{},
                       request.columns);
  if (!sql.has_value()) {
    return CellWriteReport{WriteOutcome::rejected,
                           "That cell is not editable through the editor."};
  }
  if (request.key_values.size() != request.spec.key_columns.size()) {
    return CellWriteReport{WriteOutcome::rejected,
                           "This table's key is not fully known, so the row cannot be identified."};
  }

  try {
    const std::string column = request.columns[request.column_index];
    const auto& key_columns = request.spec.key_columns;

    // `OdbcConnection::query` takes no parameters, so the key values are checked
    // to be plain integers before they are rendered into the probe. A cell is
    // never quoted by hand: building SQL text from a cell is exactly the
    // injection this editor must not have.
    for (const std::string& value : request.key_values) {
      if (is_null_text(value)) {
        return CellWriteReport{WriteOutcome::rejected,
                               "The row's key is NULL, so it cannot be addressed."};
      }
      const bool numeric = !value.empty() &&
                           value.find_first_not_of("0123456789") == std::string::npos;
      if (!numeric) {
        return CellWriteReport{WriteOutcome::rejected,
                               "The row's key is not a number, so the editor will not rewrite it."};
      }
    }

    std::string probe = "SELECT " + quote_identifier(column) + " FROM " +
                        quote_identifier(request.spec.name) + " WHERE ";
    for (std::size_t index = 0; index < key_columns.size(); ++index) {
      if (index != 0) {
        probe += " AND ";
      }
      probe += quote_identifier(key_columns[index]) + " = " + request.key_values[index];
    }

    {
      std::unique_ptr<replace::common::db::OdbcStatement> cursor =
          connection.query(probe);
      if (!cursor->next()) {
        return CellWriteReport{WriteOutcome::row_changed,
                               "That row is gone: it was deleted by somebody else."};
      }
      const std::string current = cursor->is_null(0) ? std::string("NULL")
                                                     : std::string(cursor->text(0));
      if (current != request.loaded_value) {
        return CellWriteReport{
            WriteOutcome::row_changed,
            "That row changed underneath the editor: reload the table, then try again."};
      }
      if (cursor->next()) {
        return CellWriteReport{WriteOutcome::rejected,
                               "That key matches more than one row, so nothing was written."};
      }
    }

    std::vector<OdbcParameter> parameters;
    parameters.reserve(1 + key_columns.size());
    parameters.push_back(is_null_text(request.new_value) ? OdbcParameter::from_null()
                                                         : OdbcParameter::from_text(request.new_value));
    for (const std::string& value : request.key_values) {
      parameters.push_back(OdbcParameter::from_text(value));
    }

    const std::int64_t affected = connection.execute_update_counted(*sql, parameters);
    if (affected > 1) {
      return CellWriteReport{WriteOutcome::rejected,
                             "That key matched more than one row; the database reported " +
                                 std::to_string(affected) + " rows changed."};
    }
    if (affected == 0) {
      return CellWriteReport{WriteOutcome::row_changed,
                             "Nothing was written: the row no longer matches."};
    }
    return CellWriteReport{WriteOutcome::written,
                           "Wrote the new value to " + request.spec.name + "."};
  } catch (const OdbcError& error) {
    return CellWriteReport{WriteOutcome::rejected,
                           std::string("Write failed: ") + error.what()};
  }
}

std::optional<std::string> insert_statement(const TableSpec& spec,
                                            const std::vector<std::string>& columns) {
  // No key means the editor does not know the table, and an empty column list
  // means there is nothing to write: neither can produce a row.
  if (spec.key_columns.empty() || columns.empty()) {
    return std::nullopt;
  }

  std::string sql = "INSERT INTO " + quote_identifier(spec.name) + " (";
  for (std::size_t index = 0; index < columns.size(); ++index) {
    if (index != 0) {
      sql += ", ";
    }
    sql += quote_identifier(columns[index]);
  }
  sql += ") VALUES (";
  for (std::size_t index = 0; index < columns.size(); ++index) {
    if (index != 0) {
      sql += ", ";
    }
    sql += "?";
  }
  sql += ")";
  return sql;
}

InsertReport insert_row(replace::common::db::OdbcConnection& connection,
                        const InsertRequest& request) {
  using replace::common::db::OdbcError;
  using replace::common::db::OdbcParameter;

  if (request.columns.size() != request.values.size()) {
    return InsertReport{false, "The new row is inconsistent, so nothing was written."};
  }
  if (request.columns.empty()) {
    return InsertReport{false, "Fill in at least one cell of the new row first."};
  }
  const std::optional<std::string> sql = insert_statement(request.spec, request.columns);
  if (!sql.has_value()) {
    return InsertReport{false, "That table cannot be added to through the editor."};
  }

  std::vector<OdbcParameter> parameters;
  parameters.reserve(request.values.size());
  for (const std::string& value : request.values) {
    parameters.push_back(OdbcParameter::from_text(value));
  }

  try {
    connection.execute_update(*sql, parameters);
  } catch (const OdbcError& error) {
    // A duplicate key or a missing foreign key lands here; both are the
    // operator's to fix, so the message is shown rather than thrown.
    return InsertReport{false, std::string("Insert failed: ") + error.what()};
  }
  return InsertReport{true, "Inserted " + std::to_string(request.values.size()) +
                                " value(s) into " + request.spec.name + "."};
}

std::string maintenance_statement(MaintenanceAction action) {
  // Both procedures belong to `dbo`; their names are the schema's, not the
  // editor's invention.
  switch (action) {
    case MaintenanceAction::agent_count:
      return "{call [dbo].[_UpdateAgentCount] (?)}";
    case MaintenanceAction::shard_max_user:
      return "{call [dbo].[_UpdateShardMaxUser] (?, ?)}";
    case MaintenanceAction::shard_name:
      return "{call [dbo].[_UpdateShardName] (?, ?)}";
  }
  return {};
}

/// The procedure name for `action`. The status bar names the work from this, so a
/// failure reports which of the three buttons ran instead of only the driver text.
[[nodiscard]] std::string maintenance_action_name(MaintenanceAction action) {
  switch (action) {
    case MaintenanceAction::agent_count:
      return "_UpdateAgentCount";
    case MaintenanceAction::shard_max_user:
      return "_UpdateShardMaxUser";
    case MaintenanceAction::shard_name:
      return "_UpdateShardName";
  }
  return {};
}

MaintenanceReport run_maintenance(replace::common::db::OdbcConnection& connection,
                                 const MaintenanceRequest& request) {
  using replace::common::db::OdbcError;
  using replace::common::db::OdbcParameter;

  // `_Shard.nID` and `@nMaxUser` are `smallint` in the schema the procedures
  // were written for, so the whole range is accepted and nothing beyond it.
  constexpr int kSmallIntMin = 0;
  constexpr int kSmallIntMax = 32767;

  std::vector<OdbcParameter> parameters;
  switch (request.action) {
    case MaintenanceAction::agent_count:
      if (request.agent_count < 1 || request.agent_count > 8) {
        return MaintenanceReport{false, "Agent count must be between 1 and 8."};
      }
      parameters.push_back(
          OdbcParameter::from_int16(static_cast<std::int16_t>(request.agent_count)));
      break;
    case MaintenanceAction::shard_max_user:
      if (request.shard_id < kSmallIntMin || request.shard_id > kSmallIntMax) {
        return MaintenanceReport{false, "Shard id must be between 0 and 32767."};
      }
      if (request.max_user < 1 || request.max_user > kSmallIntMax) {
        return MaintenanceReport{false, "Max users must be between 1 and 32767."};
      }
      parameters.push_back(
          OdbcParameter::from_int16(static_cast<std::int16_t>(request.shard_id)));
      parameters.push_back(
          OdbcParameter::from_int16(static_cast<std::int16_t>(request.max_user)));
      break;
    case MaintenanceAction::shard_name:
      if (request.shard_id < kSmallIntMin || request.shard_id > kSmallIntMax) {
        return MaintenanceReport{false, "Shard id must be between 0 and 32767."};
      }
      if (request.shard_name.empty() || request.shard_name.size() > 32) {
        return MaintenanceReport{
            false, "Shard name must be 1 to 32 characters, the width of the column."};
      }
      parameters.push_back(
          OdbcParameter::from_int16(static_cast<std::int16_t>(request.shard_id)));
      parameters.push_back(OdbcParameter::from_text(request.shard_name));
      break;
  }

  const std::string sql = maintenance_statement(request.action);
  if (sql.empty()) {
    return MaintenanceReport{false, "Unknown maintenance action."};
  }

  try {
    connection.execute_update(sql, parameters);
  } catch (const OdbcError& error) {
    return MaintenanceReport{false, std::string("The procedure reported: ") + error.what()};
  }
  return MaintenanceReport{
      true, maintenance_action_name(request.action) + " applied the change."};
}

}  // namespace replace::editor
