#include "common/net/packet.hpp"

#include "common/util/endian.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace replace::common {
namespace {

constexpr std::string_view kWriteLocked = "Cannot Write to a locked Packet.";
constexpr std::string_view kReadUnlocked = "Cannot Read from an unlocked Packet.";

// Windows-1252 0x80..0x9F -> Unicode, as reported by .NET Framework
// Encoding.GetEncoding(1252). Every other byte maps to U+00xx.
constexpr std::array<char16_t, 32> kCp1252ToUnicode = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
    0x2039, 0x0152, 0x008D, 0x017D, 0x008F, 0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
    0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178,
};

// Unicode U+0080..U+009F -> Windows-1252 byte. .NET maps the unassigned
// control characters to '?', which is why 0x80 (Euro) does not round trip.
constexpr std::array<std::uint8_t, 32> kUnicodeToCp1252Control = {
    0x3F, 0x81, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F,
    0x3F, 0x3F, 0x8D, 0x3F, 0x8F, 0x90, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F,
    0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x3F, 0x9D, 0x3F, 0x3F,
};

[[nodiscard]] char16_t cp1252_to_unicode(std::uint8_t byte) noexcept {
  if (byte >= 0x80 && byte <= 0x9F) {
    return kCp1252ToUnicode[byte - 0x80];
  }
  return static_cast<char16_t>(byte);
}

[[nodiscard]] std::uint8_t unicode_to_cp1252(char16_t unit) noexcept {
  const auto value = static_cast<std::uint32_t>(unit);
  if (value < 0x80 || (value >= 0xA0 && value <= 0xFF)) {
    return static_cast<std::uint8_t>(value);
  }
  if (value >= 0x80 && value <= 0x9F) {
    return kUnicodeToCp1252Control[value - 0x80];
  }
  switch (value) {
    case 0x20AC: return 0x80;
    case 0x201A: return 0x82;
    case 0x0192: return 0x83;
    case 0x201E: return 0x84;
    case 0x2026: return 0x85;
    case 0x2020: return 0x86;
    case 0x2021: return 0x87;
    case 0x02C6: return 0x88;
    case 0x2030: return 0x89;
    case 0x0160: return 0x8A;
    case 0x2039: return 0x8B;
    case 0x0152: return 0x8C;
    case 0x017D: return 0x8E;
    case 0x2018: return 0x91;
    case 0x2019: return 0x92;
    case 0x201C: return 0x93;
    case 0x201D: return 0x94;
    case 0x2022: return 0x95;
    case 0x2013: return 0x96;
    case 0x2014: return 0x97;
    case 0x02DC: return 0x98;
    case 0x2122: return 0x99;
    case 0x0161: return 0x9A;
    case 0x203A: return 0x9B;
    case 0x0153: return 0x9C;
    case 0x017E: return 0x9E;
    case 0x0178: return 0x9F;
    default: return 0x3F;  // .NET replacement character.
  }
}

/// .NET Framework UTF-7 decoding of raw bytes: bytes above 0x7F pass through as
/// U+00xx, `+` starts a base64 run, `-` terminates it (and is consumed), any
/// other non-base64 byte terminates it without being consumed. Trailing bits
/// that do not fill a 16-bit unit are dropped, matching the observed oracle.
[[nodiscard]] std::u16string utf7_decode(std::string_view bytes) {
  const auto sextet = [](char value) -> int {
    if (value >= 'A' && value <= 'Z') {
      return value - 'A';
    }
    if (value >= 'a' && value <= 'z') {
      return value - 'a' + 26;
    }
    if (value >= '0' && value <= '9') {
      return value - '0' + 52;
    }
    if (value == '+') {
      return 62;
    }
    if (value == '/') {
      return 63;
    }
    return -1;
  };

  std::u16string units;
  units.reserve(bytes.size());
  std::size_t index = 0;
  while (index < bytes.size()) {
    const auto raw = static_cast<std::uint8_t>(bytes[index]);
    if (raw != static_cast<std::uint8_t>('+')) {
      units.push_back(static_cast<char16_t>(raw));
      ++index;
      continue;
    }

    ++index;
    // "+-" is the UTF-7 escape for a literal '+', not an empty shift run.
    if (index < bytes.size() && bytes[index] == '-') {
      units.push_back(u'+');
      ++index;
      continue;
    }
    std::uint32_t bits = 0;
    std::size_t bit_count = 0;
    while (index < bytes.size()) {
      const int value = sextet(bytes[index]);
      if (value < 0) {
        break;
      }
      bits = (bits << 6) | static_cast<std::uint32_t>(value);
      bit_count += 6;
      if (bit_count >= 16) {
        bit_count -= 16;
        units.push_back(static_cast<char16_t>((bits >> bit_count) & 0xFFFFU));
        bits &= (1U << bit_count) - 1U;
      }
      ++index;
    }
    if (index < bytes.size() && bytes[index] == '-') {
      ++index;
    }
  }
  return units;
}

}  // namespace

