#include "common/util/hex.hpp"

#include <stdexcept>
#include <string>
#include <string_view>

namespace replace::common {
namespace {

constexpr std::size_t kBytesPerLine = 16;
constexpr std::string_view kHexDigits = "0123456789ABCDEF";

// `{0:d10}` pads with leading zeros, not spaces.
void append_decimal_padded(std::string& out, std::size_t value) {
  char digits[24]{};
  std::size_t count = 0;
  do {
    digits[count++] = static_cast<char>('0' + (value % 10));
    value /= 10;
  } while (value != 0);
  for (std::size_t index = count; index < 10; ++index) {
    out.push_back('0');
  }
  while (count > 0) {
    out.push_back(digits[--count]);
  }
}

void append_hex_byte(std::string& out, std::uint8_t byte) {
  out.push_back(kHexDigits[byte >> 4]);
  out.push_back(kHexDigits[byte & 0x0F]);
}

// C# appends `(char)byte` when `Char.IsControl` is false. Bytes 0x00-0x1F and
// 0x7F-0x9F are controls; 0xA0-0xFF are Latin-1 characters, kept as UTF-8 here.
void append_printable(std::string& out, std::uint8_t byte) {
  if (byte < 0x20 || (byte >= 0x7F && byte <= 0x9F)) {
    out.push_back('.');
    return;
  }
  if (byte < 0x7F) {
    out.push_back(static_cast<char>(byte));
    return;
  }
  out.push_back(static_cast<char>(0xC0 | (byte >> 6)));
  out.push_back(static_cast<char>(0x80 | (byte & 0x3F)));
}

}  // namespace

std::string hex_dump(std::span<const std::uint8_t> buffer) {
  return hex_dump(buffer, 0, buffer.size());
}

std::string hex_dump(std::span<const std::uint8_t> buffer, std::size_t offset, std::size_t count) {
  if (offset > buffer.size() || count > buffer.size() - offset) {
    throw std::out_of_range("hex_dump: offset + count exceeds the buffer size");
  }

  std::size_t length = count;
  if (length % kBytesPerLine != 0) {
    length += kBytesPerLine - length % kBytesPerLine;
  }

  std::string output;
  output.reserve(((length + 1) / kBytesPerLine) * 80 + 8);
  std::string ascii;
  ascii.reserve(kBytesPerLine);

  for (std::size_t x = 0; x <= length; ++x) {
    if (x % kBytesPerLine == 0) {
      if (x > 0) {
        output.append("  ");
        output.append(ascii);
        output.append("\r\n");
        ascii.clear();
      }
      if (x != length) {
        append_decimal_padded(output, x);
        output.append("   ");
      }
    }
    if (x < count) {
      const std::uint8_t byte = buffer[offset + x];
      append_hex_byte(output, byte);
      output.push_back(' ');
      append_printable(ascii, byte);
    } else {
      output.append("   ");
      ascii.push_back('.');
    }
  }
  return output;
}

}  // namespace replace::common
