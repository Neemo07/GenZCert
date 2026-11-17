#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace replace::common {

/// Port of `ByteArrayExtensions.HexDump`. Each line is a 10-wide decimal offset,
/// three spaces, 16 uppercase hex bytes, two spaces, then the ASCII rendering.
/// Line separator is CRLF, matching `Environment.NewLine` on the original platform.
[[nodiscard]] std::string hex_dump(std::span<const std::uint8_t> buffer);

/// Port of `HexDump(buffer, offset, count)`.
/// Throws `std::out_of_range` when `offset + count` exceeds `buffer.size()`;
/// the C# original threw `IndexOutOfRangeException` in the same case.
[[nodiscard]] std::string hex_dump(std::span<const std::uint8_t> buffer, std::size_t offset,
                                   std::size_t count);

}  // namespace replace::common
