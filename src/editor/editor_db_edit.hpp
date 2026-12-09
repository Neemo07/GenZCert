#pragma once

#include "common/db/odbc.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace replace::editor {

/// Opens `connection` from a .NET-spelled connection string, mapping it to ODBC
/// keywords and using `configured_driver` when it is set, else the built-in
/// fallback driver list.
///
/// Only the connection is opened. `CertificationDatabase::open` also loads the
/// nine tables, which refuses a server whose tables are named `_Shard` and so on,
/// but the editor only needs to browse and to call the maintenance procedures.
///
/// Throws `replace::common::db::OdbcError` when no driver connects.
void open_browse_connection(replace::common::db::OdbcConnection& connection,
                            std::string_view net_connection_string,
                            std::string_view configured_driver);

/// Why a cell could not be written. Every value is a message the status bar can
/// show; none contains a credential.
enum class WriteOutcome : std::uint8_t {
  written,
  /// The row no longer matches the value the editor loaded, so somebody else
  /// changed it. Nothing was written.
  row_changed,
  rejected,
};

/// One table the editor may write, with the key that identifies a row.
///
/// The key is the table's primary key as the schema declares it. A table with a
/// composite key (FarmContent) needs every part, so a write cannot affect more
/// than one row by accident.
struct TableSpec final {
  std::string name;
  std::vector<std::string> key_columns;
};

/// Specification for `name`, or a spec with an empty key when the table is not
/// one the editor knows. An unknown table is read-only by construction: with no
/// key a write statement cannot be built.
[[nodiscard]] TableSpec table_spec(std::string_view name);

/// True when the row form must lock `column`: it is a key of `spec` and the form is
/// editing an existing row.
///
/// An update never names a key, because changing one is a delete plus an insert. An
/// insert may name it or leave it empty: every single-column key in the shipped
/// schema is an `IDENTITY` integer, so a box left empty takes the next identity
/// value, and the composite `FarmContent` key has no identity to fall back on. The
/// window's paint, hit test, key handler, and focus choice all ask this one
/// predicate, so they cannot disagree.
[[nodiscard]] bool row_form_locked_column(const TableSpec& spec,
                                          const std::vector<std::string>& columns,
                                          std::size_t column, bool insert);

/// `UPDATE [table] SET [column] = ? WHERE [key1] = ? AND ...`.
///
/// Every value is a positional parameter, so no cell text is ever spliced into
/// SQL. The statement is only built when the table has a key and the column is
/// one of `columns`; otherwise `std::nullopt` is returned and the caller reports
/// that the cell is not writable instead of running a statement that touches
/// every row.
[[nodiscard]] std::optional<std::string> update_statement(
    const TableSpec& spec, std::string_view column,
    const std::vector<std::string>& columns);

/// The same statement for several columns at once:
/// `UPDATE [table] SET [c1] = ?, [c2] = ? WHERE [key1] = ?`. The row form saves
/// every column it edits in one statement, so a half-applied row is impossible.
/// Any key column, an unknown column, or an empty set returns `std::nullopt`.
[[nodiscard]] std::optional<std::string> update_statement(
    const TableSpec& spec, const std::vector<std::string>& set_columns,
    const std::vector<std::string>& columns);

/// True when `text` is SQL `NULL` as the grid spells it. The grid shows NULL in
/// words so an empty string and a missing value stay distinguishable.
[[nodiscard]] bool is_null_text(std::string_view text);

/// Result of one cell write: a code plus a message for the status bar. The
/// message never contains a credential, and the values are the caller's own.
struct CellWriteReport final {
  WriteOutcome outcome = WriteOutcome::rejected;
  std::string message;
};

/// One request to change a single cell.
struct CellWriteRequest final {
  TableSpec spec;
  std::vector<std::string> columns;
  /// Values of the row as the grid loaded them; `loaded_value` is the old cell.
  std::vector<std::string> row;
  std::size_t column_index = 0;
  std::string loaded_value;
  std::string new_value;
  /// Right-hand sides of the key equality, in `spec.key_columns` order.
  std::vector<std::string> key_values;
};

/// Writes one cell through `connection`.
///
/// The observable value is re-read first and compared with `loaded_value`, so a
/// row changed by somebody else in the meantime is reported instead of silently
/// overwritten. The update itself is parameterised; nothing from the grid is ever
/// spliced into SQL. A driver that does not report a row count is trusted once the
/// comparison passed, because refusing every write would make the editor useless
/// on that driver.
[[nodiscard]] CellWriteReport write_cell(replace::common::db::OdbcConnection& connection,
                                        const CellWriteRequest& request);

