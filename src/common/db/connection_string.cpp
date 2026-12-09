#include "common/db/connection_string.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace replace::common::db {
namespace {

/// Splits an ADO.NET connection string into raw key/value pairs.
///
/// .NET accepts `key=value;key=value`, trailing or repeated semicolons, and
/// values wrapped in single quotes, double quotes or `{}` (with `}}` escaping a
/// literal brace). A value may itself contain the separator when quoted, which
/// is the case this must not get wrong.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> split_pairs(std::string_view text) {
  std::vector<std::pair<std::string, std::string>> pairs;
  std::size_t index = 0;

  const auto skip_blanks = [&text](std::size_t& position) {
    while (position < text.size() && (text[position] == ' ' || text[position] == '\t')) {
      ++position;
    }
  };

  while (index < text.size()) {
    while (index < text.size() && (text[index] == ';' || text[index] == ' ' || text[index] == '\t')) {
      ++index;
    }
    if (index >= text.size()) {
      break;
    }

    const std::size_t equals = text.find('=', index);
    if (equals == std::string_view::npos) {
      break;  // A trailing fragment with no '=' carries no keyword.
    }

    std::string key(text.substr(index, equals - index));
    index = equals + 1;
    skip_blanks(index);

    std::string value;
    if (index < text.size() && (text[index] == '\'' || text[index] == '"')) {
      const char quote = text[index];
      ++index;
      const std::size_t close = text.find(quote, index);
      if (close == std::string_view::npos) {
        value.assign(text.substr(index));
        index = text.size();
      } else {
        value.assign(text.substr(index, close - index));
        index = close + 1;
      }
    } else if (index < text.size() && text[index] == '{') {
      ++index;
      while (index < text.size()) {
        if (text[index] == '}') {
          if (index + 1 < text.size() && text[index + 1] == '}') {
            value.push_back('}');
            index += 2;
            continue;
          }
          ++index;
          break;
        }
        value.push_back(text[index]);
        ++index;
      }
    } else {
      const std::size_t separator = text.find(';', index);
      const std::size_t end = separator == std::string_view::npos ? text.size() : separator;
      value.assign(text.substr(index, end - index));
      index = end;
    }

    // Unquoted values keep no surrounding blanks; quoted values were taken raw.
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
      value.pop_back();
    }

    pairs.emplace_back(std::move(key), std::move(value));

    if (index < text.size() && text[index] == ';') {
      ++index;
    }
  }

  return pairs;
}

/// `SqlConnectionStringBuilder` matches keywords case-insensitively and ignores
/// spaces and underscores, so `User Id`, `user_id` and `USERID` are one key.
[[nodiscard]] std::string normalize_key(std::string_view key) {
  std::string normalized;
  normalized.reserve(key.size());
  for (const char character : key) {
    if (character == ' ' || character == '\t' || character == '_') {
      continue;
    }
    const auto byte = static_cast<unsigned char>(character);
    normalized.push_back(static_cast<char>(std::tolower(byte)));
  }
  return normalized;
}

enum class KeyKind {
  server,
  database,
  user,
  password,
  integrated_security,
  encrypt,
  trust_server_certificate,
  application_name,
  workstation_id,
  driver,
  unknown,
};

[[nodiscard]] KeyKind classify(const std::string& normalized) {
  if (normalized == "datasource" || normalized == "server" || normalized == "address" ||
      normalized == "addr" || normalized == "networkaddress") {
    return KeyKind::server;
  }
  if (normalized == "initialcatalog" || normalized == "database") {
    return KeyKind::database;
  }
  if (normalized == "userid" || normalized == "user" || normalized == "uid") {
    return KeyKind::user;
  }
  if (normalized == "password" || normalized == "pwd") {
    return KeyKind::password;
  }
  if (normalized == "integratedsecurity" || normalized == "trustedconnection") {
    return KeyKind::integrated_security;
  }
  if (normalized == "encrypt") {
    return KeyKind::encrypt;
  }
  if (normalized == "trustservercertificate") {
    return KeyKind::trust_server_certificate;
  }
  if (normalized == "applicationname" || normalized == "app") {
    return KeyKind::application_name;
  }
  if (normalized == "workstationid" || normalized == "wsid") {
    return KeyKind::workstation_id;
  }
  if (normalized == "driver") {
    return KeyKind::driver;
  }
  return KeyKind::unknown;
}

