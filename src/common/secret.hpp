#pragma once

#include <stdexcept>
#include <string>
#include <string_view>

namespace replace::common::secret {

/// A secret could not be protected or revealed. The message never contains the
/// secret itself.
class SecretError final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

/// Marks a value that `protect` produced. The prefix is part of the on-disk
/// format, so a configuration file that predates encryption keeps working: a
/// value without it is treated as plaintext.
inline constexpr std::string_view kProtectedPrefix = "dpapi:";

/// True when `text` carries the protected-value prefix.
[[nodiscard]] bool is_protected(std::string_view text) noexcept;

/// Encrypts `plaintext` and returns `dpapi:` followed by base64. Windows only:
/// the result is bound to the current user on the current machine through DPAPI,
/// so a copied configuration file cannot be read elsewhere. Throws
/// `SecretError` on failure, and on a platform with no DPAPI.
[[nodiscard]] std::string protect(std::string_view plaintext);

/// Reverses `protect`. A value without the prefix is returned unchanged, which is
/// what lets a hand-written plaintext configuration keep working.
[[nodiscard]] std::string reveal(std::string_view text);

/// `reveal` when the value is protected, otherwise `protect`. Used when saving, so
/// re-saving an already-protected file does not encrypt an encrypted blob.
[[nodiscard]] std::string protect_if_needed(std::string_view text);

}  // namespace replace::common::secret
