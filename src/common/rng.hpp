#pragma once

#include <cstdint>
#include <span>

namespace replace::common {

/// Byte source for the handshake material. The C# code used the static
/// `System.Random` instance; the port injects the source so tests can be
/// deterministic and production can use the OS CSPRNG (PRD D-8).
class RandomSource {
 public:
  RandomSource() = default;
  RandomSource(const RandomSource&) = delete;
  RandomSource& operator=(const RandomSource&) = delete;
  virtual ~RandomSource() = default;

  /// Fills `destination` completely.
  virtual void next_bytes(std::span<std::uint8_t> destination) = 0;

  /// The four helpers below mirror `NextUInt8/16/32/64`: a little-endian draw
  /// of the full width, with `next_u8` keeping only the low byte of a 16-bit
  /// draw so the byte consumption order matches the original.
  [[nodiscard]] std::uint8_t next_u8();
  [[nodiscard]] std::uint16_t next_u16();
  [[nodiscard]] std::uint32_t next_u32();
  [[nodiscard]] std::uint64_t next_u64();
};

/// Operating-system CSPRNG: `BCryptGenRandom` on Windows, `std::random_device`
/// elsewhere or when the call fails.
class OsRandomSource final : public RandomSource {
 public:
  void next_bytes(std::span<std::uint8_t> destination) override;
};

/// Process-wide OS source used by the default `SecurityManager` constructor.
[[nodiscard]] RandomSource& shared_random_source();

/// Deterministic splitmix64 stream. Test-only: never use for security material.
class DeterministicRandomSource final : public RandomSource {
 public:
  explicit DeterministicRandomSource(std::uint64_t seed = 0x0123456789ABCDEFULL);

  void next_bytes(std::span<std::uint8_t> destination) override;

 private:
  std::uint64_t state_;
};

}  // namespace replace::common