Packet::Packet(std::uint16_t opcode) : opcode_(opcode) {}

Packet::Packet(std::uint16_t opcode, bool encrypted)
    : opcode_(opcode), encrypted_(encrypted) {}

Packet::Packet(std::uint16_t opcode, bool encrypted, bool massive)
    : opcode_(opcode), encrypted_(encrypted), massive_(massive) {
  if (encrypted && massive) {
    throw PacketException("[Packet::ctor] Packets cannot both be massive and encrypted!");
  }
}

Packet::Packet(std::uint16_t opcode, bool encrypted, bool massive,
               std::span<const std::uint8_t> bytes)
    : opcode_(opcode), encrypted_(encrypted), massive_(massive), bytes_(bytes.begin(), bytes.end()) {
  if (encrypted && massive) {
    throw PacketException("[Packet::ctor] Packets cannot both be massive and encrypted!");
  }
}

Packet::Packet(std::uint16_t opcode, bool encrypted, bool massive,
               std::span<const std::uint8_t> bytes, std::size_t offset, std::size_t length)
    : opcode_(opcode), encrypted_(encrypted), massive_(massive) {
  if (encrypted && massive) {
    throw PacketException("[Packet::ctor] Packets cannot both be massive and encrypted!");
  }
  if (offset > bytes.size() || length > bytes.size() - offset) {
    throw std::out_of_range("Packet: constructor range exceeds the buffer");
  }
  bytes_.assign(bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                bytes.begin() + static_cast<std::ptrdiff_t>(offset + length));
}

Packet::Packet(const Packet& other)
    : opcode_(other.opcode_),
      encrypted_(other.encrypted_),
      massive_(other.massive_),
      locked_(other.locked_),
      bytes_(other.bytes_) {}

std::string Packet::hex_code() const {
  static constexpr char kDigits[] = "0123456789ABCDEF";
  std::string text(4, '0');
  text[0] = kDigits[(opcode_ >> 12) & 0xF];
  text[1] = kDigits[(opcode_ >> 8) & 0xF];
  text[2] = kDigits[(opcode_ >> 4) & 0xF];
  text[3] = kDigits[opcode_ & 0xF];
  return text;
}

void Packet::lock() {
  if (!locked_) {
    locked_ = true;
    position_ = 0;
  }
}

void Packet::require_unlocked(char const* message) const {
  if (locked_) {
    throw PacketException(message);
  }
}

void Packet::require_locked(char const* message) const {
  if (!locked_) {
    throw PacketException(message);
  }
}

std::span<const std::uint8_t> Packet::take(std::size_t count) {
  const std::size_t available = bytes_.size() - position_;
  if (count > available) {
    throw std::out_of_range("Packet: read past the end");
  }
  const auto view = std::span<const std::uint8_t>(bytes_).subspan(position_, count);
  position_ += count;
  return view;
}

bool Packet::read_bool() {
  require_locked(kReadUnlocked.data());
  return take(1)[0] != 0;
}

std::uint8_t Packet::read_byte() {
  require_locked(kReadUnlocked.data());
  return take(1)[0];
}

std::int8_t Packet::read_sbyte() { return static_cast<std::int8_t>(read_byte()); }

std::uint16_t Packet::read_ushort() {
  require_locked(kReadUnlocked.data());
  return load_le16(take(2).data());
}

std::int16_t Packet::read_short() { return static_cast<std::int16_t>(read_ushort()); }

std::uint32_t Packet::read_uint() {
  require_locked(kReadUnlocked.data());
  return load_le32(take(4).data());
}

std::int32_t Packet::read_int() { return static_cast<std::int32_t>(read_uint()); }

std::uint64_t Packet::read_ulong() {
  require_locked(kReadUnlocked.data());
  return load_le64(take(8).data());
}

std::int64_t Packet::read_long() { return static_cast<std::int64_t>(read_ulong()); }

float Packet::read_float() { return std::bit_cast<float>(read_uint()); }

double Packet::read_double() { return std::bit_cast<double>(read_ulong()); }

std::string Packet::read_ascii(std::uint32_t code_page) {
  if (code_page != 1252) {
    throw std::invalid_argument("Packet::read_ascii: only code page 1252 is supported");
  }
  require_locked(kReadUnlocked.data());
  const std::uint16_t length = load_le16(take(2).data());
  const auto payload = read_bytes(length);
  return std::string(payload.begin(), payload.end());
}

