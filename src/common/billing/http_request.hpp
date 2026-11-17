#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace replace::common::billing {

/// Malformed HTTP request. The server answers 400 and closes; the original
/// `HttpListener` did the same before handing a context to the application.
class HttpParseError final : public std::runtime_error {
 public:
  explicit HttpParseError(const std::string& message) : std::runtime_error(message) {}
};

/// One request as far as the billing handlers care: method, decoded path,
/// decoded query pairs, and the client address. Headers are parsed only enough
/// to find the end of the head.
struct HttpRequest final {
  std::string method;
  std::string target;
  std::string path;
  std::vector<std::pair<std::string, std::string>> query;
  std::string version;
  std::string client_ip;

  /// All values for `name` joined with `,`, as `NameValueCollection`'s indexer
  /// does; an empty string when absent. `?JID=7&JID=9` therefore yields `7,9`,
  /// which fails `int.TryParse` exactly like the original.
  [[nodiscard]] std::string query_value(std::string_view name) const;
};

/// Parses the head (everything up to and including the blank line). Accepts CRLF
/// line endings. Throws `HttpParseError` for a malformed request line.
[[nodiscard]] HttpRequest parse_http_request(std::string_view head);

/// Percent decoding. `plus_as_space` matches query-string decoding; a path keeps
/// '+'. Invalid escapes are kept verbatim, as the original decoder did.
[[nodiscard]] std::string percent_decode(std::string_view text, bool plus_as_space);

/// .NET `int.TryParse` with `NumberStyles.Integer`: surrounding ASCII white
/// space, one optional sign, decimal digits only, no overflow.
[[nodiscard]] bool try_parse_int(std::string_view text, std::int32_t& value) noexcept;

}  // namespace replace::common::billing