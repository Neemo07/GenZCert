#pragma once

#include <string>
#include <string_view>

namespace replace::common {

/// Masks credentials in text that is about to leave the process: a log line, the
/// dashboard's panels, or an error message.
///
/// The rules are deliberately conservative. A line is scanned for
/// `Password=`, `PWD=`, `User ID=`, `UID=`, `Data Source=`, `Server=` and the
/// other connection-string keywords, and the value after each is replaced with
/// `***`. Protected (`dpapi:`) blobs are masked too, because a ciphertext that
/// can be replayed is still worth stealing.
///
/// Text with no keyword is returned unchanged, so ordinary log lines are not
/// mangled and the cost stays proportional to the line.
[[nodiscard]] std::string redact(std::string_view text);

/// `redact`, but never throws and returns a fixed marker on allocation failure.
/// Used on log paths where an exception would take the server down.
[[nodiscard]] std::string redact_noexcept(std::string_view text) noexcept;

}  // namespace replace::common
