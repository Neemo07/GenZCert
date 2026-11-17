#include "common/net/packet.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using replace::common::Packet;
using replace::common::PacketException;
using replace::testing::Fixture;

[[nodiscard]] std::vector<std::uint8_t> as_bytes(std::initializer_list<int> values) {
  std::vector<std::uint8_t> bytes;
  for (const int value : values) {
    bytes.push_back(static_cast<std::uint8_t>(value));
  }
  return bytes;
}

[[nodiscard]] std::vector<std::uint8_t> to_vector(std::span<const std::uint8_t> span) {
  return std::vector<std::uint8_t>(span.begin(), span.end());
}

/// Golden "read" records are UTF-16LE; every fixture character fits in CP1252.
[[nodiscard]] std::string utf16le_to_cp1252(const std::vector<std::uint8_t>& bytes) {
  std::string text;
  text.reserve(bytes.size() / 2);
  for (std::size_t index = 0; index + 1 < bytes.size(); index += 2) {
    text.push_back(static_cast<char>(bytes[index]));
  }
  return text;
}

}  // namespace

TEST_CASE("Packet scalars round-trip through the wire layout") {
  Packet packet(0x1234);
  packet.write_bool(true);
  packet.write_bool(false);
  packet.write_byte(0x7F);
  packet.write_sbyte(-2);
  packet.write_ushort(0xABCD);
  packet.write_short(-1234);
  packet.write_uint(0xDEADBEEF);
  packet.write_int(-2147483647);
  packet.write_ulong(0x0123456789ABCDEFULL);
  packet.write_long(-1234567890123LL);
  packet.write_float(1.5F);
  packet.write_double(-2.25);

  // bool, bool, byte, sbyte, ushort, short, uint, int, ulong, long, float, double
  const auto expected = as_bytes({0x01, 0x00, 0x7F, 0xFE, 0xCD, 0xAB, 0x2E, 0xFB, 0xEF, 0xBE,
                                  0xAD, 0xDE, 0x01, 0x00, 0x00, 0x80, 0xEF, 0xCD, 0xAB, 0x89,
                                  0x67, 0x45, 0x23, 0x01, 0x35, 0xFB, 0x04, 0x8E, 0xE0, 0xFE,
                                  0xFF, 0xFF, 0x00, 0x00, 0xC0, 0x3F, 0x00, 0x00, 0x00, 0x00,
                                  0x00, 0x00, 0x02, 0xC0});
  CHECK_EQ(to_vector(packet.bytes()), expected);

  packet.lock();
  CHECK(packet.locked());
  CHECK_EQ(packet.read_bool(), true);
  CHECK_EQ(packet.read_bool(), false);
  CHECK_EQ(packet.read_byte(), std::uint8_t{0x7F});
  CHECK_EQ(packet.read_sbyte(), std::int8_t{-2});
  CHECK_EQ(packet.read_ushort(), std::uint16_t{0xABCD});
  CHECK_EQ(packet.read_short(), std::int16_t{-1234});
  CHECK_EQ(packet.read_uint(), std::uint32_t{0xDEADBEEF});
  CHECK_EQ(packet.read_int(), std::int32_t{-2147483647});
  CHECK_EQ(packet.read_ulong(), std::uint64_t{0x0123456789ABCDEFULL});
  CHECK_EQ(packet.read_long(), std::int64_t{-1234567890123LL});
  CHECK_EQ(packet.read_float(), 1.5F);
  CHECK_EQ(packet.read_double(), -2.25);
  CHECK_THROWS_AS(packet.read_byte(), std::out_of_range);
}

TEST_CASE("Packet rejects reads before Lock and writes after Lock") {
  Packet packet(0x0001);
  CHECK_THROWS_AS(packet.read_byte(), PacketException);
  packet.write_byte(0x42);
  packet.lock();
  CHECK_THROWS_AS(packet.write_byte(0x43), PacketException);
  CHECK_THROWS_AS(packet.write_ascii("x"), PacketException);
  CHECK_EQ(packet.read_byte(), std::uint8_t{0x42});
}

TEST_CASE("Packet rejects encrypted massive packets") {
  CHECK_THROWS_AS(Packet(0x0001, true, true), PacketException);
  const std::vector<std::uint8_t> payload{1, 2, 3};
  CHECK_THROWS_AS(Packet(0x0001, true, true, payload), PacketException);
}

