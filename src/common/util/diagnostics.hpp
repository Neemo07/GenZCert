#pragma once

#include <source_location>
#include <string_view>

namespace replace::common {

/// Stand-in for `Caller.GetMemberName()`. Returns the compiler's qualified
/// function name for the call site, which is enough to identify the caller in a
/// log line; it is not byte-identical to the C# member name.
[[nodiscard]] constexpr std::string_view current_function(
    const std::source_location& location = std::source_location::current()) noexcept {
  return location.function_name();
}

}  // namespace replace::common
