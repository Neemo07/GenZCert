#include "common/db/odbc.hpp"

#include "common/log.hpp"

// ODBC headers use the Windows base types (INT64, UINT64) without including
// windows.h themselves, so the base header must come first. Lean-and-mean keeps
// the socket and GDI cruft out of this translation unit.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <sqlext.h>

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace replace::common::db {
namespace {

Logger& db_logger() { return Logger::get("OdbcConnection"); }

[[nodiscard]] std::string read_diagnostics(void* handle, std::int16_t handle_type) {
  std::string text;
  SQLSMALLINT record = 1;
  while (true) {
    SQLCHAR state[6]{};
    SQLINTEGER native_error = 0;
    SQLCHAR message[1024]{};
    SQLSMALLINT message_length = 0;

    const SQLRETURN result =
        SQLGetDiagRecA(handle_type, static_cast<SQLHANDLE>(handle), record, state,
                       &native_error, message, static_cast<SQLSMALLINT>(sizeof(message)),
                       &message_length);
    if (result != SQL_SUCCESS && result != SQL_SUCCESS_WITH_INFO) {
      break;
    }

    if (!text.empty()) {
      text.append("; ");
    }
    text.append("SQLSTATE ");
    text.append(reinterpret_cast<const char*>(state));
    text.append(": ");
    text.append(reinterpret_cast<const char*>(message),
                static_cast<std::size_t>(message_length));
    ++record;
  }
  return text;
}

[[noreturn]] void throw_statement_error(void* handle, std::string_view action) {
  throw OdbcError(std::string(action), read_diagnostics(handle, SQL_HANDLE_STMT));
}

[[nodiscard]] bool is_failure(SQLRETURN result) {
  return result == SQL_ERROR || result == SQL_INVALID_HANDLE;
}

/// Parses a decimal integer the way a `SQL_C_CHAR` conversion produces it:
/// optional surrounding blanks and sign, nothing else.
template <typename T>
[[nodiscard]] T parse_integer(std::string_view text, std::size_t column) {
  while (!text.empty() && text.front() == ' ') {
    text.remove_prefix(1);
  }
  while (!text.empty() && text.back() == ' ') {
    text.remove_suffix(1);
  }

  T value{};
  const char* const first = text.data();
  const char* const last = text.data() + text.size();
  const auto result = std::from_chars(first, last, value);
  if (result.ec != std::errc{} || result.ptr != last) {
    throw OdbcError("column " + std::to_string(column) + " is not an integer: '" +
                        std::string(text) + "'",
                    {});
  }
  return value;
}

}  // namespace

OdbcError::OdbcError(std::string message, std::string diagnostics)
    : std::runtime_error(diagnostics.empty() ? message : message + " (" + diagnostics + ")"),
      diagnostics_(std::move(diagnostics)) {}

OdbcParameter OdbcParameter::from_text(std::string value) {
  OdbcParameter parameter;
  parameter.kind = Kind::text;
  parameter.text = std::move(value);
  return parameter;
}

OdbcParameter OdbcParameter::from_int16(std::int16_t value) {
  OdbcParameter parameter;
  parameter.kind = Kind::small_int;
  parameter.small_int = value;
  return parameter;
}

OdbcParameter OdbcParameter::from_null() {
  OdbcParameter parameter;
  parameter.kind = Kind::null_value;
  return parameter;
}

// ---------------------------------------------------------------- statement

void OdbcStatement::attach(void* handle, void* connection_handle) {
  handle_ = handle;
  connection_handle_ = connection_handle;
  // A statement whose first result has no columns is fine: `next()` walks on to
  // the next result set.
  current_has_columns_ = describe_columns();
}

bool OdbcStatement::describe_columns() {
  SQLSMALLINT count = 0;
  if (is_failure(SQLNumResultCols(static_cast<SQLHSTMT>(handle_), &count))) {
    const std::string diagnostics = read_diagnostics(handle_, SQL_HANDLE_STMT);
    release();
    throw OdbcError("SQLNumResultCols failed", diagnostics);
  }

  columns_.clear();
  columns_.resize(static_cast<std::size_t>(count));
  for (std::size_t index = 0; index < columns_.size(); ++index) {
    SQLCHAR name[256]{};
    SQLSMALLINT name_length = 0;
    SQLSMALLINT data_type = 0;
    // The column default size, scale and nullability are unused, and the two
    // Windows ODBC header generations disagree on the size parameter's type
    // (`SQLULEN*` in the SDK, `SQLUINTEGER*` in MinGW). ODBC allows all three to
    // be null pointers, which sidesteps the conflict entirely.
    if (is_failure(SQLDescribeColA(static_cast<SQLHSTMT>(handle_),
                                   static_cast<SQLUSMALLINT>(index + 1), name,
                                   static_cast<SQLSMALLINT>(sizeof(name)), &name_length,
                                   &data_type, nullptr, nullptr, nullptr))) {
      const std::string diagnostics = read_diagnostics(handle_, SQL_HANDLE_STMT);
      release();
      throw OdbcError("SQLDescribeCol failed", diagnostics);
    }
    columns_[index].name.assign(reinterpret_cast<const char*>(name),
                                static_cast<std::size_t>(name_length));
  }
  return count > 0;
}

bool OdbcStatement::advance_result_set() {
  if (handle_ == nullptr) {
    return false;
  }
  while (true) {
    const SQLRETURN result = SQLMoreResults(static_cast<SQLHSTMT>(handle_));
    if (result == SQL_NO_DATA) {
      return false;
    }
    if (is_failure(result)) {
      throw_statement_error(handle_, "SQLMoreResults failed");
    }
    current_has_columns_ = describe_columns();
    if (current_has_columns_) {
      return true;
    }
  }
}

OdbcStatement::OdbcStatement(OdbcStatement&& other) noexcept
    : handle_(std::exchange(other.handle_, nullptr)),
      connection_handle_(other.connection_handle_),
      columns_(std::move(other.columns_)),
      current_has_columns_(other.current_has_columns_) {}

OdbcStatement& OdbcStatement::operator=(OdbcStatement&& other) noexcept {
  if (this != &other) {
    release();
    handle_ = std::exchange(other.handle_, nullptr);
    connection_handle_ = other.connection_handle_;
    columns_ = std::move(other.columns_);
    current_has_columns_ = other.current_has_columns_;
  }
  return *this;
}

OdbcStatement::~OdbcStatement() { release(); }

void OdbcStatement::release() noexcept {
  if (handle_ != nullptr) {
    SQLFreeHandle(SQL_HANDLE_STMT, static_cast<SQLHSTMT>(handle_));
    handle_ = nullptr;
  }
}

bool OdbcStatement::next() {
  if (handle_ == nullptr) {
    return false;
  }
  while (true) {
    const SQLRETURN result = SQLFetch(static_cast<SQLHSTMT>(handle_));
    if (result != SQL_NO_DATA) {
      if (is_failure(result)) {
        throw_statement_error(handle_, "SQLFetch failed");
      }
      fetch_row();
      return true;
    }
    // A batch such as `DECLARE ...; EXEC ...; SELECT ...` yields row-count
    // results without columns; only a columned result set is a DataReader
    // result set. Stop at the end of that set, even when it has no rows, so an
    // empty `SELECT` reports "no row" exactly as the original reader did.
    if (current_has_columns_ || !advance_result_set()) {
      return false;
    }
  }
}

void OdbcStatement::fetch_row() {
  for (std::size_t index = 0; index < columns_.size(); ++index) {
    Column& column = columns_[index];
    column.value.clear();
    column.is_null = false;

    // Every certification column is an integer or a varchar, so asking ODBC for
    // character data is exact and driver-independent. Chunked reads cover
    // varchar(256); a single read would silently truncate.
    while (true) {
      char buffer[512];
      SQLLEN indicator = 0;
      const SQLRETURN result =
          SQLGetData(static_cast<SQLHSTMT>(handle_), static_cast<SQLUSMALLINT>(index + 1),
                     SQL_C_CHAR, buffer, static_cast<SQLLEN>(sizeof(buffer)), &indicator);
      if (result == SQL_NO_DATA) {
        break;
      }
      if (is_failure(result)) {
        throw_statement_error(handle_, "SQLGetData failed");
      }
      if (indicator == SQL_NULL_DATA) {
        column.is_null = true;
        break;
      }

      // Chunked-read contract: SQL_SUCCESS_WITH_INFO means the buffer filled and
      // more data remains, with `indicator` giving the bytes still unread
      // (SQL_NO_TOTAL when the driver will not say), so the value is accumulated
      // chunk by chunk until a plain SQL_SUCCESS ends the column.
      const std::size_t available = static_cast<std::size_t>(sizeof(buffer) - 1);
      std::size_t produced = 0;
      if (indicator == SQL_NO_TOTAL) {
        // Length unknown: the driver only guarantees a NUL-terminated chunk.
        produced = std::string_view(buffer).size();
      } else if (indicator >= 0) {
        const auto remaining = static_cast<std::size_t>(indicator);
        produced = remaining < available ? remaining : available;
      }
      column.value.append(buffer, produced);

      if (result == SQL_SUCCESS) {
        break;  // No truncation: the whole value is in.
      }
    }
  }
}

const OdbcStatement::Column& OdbcStatement::checked(std::size_t column) const {
  if (column >= columns_.size()) {
    throw OdbcError("column " + std::to_string(column) + " is out of range (" +
                        std::to_string(columns_.size()) + " columns)",
                    {});
  }
  return columns_[column];
}

bool OdbcStatement::is_null(std::size_t column) const { return checked(column).is_null; }

std::string_view OdbcStatement::text(std::size_t column) const {
  const Column& value = checked(column);
  if (value.is_null) {
    throw OdbcError("column " + std::to_string(column) + " (" + value.name + ") is NULL", {});
  }
  return value.value;
}

std::string_view OdbcStatement::column_name(std::size_t column) const {
  return checked(column).name;
}

std::int16_t OdbcStatement::int16(std::size_t column) const {
  return parse_integer<std::int16_t>(text(column), column);
}

std::int32_t OdbcStatement::int32(std::size_t column) const {
  return parse_integer<std::int32_t>(text(column), column);
}

std::uint8_t OdbcStatement::uint8(std::size_t column) const {
  return parse_integer<std::uint8_t>(text(column), column);
}

std::uint16_t OdbcStatement::uint16(std::size_t column) const {
  return parse_integer<std::uint16_t>(text(column), column);
}

std::uint32_t OdbcStatement::uint32(std::size_t column) const {
  return parse_integer<std::uint32_t>(text(column), column);
}

// --------------------------------------------------------------- connection

OdbcConnection::OdbcConnection() = default;

OdbcConnection::OdbcConnection(OdbcConnection&& other) noexcept
    : environment_(std::exchange(other.environment_, nullptr)),
      connection_(std::exchange(other.connection_, nullptr)) {}

OdbcConnection& OdbcConnection::operator=(OdbcConnection&& other) noexcept {
  if (this != &other) {
    release();
    environment_ = std::exchange(other.environment_, nullptr);
    connection_ = std::exchange(other.connection_, nullptr);
  }
  return *this;
}

OdbcConnection::~OdbcConnection() { release(); }

void OdbcConnection::allocate() {
  if (environment_ == nullptr) {
    SQLHENV environment = SQL_NULL_HENV;
    if (is_failure(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &environment))) {
      throw OdbcError("SQLAllocHandle(SQL_HANDLE_ENV) failed", {});
    }
    environment_ = environment;

    // ODBC 3 semantics; without this a driver defaults to 2.x and rejects the
    // handles used here.
    const SQLRETURN version =
        SQLSetEnvAttr(environment, SQL_ATTR_ODBC_VERSION,
                      reinterpret_cast<SQLPOINTER>(static_cast<std::uintptr_t>(SQL_OV_ODBC3)), 0);
    if (is_failure(version)) {
      const std::string diagnostics = read_diagnostics(environment, SQL_HANDLE_ENV);
      release();
      throw OdbcError("SQLSetEnvAttr(SQL_ATTR_ODBC_VERSION) failed", diagnostics);
    }
  }

  if (connection_ == nullptr) {
    SQLHDBC connection = SQL_NULL_HDBC;
    if (is_failure(SQLAllocHandle(SQL_HANDLE_DBC, static_cast<SQLHENV>(environment_), &connection))) {
      const std::string diagnostics = read_diagnostics(environment_, SQL_HANDLE_ENV);
      release();
      throw OdbcError("SQLAllocHandle(SQL_HANDLE_DBC) failed", diagnostics);
    }
    connection_ = connection;

    if (login_timeout_seconds_ != 0) {
      // Set before SQLDriverConnect: the driver reads the value while it
      // negotiates the login, so after the call it would have no effect.
      const SQLRETURN timeout = SQLSetConnectAttr(
          connection, SQL_ATTR_LOGIN_TIMEOUT,
          reinterpret_cast<SQLPOINTER>(static_cast<std::uintptr_t>(login_timeout_seconds_)), 0);
      if (is_failure(timeout)) {
        const std::string diagnostics = read_diagnostics(connection, SQL_HANDLE_DBC);
        release();
        throw OdbcError("SQLSetConnectAttr(SQL_ATTR_LOGIN_TIMEOUT) failed", diagnostics);
      }
    }
  }
}

