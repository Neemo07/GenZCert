#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace replace::common::crypto {

/// Port of `Replace.Common.Security.Blowfish`. Key schedule and block cipher are
/// bit-identical to the C# implementation; `initialize` keeps the original
/// four-byte key cycling and the little-endian word interpretation.
class Blowfish final {
 public:
  /// Replaces the key schedule with the standard tables. The key must not be empty.
  void initialize(std::span<const std::uint8_t> key);

  /// C# overload `Initialize(byte[], int, int)`. The C# code ignores `offset`,
  /// so this port does too; `length` only feeds the key cycling modulus.
  void initialize(std::span<const std::uint8_t> key, std::size_t offset, std::size_t length);

  /// `GetOutputLength`: rounds up to the next multiple of 8.
  [[nodiscard]] static std::size_t output_length(std::size_t length) noexcept;

  /// `Encode`. Returns `std::nullopt` where the C# code returned null (empty input).
  [[nodiscard]] std::optional<std::vector<std::uint8_t>> encode(
      std::span<const std::uint8_t> stream) const;
  [[nodiscard]] std::optional<std::vector<std::uint8_t>> encode(
      std::span<const std::uint8_t> stream, std::size_t offset, std::size_t length) const;

  /// `Decode`. Returns `std::nullopt` for empty or non-multiple-of-8 input.
  [[nodiscard]] std::optional<std::vector<std::uint8_t>> decode(
      std::span<const std::uint8_t> stream) const;
  [[nodiscard]] std::optional<std::vector<std::uint8_t>> decode(
      std::span<const std::uint8_t> stream, std::size_t offset, std::size_t length) const;

  /// Raw block operations, exposed for standard test vectors.
  [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> encipher_block(
      std::uint32_t left, std::uint32_t right) const noexcept;
  [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> decipher_block(
      std::uint32_t left, std::uint32_t right) const noexcept;

 private:
  std::array<std::uint32_t, 18> p_array_{};
  std::array<std::array<std::uint32_t, 256>, 4> s_boxes_{};
};

}  // namespace replace::common::crypto
