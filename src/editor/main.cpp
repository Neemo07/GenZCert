#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "editor/editor_window.hpp"

#include "editor/editor_model.hpp"

#include "common/log.hpp"
#include "common/version.hpp"

#include <windows.h>

#include <utility>

namespace {

/// The editor is a window application with no console, so every sink is off: a
/// log file per launch would be noise, and nothing else writes one.
void quiet_logging() {
  replace::common::LogOptions options;
  options.console_enabled = false;
  options.file_enabled = false;
  replace::common::configure_logging(options);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command) {
  quiet_logging();

  replace::editor::EditorOptions options;
  options.config_path = replace::editor::config_path();
  options.version = std::string(replace::common::kVersion);

  // `run_editor` fills the form from this path before the window opens, so the
  // first frame already shows the operator's values.
  return replace::editor::run_editor(instance, show_command, std::move(options));
}