void OdbcConnection::release() noexcept {
  if (connection_ != nullptr) {
    SQLDisconnect(static_cast<SQLHDBC>(connection_));
    SQLFreeHandle(SQL_HANDLE_DBC, static_cast<SQLHDBC>(connection_));
    connection_ = nullptr;
  }
  if (environment_ != nullptr) {
    SQLFreeHandle(SQL_HANDLE_ENV, static_cast<SQLHENV>(environment_));
    environment_ = nullptr;
  }
}

void OdbcConnection::open(std::string_view odbc_connection_string) {
  allocate();

  SQLCHAR output[1024]{};
  SQLSMALLINT output_length = 0;
  const std::string text(odbc_connection_string);
  const SQLRETURN result =
      SQLDriverConnectA(static_cast<SQLHDBC>(connection_), nullptr,
                        reinterpret_cast<SQLCHAR*>(const_cast<char*>(text.c_str())),
                        static_cast<SQLSMALLINT>(text.size()), output,
                        static_cast<SQLSMALLINT>(sizeof(output)), &output_length,
                        SQL_DRIVER_NOPROMPT);
  if (is_failure(result)) {
    // Read the diagnostics before the handles go: `release` frees the connection
    // handle the driver reported on, and a failed open must leave nothing behind
    // for a caller that never retries this connection.
    const std::string diagnostics = read_diagnostics(connection_, SQL_HANDLE_DBC);
    release();
    throw OdbcError("SQLDriverConnect failed", diagnostics);
  }
  db_logger().info("database connection established");
}

