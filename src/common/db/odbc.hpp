#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace replace::common::db {

/// ODBC failure carrying the driver diagnostics (`SQLGetDiagRec`). The message
/// never includes the connection string, which may hold a password.
class OdbcError final : public std::runtime_error {
 public:
  OdbcError(std::string message, std::string diagnostics);

  [[nodiscard]] const std::string& diagnostics() const noexcept { return diagnostics_; }

 private:
  std::string diagnostics_;
};

/// One bound parameter for `OdbcConnection::execute_update`. The original used
/// `SqlParameter` with a name; ODBC binds by position, so the caller must pass
/// them in the order the `?` markers appear.
struct OdbcParameter final {
  enum class Kind : std::uint8_t { text, small_int, null_value };

  Kind kind = Kind::text;
  std::string text;
  std::int16_t small_int = 0;

  [[nodiscard]] static OdbcParameter from_text(std::string value);
  [[nodiscard]] static OdbcParameter from_int16(std::int16_t value);
  /// Binds SQL `NULL`. Needed by the configuration editor, where clearing a
  /// nullable cell must not store the four characters `NULL`.
  [[nodiscard]] static OdbcParameter from_null();
};

class OdbcConnection;

/// Forward-only row cursor. Columns are 0-based, unlike the raw ODBC API.
///
/// `next()` fetches the whole row through `SQLGetData`, so accessors are pure
/// lookups and can be called in any order or repeatedly. SQL `NULL` is reported
/// by `is_null`; the typed accessors throw instead of inventing a value, which
/// keeps the caller's "NULL leaves the field at its default" rule explicit.
class OdbcStatement final {
 public:
  /// An unattached statement: `next()` returns false. `OdbcConnection::query`
  /// attaches one, so `make_unique` can build it without a raw `new`.
  OdbcStatement() = default;
  OdbcStatement(const OdbcStatement&) = delete;
  OdbcStatement& operator=(const OdbcStatement&) = delete;
  OdbcStatement(OdbcStatement&&) noexcept;
  OdbcStatement& operator=(OdbcStatement&&) noexcept;
  ~OdbcStatement();

  /// Advances to the next row. Returns false once the result set is exhausted.
  bool next();

  [[nodiscard]] bool is_null(std::size_t column) const;
  [[nodiscard]] std::string_view text(std::size_t column) const;

  /// Column name as the driver reports it, and how many columns the current
  /// result set carries. Used by the configuration editor's table view.
  [[nodiscard]] std::size_t column_count() const noexcept { return columns_.size(); }
  [[nodiscard]] std::string_view column_name(std::size_t column) const;

  [[nodiscard]] std::int16_t int16(std::size_t column) const;
  [[nodiscard]] std::int32_t int32(std::size_t column) const;
  [[nodiscard]] std::uint8_t uint8(std::size_t column) const;
  [[nodiscard]] std::uint16_t uint16(std::size_t column) const;
  [[nodiscard]] std::uint32_t uint32(std::size_t column) const;

 private:
  friend class OdbcConnection;

  struct Column {
    std::string name;
    std::string value;
    bool is_null = false;
  };

  [[nodiscard]] const Column& checked(std::size_t column) const;
  void attach(void* handle, void* connection_handle);
  /// Describes the current result set. False when that result carries no
  /// columns (a row-count or update result), which `next()` skips.
  [[nodiscard]] bool describe_columns();
  /// `SQLMoreResults` until a result set with columns appears. False once the
  /// batch is exhausted.
  [[nodiscard]] bool advance_result_set();
  void fetch_row();
  void release() noexcept;

  void* handle_ = nullptr;
  void* connection_handle_ = nullptr;
  std::vector<Column> columns_;
  /// True when the current result set carries columns, so `next()` stops at its
  /// last row instead of walking on (the `SqlDataReader` boundary).
  bool current_has_columns_ = false;
};

/// RAII environment + connection pair. One instance per logical database, as in
/// the original (`SqlDatabase` held one `SqlConnection`).
class OdbcConnection final {
 public:
  OdbcConnection();
  OdbcConnection(const OdbcConnection&) = delete;
  OdbcConnection& operator=(const OdbcConnection&) = delete;
  OdbcConnection(OdbcConnection&&) noexcept;
  OdbcConnection& operator=(OdbcConnection&&) noexcept;
  ~OdbcConnection();

  /// Connects with an already-rendered ODBC connection string. Throws
  /// `OdbcError` with the driver diagnostics on failure.
  void open(std::string_view odbc_connection_string);

  /// Connects, trying `odbc_connection_string` with each driver in `drivers`
  /// until one succeeds. The last failure is reported when all fail. Used for
  /// the fallback list of PRD FR-3.
  void open(std::string_view odbc_connection_string,
            const std::vector<std::string>& drivers);

  void close() noexcept;
  [[nodiscard]] bool is_open() const noexcept { return connection_ != nullptr; }

  /// Runs a statement that returns no rows. Throws `OdbcError` on failure.
  void execute(std::string_view sql);

  /// Runs a parameterised statement. Values are bound, never interpolated.
  /// Throws `OdbcError` on failure.
  void execute_update(std::string_view sql, std::span<const OdbcParameter> parameters);

  /// `execute_update` that also reports how many rows the statement touched, so a
  /// caller can tell "the row I meant" from "nothing, or more than one". Throws
  /// `OdbcError` on failure.
  [[nodiscard]] std::int64_t execute_update_counted(
      std::string_view sql, std::span<const OdbcParameter> parameters);

  /// Runs a query and returns a cursor over its rows.
  [[nodiscard]] std::unique_ptr<OdbcStatement> query(std::string_view sql);

  /// `SQLGetDiagRec` output for the most recent failure on this connection.
  [[nodiscard]] std::string diagnostics() const;

  /// Caps how long the driver waits for the server on the next `open`. Zero
  /// keeps the driver default, which is the server's behaviour.
  void set_login_timeout(std::uint32_t seconds) noexcept { login_timeout_seconds_ = seconds; }

  /// Driver names tried in order when the configuration names none.
  [[nodiscard]] static std::vector<std::string> default_drivers();

 private:
  void allocate();
  void release() noexcept;

  void* environment_ = nullptr;
  void* connection_ = nullptr;
  std::uint32_t login_timeout_seconds_ = 0;
};

}  // namespace replace::common::db
