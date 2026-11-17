#include "common/crypto/blowfish.hpp"
#include "common/util/endian.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using replace::common::crypto::Blowfish;
using replace::testing::Fixture;

[[nodiscard]] std::vector<std::uint8_t> bytes_from_hex(std::string_view text) {
  std::vector<std::uint8_t> bytes;
  bytes.reserve(text.size() / 2);
  for (std::size_t index = 0; index + 1 < text.size(); index += 2) {
    const auto digit = [](char value) -> std::uint8_t {
      if (value >= '0' && value <= '9') {
        return static_cast<std::uint8_t>(value - '0');
      }
      if (value >= 'A' && value <= 'F') {
        return static_cast<std::uint8_t>(value - 'A' + 10);
      }
      return static_cast<std::uint8_t>(value - 'a' + 10);
    };
    bytes.push_back(static_cast<std::uint8_t>((digit(text[index]) << 4) | digit(text[index + 1])));
  }
  return bytes;
}

void check_standard_vector(std::string_view key_hex, std::uint32_t left, std::uint32_t right,
                           std::uint32_t expected_left, std::uint32_t expected_right) {
  Blowfish cipher;
  const std::vector<std::uint8_t> key = bytes_from_hex(key_hex);
  cipher.initialize(key);

  const auto block = cipher.encipher_block(left, right);
  CHECK_EQ(block.first, expected_left);
  CHECK_EQ(block.second, expected_right);

  const auto back = cipher.decipher_block(block.first, block.second);
  CHECK_EQ(back.first, left);
  CHECK_EQ(back.second, right);
}

/// The golden generator records a block as 8 big-endian bytes: `xl` then `xr`.
[[nodiscard]] std::uint32_t read_big_endian_word(const std::vector<std::uint8_t>& bytes,
                                                 std::size_t offset) {
  return (static_cast<std::uint32_t>(bytes[offset]) << 24) |
         (static_cast<std::uint32_t>(bytes[offset + 1]) << 16) |
         (static_cast<std::uint32_t>(bytes[offset + 2]) << 8) |
         static_cast<std::uint32_t>(bytes[offset + 3]);
}

[[nodiscard]] std::vector<std::uint8_t> to_big_endian_words(std::uint32_t left,
                                                            std::uint32_t right) {
  std::vector<std::uint8_t> bytes(8);
  const auto store = [&bytes](std::size_t offset, std::uint32_t value) {
    bytes[offset] = static_cast<std::uint8_t>(value >> 24);
    bytes[offset + 1] = static_cast<std::uint8_t>(value >> 16);
    bytes[offset + 2] = static_cast<std::uint8_t>(value >> 8);
    bytes[offset + 3] = static_cast<std::uint8_t>(value);
  };
  store(0, left);
  store(4, right);
  return bytes;
}

}  // namespace

TEST_CASE("Blowfish matches the standard all-zero test vector") {
  // Eric Young's reference vectors, the same ones the original C# class implies.
  check_standard_vector("0000000000000000", 0x00000000U, 0x00000000U, 0x4EF99745U, 0x6198DD78U);
}

TEST_CASE("Blowfish matches the standard all-ones test vector") {
  check_standard_vector("FFFFFFFFFFFFFFFF", 0xFFFFFFFFU, 0xFFFFFFFFU, 0x51866FD5U, 0xB85ECB8AU);
}

TEST_CASE("Blowfish encode pads to a multiple of eight and round-trips") {
  const std::vector<std::uint8_t> key = bytes_from_hex("0123456789ABCDEF");
  Blowfish cipher;
  cipher.initialize(key);

  for (const std::size_t length : {std::size_t{8}, std::size_t{9}, std::size_t{16}, std::size_t{17}}) {
    std::vector<std::uint8_t> plain(length);
    for (std::size_t index = 0; index < length; ++index) {
      plain[index] = static_cast<std::uint8_t>(index * 7 + 1);
    }

    const auto encoded = cipher.encode(plain);
    CHECK(encoded.has_value());
    CHECK_EQ(encoded->size(), Blowfish::output_length(length));
    CHECK_EQ(encoded->size() % 8, std::size_t{0});

    const auto decoded = cipher.decode(*encoded);
    CHECK(decoded.has_value());
    CHECK_EQ(decoded->size(), encoded->size());
    CHECK(std::equal(plain.begin(), plain.end(), decoded->begin()));
  }
}

