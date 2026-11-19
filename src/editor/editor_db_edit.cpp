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

/// True when `value` is a key the editor will address one row with: a plain
/// non-negative integer. The probe that checks a row is built as SQL text, so
/// anything else is refused rather than quoted by hand.
[[nodiscard]] bool addressable_key(std::string_view value) {
  return !value.empty() && value.find_first_not_of("0123456789") == std::string_view::npos;
}

/// Why the key values cannot address one row, or an empty string when they can.
/// `verb` names the refused action, so the message reads for the operation the
/// operator asked for rather than a generic "edit".
[[nodiscard]] std::string key_refusal(const TableSpec& spec,
                                      const std::vector<std::string>& key_values,
                                      std::string_view verb) {
  if (key_values.size() != spec.key_columns.size()) {
    return "This table's key is not fully known, so the row cannot be identified.";
  }
  for (const std::string& value : key_values) {
    if (value == "NULL") {
      return "The row's key is NULL, so it cannot be addressed.";
    }
    if (!addressable_key(value)) {
      std::string message = "The row's key is not a number, so the editor will not ";
      message += verb;
      message += " it.";
      return message;
    }
  }
  return {};
}

/// `WHERE [k1] = 1 AND [k2] = 2` for the probe that counts matching rows.
///
/// `OdbcConnection::query` takes no parameters, so the values are rendered here.
/// That is safe only because `key_refusal` proved every one of them is a plain
/// integer; a cell is never quoted by hand.
[[nodiscard]] std::string key_predicate(const TableSpec& spec,
                                        const std::vector<std::string>& key_values) {
  std::string predicate;
  for (std::size_t index = 0; index < spec.key_columns.size(); ++index) {
    if (index != 0) {
      predicate += " AND ";
    }
    predicate += quote_identifier(spec.key_columns[index]) + " = " + key_values[index];
  }
  return predicate;
}

/// Names one row's cells as `SELECT [c1], [c2] FROM [t] WHERE ...`.
[[nodiscard]] std::string probe_statement(const TableSpec& spec,
                                          const std::vector<std::string>& columns,
                                          const std::vector<std::string>& key_values) {
  std::string sql = "SELECT ";
  for (std::size_t index = 0; index < columns.size(); ++index) {
    if (index != 0) {
      sql += ", ";
    }
    sql += quote_identifier(columns[index]);
  }
  sql += " FROM " + quote_identifier(spec.name) + " WHERE " +
         key_predicate(spec, key_values);
  return sql;
}

/// Compares the row on the server with the values the grid loaded.
///
/// Returns a report only when the probe refused the write; an empty `message`
/// means the row still matches and the update may run. `loaded` is parallel to
/// `columns`.
[[nodiscard]] std::optional<CellWriteReport> probe_changed(
    replace::common::db::OdbcConnection& connection, const TableSpec& spec,
    const std::vector<std::string>& columns, const std::vector<std::string>& loaded,
    const std::vector<std::string>& key_values) {
  std::unique_ptr<replace::common::db::OdbcStatement> cursor =
      connection.query(probe_statement(spec, columns, key_values));
  if (!cursor->next()) {
    return CellWriteReport{WriteOutcome::row_changed,
                           "That row is gone: it was deleted by somebody else."};
  }
  for (std::size_t index = 0; index < columns.size(); ++index) {
    const std::string current =
        cursor->is_null(index) ? std::string("NULL") : std::string(cursor->text(index));
    const std::string& expected = loaded[index];
    if (current != expected) {
      return CellWriteReport{
          WriteOutcome::row_changed,
          "That row changed underneath the editor: reload the table, then try again."};
    }
  }
  if (cursor->next()) {
    return CellWriteReport{WriteOutcome::rejected,
                           "That key matches more than one row, so nothing was written."};
  }
  return std::nullopt;
}

/// Parameters for a multi-column update: the new values in `set_columns` order,
/// then the key values.
[[nodiscard]] std::vector<replace::common::db::OdbcParameter> update_parameters(
    const std::vector<std::string>& values, const std::vector<bool>& nulls,
    const std::vector<std::string>& key_values) {
  using replace::common::db::OdbcParameter;
  std::vector<OdbcParameter> parameters;
  parameters.reserve(values.size() + key_values.size());
  for (std::size_t index = 0; index < values.size(); ++index) {
    const bool is_null = index < nulls.size() ? nulls[index] : false;
    parameters.push_back(is_null ? OdbcParameter::from_null()
                                 : OdbcParameter::from_text(values[index]));
  }
  for (const std::string& value : key_values) {
    parameters.push_back(OdbcParameter::from_text(value));
  }
  return parameters;
}

/// Turns the affected-row count into the report a caller shows.
[[nodiscard]] CellWriteReport write_outcome(std::int64_t affected,
                                            std::string_view table) {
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
                         "Wrote the new value to " + std::string(table) + "."};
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

[[nodiscard]] bool row_form_locked_column(const TableSpec& spec,
                                          const std::vector<std::string>& columns,
                                          std::size_t column, bool insert) {
  if (insert) {
    return false;
  }
  if (column >= columns.size()) {
    return false;
  }
  return contains(spec.key_columns, columns[column]);
}

std::optional<std::string> update_statement(const TableSpec& spec,
                                            std::string_view column,
                                            const std::vector<std::string>& columns) {
  return update_statement(spec, std::vector<std::string>{std::string(column)}, columns);
}