/// `SqlClient` accepts `true`/`false`/`yes`/`no`/`sspi` for booleans. Anything
/// unrecognised keeps its text and is passed through, so a driver that
/// understands a longer spelling still gets it.
[[nodiscard]] std::string normalize_boolean(std::string_view value) {
  std::string lowered;
  lowered.reserve(value.size());
  for (const char character : value) {
    const auto byte = static_cast<unsigned char>(character);
    lowered.push_back(static_cast<char>(std::tolower(byte)));
  }
  if (lowered == "true" || lowered == "yes" || lowered == "sspi" || lowered == "1") {
    return "Yes";
  }
  if (lowered == "false" || lowered == "no" || lowered == "0") {
    return "No";
  }
  return std::string(value);
}

/// Sets `key` in place, keeping the first position and taking the last value.
void assign_entry(std::vector<ConnectionStringEntry>& entries, std::string_view key,
                  std::string_view value) {
  for (ConnectionStringEntry& entry : entries) {
    if (entry.key == key) {
      entry.value = std::string(value);
      return;
    }
  }
  entries.push_back(ConnectionStringEntry{std::string(key), std::string(value)});
}

[[nodiscard]] bool has_entry(const std::vector<ConnectionStringEntry>& entries,
                             std::string_view key) {
  return std::any_of(entries.begin(), entries.end(),
                     [key](const ConnectionStringEntry& entry) { return entry.key == key; });
}

}  // namespace

ConnectionStringMapping map_connection_string(std::string_view net_connection_string) {
  ConnectionStringMapping mapping;

  for (const auto& [raw_key, raw_value] : split_pairs(net_connection_string)) {
    const std::string normalized = normalize_key(raw_key);
    if (normalized.empty()) {
      continue;
    }

    switch (classify(normalized)) {
      case KeyKind::server:
        assign_entry(mapping.entries, "SERVER", raw_value);
        break;
      case KeyKind::database:
        assign_entry(mapping.entries, "DATABASE", raw_value);
        break;
      case KeyKind::user:
        assign_entry(mapping.entries, "UID", raw_value);
        break;
      case KeyKind::password:
        assign_entry(mapping.entries, "PWD", raw_value);
        break;
      case KeyKind::integrated_security:
        assign_entry(mapping.entries, "Trusted_Connection", normalize_boolean(raw_value));
        break;
      case KeyKind::encrypt:
        assign_entry(mapping.entries, "Encrypt", normalize_boolean(raw_value));
        break;
      case KeyKind::trust_server_certificate:
        assign_entry(mapping.entries, "TrustServerCertificate", normalize_boolean(raw_value));
        break;
      case KeyKind::application_name:
        assign_entry(mapping.entries, "APP", raw_value);
        break;
      case KeyKind::workstation_id:
        assign_entry(mapping.entries, "WSID", raw_value);
        break;
      case KeyKind::driver:
        mapping.driver = raw_value;
        break;
      case KeyKind::unknown:
        // The key itself is safe to echo: a credential would be a value.
        mapping.warnings.push_back("ignored unsupported connection string key '" + raw_key + "'");
        break;
    }
  }

  // No explicit encryption request means the legacy `SqlClient` default, which
  // is what an old server expects (PRD FR-1, D-4).
  if (!has_entry(mapping.entries, "Encrypt")) {
    assign_entry(mapping.entries, "Encrypt", "No");
  }

  return mapping;
}

std::string to_odbc_string(const std::vector<ConnectionStringEntry>& entries,
                           std::string_view driver) {
  const auto quote = [](std::string_view value, bool always) {
    const bool needs_braces =
        always || value.find_first_of(";{}=") != std::string_view::npos ||
        value.find_first_of(" \t") != std::string_view::npos;
    if (!needs_braces) {
      return std::string(value);
    }
    std::string quoted;
    quoted.reserve(value.size() + 2);
    quoted.push_back('{');
    for (const char character : value) {
      if (character == '}') {
        quoted.push_back('}');  // `}}` is the brace escape inside a braced value.
      }
      quoted.push_back(character);
    }
    quoted.push_back('}');
    return quoted;
  };

  std::string result;
  if (!driver.empty()) {
    // The DRIVER keyword always takes a braced value, even without spaces: a
    // bare driver name is not valid ODBC syntax.
    result.append("DRIVER=");
    result.append(quote(driver, true));
  }

  for (const ConnectionStringEntry& entry : entries) {
    if (!result.empty()) {
      result.push_back(';');
    }
    result.append(entry.key);
    result.push_back('=');
    result.append(quote(entry.value, false));
  }

  return result;
}

