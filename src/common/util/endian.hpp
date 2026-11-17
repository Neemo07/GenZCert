#pragma once

#include <cstdint>

namespace replace::common {

// Explicit little-endian codecs. The wire format is little-endian everywhere, so
// no code depends on host byte order.
[[nodiscard]] constexpr std::uint16_t load_le16(const std::uint8_t* data) noexcept {
  return static_cast<std::uint16_t>(static_cast<std::uint16_t>(data[0]) |
                                    (static_cast<std::uint16_t>(data[1]) << 8));
}

[[nodiscard]] constexpr std::uint32_t load_le32(const std::uint8_t* data) noexcept {
  return static_cast<std::uint32_t>(data[0]) | (static_cast<std::uint32_t>(data[1]) << 8) |
         (static_cast<std::uint32_t>(data[2]) << 16) |
         (static_cast<std::uint32_t>(data[3]) << 24);
}

[[nodiscard]] constexpr std::uint64_t load_le64(const std::uint8_t* data) noexcept {
  return static_cast<std::uint64_t>(load_le32(data)) |
         (static_cast<std::uint64_t>(load_le32(data + 4)) << 32);
}

constexpr void store_le16(std::uint8_t* data, std::uint16_t value) noexcept {
  data[0] = static_cast<std::uint8_t>(value & 0xFF);
  data[1] = static_cast<std::uint8_t>((value >> 8) & 0xFF);
}

constexpr void store_le32(std::uint8_t* data, std::uint32_t value) noexcept {
  data[0] = static_cast<std::uint8_t>(value & 0xFF);
  data[1] = static_cast<std::uint8_t>((value >> 8) & 0xFF);
  data[2] = static_cast<std::uint8_t>((value >> 16) & 0xFF);
  data[3] = static_cast<std::uint8_t>((value >> 24) & 0xFF);
}

constexpr void store_le64(std::uint8_t* data, std::uint64_t value) noexcept {
  store_le32(data, static_cast<std::uint32_t>(value & 0xFFFFFFFF));
  store_le32(data + 4, static_cast<std::uint32_t>(value >> 32));
}

}  // namespace replace::common
