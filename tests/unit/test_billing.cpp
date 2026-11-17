#include "common/billing/http_request.hpp"
#include "common/billing/md5.hpp"
#include "common/billing/silk_data.hpp"
#include "test_framework.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using replace::common::billing::HttpParseError;
using replace::common::billing::HttpRequest;
using replace::common::billing::md5_hex_lower;
using replace::common::billing::parse_http_request;
using replace::common::billing::percent_decode;
using replace::common::billing::SilkData;
using replace::common::billing::silk_checksum;
using replace::common::billing::try_parse_int;

}  // namespace

TEST_CASE("billing: md5 matches the RFC 1321 vectors") {
  CHECK_EQ(std::string("d41d8cd98f00b204e9800998ecf8427e"), md5_hex_lower(std::string_view{}));
  CHECK_EQ(std::string("900150983cd24fb0d6963f7d28e17f72"), md5_hex_lower(std::string_view("abc")));
  CHECK_EQ(std::string("9e107d9d372bb6826bd81d3542a419d6"),
           md5_hex_lower(std::string_view("The quick brown fox jumps over the lazy dog")));
  // 56-byte message: exercises the second padding block.
  CHECK_EQ(std::string("49f193adce178490e34d1b3a4ec0064c"),
           md5_hex_lower(std::string_view("12345678901234567890123456789012345678901234567890123456")));
}

TEST_CASE("billing: silk checksum uses the original key and dot format") {
  // Expected values produced by .NET MD5 over the ASCII plaintext of
  // `SlkDataCallHandler.Md5Sum`, i.e. an oracle independent of this port.
  const SilkData data{5, 6, 7};
  CHECK_EQ(std::string("e2b5c7c2dfcb544f0b1c0c7ee00a045b"), silk_checksum(5, data));

  const SilkData edge{0, -1, -2147483647 - 1};
  CHECK_EQ(std::string("bfb01f2164f5690f5ab15ecca037028c"), silk_checksum(2147483647, edge));
}

TEST_CASE("billing: try_parse_int follows int.TryParse") {
  std::int32_t value = 0;

  CHECK(try_parse_int("123", value));
  CHECK_EQ(std::int32_t{123}, value);

  CHECK(try_parse_int(" 42 ", value));
  CHECK_EQ(std::int32_t{42}, value);

  CHECK(try_parse_int("+7", value));
  CHECK_EQ(std::int32_t{7}, value);

  CHECK(try_parse_int("-0", value));
  CHECK_EQ(std::int32_t{0}, value);

  CHECK(try_parse_int("-2147483648", value));
  CHECK_EQ(std::int32_t{-2147483647 - 1}, value);

  CHECK(try_parse_int("2147483647", value));
  CHECK_EQ(std::int32_t{2147483647}, value);

  CHECK(!try_parse_int("2147483648", value));
  CHECK(!try_parse_int("-2147483649", value));
  CHECK(!try_parse_int("", value));
  CHECK(!try_parse_int("   ", value));
  CHECK(!try_parse_int("+", value));
  CHECK(!try_parse_int("1.5", value));
  CHECK(!try_parse_int("0x10", value));
  CHECK(!try_parse_int("12a", value));
}

TEST_CASE("billing: percent decoding keeps '+' in paths and decodes in queries") {
  CHECK_EQ(std::string("/a b"), percent_decode("/a%20b", false));
  CHECK_EQ(std::string("/a+b"), percent_decode("/a+b", false));
  CHECK_EQ(std::string("a b"), percent_decode("a+b", true));
  CHECK_EQ(std::string("/"), percent_decode("%2F", false));
  // Incomplete or invalid escapes stay verbatim, as UrlDecode did.
  CHECK_EQ(std::string("%zz"), percent_decode("%zz", false));
  CHECK_EQ(std::string("%4"), percent_decode("%4", false));
}

TEST_CASE("billing: parse_http_request splits request line and query") {
  const HttpRequest request =
      parse_http_request("GET /billing_silkdatacall.asp?JID=7&x=a+b HTTP/1.1\r\nHost: local\r\n\r\n");
  CHECK_EQ(std::string("GET"), request.method);
  CHECK_EQ(std::string("/billing_silkdatacall.asp"), request.path);
  CHECK_EQ(std::string("HTTP/1.1"), request.version);

  const std::string jid = request.query_value("JID");
  CHECK_EQ(std::string("7"), jid);

  const std::string x = request.query_value("x");
  CHECK_EQ(std::string("a b"), x);

  CHECK(request.query_value("missing").empty());
}

TEST_CASE("billing: duplicate query parameters join with a comma") {
  // `NameValueCollection`'s indexer returns "7,9", so `int.TryParse` fails and
  // the handler answers -2, exactly like the original.
  const HttpRequest request =
      parse_http_request("GET /billing_silkdatacall.asp?JID=7&JID=9 HTTP/1.1\r\n\r\n");
  CHECK_EQ(std::string("7,9"), request.query_value("JID"));
}

TEST_CASE("billing: parse_http_request accepts absolute-form targets") {
  const HttpRequest request =
      parse_http_request("GET http://127.0.0.1:50000/billing_serverstate.asp HTTP/1.1\r\n\r\n");
  CHECK_EQ(std::string("/billing_serverstate.asp"), request.path);
}

TEST_CASE("billing: malformed request line is rejected") {
  CHECK_THROWS_AS(parse_http_request("GET / HTTP/1.1\n\n"), HttpParseError);
  CHECK_THROWS_AS(parse_http_request("GET /\r\n\r\n"), HttpParseError);
  CHECK_THROWS_AS(parse_http_request("GET / HTTP/1.1\r\nBroken header\r\n\r\n"), HttpParseError);
}
