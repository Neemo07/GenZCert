#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace replace::common::billing {

/// RFC 1321 MD5. Present only because the billing checksum on the wire is MD5;
/// nothing security-relevant is protected by it.
[[nodiscard]] std::array<std::uint8_t, 16> md5(std::span<const std::uint8_t> data);

/// Lowercase hex, as `hash[i].ToString("x2")` produced it.
[[nodiscard]] std::string md5_hex_lower(std::span<const std::uint8_t> data);

/// Convenience overload for byte strings.
[[nodiscard]] std::string md5_hex_lower(std::string_view text);

}  // namespace replace::common::billing
