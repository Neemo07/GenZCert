#pragma once

#include <string_view>

namespace replace::common {

/// The product version. Both window titles, the dashboard's `Application` tab,
/// and the editor's sidebar print it, so a screenshot names the build it came
/// from. Keep in step with `project(GenZCert VERSION ...)` in CMakeLists.txt.
inline constexpr std::string_view kVersion = "1.2.0";

}  // namespace replace::common