void OdbcConnection::open(std::string_view odbc_connection_string,
                          const std::vector<std::string>& drivers) {
  if (drivers.empty()) {
    open(odbc_connection_string);
    return;
  }

  std::string last_diagnostics;
  std::string last_driver;
  for (const std::string& driver : drivers) {
    std::string text(odbc_connection_string);
    if (!driver.empty()) {
      if (!text.empty()) {
        text.insert(0, ";");
      }
      text.insert(0, "DRIVER={" + driver + "}");
    }

    try {
      open(text);
      return;
    } catch (const OdbcError& error) {
      // Retry with the next candidate driver; report the last failure only.
      last_diagnostics = error.diagnostics();
      last_driver = driver;
    }

    // A rejected driver leaves the handle unusable for a second attempt.
    release();
  }

  throw OdbcError("no ODBC driver accepted the connection string (last tried '" + last_driver + "')",
                  last_diagnostics);
}

void OdbcConnection::close() noexcept { release(); }

void OdbcConnection::execute(std::string_view sql) {
  SQLHSTMT statement = SQL_NULL_HSTMT;
  if (is_failure(SQLAllocHandle(SQL_HANDLE_STMT, static_cast<SQLHDBC>(connection_), &statement))) {
    const std::string diagnostics = read_diagnostics(connection_, SQL_HANDLE_DBC);
    throw OdbcError("SQLAllocHandle(SQL_HANDLE_STMT) failed", diagnostics);
  }

  const std::string text(sql);
  const SQLRETURN result =
      SQLExecDirectA(statement, reinterpret_cast<SQLCHAR*>(const_cast<char*>(text.c_str())),
                     static_cast<SQLINTEGER>(text.size()));
  if (result == SQL_NO_DATA) {
    SQLFreeHandle(SQL_HANDLE_STMT, statement);
    return;
  }
  if (is_failure(result)) {
    const std::string diagnostics = read_diagnostics(statement, SQL_HANDLE_STMT);
    SQLFreeHandle(SQL_HANDLE_STMT, statement);
    throw OdbcError("SQLExecDirect failed", diagnostics);
  }
  SQLFreeHandle(SQL_HANDLE_STMT, statement);
}