std::string Packet::read_unicode() {
  require_locked(kReadUnlocked.data());
  const std::uint16_t length = load_le16(take(2).data());
  const auto payload = read_bytes(static_cast<std::size_t>(length) * 2);
  std::string text;
  text.reserve(payload.size() / 2);
  for (std::size_t index = 0; index + 1 < payload.size(); index += 2) {
    text.push_back(static_cast<char>(unicode_to_cp1252(load_le16(payload.data() + index))));
  }
  return text;
}

std::vector<std::uint8_t> Packet::read_bytes(std::size_t count) {
  require_locked(kReadUnlocked.data());
  const std::size_t available = bytes_.size() - position_;
  const std::size_t taken = count < available ? count : available;
  std::vector<std::uint8_t> out(bytes_.begin() + static_cast<std::ptrdiff_t>(position_),
                                bytes_.begin() + static_cast<std::ptrdiff_t>(position_ + taken));
  position_ += taken;
  return out;
}

std::vector<std::uint8_t> Packet::read_byte_array(std::size_t count) {
  require_locked(kReadUnlocked.data());
  const auto view = take(count);
  return std::vector<std::uint8_t>(view.begin(), view.end());
}

void Packet::write_bool(bool value) {
  require_unlocked(kWriteLocked.data());
  bytes_.push_back(value ? std::uint8_t{1} : std::uint8_t{0});
}

void Packet::write_byte(std::uint8_t value) {
  require_unlocked(kWriteLocked.data());
  bytes_.push_back(value);
}

void Packet::write_sbyte(std::int8_t value) {
  write_byte(static_cast<std::uint8_t>(value));
}

void Packet::write_ushort(std::uint16_t value) {
  require_unlocked(kWriteLocked.data());
  const std::size_t offset = bytes_.size();
  bytes_.resize(offset + 2);
  store_le16(bytes_.data() + offset, value);
}

void Packet::write_short(std::int16_t value) {
  write_ushort(static_cast<std::uint16_t>(value));
}

void Packet::write_uint(std::uint32_t value) {
  require_unlocked(kWriteLocked.data());
  const std::size_t offset = bytes_.size();
  bytes_.resize(offset + 4);
  store_le32(bytes_.data() + offset, value);
}

void Packet::write_int(std::int32_t value) {
  write_uint(static_cast<std::uint32_t>(value));
}

void Packet::write_ulong(std::uint64_t value) {
  require_unlocked(kWriteLocked.data());
  const std::size_t offset = bytes_.size();
  bytes_.resize(offset + 8);
  store_le64(bytes_.data() + offset, value);
}

void Packet::write_long(std::int64_t value) {
  write_ulong(static_cast<std::uint64_t>(value));
}

void Packet::write_float(float value) { write_uint(std::bit_cast<std::uint32_t>(value)); }

void Packet::write_double(double value) { write_ulong(std::bit_cast<std::uint64_t>(value)); }

void Packet::write_ascii(std::string_view value, std::uint32_t code_page) {
  if (code_page != 1252) {
    throw std::invalid_argument("Packet::write_ascii: only code page 1252 is supported");
  }
  require_unlocked(kWriteLocked.data());

  const std::u16string decoded = utf7_decode(value);
  std::string encoded;
  encoded.reserve(decoded.size());
  for (const char16_t unit : decoded) {
    encoded.push_back(static_cast<char>(unicode_to_cp1252(unit)));
  }

  const auto length = static_cast<std::uint16_t>(encoded.size());
  write_ushort(length);
  bytes_.insert(bytes_.end(), encoded.begin(), encoded.end());
}

void Packet::write_unicode(std::string_view value) {
  require_unlocked(kWriteLocked.data());
  const auto count = static_cast<std::uint16_t>(value.size());
  write_ushort(count);
  const std::size_t offset = bytes_.size();
  bytes_.resize(offset + (value.size() * 2));
  for (std::size_t index = 0; index < value.size(); ++index) {
    store_le16(bytes_.data() + offset + (index * 2),
               cp1252_to_unicode(static_cast<std::uint8_t>(value[index])));
  }
}

void Packet::write_bytes(std::span<const std::uint8_t> value) {
  require_unlocked(kWriteLocked.data());
  bytes_.insert(bytes_.end(), value.begin(), value.end());
}

void Packet::write_bytes(std::span<const std::uint8_t> value, std::size_t offset,
                         std::size_t length) {
  if (offset > value.size() || length > value.size() - offset) {
    throw std::out_of_range("Packet::write_bytes: range exceeds the input");
  }
  write_bytes(value.subspan(offset, length));
}

}  // namespace replace::common
