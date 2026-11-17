#include "common/rng.hpp"

#include "common/util/endian.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <random>
#include <stdexcept>

#ifdef _WIN32
#include <windows.h>

#include <bcrypt.h>
#endif

namespace replace::common {
namespace {

[[nodiscard]] std::uint64_t splitmix64(std::uint64_t& state) noexcept {
  state += 0x9E3779B97F4A7C15ULL;
  std::uint64_t value = state;
  value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ULL;
  value = (value ^ (value >> 27)) * 0x94D049BB133111EBULL;
  return value ^ (value >> 31);
}

#ifdef _WIN32
void system_random(std::span<std::uint8_t> destination) {
  while (!destination.empty()) {
    const auto chunk = static_cast<ULONG>(destination.size() > 0x10000 ? 0x10000 : destination.size());
    const NTSTATUS status = ::BCryptGenRandom(nullptr, destination.data(), chunk,
                                              BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (status < 0) {
      throw std::runtime_error("BCryptGenRandom failed");
    }
    destination = destination.subspan(chunk);
  }
}
#else
void system_random(std::span<std::uint8_t> destination) {
  std::random_device device;
  for (std::uint8_t& byte : destination) {
    byte = static_cast<std::uint8_t>(device());
  }
}
#endif

}  // namespace

std::uint8_t RandomSource::next_u8() {
  std::array<std::uint8_t, 2> bytes{};
  next_bytes(bytes);
  return bytes[0];
}

std::uint16_t RandomSource::next_u16() {
  std::array<std::uint8_t, 2> bytes{};
  next_bytes(bytes);
  return load_le16(bytes.data());
}

std::uint32_t RandomSource::next_u32() {
  std::array<std::uint8_t, 4> bytes{};
  next_bytes(bytes);
  return load_le32(bytes.data());
}

std::uint64_t RandomSource::next_u64() {
  std::array<std::uint8_t, 8> bytes{};
  next_bytes(bytes);
  return load_le64(bytes.data());
}

void OsRandomSource::next_bytes(std::span<std::uint8_t> destination) {
  system_random(destination);
}

RandomSource& shared_random_source() {
  static OsRandomSource source;
  return source;
}

DeterministicRandomSource::DeterministicRandomSource(std::uint64_t seed) : state_(seed) {}

void DeterministicRandomSource::next_bytes(std::span<std::uint8_t> destination) {
  while (!destination.empty()) {
    const std::uint64_t value = splitmix64(state_);
    std::array<std::uint8_t, 8> bytes{};
    store_le64(bytes.data(), value);
    const std::size_t count = destination.size() < bytes.size() ? destination.size() : bytes.size();
    for (std::size_t index = 0; index < count; ++index) {
      destination[index] = bytes[index];
    }
    destination = destination.subspan(count);
  }
}

}  // namespace replace::common