void OdbcConnection::execute_update(std::string_view sql,
                                    std::span<const OdbcParameter> parameters) {
  static_cast<void>(execute_update_counted(sql, parameters));
}

std::int64_t OdbcConnection::execute_update_counted(
    std::string_view sql, std::span<const OdbcParameter> parameters) {
  SQLHSTMT statement = SQL_NULL_HSTMT;
  if (is_failure(SQLAllocHandle(SQL_HANDLE_STMT, static_cast<SQLHDBC>(connection_), &statement))) {
    const std::string diagnostics = read_diagnostics(connection_, SQL_HANDLE_DBC);
    throw OdbcError("SQLAllocHandle(SQL_HANDLE_STMT) failed", diagnostics);
  }

  SQLRETURN result = SQL_SUCCESS;
  // One indicator per parameter, declared for the whole call: the driver reads it
  // during `SQLExecDirect`, so it must outlive the bind loop.
  std::vector<SQLLEN> null_indicators(parameters.size(), 0);
  for (std::size_t index = 0; index < parameters.size() && !is_failure(result); ++index) {
    const OdbcParameter& parameter = parameters[index];
    const auto position = static_cast<SQLUSMALLINT>(index + 1);

    if (parameter.kind == OdbcParameter::Kind::text) {
      // SQL_VARCHAR with an explicit length: the driver must not guess from the
      // buffer, because the string is not NUL-terminated at a known offset.
      result = SQLBindParameter(
          statement, position, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
          static_cast<SQLULEN>(parameter.text.size()), 0,
          const_cast<char*>(parameter.text.data()),
          static_cast<SQLLEN>(parameter.text.size()),
          nullptr);
    } else if (parameter.kind == OdbcParameter::Kind::null_value) {
      // A null indicator of SQL_NULL_DATA is what makes the driver send NULL
      // instead of an empty string.
      null_indicators[index] = SQL_NULL_DATA;
      result = SQLBindParameter(statement, position, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR, 1,
                                0, nullptr, 0, &null_indicators[index]);
    } else {
      result = SQLBindParameter(statement, position, SQL_PARAM_INPUT, SQL_C_SSHORT, SQL_SMALLINT,
                                0, 0, const_cast<std::int16_t*>(&parameter.small_int), 0, nullptr);
    }
  }

  if (!is_failure(result)) {
    const std::string text(sql);
    result = SQLExecDirectA(statement, reinterpret_cast<SQLCHAR*>(const_cast<char*>(text.c_str())),
                            static_cast<SQLINTEGER>(text.size()));
  }

  if (is_failure(result)) {
    const std::string diagnostics = read_diagnostics(statement, SQL_HANDLE_STMT);
    SQLFreeHandle(SQL_HANDLE_STMT, statement);
    throw OdbcError("parameterised SQLExecDirect failed", diagnostics);
  }

  // `SQLRowCount` is how the caller learns whether the `WHERE` clause matched the
  // row it loaded. A driver that does not report it leaves the count at -1, which
  // the caller must treat as unknown rather than as zero rows.
  SQLLEN affected = -1;
  if (is_failure(SQLRowCount(statement, &affected))) {
    affected = -1;
  }

  SQLFreeHandle(SQL_HANDLE_STMT, statement);
  return static_cast<std::int64_t>(affected);
}

