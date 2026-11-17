#include "common/redact.hpp"

#include "common/secret.hpp"

#include <cctype>
#include <cstddef>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace replace::common {
namespace {

/// Keys whose value is a credential. Matching is on the normalised key, so
/// `User Id`, `user_id` and `USERID` all hit.
[[nodiscard]] bool is_secret_key(std::string_view normalized) {
  return normalized == "password" || normalized == "pwd" || normalized == "userid" ||
         normalized == "user" || normalized == "uid";
}

/// Every connection-string keyword this knows. A value after one of these is a
/// plaintext credential or an identifier worth masking, so it is replaced.
[[nodiscard]] bool is_connection_key(std::string_view normalized) {
  return is_secret_key(normalized) || normalized == "datasource" ||
         normalized == "server" || normalized == "address" || normalized == "addr" ||
         normalized == "networkaddress" || normalized == "initialcatalog" ||
         normalized == "database" || normalized == "dsn";
}

[[nodiscard]] std::string normalize(std::string_view key) {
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

/// True when `position` starts a `key=value` pair, which is how a continuation of
/// an unquoted password is told apart from the next setting.
[[nodiscard]] bool starts_pair(std::string_view text, std::size_t position) {
  while (position < text.size() && (text[position] == ' ' || text[position] == '\t')) {
    ++position;
  }
  if (position >= text.size() || text[position] == ';' || text[position] == '\r' ||
      text[position] == '\n') {
    return false;
  }
  const std::size_t equals = text.find('=', position);
  if (equals == std::string_view::npos) {
    return false;
  }
  const std::size_t separator = text.find_first_of(";\r\n", position);
  return separator == std::string_view::npos || equals < separator;
}

/// Collects `[begin, end)` of every `key=value` value whose key is a connection
/// keyword. Semicolons separate pairs, which is what both the .NET and the ODBC
/// spellings use.
[[nodiscard]] std::vector<std::pair<std::size_t, std::size_t>> value_spans(
    std::string_view text) {
  std::vector<std::pair<std::size_t, std::size_t>> spans;

  std::size_t position = 0;
  while (position < text.size()) {
    // A pair starts at the beginning or just after a separator.
    while (position < text.size() &&
           (text[position] == ';' || text[position] == ' ' || text[position] == '\t')) {
      ++position;
    }
    if (position >= text.size()) {
      break;
    }

    const std::size_t equals = text.find('=', position);
    if (equals == std::string_view::npos) {
      break;
    }
    // A key cannot contain a separator or span a newline.
    const std::size_t key_end = text.find_first_of(";\r\n", position);
    if (key_end != std::string_view::npos && key_end < equals) {
      position = key_end + 1;
      continue;
    }

    const std::string_view key = text.substr(position, equals - position);
    const std::string normalized = normalize(key);
    if (is_connection_key(normalized)) {
      std::size_t value_begin = equals + 1;
      while (value_begin < text.size() &&
             (text[value_begin] == ' ' || text[value_begin] == '\t')) {
        ++value_begin;
      }
      // A quoted or braced value ends at its closing delimiter, so a `;` inside a
      // password cannot end the span early.
      std::size_t value_end = text.find_first_of(";\r\n", value_begin);
      bool delimited = false;
      if (value_begin < text.size() && text[value_begin] == '{') {
        const std::size_t close = text.find('}', value_begin + 1);
        if (close != std::string_view::npos) {
          value_end = close + 1;
          delimited = true;
        }
      } else if (value_begin < text.size() &&
                 (text[value_begin] == '\'' || text[value_begin] == '"')) {
        const std::size_t close = text.find(text[value_begin], value_begin + 1);
        if (close != std::string_view::npos) {
          value_end = close + 1;
          delimited = true;
        }
      }
      if (value_end == std::string_view::npos) {
        value_end = text.size();
      }

      // An unquoted credential may itself contain `;`. Any following fragment that
      // is not a new `key=value` is its continuation, so masking only up to the
      // first separator would leak the rest of a password.
      if (is_secret_key(normalized) && !delimited) {
        for (;;) {
          if (value_end >= text.size() || text[value_end] != ';') {
            break;
          }
          if (starts_pair(text, value_end + 1)) {
            break;
          }
          const std::size_t next = text.find_first_of(";\r\n", value_end + 1);
          if (next == std::string_view::npos) {
            value_end = text.size();
            break;
          }
          value_end = next;
        }
      }

      // Trailing blanks belong to the separator, not the value.
      while (value_end > value_begin &&
             (text[value_end - 1] == ' ' || text[value_end - 1] == '\t')) {
        --value_end;
      }
      if (value_end > value_begin) {
        spans.emplace_back(value_begin, value_end);
      }
      position = value_end;
    } else {
      const std::size_t separator = text.find(';', equals);
      position = separator == std::string_view::npos ? text.size() : separator + 1;
    }
  }

  return spans;
}

/// Replaces each protected blob in the text with `***`. Scans for the prefix
/// directly rather than by key, because a blob can appear anywhere.
[[nodiscard]] std::string mask_blobs(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  std::size_t position = 0;
  while (position < text.size()) {
    const std::size_t found = text.find(secret::kProtectedPrefix, position);
    if (found == std::string_view::npos) {
      out.append(text.substr(position));
      break;
    }
    out.append(text.substr(position, found - position));
    out.append("***");
    // A blob runs until a delimiter, which keeps the surrounding text intact.
    std::size_t end = text.find_first_of(";,\"' \t\r\n}", found);
    if (end == std::string_view::npos) {
      end = text.size();
    }
    position = end;
  }
  return out;
}

}  // namespace

std::string redact(std::string_view text) {
  if (text.empty()) {
    return {};
  }
  const std::vector<std::pair<std::size_t, std::size_t>> spans = value_spans(text);

  std::string out;
  if (spans.empty()) {
    out = mask_blobs(text);
    return out;
  }

  out.reserve(text.size());
  std::size_t position = 0;
  for (const auto& [begin, end] : spans) {
    out.append(text.substr(position, begin - position));
    out.append("***");
    position = end;
  }
  out.append(text.substr(position));
  return mask_blobs(out);
}

std::string redact_noexcept(std::string_view text) noexcept {
  try {
    return redact(text);
  } catch (...) {
    // A log line must never take the process down, so a failed redaction reports
    // that it happened rather than falling back to the raw text.
    return "<log line withheld: redaction failed>";
  }
}

}  // namespace replace::common
