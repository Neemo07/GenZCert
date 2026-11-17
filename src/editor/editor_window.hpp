#pragma once

#include <windows.h>

#include <filesystem>
#include <string>

namespace replace::editor {

/// Everything the window needs before it opens. The entry point resolves the
/// configuration path and reads the file, so the window never guesses at either.
struct EditorOptions final {
  std::filesystem::path config_path;
  /// A problem found while loading, shown in the status bar. The form then opens
  /// empty so the operator can fill it in rather than being blocked.
  std::string startup_note;
  /// Printed in the header.
  std::string version;
};

/// Opens the editor window and pumps messages until it closes. Returns the
/// process exit code.
[[nodiscard]] int run_editor(HINSTANCE instance, int show_command, EditorOptions options);

}  // namespace replace::editor
