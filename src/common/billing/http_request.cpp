#include "common/billing/http_request.hpp"

#include <cstddef>
#include <cstdint>

namespace replace::common::billing {
namespace {

[[nodiscard]] bool is_http_space(char value) noexcept {
  return value == ' ' || value == '\t';
}

[[nodiscard]] bool is_parse_space(char value) noexcept {
  return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\v' ||
         value == '\f';
}

[[nodiscard]] int hex_value(char value) noexcept {
  if (value >= '0' && value <= '9') {
    return value - '0';
  }
  if (value >= 'a' && value <= 'f') {
    return value - 'a' + 10;
  }
  if (value >= 'A' && value <= 'F') {
    return value - 'A' + 10;
  }
  return -1;
}

/// Splits a request target into path and query, dropping an absolute-form
/// scheme and authority when present.
void split_target(std::string_view target, std::string_view& raw_path, std::string_view& raw_query) {
  std::string_view rest = target;
  const std::size_t scheme = rest.find("://");
  if (scheme != std::string_view::npos) {
    const std::size_t authority = rest.find('/', scheme + 3);
    rest = authority == std::string_view::npos ? std::string_view("/") : rest.substr(authority);
  }

  const std::size_t question = rest.find('?');
  if (question == std::string_view::npos) {
    raw_path = rest;
    raw_query = {};
    return;
  }
  raw_path = rest.substr(0, question);
  raw_query = rest.substr(question + 1);
}

void parse_query(std::string_view raw_query,
                 std::vector<std::pair<std::string, std::string>>& query) {
  std::size_t start = 0;
  while (start <= raw_query.size()) {
    const std::size_t ampersand = raw_query.find('&', start);
    const std::string_view pair = raw_query.substr(
        start, ampersand == std::string_view::npos ? std::string_view::npos : ampersand - start);
    if (!pair.empty()) {
      const std::size_t equals = pair.find('=');
      if (equals == std::string_view::npos) {
        query.emplace_back(percent_decode(pair, true), std::string{});
      } else {
        query.emplace_back(percent_decode(pair.substr(0, equals), true),
                           percent_decode(pair.substr(equals + 1), true));
      }
    }
    if (ampersand == std::string_view::npos) {
      break;
    }
    start = ampersand + 1;
  }
}

}  // namespace

std::string HttpRequest::query_value(std::string_view name) const {
  std::string joined;
  bool first = true;
  for (const auto& entry : query) {
    if (entry.first != name) {
      continue;
    }
    if (!first) {
      joined.push_back(',');
    }
    joined += entry.second;
    first = false;
  }
  return joined;
}

HttpRequest parse_http_request(std::string_view head) {
  const std::size_t line_end = head.find("\r\n");
  if (line_end == std::string_view::npos) {
    throw HttpParseError("request line is not CRLF-terminated");
  }

  HttpRequest request;
  std::vector<std::string_view> tokens;
  std::size_t position = 0;
  const std::string_view line = head.substr(0, line_end);
  while (position < line.size()) {
    while (position < line.size() && is_http_space(line[position])) {
      ++position;
    }
    const std::size_t start = position;
    while (position < line.size() && !is_http_space(line[position])) {
      ++position;
    }
    if (position > start) {
      tokens.push_back(line.substr(start, position - start));
    }
  }
  if (tokens.size() != 3) {
    throw HttpParseError("malformed request line");
  }

  request.method = std::string(tokens[0]);
  request.target = std::string(tokens[1]);
  request.version = std::string(tokens[2]);

  std::string_view raw_path;
  std::string_view raw_query;
  split_target(tokens[1], raw_path, raw_query);
  request.path = percent_decode(raw_path, false);
  parse_query(raw_query, request.query);

  // Header lines are validated only for shape; the billing handlers read none,
  // because `HttpListener` had already framed the message.
  std::size_t cursor = line_end + 2;
  while (cursor < head.size()) {
    const std::size_t end = head.find("\r\n", cursor);
    if (end == std::string_view::npos) {
      break;
    }
    if (end == cursor) {
      break;
    }
    if (head.substr(cursor, end - cursor).find(':') == std::string_view::npos) {
      throw HttpParseError("malformed header line");
    }
    cursor = end + 2;
  }

  return request;
}

std::string percent_decode(std::string_view text, bool plus_as_space) {
  std::string decoded;
  decoded.reserve(text.size());
  for (std::size_t index = 0; index < text.size(); ++index) {
    const char value = text[index];
    if (value == '%' && index + 2 < text.size()) {
      const int high = hex_value(text[index + 1]);
      const int low = hex_value(text[index + 2]);
      if (high >= 0 && low >= 0) {
        decoded.push_back(static_cast<char>((high << 4) | low));
        index += 2;
        continue;
      }
    }
    if (value == '+' && plus_as_space) {
      decoded.push_back(' ');
      continue;
    }
    decoded.push_back(value);
  }
  return decoded;
}

bool try_parse_int(std::string_view text, std::int32_t& value) noexcept {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && is_parse_space(text[begin])) {
    ++begin;
  }
  while (end > begin && is_parse_space(text[end - 1])) {
    --end;
  }
  if (begin == end) {
    return false;
  }

  bool negative = false;
  if (text[begin] == '+' || text[begin] == '-') {
    negative = text[begin] == '-';
    ++begin;
  }
  if (begin == end) {
    return false;
  }

  std::int64_t accumulated = 0;
  for (std::size_t index = begin; index < end; ++index) {
    const char digit = text[index];
    if (digit < '0' || digit > '9') {
      return false;
    }
    accumulated = accumulated * 10 + (digit - '0');
    if (accumulated > 2147483648LL) {
      return false;
    }
  }

  if (negative) {
    if (accumulated > 2147483648LL) {
      return false;
    }
    value = static_cast<std::int32_t>(-accumulated);
    return true;
  }
  if (accumulated > 2147483647LL) {
    return false;
  }
  value = static_cast<std::int32_t>(accumulated);
  return true;
}

}  // namespace replace::common::billing