TEST_CASE("Blowfish output_length rounds up like GetOutputLength") {
  CHECK_EQ(Blowfish::output_length(0), std::size_t{0});
  CHECK_EQ(Blowfish::output_length(1), std::size_t{8});
  CHECK_EQ(Blowfish::output_length(7), std::size_t{8});
  CHECK_EQ(Blowfish::output_length(8), std::size_t{8});
  CHECK_EQ(Blowfish::output_length(9), std::size_t{16});
  CHECK_EQ(Blowfish::output_length(17), std::size_t{24});
}

TEST_CASE("Blowfish encode and decode reject the ranges the C# code rejected") {
  Blowfish cipher;
  cipher.initialize(bytes_from_hex("0000000000000000"));

  const std::vector<std::uint8_t> empty;
  CHECK(!cipher.encode(empty).has_value());
  CHECK(!cipher.decode(empty).has_value());

  const std::vector<std::uint8_t> seven(7, 0x41);
  CHECK(!cipher.decode(seven).has_value());

  const std::vector<std::uint8_t> nine(9, 0x41);
  CHECK(!cipher.decode(nine).has_value());
  CHECK_THROWS_AS(cipher.decode(nine, 2, 8), std::out_of_range);
  CHECK_THROWS_AS(cipher.encode(nine, 2, 8), std::out_of_range);
}

TEST_CASE("Blowfish Initialize ignores the offset argument") {
  // The C# overload reads from index 0 even when called with offset 8.
  const std::vector<std::uint8_t> key16 = bytes_from_hex("0001020304050604F0E0D0C0B0A0908F");
  Blowfish with_offset;
  with_offset.initialize(key16, 8, 8);

  Blowfish reference;
  const std::vector<std::uint8_t> first_half(key16.begin(), key16.begin() + 8);
  reference.initialize(first_half);

  const auto a = with_offset.encipher_block(0x11223344U, 0x55667788U);
  const auto b = reference.encipher_block(0x11223344U, 0x55667788U);
  CHECK_EQ(a.first, b.first);
  CHECK_EQ(a.second, b.second);
}

TEST_CASE("Blowfish Initialize rejects an empty key") {
  Blowfish cipher;
  const std::vector<std::uint8_t> empty;
  CHECK_THROWS_AS(cipher.initialize(empty), std::invalid_argument);
}

TEST_CASE("Blowfish block operations match the C# golden standard vectors") {
  const Fixture fixture("blowfish.txt");
  for (int index = 0; index < 8; ++index) {
    const std::string prefix = "blowfish.std." + std::to_string(index);
    const auto& key = fixture[prefix + ".key"];
    const auto& plain = fixture[prefix + ".plain"];
    CHECK_EQ(plain.size(), std::size_t{8});

    Blowfish cipher;
    cipher.initialize(key);

    const std::uint32_t left = read_big_endian_word(plain, 0);
    const std::uint32_t right = read_big_endian_word(plain, 4);

    const auto block = cipher.encipher_block(left, right);
    CHECK_EQ(to_big_endian_words(block.first, block.second), fixture[prefix + ".cipher"]);

    const auto back = cipher.decipher_block(block.first, block.second);
    CHECK_EQ(to_big_endian_words(back.first, back.second), fixture[prefix + ".deciphered"]);
  }
}

TEST_CASE("Blowfish stream encode and decode match the C# golden fixture") {
  const Fixture fixture("blowfish.txt");
  const char* const names[] = {
      "blowfish.encode.p8",  "blowfish.encode.p9",  "blowfish.encode.p16",
      "blowfish.encode.p17", "blowfish.keylen.k9",  "blowfish.keylen.k16",
      "blowfish.keylen.k17",
  };

  for (const char* const name : names) {
    const std::string prefix(name);
    const auto& key = fixture[prefix + ".key"];
    const auto& plain = fixture[prefix + ".plain"];

    Blowfish cipher;
    cipher.initialize(key);

    const auto encoded = cipher.encode(plain);
    CHECK(encoded.has_value());
    if (!encoded) {
      continue;
    }
    CHECK_EQ(*encoded, fixture[prefix + ".encoded"]);

    if (fixture.contains(prefix + ".output.length")) {
      const auto& length_bytes = fixture[prefix + ".output.length"];
      CHECK_EQ(length_bytes.size(), std::size_t{4});
      CHECK_EQ(encoded->size(), static_cast<std::size_t>(
                                    replace::common::load_le32(length_bytes.data())));
    }

    const auto decoded = cipher.decode(*encoded);
    CHECK(decoded.has_value());
    if (decoded) {
      CHECK_EQ(*decoded, fixture[prefix + ".decoded"]);
    }
    CHECK_EQ(fixture[prefix + ".roundtrip"], std::vector<std::uint8_t>{0x01});
  }
}
