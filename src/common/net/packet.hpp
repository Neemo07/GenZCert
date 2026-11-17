#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace replace::common {

/// Port of `Replace.Common.Security.PacketException`.
class PacketException : public std::runtime_error {
 public:
  explicit PacketException(const std::string& message) : std::runtime_error(message) {}
};

/// Port of `Replace.Common.Security.Packet`. Bytes are the only currency: strings
/// are CP1252 byte strings, exactly as they travel on the wire.
class Packet final {
 public:
  explicit Packet(std::uint16_t opcode);
  Packet(std::uint16_t opcode, bool encrypted);
  Packet(std::uint16_t opcode, bool encrypted, bool massive);
  Packet(std::uint16_t opcode, bool encrypted, bool massive, std::span<const std::uint8_t> bytes);
  Packet(std::uint16_t opcode, bool encrypted, bool massive, std::span<const std::uint8_t> bytes,
         std::size_t offset, std::size_t length);

  /// Copy follows the C# copy constructor: a locked packet copies its read
  /// buffer and restarts reading at offset 0; an unlocked one copies the payload.
  Packet(const Packet& other);
  Packet& operator=(const Packet&) = delete;
  Packet(Packet&&) noexcept = default;
  Packet& operator=(Packet&&) noexcept = default;
  ~Packet() = default;

  [[nodiscard]] std::uint8_t type() const noexcept {
    return static_cast<std::uint8_t>((opcode_ >> 12) & 0xFF);
  }
  [[nodiscard]] std::uint16_t opcode() const noexcept { return opcode_; }
  [[nodiscard]] std::string hex_code() const;
  [[nodiscard]] bool encrypted() const noexcept { return encrypted_; }
  [[nodiscard]] bool massive() const noexcept { return massive_; }
  [[nodiscard]] bool locked() const noexcept { return locked_; }

  /// Port of `GetBytes`.
  [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept { return bytes_; }

  /// Port of `Lock`: freezes the payload and makes it readable.
  void lock();

  [[nodiscard]] bool read_bool();
  [[nodiscard]] std::uint8_t read_byte();
  [[nodiscard]] std::int8_t read_sbyte();
  [[nodiscard]] std::uint16_t read_ushort();
  [[nodiscard]] std::int16_t read_short();
  [[nodiscard]] std::uint32_t read_uint();
  [[nodiscard]] std::int32_t read_int();
  [[nodiscard]] std::uint64_t read_ulong();
  [[nodiscard]] std::int64_t read_long();
  [[nodiscard]] float read_float();
  [[nodiscard]] double read_double();

  /// Reads a `ushort` byte count, then that many bytes, and returns them as a
  /// CP1252 byte string. Only code page 1252 is supported; the original accepted
  /// any installed page, but no call site uses another one.
  [[nodiscard]] std::string read_ascii(std::uint32_t code_page = 1252);

  /// Reads a `ushort` UTF-16 unit count, then that many UTF-16LE units, and
  /// returns the CP1252 byte string; code points outside CP1252 become '?'.
  [[nodiscard]] std::string read_unicode();

  /// Port of `ReadBytes`: clamps to the bytes left, like `BinaryReader.ReadBytes`.
  [[nodiscard]] std::vector<std::uint8_t> read_bytes(std::size_t count);

  /// Port of `ReadByteArray`: always returns exactly `count` bytes or throws.
  [[nodiscard]] std::vector<std::uint8_t> read_byte_array(std::size_t count);

  void write_bool(bool value);
  void write_byte(std::uint8_t value);
  void write_sbyte(std::int8_t value);
  void write_ushort(std::uint16_t value);
  void write_short(std::int16_t value);
  void write_uint(std::uint32_t value);
  void write_int(std::int32_t value);
  void write_ulong(std::uint64_t value);
  void write_long(std::int64_t value);
  void write_float(float value);
  void write_double(double value);

  /// Port of `WriteAscii`: CP1252 -> UTF-7 decode -> CP1252, then a `ushort`
  /// length prefix. Reproduces the original byte mangling, including the
  /// dropped `+` sequences.
  void write_ascii(std::string_view value, std::uint32_t code_page = 1252);

  /// Port of `WriteUnicode`: CP1252 -> UTF-16LE, prefixed with the unit count.
  void write_unicode(std::string_view value);

  /// Port of the raw `_writer.Write(byte[])` path used by `WriteMarshalled`.
  void write_bytes(std::span<const std::uint8_t> value);
  void write_bytes(std::span<const std::uint8_t> value, std::size_t offset, std::size_t length);

 private:
  void require_unlocked(char const* action) const;
  void require_locked(char const* action) const;
  [[nodiscard]] std::span<const std::uint8_t> take(std::size_t count);

  std::uint16_t opcode_ = 0;
  bool encrypted_ = false;
  bool massive_ = false;
  bool locked_ = false;
  std::size_t position_ = 0;
  std::vector<std::uint8_t> bytes_;
};

}  // namespace replace::common
