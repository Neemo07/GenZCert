#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace replace::common::db {

/// One keyword/value pair of an ODBC connection string, already normalised to
/// the ODBC spelling. Values are stored unquoted; `to_odbc_string` adds braces
/// only when a value needs them.
struct ConnectionStringEntry {
  std::string key;
  std::string value;
};

/// Result of translating a .NET `SqlClient` connection string (PRD FR-1).
struct ConnectionStringMapping {
  /// Mapped pairs in input order; a repeated key keeps its first position and
  /// takes its last value, which is what `SqlConnectionStringBuilder` does.
  std::vector<ConnectionStringEntry> entries;

  /// Driver named by a `Driver` key in the input, if any. Empty otherwise.
  std::string driver;

  /// Human-readable notes for keys that were dropped. Never contains a value,
  /// because a dropped key may be a credential under a misspelled name.
  std::vector<std::string> warnings;
};

/// Translates a .NET connection string into ODBC keyword/value pairs:
/// `Data Source`->`SERVER`, `Initial Catalog`->`DATABASE`, `User ID`->`UID`,
/// `Password`->`PWD`, `Integrated Security`/`Trusted_Connection`->
/// `Trusted_Connection`, plus `Encrypt`, `TrustServerCertificate`,
/// `Application Name`, `Workstation ID` and `Driver`. Unknown keys are dropped
/// with a warning. `Encrypt=No` is appended when the input names no encryption,
/// matching the `SqlClient` default against legacy servers.
///
/// Keys are case-insensitive and ignore spaces and underscores, so `Trusted
/// Connection` and `trusted_connection` are the same key.
[[nodiscard]] ConnectionStringMapping map_connection_string(
    std::string_view net_connection_string);

/// Renders pairs as an ODBC connection string. `driver` is emitted first as
/// `DRIVER={...}`; an empty `driver` omits the clause, leaving the caller free
/// to try the fallback list.
[[nodiscard]] std::string to_odbc_string(const std::vector<ConnectionStringEntry>& entries,
                                         std::string_view driver);

/// Replaces every password value with `***`, keeping the rest of the text
/// byte-for-byte so a redacted string is still recognisable. Used for
/// diagnostics; a full connection string is never logged.
[[nodiscard]] std::string redact_connection_string(std::string_view connection_string);

}  // namespace replace::common::db