/// `INSERT INTO [table] ([c1], [c2]) VALUES (?, ?)` naming exactly `columns`.
///
/// Only the columns the operator filled in are named, so a column left empty is
/// not written at all and its identity or default value applies. Every value is a
/// positional parameter. `std::nullopt` when the table is unknown to the editor
/// (it has no key, so it cannot be addressed) or there is nothing to insert.
[[nodiscard]] std::optional<std::string> insert_statement(
    const TableSpec& spec, const std::vector<std::string>& columns);

/// One request to add a row. `columns` and `values` are parallel and in grid
/// order; a column left out is one the operator left empty. `nulls` is parallel
/// too and may be shorter or empty: an entry that is true binds SQL NULL instead
/// of the text, which is what the row form's NULL tick asks for.
struct InsertRequest final {
  TableSpec spec;
  std::vector<std::string> columns;
  std::vector<std::string> values;
  std::vector<bool> nulls;
};

/// Result of one insert: a flag plus a message for the status bar. The message
/// never contains a credential.
struct InsertReport final {
  bool ok = false;
  std::string message;
};

/// Inserts one row through `connection`. Values are bound, never spliced, and a
/// duplicate key or a constraint violation is reported rather than thrown.
[[nodiscard]] InsertReport insert_row(replace::common::db::OdbcConnection& connection,
                                      const InsertRequest& request);

/// `DELETE FROM [table] WHERE [key1] = ? AND ...`.
///
/// `std::nullopt` when the table has no key the editor knows: without one a
/// delete would remove every row. The key values are positional parameters.
[[nodiscard]] std::optional<std::string> delete_statement(const TableSpec& spec);

/// One request to remove a row, identified by its key values in
/// `spec.key_columns` order.
struct DeleteRequest final {
  TableSpec spec;
  std::vector<std::string> key_values;
};

/// Result of one delete: a flag plus a message for the status bar.
struct DeleteReport final {
  bool ok = false;
  std::string message;
};

/// Deletes one row through `connection`.
///
/// The row is looked up first, so a key that matches nothing or matches more
/// than one row is reported and nothing is removed. A key that is NULL or not a
/// number is refused before the probe is built, the same rule cell writes use.
[[nodiscard]] DeleteReport delete_row(replace::common::db::OdbcConnection& connection,
                                      const DeleteRequest& request);

/// One request to change several cells of one row at once. `set_columns`,
/// `new_values`, and `nulls` are parallel; `loaded_values` is the same length and
/// holds what the grid read, in the same order. A true entry in `nulls` binds SQL
/// NULL for that column instead of the text.
struct RowWriteRequest final {
  TableSpec spec;
  std::vector<std::string> columns;
  std::vector<std::string> set_columns;
  std::vector<std::string> loaded_values;
  std::vector<std::string> new_values;
  std::vector<bool> nulls;
  /// Right-hand sides of the key equality, in `spec.key_columns` order.
  std::vector<std::string> key_values;
};

/// Writes one row's cells in a single statement, so a row cannot be half applied.
///
/// The set columns are re-read first and compared with `loaded_values`, exactly
/// as `write_cell` does, so a row somebody else changed is reported instead of
/// silently overwritten.
[[nodiscard]] CellWriteReport write_row(replace::common::db::OdbcConnection& connection,
                                        const RowWriteRequest& request);

/// The maintenance procedures the certification schema exposes. Each one is a
/// thin wrapper over an `UPDATE`, so they are the supported way to change the
/// agent count and a shard's limits and name without rewriting rows by hand.
enum class MaintenanceAction : std::uint8_t {
  agent_count,
  shard_max_user,
  shard_name,
};

/// The `EXEC` statement for `action`, using the ODBC call escape so the driver
/// sends the values as procedure parameters instead of text spliced into a
/// batch. Exposed so a test can pin the procedure names without a database.
[[nodiscard]] std::string maintenance_statement(MaintenanceAction action);

/// The procedure name for `action` (`_UpdateAgentCount` and so on). Exposed so the
/// status bar can name the operation that failed, which the driver message alone
/// does not say.
[[nodiscard]] std::string maintenance_action_name(MaintenanceAction action);

/// One request to run a maintenance procedure. Only the fields the action needs
/// are read; the ranges are validated before the server is asked.
struct MaintenanceRequest final {
  MaintenanceAction action = MaintenanceAction::agent_count;
  int agent_count = 1;
  int shard_id = 0;
  int max_user = 0;
  std::string shard_name;
};

/// Result of one maintenance call: a flag plus a message for the status bar.
struct MaintenanceReport final {
  bool ok = false;
  std::string message;
};

/// Runs one maintenance procedure over `connection`. Out-of-range values are
/// rejected here so the server never sees them, and a procedure error is
/// reported rather than thrown.
[[nodiscard]] MaintenanceReport run_maintenance(
    replace::common::db::OdbcConnection& connection, const MaintenanceRequest& request);

}  // namespace replace::editor