TEST_CASE("Packet copy follows the C# copy constructor") {
  Packet source(0x0002);
  source.write_byte(0x10);
  source.write_byte(0x20);

  Packet unlocked_copy(source);
  CHECK_EQ(to_vector(unlocked_copy.bytes()), as_bytes({0x10, 0x20}));
  unlocked_copy.write_byte(0x30);
  CHECK_EQ(source.bytes().size(), std::size_t{2});

  source.lock();
  CHECK_EQ(source.read_byte(), std::uint8_t{0x10});
  Packet locked_copy(source);
  CHECK(locked_copy.locked());
  // A locked copy starts reading from the beginning, like a fresh PacketReader.
  CHECK_EQ(locked_copy.read_byte(), std::uint8_t{0x10});
  CHECK_EQ(source.read_byte(), std::uint8_t{0x20});
}

TEST_CASE("Packet read_bytes clamps like BinaryReader.ReadBytes") {
  Packet packet(0x0003);
  packet.write_byte(0xAA);
  packet.write_byte(0xBB);
  packet.lock();

  CHECK_EQ(packet.read_bytes(1), as_bytes({0xAA}));
  CHECK_EQ(packet.read_bytes(5), as_bytes({0xBB}));
  CHECK_EQ(packet.read_bytes(1), std::vector<std::uint8_t>{});

  Packet strict(0x0004);
  strict.write_byte(0xAA);
  strict.lock();
  CHECK_THROWS_AS(strict.read_byte_array(2), std::out_of_range);
}

TEST_CASE("Packet write_ascii matches the C# golden bytes") {
  const Fixture fixture("ascii.txt");
  const struct {
    const char* source;
    const char* written;
    const char* read;
  } cases[] = {
      {"ascii.empty.source_cp1252", "ascii.empty.written", "ascii.empty.read"},
      {"ascii.abc.source_cp1252", "ascii.abc.written", "ascii.abc.read"},
      {"ascii.cp1252_e9.source_cp1252", "ascii.cp1252_e9.written", "ascii.cp1252_e9.read"},
      {"ascii.cp1252_80.source_cp1252", "ascii.cp1252_80.written", "ascii.cp1252_80.read"},
      {"ascii.long_300.source_cp1252", "ascii.long_300.written", "ascii.long_300.read"},
  };

  for (const auto& test : cases) {
    const auto& source = fixture[test.source];
    const std::string input(source.begin(), source.end());

    Packet packet(0x0000);
    packet.write_ascii(input);
    CHECK_EQ(to_vector(packet.bytes()), fixture[test.written]);

    packet.lock();
    CHECK_EQ(packet.read_ascii(), utf16le_to_cp1252(fixture[test.read]));
  }
}

TEST_CASE("Packet write_ascii reproduces the UTF-7 shift quirks") {
  const auto written = [](std::string_view input) {
    Packet packet(0x0000);
    packet.write_ascii(input);
    return to_vector(packet.bytes());
  };

  // "A+B": '+' starts an unterminated base64 run that decodes to nothing.
  CHECK_EQ(written("A+B"), as_bytes({0x01, 0x00, 'A'}));
  // "+ABC-": base64 "ABC" is 16 bits, U+0010.
  CHECK_EQ(written("+ABC-"), as_bytes({0x01, 0x00, 0x10}));
  // "+-": empty base64 run, then the '-' terminator yields '+'.
  CHECK_EQ(written("+-"), as_bytes({0x01, 0x00, '+'}));
  // "++": first run ends at the second '+', which starts a run that never closes.
  CHECK_EQ(written("++"), as_bytes({0x00, 0x00}));
}

TEST_CASE("Packet write_unicode and read_unicode match the C# golden bytes") {
  const Fixture fixture("ascii.txt");
  // CP1252 source text "ünïcode€": U+20AC needs the 0x80 byte, not its low byte.
  std::string cp1252;
  for (const int byte : {0xDC, 0x6E, 0xEF, 0x63, 0x6F, 0x64, 0x65, 0x80}) {
    cp1252.push_back(static_cast<char>(byte));
  }

  Packet packet(0x0000);
  packet.write_unicode(cp1252);
  CHECK_EQ(to_vector(packet.bytes()), fixture["unicode.sample.written"]);

  packet.lock();
  CHECK_EQ(packet.read_unicode(), cp1252);
}

TEST_CASE("Packet write_ascii rejects unsupported code pages") {
  Packet packet(0x0000);
  CHECK_THROWS_AS(packet.write_ascii("x", 1251), std::invalid_argument);
  packet.lock();
  CHECK_THROWS_AS(packet.read_ascii(1251), std::invalid_argument);
}