std::unique_ptr<OdbcStatement> OdbcConnection::query(std::string_view sql) {
  SQLHSTMT statement = SQL_NULL_HSTMT;
  if (is_failure(SQLAllocHandle(SQL_HANDLE_STMT, static_cast<SQLHDBC>(connection_), &statement))) {
    const std::string diagnostics = read_diagnostics(connection_, SQL_HANDLE_DBC);
    throw OdbcError("SQLAllocHandle(SQL_HANDLE_STMT) failed", diagnostics);
  }

  const std::string text(sql);
  const SQLRETURN result =
      SQLExecDirectA(statement, reinterpret_cast<SQLCHAR*>(const_cast<char*>(text.c_str())),
                     static_cast<SQLINTEGER>(text.size()));
  if (is_failure(result)) {
    const std::string diagnostics = read_diagnostics(statement, SQL_HANDLE_STMT);
    SQLFreeHandle(SQL_HANDLE_STMT, statement);
    throw OdbcError("SQLExecDirect failed for a query", diagnostics);
  }

  auto cursor = std::make_unique<OdbcStatement>();
  cursor->attach(statement, connection_);
  return cursor;
}

std::string OdbcConnection::diagnostics() const {
  if (connection_ != nullptr) {
    return read_diagnostics(connection_, SQL_HANDLE_DBC);
  }
  if (environment_ != nullptr) {
    return read_diagnostics(environment_, SQL_HANDLE_ENV);
  }
  return {};
}

std::vector<std::string> OdbcConnection::default_drivers() {
  return {
      "ODBC Driver 18 for SQL Server",
      "ODBC Driver 17 for SQL Server",
      "ODBC Driver 11 for SQL Server",
      "SQL Server",
  };
}

}  // namespace replace::common::db
