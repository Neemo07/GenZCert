#include "common/secret.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <dpapi.h>
#endif

namespace replace::common::secret {
namespace {

/// Base64, so the ciphertext survives a JSON string without escapes. Written
/// here rather than pulled from a library because the project has no third-party
/// dependencies (AGENTS.md §2).
constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

[[nodiscard]] std::string to_base64(const std::vector<std::uint8_t>& bytes) {
  std::string out;
  out.reserve((bytes.size() + 2) / 3 * 4);
  std::size_t index = 0;
  while (index + 2 < bytes.size()) {
    const std::uint32_t block = (static_cast<std::uint32_t>(bytes[index]) << 16U) |
                                (static_cast<std::uint32_t>(bytes[index + 1]) << 8U) |
                                static_cast<std::uint32_t>(bytes[index + 2]);
    out.push_back(kAlphabet[(block >> 18U) & 0x3FU]);
    out.push_back(kAlphabet[(block >> 12U) & 0x3FU]);
    out.push_back(kAlphabet[(block >> 6U) & 0x3FU]);
    out.push_back(kAlphabet[block & 0x3FU]);
    index += 3;
  }
  const std::size_t remaining = bytes.size() - index;
  if (remaining == 1) {
    const std::uint32_t block = static_cast<std::uint32_t>(bytes[index]) << 16U;
    out.push_back(kAlphabet[(block >> 18U) & 0x3FU]);
    out.push_back(kAlphabet[(block >> 12U) & 0x3FU]);
    out.append("==");
  } else if (remaining == 2) {
    const std::uint32_t block = (static_cast<std::uint32_t>(bytes[index]) << 16U) |
                                (static_cast<std::uint32_t>(bytes[index + 1]) << 8U);
    out.push_back(kAlphabet[(block >> 18U) & 0x3FU]);
    out.push_back(kAlphabet[(block >> 12U) & 0x3FU]);
    out.push_back(kAlphabet[(block >> 6U) & 0x3FU]);
    out.push_back('=');
  }
  return out;
}

[[nodiscard]] int base64_index(char character) {
  if (character >= 'A' && character <= 'Z') {
    return character - 'A';
  }
  if (character >= 'a' && character <= 'z') {
    return character - 'a' + 26;
  }
  if (character >= '0' && character <= '9') {
    return character - '0' + 52;
  }
  if (character == '+') {
    return 62;
  }
  if (character == '/') {
    return 63;
  }
  return -1;
}

/// Decodes base64, skipping `=` padding. Throws on a byte outside the alphabet so
/// a corrupted blob is reported instead of silently producing garbage.
[[nodiscard]] std::vector<std::uint8_t> from_base64(std::string_view text) {
  std::vector<std::uint8_t> bytes;
  bytes.reserve(text.size() / 4 * 3);
  std::uint32_t block = 0;
  int bits = 0;
  for (const char character : text) {
    if (character == '=') {
      break;
    }
    const int value = base64_index(character);
    if (value < 0) {
      throw SecretError("protected value is not valid base64");
    }
    block = (block << 6U) | static_cast<std::uint32_t>(value);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      bytes.push_back(static_cast<std::uint8_t>((block >> static_cast<unsigned>(bits)) & 0xFFU));
    }
  }
  return bytes;
}

}  // namespace

bool is_protected(std::string_view text) noexcept {
  // `>=`, not `>`: a value of exactly the prefix is a corrupted protected value,
  // not plaintext. Treating it as plaintext would silently hand `dpapi:` to the
  // driver as if it were a connection string.
  return text.size() >= kProtectedPrefix.size() &&
         text.substr(0, kProtectedPrefix.size()) == kProtectedPrefix;
}

#if defined(_WIN32)

std::string protect(std::string_view plaintext) {
  if (plaintext.empty()) {
    return {};
  }
  DATA_BLOB input{};
  input.cbData = static_cast<DWORD>(plaintext.size());
  // `CryptProtectData` takes a non-const pointer but does not modify the input.
  input.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plaintext.data()));

  DATA_BLOB output{};
  // The description is what the Windows credential UI would show. It never
  // contains the secret itself.
  const wchar_t kDescription[] = L"GenZCert configuration secret";
  if (CryptProtectData(&input, kDescription, nullptr, nullptr, nullptr,
                       CRYPTPROTECT_UI_FORBIDDEN, &output) == FALSE) {
    throw SecretError("CryptProtectData failed");
  }

  std::vector<std::uint8_t> bytes(output.pbData, output.pbData + output.cbData);
  LocalFree(output.pbData);
  return std::string(kProtectedPrefix) + to_base64(bytes);
}

std::string reveal(std::string_view text) {
  if (!is_protected(text)) {
    return std::string(text);
  }
  const std::vector<std::uint8_t> bytes =
      from_base64(text.substr(kProtectedPrefix.size()));
  if (bytes.empty()) {
    throw SecretError("protected value is empty");
  }

  DATA_BLOB input{};
  input.cbData = static_cast<DWORD>(bytes.size());
  input.pbData = const_cast<BYTE*>(bytes.data());

  DATA_BLOB output{};
  // `CRYPTPROTECT_UI_FORBIDDEN` keeps a headless launch from opening a prompt,
  // which would hang the server waiting for a click nobody sees.
  if (CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr,
                         CRYPTPROTECT_UI_FORBIDDEN, &output) == FALSE) {
    // The usual cause is a file copied from another machine or user account, so
    // the message names that instead of only the API.
    throw SecretError(
        "cannot decrypt a protected value: it was encrypted for another Windows "
        "user or machine, or the file was modified");
  }

  std::string plain(reinterpret_cast<const char*>(output.pbData), output.cbData);
  LocalFree(output.pbData);
  return plain;
}

#else

std::string protect(std::string_view) {
  throw SecretError("configuration encryption needs Windows DPAPI");
}

std::string reveal(std::string_view text) {
  if (!is_protected(text)) {
    return std::string(text);
  }
  throw SecretError("configuration decryption needs Windows DPAPI");
}

#endif

std::string protect_if_needed(std::string_view text) {
  return is_protected(text) ? std::string(text) : protect(text);
}

}  // namespace replace::common::secret