namespace {

[[nodiscard]] bool is_true(std::string_view value) {
  return normalize_boolean(value) == "Yes";
}

/// Quotes a value only when a bare one would be misread by `split_pairs`.
[[nodiscard]] std::string quote_value(std::string_view value) {
  const bool plain =
      value.find_first_of(";=\"'{}") == std::string_view::npos &&
      (value.empty() || (value.front() != ' ' && value.back() != ' '));
  if (plain) {
    return std::string(value);
  }
  if (value.find('"') == std::string_view::npos) {
    return "\"" + std::string(value) + "\"";
  }
  if (value.find('\'') == std::string_view::npos) {
    return "'" + std::string(value) + "'";
  }
  std::string escaped = "{";
  for (const char character : value) {
    escaped.push_back(character);
    if (character == '}') {
      escaped.push_back('}');
    }
  }
  escaped.push_back('}');
  return escaped;
}

void append_pair(std::string& out, std::string_view key, std::string_view value) {
  if (!out.empty()) {
    out.push_back(';');
  }
  out.append(key);
  out.push_back('=');
  out.append(quote_value(value));
}

}  // namespace

SqlConnectionSettings parse_sql_connection(std::string_view net_connection_string) {
  const auto pairs = split_pairs(net_connection_string);

  bool integrated = false;
  bool encrypt = false;
  for (const auto& [key, value] : pairs) {
    const KeyKind kind = classify(normalize_key(key));
    if (kind == KeyKind::integrated_security) {
      integrated = is_true(value);
    } else if (kind == KeyKind::encrypt) {
      encrypt = is_true(value);
    }
  }

  SqlConnectionSettings settings;
  settings.mode = integrated ? SqlAuthMode::windows_login
                             : (encrypt ? SqlAuthMode::remote_sql_login : SqlAuthMode::sql_login);
  const bool remote = settings.mode == SqlAuthMode::remote_sql_login;

  for (const auto& [key, value] : pairs) {
    switch (classify(normalize_key(key))) {
      case KeyKind::server:
        settings.server = value;
        continue;
      case KeyKind::database:
        settings.database = value;
        continue;
      case KeyKind::user:
        settings.user = value;
        continue;
      case KeyKind::password:
        settings.password = value;
        continue;
      case KeyKind::integrated_security:
        continue;
      case KeyKind::encrypt:
      case KeyKind::trust_server_certificate:
        if (remote) {
          continue;
        }
        break;
      default:
        break;
    }
    append_pair(settings.options, key, value);
  }
  if (settings.mode == SqlAuthMode::windows_login) {
    settings.user.clear();
    settings.password.clear();
  }
  return settings;
}

std::string build_sql_connection(const SqlConnectionSettings& settings) {
  std::string out;
  append_pair(out, "Data Source", settings.server);
  append_pair(out, "Initial Catalog", settings.database);
  if (settings.mode == SqlAuthMode::windows_login) {
    append_pair(out, "Integrated Security", "True");
  } else {
    append_pair(out, "User ID", settings.user);
    append_pair(out, "Password", settings.password);
  }
  if (settings.mode == SqlAuthMode::remote_sql_login) {
    append_pair(out, "Encrypt", "True");
    append_pair(out, "TrustServerCertificate", "True");
  }
  if (!settings.options.empty()) {
    out.push_back(';');
    out.append(settings.options);
  }
  return out;
}


std::string redact_connection_string(std::string_view connection_string) {
  // Rebuild from the parsed pairs rather than pattern-matching the text, so a
  // password containing `;` or `Password=` cannot survive the redaction.
  std::string result;
  for (const auto& [key, value] : split_pairs(connection_string)) {
    if (!result.empty()) {
      result.push_back(';');
    }
    result.append(key);
    result.push_back('=');
    if (classify(normalize_key(key)) == KeyKind::password) {
      result.append("***");
    } else {
      result.append(value);
    }
  }
  return result;
}

}  // namespace replace::common::db
