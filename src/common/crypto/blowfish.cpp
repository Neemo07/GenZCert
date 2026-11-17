#include "common/crypto/blowfish.hpp"

#include "common/util/endian.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>

namespace replace::common::crypto {
namespace {

#include "blowfish_tables.inc"

static_assert(kPArray.size() == 18, "Blowfish needs 18 P entries");
static_assert(kSBoxes.size() == 4, "Blowfish needs 4 S-boxes");
static_assert(kSBoxes[0].size() == 256, "Blowfish S-boxes have 256 entries");

}  // namespace

void Blowfish::initialize(std::span<const std::uint8_t> key) {
  initialize(key, 0, key.size());
}

void Blowfish::initialize(std::span<const std::uint8_t> key, std::size_t offset,
                          std::size_t length) {
  // The C# original ignores `offset` and always reads from the start of the
  // array; `length` is only used as the key-cycling modulus. Preserved.
  static_cast<void>(offset);
  if (length == 0) {
    throw std::invalid_argument("Blowfish::initialize: empty key");
  }
  if (key.size() < length) {
    throw std::out_of_range("Blowfish::initialize: key shorter than length");
  }

  p_array_ = kPArray;
  s_boxes_ = kSBoxes;

  std::size_t j = 0;
  for (std::size_t i = 0; i < p_array_.size(); ++i) {
    // The first byte has no modulo in the original, so keep the direct read.
    std::array<std::uint8_t, 4> temp{};
    temp[3] = key[j];
    temp[2] = key[(j + 1) % length];
    temp[1] = key[(j + 2) % length];
    temp[0] = key[(j + 3) % length];
    p_array_[i] ^= load_le32(temp.data());
    j = (j + 4) % length;
  }

  std::uint32_t datal = 0;
  std::uint32_t datar = 0;
  for (std::size_t i = 0; i < p_array_.size(); i += 2) {
    const auto block = encipher_block(datal, datar);
    datal = block.first;
    datar = block.second;
    p_array_[i] = datal;
    p_array_[i + 1] = datar;
  }

  for (auto& box : s_boxes_) {
    for (std::size_t j_index = 0; j_index < box.size(); j_index += 2) {
      const auto block = encipher_block(datal, datar);
      datal = block.first;
      datar = block.second;
      box[j_index] = datal;
      box[j_index + 1] = datar;
    }
  }
}

std::size_t Blowfish::output_length(std::size_t length) noexcept {
  return length % 8 == 0 ? length : length + (8 - length % 8);
}

std::pair<std::uint32_t, std::uint32_t> Blowfish::encipher_block(std::uint32_t left,
                                                                std::uint32_t right) const
    noexcept {
  const auto s = [this](std::uint32_t x, std::size_t index) noexcept -> std::uint32_t {
    const std::uint32_t shifted = x >> (24 - (8 * index));
    return s_boxes_[index][shifted & 0xFFU];
  };
  const auto f = [&s](std::uint32_t x) noexcept -> std::uint32_t {
    return (((s(x, 0) + s(x, 1)) ^ s(x, 2)) + s(x, 3));
  };
  const auto round = [this, &f](std::uint32_t& a, std::uint32_t b,
                                std::size_t n) noexcept { a ^= (f(b) ^ p_array_[n]); };

  std::uint32_t xl = left;
  std::uint32_t xr = right;

  xl ^= p_array_[0];
  round(xr, xl, 1);
  round(xl, xr, 2);
  round(xr, xl, 3);
  round(xl, xr, 4);
  round(xr, xl, 5);
  round(xl, xr, 6);
  round(xr, xl, 7);
  round(xl, xr, 8);
  round(xr, xl, 9);
  round(xl, xr, 10);
  round(xr, xl, 11);
  round(xl, xr, 12);
  round(xr, xl, 13);
  round(xl, xr, 14);
  round(xr, xl, 15);
  round(xl, xr, 16);
  xr ^= p_array_[17];

  return {xr, xl};
}

std::pair<std::uint32_t, std::uint32_t> Blowfish::decipher_block(std::uint32_t left,
                                                                std::uint32_t right) const
    noexcept {
  const auto s = [this](std::uint32_t x, std::size_t index) noexcept -> std::uint32_t {
    const std::uint32_t shifted = x >> (24 - (8 * index));
    return s_boxes_[index][shifted & 0xFFU];
  };
  const auto f = [&s](std::uint32_t x) noexcept -> std::uint32_t {
    return (((s(x, 0) + s(x, 1)) ^ s(x, 2)) + s(x, 3));
  };
  const auto round = [this, &f](std::uint32_t& a, std::uint32_t b,
                                std::size_t n) noexcept { a ^= (f(b) ^ p_array_[n]); };

  std::uint32_t xl = left;
  std::uint32_t xr = right;

  xl ^= p_array_[17];
  round(xr, xl, 16);
  round(xl, xr, 15);
  round(xr, xl, 14);
  round(xl, xr, 13);
  round(xr, xl, 12);
  round(xl, xr, 11);
  round(xr, xl, 10);
  round(xl, xr, 9);
  round(xr, xl, 8);
  round(xl, xr, 7);
  round(xr, xl, 6);
  round(xl, xr, 5);
  round(xr, xl, 4);
  round(xl, xr, 3);
  round(xr, xl, 2);
  round(xl, xr, 1);
  xr ^= p_array_[0];

  return {xr, xl};
}

std::optional<std::vector<std::uint8_t>> Blowfish::encode(std::span<const std::uint8_t> stream) const {
  return encode(stream, 0, stream.size());
}

std::optional<std::vector<std::uint8_t>> Blowfish::encode(std::span<const std::uint8_t> stream,
                                                          std::size_t offset,
                                                          std::size_t length) const {
  if (length == 0) {
    return std::nullopt;  // C# returned null for an empty range.
  }
  if (offset > stream.size() || length > stream.size() - offset) {
    throw std::out_of_range("Blowfish::encode: range exceeds the input");
  }

  std::vector<std::uint8_t> workspace(output_length(length), 0);
  for (std::size_t index = 0; index < length; ++index) {
    workspace[index] = stream[offset + index];
  }

  for (std::size_t x = 0; x < workspace.size(); x += 8) {
    const std::uint32_t left = load_le32(workspace.data() + x);
    const std::uint32_t right = load_le32(workspace.data() + x + 4);
    const auto block = encipher_block(left, right);
    store_le32(workspace.data() + x, block.first);
    store_le32(workspace.data() + x + 4, block.second);
  }
  return workspace;
}

std::optional<std::vector<std::uint8_t>> Blowfish::decode(std::span<const std::uint8_t> stream) const {
  return decode(stream, 0, stream.size());
}

std::optional<std::vector<std::uint8_t>> Blowfish::decode(std::span<const std::uint8_t> stream,
                                                          std::size_t offset,
                                                          std::size_t length) const {
  if (length % 8 != 0 || length == 0) {
    return std::nullopt;
  }
  if (offset > stream.size() || length > stream.size() - offset) {
    throw std::out_of_range("Blowfish::decode: range exceeds the input");
  }

  std::vector<std::uint8_t> workspace(length);
  for (std::size_t index = 0; index < length; ++index) {
    workspace[index] = stream[offset + index];
  }

  for (std::size_t x = 0; x < workspace.size(); x += 8) {
    const std::uint32_t left = load_le32(workspace.data() + x);
    const std::uint32_t right = load_le32(workspace.data() + x + 4);
    const auto block = decipher_block(left, right);
    store_le32(workspace.data() + x, block.first);
    store_le32(workspace.data() + x + 4, block.second);
  }
  return workspace;
}

}  // namespace replace::common::crypto