std::optional<std::string> update_statement(const TableSpec& spec,
                                            const std::vector<std::string>& set_columns,
                                            const std::vector<std::string>& columns) {
  if (spec.key_columns.empty() || set_columns.empty()) {
    return std::nullopt;
  }
  for (const std::string& column : set_columns) {
    if (!contains(columns, column) || contains(spec.key_columns, column)) {
      return std::nullopt;
    }
  }

  std::string sql = "UPDATE " + quote_identifier(spec.name) + " SET ";
  for (std::size_t index = 0; index < set_columns.size(); ++index) {
    if (index != 0) {
      sql += ", ";
    }
    sql += quote_identifier(set_columns[index]) + " = ?";
  }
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
  if (const std::string refusal = key_refusal(request.spec, request.key_values, "rewrite");
      !refusal.empty()) {
    return CellWriteReport{WriteOutcome::rejected, refusal};
  }

  try {
    const std::string column = request.columns[request.column_index];
    const auto& key_columns = request.spec.key_columns;

    if (const std::optional<CellWriteReport> stale =
            probe_changed(connection, request.spec, {column}, {request.loaded_value},
                          request.key_values);
        stale.has_value()) {
      return *stale;
    }

    std::vector<OdbcParameter> parameters;
    parameters.reserve(1 + key_columns.size());
    parameters.push_back(is_null_text(request.new_value) ? OdbcParameter::from_null()
                                                         : OdbcParameter::from_text(request.new_value));
    for (const std::string& value : request.key_values) {
      parameters.push_back(OdbcParameter::from_text(value));
    }

    return write_outcome(connection.execute_update_counted(*sql, parameters),
                         request.spec.name);
  } catch (const OdbcError& error) {
    return CellWriteReport{WriteOutcome::rejected,
                           std::string("Write failed: ") + error.what()};
  }
}

CellWriteReport write_row(replace::common::db::OdbcConnection& connection,
                          const RowWriteRequest& request) {
  using replace::common::db::OdbcError;

  if (request.set_columns.size() != request.new_values.size() ||
      request.set_columns.size() != request.loaded_values.size()) {
    return CellWriteReport{WriteOutcome::rejected,
                           "The row is inconsistent, so nothing was written."};
  }
  const std::optional<std::string> sql =
      update_statement(request.spec, request.set_columns, request.columns);
  if (!sql.has_value()) {
    return CellWriteReport{WriteOutcome::rejected,
                           "That row is not editable through the editor."};
  }
  if (const std::string refusal = key_refusal(request.spec, request.key_values, "rewrite");
      !refusal.empty()) {
    return CellWriteReport{WriteOutcome::rejected, refusal};
  }

  try {
    if (const std::optional<CellWriteReport> stale =
            probe_changed(connection, request.spec, request.set_columns,
                          request.loaded_values, request.key_values);
        stale.has_value()) {
      return *stale;
    }
    return write_outcome(
        connection.execute_update_counted(
            *sql, update_parameters(request.new_values, request.nulls, request.key_values)),
        request.spec.name);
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
  for (std::size_t index = 0; index < request.values.size(); ++index) {
    const bool is_null = index < request.nulls.size() && request.nulls[index];
    parameters.push_back(is_null ? OdbcParameter::from_null()
                                 : OdbcParameter::from_text(request.values[index]));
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

std::optional<std::string> delete_statement(const TableSpec& spec) {
  if (spec.key_columns.empty()) {
    return std::nullopt;
  }
  std::string sql = "DELETE FROM " + quote_identifier(spec.name) + " WHERE ";
  for (std::size_t index = 0; index < spec.key_columns.size(); ++index) {
    if (index != 0) {
      sql += " AND ";
    }
    sql += quote_identifier(spec.key_columns[index]) + " = ?";
  }
  return sql;
}

DeleteReport delete_row(replace::common::db::OdbcConnection& connection,
                        const DeleteRequest& request) {
  using replace::common::db::OdbcError;
  using replace::common::db::OdbcParameter;

  const std::optional<std::string> sql = delete_statement(request.spec);
  if (!sql.has_value()) {
    return DeleteReport{false, "That table cannot be deleted from through the editor."};
  }
  if (const std::string refusal = key_refusal(request.spec, request.key_values, "delete");
      !refusal.empty()) {
    return DeleteReport{false, refusal};
  }

  try {
    // The probe counts the matches first, so a key that addresses nothing or
    // several rows is reported instead of removing more than the operator saw.
    const std::string probe =
        probe_statement(request.spec, {request.spec.key_columns.front()},
                        request.key_values);
    std::size_t matches = 0;
    {
      std::unique_ptr<replace::common::db::OdbcStatement> cursor = connection.query(probe);
      while (cursor->next()) {
        ++matches;
        if (matches > 1) {
          break;
        }
      }
    }
    if (matches == 0) {
      return DeleteReport{false, "That row is gone: it was already deleted."};
    }
    if (matches > 1) {
      return DeleteReport{false,
                          "That key matches more than one row, so nothing was deleted."};
    }

    std::vector<OdbcParameter> parameters;
    parameters.reserve(request.key_values.size());
    for (const std::string& value : request.key_values) {
      parameters.push_back(OdbcParameter::from_text(value));
    }
    const std::int64_t affected = connection.execute_update_counted(*sql, parameters);
    if (affected == 0) {
      return DeleteReport{false, "Nothing was deleted: the row no longer matches."};
    }
    if (affected > 1) {
      return DeleteReport{false, "The key matched more than one row; the database reported " +
                                     std::to_string(affected) + " rows removed."};
    }
    return DeleteReport{true, "Deleted 1 row from " + request.spec.name + "."};
  } catch (const OdbcError& error) {
    return DeleteReport{false, std::string("Delete failed: ") + error.what()};
  }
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
