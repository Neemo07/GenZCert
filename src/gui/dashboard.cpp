#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "gui/dashboard.hpp"

#include "gui/cluster_layout.hpp"

#include "common/config/json.hpp"
#include "common/redact.hpp"
#include "common/version.hpp"

#include <commdlg.h>
#include <tlhelp32.h>
#include <d2d1.h>
#include <d2d1helper.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <windowsx.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using replace::gui::ClusterEdge;
using replace::gui::ClusterLayout;
using replace::gui::ClusterSnapshot;
using replace::gui::DashboardOptions;
using replace::gui::LayoutNode;
using replace::gui::TopologySource;

constexpr wchar_t kWindowClass[] = L"GenZCertClusterDashboard";
constexpr UINT kSnapshotReady = WM_APP + 1;
constexpr UINT kLogLine = WM_APP + 2;
constexpr UINT kBrowseRequest = WM_APP + 3;
constexpr int kNoBody = -1;
/// SMC is an external tool, not a certification body. It uses a reserved key in
/// the module-state maps and in the deferred `Browse` message.
constexpr int kSmcBodyId = -2;
constexpr UINT_PTR kClockTimer = 1;
/// One-shot timer that spaces `Start all` launches out.
constexpr UINT_PTR kStartAllTimer = 2;
/// Gap between two `Start all` launches, in milliseconds.
constexpr UINT kStartAllDelayMs = 3000;
/// Backstop lifetime of a map banner, longer than a reload should take. The banner
/// is normally cleared by the task finishing or by its own explicit timeout.
constexpr ULONGLONG kNoticeTimeoutMs = 30000;
/// Shortest time a banner stays up. A reload against a small database finishes in
/// well under a second, and a message that flashes once and is gone is not a
/// message: the operator would never read it.
constexpr ULONGLONG kNoticeMinimumMs = 1200;

/// The window that owns the log sink, or nullptr. Guarded by `log_mutex` so a
/// logging thread can hand off a line while the window is being destroyed.
std::mutex log_mutex;
HWND log_window = nullptr;
std::deque<replace::gui::DashboardLogLine> log_backlog;
/// Lines buffered before the window exists; the dashboard drains them at creation
/// so startup messages are not lost.
constexpr std::size_t kMaxBacklog = 512;

/// One node is a monitor glyph with its label underneath, as in the reference
/// cluster control window; the box below is the click target.
constexpr float kNodeWidth = 152.0F;
constexpr float kNodeHeight = 76.0F;
constexpr float kGapX = 112.0F;
constexpr float kGapY = 24.0F;
constexpr float kIconWidth = 46.0F;
constexpr float kIconHeight = 32.0F;

constexpr float kTabHeight = 30.0F;
constexpr float kMetricHeight = 118.0F;
constexpr float kHeaderHeight = kTabHeight + kMetricHeight;
/// The log panel is resizable: it opens at the collapsed height and the operator
/// drags the grip on its top edge, or double-clicks it, to give the log more room.
/// `kLogHeightCollapsed` keeps the rows at the height the panel always had, with
/// `kLogHandleHeight` added for the grip band above the filter row.
constexpr float kLogHandleHeight = 8.0F;
constexpr float kLogHeightCollapsed = 158.0F + kLogHandleHeight;
constexpr float kLogHeightExpanded = 460.0F;
/// The map always keeps this much room, so the panel cannot swallow the tree.
constexpr float kMapMinHeight = 160.0F;
/// One log row, and the width of the scroll bar in the strip to their right.
constexpr float kLogRowHeight = 20.0F;
constexpr float kLogScrollbarWidth = 6.0F;
constexpr float kMinZoom = 0.35F;
constexpr float kMaxZoom = 2.2F;
/// The map opens at 80 % so node captions stay readable; the operator pans or
/// zooms out with the wheel. `F` re-centres at the same scale.
constexpr float kDefaultZoom = 0.8F;

/// Pages behind the three tabs, matching the reference window's Cluster/Server
/// split plus an application page for this process.
enum class Page : int {
  cluster = 0,
  application = 1,
  server = 2,
};

/// One entry of the tab strip. `setting`, `reload`, and `theme` are actions, not
/// pages: `setting` opens the configuration editor beside the server, `reload`
/// re-reads the configuration and the certification database, and `theme` switches
/// the palette. None of them changes the current page.
enum class Tab : int {
  application = 0,
  server = 1,
  setting = 2,
  cluster = 3,
  reload = 4,
  theme = 5,
};

/// Screen rectangle of one tab entry. Drawing and hit-testing share it so a tab
/// cannot be painted where it cannot be clicked.
[[nodiscard]] D2D1_RECT_F tab_rect(Tab tab) {
  switch (tab) {
    case Tab::application:
      return D2D1::RectF(6.0F, 0.0F, 104.0F, kTabHeight);
    case Tab::server:
      return D2D1::RectF(106.0F, 0.0F, 174.0F, kTabHeight);
    case Tab::setting:
      return D2D1::RectF(176.0F, 0.0F, 254.0F, kTabHeight);
    case Tab::cluster:
      // Wide enough that the long title fits at the same font as every other tab,
      // with the page-style padding either side.
      return D2D1::RectF(264.0F, 0.0F, 540.0F, kTabHeight);
    case Tab::reload:
      // Same flat entry as `Setting`: an action, so it sits after the pages and
      // never takes the active fill.
      return D2D1::RectF(548.0F, 0.0F, 620.0F, kTabHeight);
    case Tab::theme:
      // The label reads as the theme it switches to, so it needs room for `Light`.
      return D2D1::RectF(628.0F, 0.0F, 700.0F, kTabHeight);
  }
  return D2D1::RectF();
}

/// Tab entry under the cursor as a `Tab` value, or -1 outside the strip.
[[nodiscard]] int tab_at(D2D1_POINT_2F cursor) {
  if (cursor.y < 0.0F || cursor.y > kTabHeight) {
    return -1;
  }
  for (int index = 0; index <= static_cast<int>(Tab::theme); ++index) {
    const D2D1_RECT_F rect = tab_rect(static_cast<Tab>(index));
    if (cursor.x >= rect.left && cursor.x <= rect.right) {
      return index;
    }
  }
  return -1;
}

/// The chart keeps one sample per second for four minutes, matching the
/// "-228 s ... now" axis of the reference window.
constexpr std::size_t kMaxSamples = 240;
constexpr std::size_t kMaxLogEntries = 200;

struct LogEntry final {
  /// Monotonic id, so a selection survives new lines arriving and old ones being trimmed.
  std::uint64_t id = 0;
  bool warning = false;
  std::wstring text;
  SYSTEMTIME at{};
};

/// What the dashboard knows about one map node beyond the certification graph:
/// the process behind it, launched here or adopted from outside the cluster.
struct ModuleState final {
  bool running = false;
  /// False when the dashboard adopted a process it did not launch. Such a state
  /// has no owned handle, so shutdown never terminates it.
  bool owned = true;
  unsigned long pid = 0;
  HANDLE process = nullptr;
  std::wstring executable;
};

/// The four actions of the node popover, in draw order.
enum class NodeAction : int {
  browse = 0,
  start = 1,
  stop = 2,
  hide = 3,
};

struct App final {
  HWND window = nullptr;
  DashboardOptions options;

  std::thread worker;
  std::mutex mutex;
  std::condition_variable wake;
  bool stopping = false;
  bool refresh_requested = false;
  bool has_pending = false;
  ClusterSnapshot pending_snapshot;
  std::string pending_status;

  ClusterSnapshot snapshot;
  ClusterLayout layout;
  bool live = false;
  std::string status;
  bool view_initialized = false;
  SYSTEMTIME updated{};
  /// GetTickCount64 at window creation, for the uptime row.
  ULONGLONG started_tick = 0;

  /// One-line banner over the map, for an instruction that matters only while a
  /// task runs: `Reload` and `Start all` both take seconds, and the status line at
  /// the bottom of the window is easy to miss. Empty draws nothing.
  std::wstring notice;
  /// GetTickCount64 when `notice` stops being useful. A task that never answers
  /// must not leave the banner on screen, so the clock tick clears it.
  ULONGLONG notice_deadline = 0;
  /// GetTickCount64 before which `notice` must not be cleared, so a task that
  /// finishes instantly still leaves a readable message.
  ULONGLONG notice_hold_until = 0;
  /// True while a `Reload` is waiting for the server to report the result.
  bool reload_pending = false;

  int selected_body = -1;
  int hover_body = -1;
  /// Body whose action popover is open, or -1.
  int popover_body = -1;
  /// Button under the cursor inside the popover, or -1.
  int popover_hot = -1;
  /// SMC is not a map node: its card is opened by the action pill and carries the
  /// same four actions as a monitor card.
  bool smc_card_open = false;
  int smc_card_hot = -1;
  /// Action pill under the cursor on the map (`ActionPill`), or -1 when none.
  int action_hot = -1;
  /// Tab entry under the cursor (`Tab`), or -1 when the pointer is elsewhere.
  int tab_hot = -1;

  /// Bodies `Start all` still has to launch, oldest next, and the running tally.
  /// The chain is driven by `kStartAllTimer` so the window stays responsive.
  std::vector<int> start_all_queue;
  std::size_t start_all_started = 0;
  std::size_t start_all_skipped = 0;

  Page page = Page::cluster;

  /// Active theme. Light is the default look (owner request); the sixth strip
  /// entry switches it and the window chrome follows, so the caption never
  /// disagrees with the content.
  bool dark_theme = false;

  /// Per-node operator state: the process this window started for it.
  std::map<int, ModuleState> modules;
  /// Windows this window hid, keyed by body id. Hiding acts on the module's own
  /// windows, never on the map icon, so the tree stays complete (PRD FR-10).
  std::map<int, std::vector<HWND>> hidden_windows;
  /// Executable chosen through `Browse`, keyed by module name so every instance
  /// of that module starts the same binary, the way the reference window does.
  /// Mirrors `Config/Modules.json`.
  std::map<std::string, std::wstring> module_paths;
  bool module_paths_loaded = false;

  std::vector<LogEntry> log;
  std::deque<std::uint32_t> samples;
  /// Last status string written to the log, so a repeated poll cannot flood it.
  std::string logged_status;
  bool logged_result = false;
  bool has_log_state = false;

  /// Log panel filters. `log_filter` cycles all / notify / warn, and
  /// `log_search_focused` routes keystrokes into `log_search`.
  std::wstring log_search;
  int log_filter = 0;
  bool log_search_focused = false;
  /// Vertical scroll offset of the log rows in logical pixels, measured up from
  /// the bottom of the list. Zero keeps the newest line in the bottom row, which
  /// is the state the panel opens in; a larger value reveals older lines above.
  float log_scroll = 0.0F;
  bool log_drag = false;
  /// Row selection: the ids of the first and last selected line (0 = none). Every
  /// visible line between them, inclusive, is selected. Dragging over rows, shift
  /// click, Ctrl+A and the context menu all work on this range.
  std::uint64_t next_log_id = 1;
  std::uint64_t log_sel_anchor = 0;
  std::uint64_t log_sel_end = 0;
  bool log_select_drag = false;
  /// Height of the log panel. The grip on its top edge drags it, and a double
  /// click there toggles between collapsed and expanded. `log_height` is clamped
  /// against the client area whenever it is read, so the panel can never take the
  /// map's room.
  float log_height = kLogHeightCollapsed;
  bool log_height_drag = false;
  float log_height_drag_origin = 0.0F;
  float log_height_drag_start = 0.0F;

  float zoom = 1.0F;
  D2D1_POINT_2F pan{0.0F, 0.0F};
  /// Set once the operator zooms or pans, so a resize stops refitting and keeps
  /// the view they chose. The fit key and the zoom pill's centre clear it.
  bool manual_view = false;
  /// Layout extents the current fit was computed for, so a later topology that
  /// changes size refits instead of overflowing under the log panel.
  float fitted_width = -1.0F;
  float fitted_height = -1.0F;
  bool dragging = false;
  bool drag_moved = false;
  bool tracking_mouse = false;
  /// Handle of the configuration editor this dashboard started, so a second press
  /// of `Setting` focuses that editor instead of opening another. Owned: closed
  /// when the editor exits or when the dashboard closes.
  HANDLE editor_process = nullptr;
  D2D1_POINT_2F drag_origin{0.0F, 0.0F};
  D2D1_POINT_2F pan_origin{0.0F, 0.0F};

  UINT dpi = 96;

  ComPtr<ID2D1Factory> d2d;
  ComPtr<IDWriteFactory> dwrite;
  ComPtr<ID2D1HwndRenderTarget> target;
  ComPtr<ID2D1SolidColorBrush> solid;
  ComPtr<ID2D1StrokeStyle> dotted;
  ComPtr<ID2D1LinearGradientBrush> map_brush;
  D2D1_SIZE_F gradient_size{0.0F, 0.0F};

  ComPtr<IDWriteTextFormat> fmt_tab;
  ComPtr<IDWriteTextFormat> fmt_chip_label;
  ComPtr<IDWriteTextFormat> fmt_chip_value;
  ComPtr<IDWriteTextFormat> fmt_axis;
  ComPtr<IDWriteTextFormat> fmt_node;
  ComPtr<IDWriteTextFormat> fmt_log_header;
  ComPtr<IDWriteTextFormat> fmt_log_text;
  ComPtr<IDWriteTextFormat> fmt_log_time;
  ComPtr<IDWriteTextFormat> fmt_pill;
  /// Button labels, centred so a pill reads the same whatever its width.
  ComPtr<IDWriteTextFormat> fmt_button;
  ComPtr<IDWriteTextFormat> fmt_hint;
};

[[nodiscard]] D2D1_COLOR_F rgb(std::uint32_t value, float alpha = 1.0F) {
  return D2D1::ColorF(value, alpha);
}

/// One complete theme. The names describe the role, so the drawing code reads the
/// same whatever theme is active and the choice is made in `palette`, not at each
/// call site. Both sets carry the same roles; values match the configuration
/// editor's palettes so the two windows read as one product.
struct Palette final {
  std::uint32_t background;
  std::uint32_t sidebar;
  std::uint32_t card;
  std::uint32_t card_raised;
  std::uint32_t border;
  std::uint32_t border_strong;
  std::uint32_t text;
  std::uint32_t muted;
  std::uint32_t faint;
  std::uint32_t accent;
  /// Accent used as text rather than as a fill, where the accent itself would be
  /// too dark against the panel.
  std::uint32_t accent_text;
  std::uint32_t warning;
  std::uint32_t on_accent;
  std::uint32_t grid;
  std::uint32_t grid_header;
  std::uint32_t active_fill;
  std::uint32_t hover_fill;
  std::uint32_t chip_fill;
  std::uint32_t input_fill;
  std::uint32_t input_fill_idle;
  std::uint32_t placeholder;
  std::uint32_t pill_fill;
  std::uint32_t pill_hover_fill;
  /// Map texture: the gradient behind the tree, its dot grid, and the edge lines.
  std::uint32_t map_top;
  std::uint32_t map_bottom;
  std::uint32_t dot;
  std::uint32_t edge;
  /// Monitor screens: a running module lights its screen, an idle one stays flat.
  std::uint32_t screen_lit;
  std::uint32_t screen_off;
  std::uint32_t screen_line_lit;
  std::uint32_t screen_line;
};

constexpr Palette kDarkPalette{
    0x14171B, 0x1A1E24, 0x21262D, 0x262D36, 0x2E353D, 0x414A55, 0xE6EAEF, 0x9AA4B0,
    0x6E7885, 0x4D93FF, 0x8FC0FF, 0xF0A055, 0xFFFFFF, 0x2B323A, 0x272D35, 0x2A313A,
    0x232932, 0x272D35, 0x2A313A, 0x1F242B, 0x6E7885, 0x2A313A, 0x243349, 0x191D23,
    0x14171B, 0x232A33, 0x4A5563, 0x9CC4FF, 0x2E353D, 0x5C8FD6, 0x3C444E,
};

/// The light set keeps the same relationships the dark set has: a raised surface
/// is one step lighter than the page in dark and one step darker in light, text is
/// the opposite end of the ramp, and the accent darkens so it stays legible on a
/// white card.
constexpr Palette kLightPalette{
    0xF4F6F9, 0xFFFFFF, 0xFFFFFF, 0xFAFBFD, 0xD8DEE6, 0xB4BECB, 0x1B2029, 0x5A6675,
    0x8894A3, 0x2F6FDB, 0x1F5FC8, 0x9C5A12, 0xFFFFFF, 0xE2E7EE, 0xEDF1F6, 0xE3E9F2,
    0xEDF1F6, 0xF4F7FA, 0xFFFFFF, 0xF7F9FB, 0x98A2AF, 0xEDF1F6, 0xDDE9FB, 0xFAFBFD,
    0xF1F4F8, 0xDDE3EB, 0xA9B4C2, 0x3F7FE0, 0xD4DBE4, 0x5C8FD6, 0xC2CAD5,
};

/// The theme in force. One window, one UI thread, so the choice needs no lock.
[[nodiscard]] const Palette& palette(const App& app) {
  return app.dark_theme ? kDarkPalette : kLightPalette;
}

[[nodiscard]] std::wstring widen(std::string_view text) {
  if (text.empty()) {
    return {};
  }
  const int length = MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0);
  if (length <= 0) {
    return {};
  }
  std::wstring result(static_cast<std::size_t>(length), L'\0');
  MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
  return result;
}

/// The window title names the build, so a screenshot or a support thread can say
/// which release it came from without opening the `Application` tab.
[[nodiscard]] std::wstring window_title() {
  return L"GenZCert " + widen(replace::common::kVersion);
}

/// Height of the log panel right now: the height the operator chose, clamped so
/// the map keeps `kMapMinHeight` and the panel keeps room for its grip and filter
/// row. Everything that lays out against the panel must read this, not the raw
/// stored value, so a small window cannot push the map off-screen.
[[nodiscard]] float log_panel_height(const App& app, D2D1_SIZE_F size) {
  const float ceiling = std::max(kLogHeightCollapsed, size.height - kHeaderHeight - kMapMinHeight);
  return std::clamp(app.log_height, kLogHeightCollapsed, ceiling);
}

[[nodiscard]] D2D1_RECT_F map_rect(D2D1_SIZE_F size, float log_height) {
  return D2D1::RectF(0.0F, kHeaderHeight, size.width,
                     std::max(kHeaderHeight + 1.0F, size.height - log_height));
}

[[nodiscard]] D2D1_SIZE_F client_size(const App& app) {
  RECT bounds{};
  GetClientRect(app.window, &bounds);
  const float scale = 96.0F / static_cast<float>(app.dpi == 0 ? 96 : app.dpi);
  return D2D1::SizeF(static_cast<float>(bounds.right - bounds.left) * scale,
                     static_cast<float>(bounds.bottom - bounds.top) * scale);
}

[[nodiscard]] D2D1_POINT_2F mouse_point(const App& app, LPARAM position) {
  const float scale = 96.0F / static_cast<float>(app.dpi == 0 ? 96 : app.dpi);
  return D2D1::Point2F(static_cast<float>(GET_X_LPARAM(position)) * scale,
                       static_cast<float>(GET_Y_LPARAM(position)) * scale);
}

void draw_text(ID2D1RenderTarget& target, std::wstring_view text, IDWriteTextFormat* format,
               const D2D1_RECT_F& bounds, ID2D1Brush* brush) {
  if (text.empty() || format == nullptr) {
    return;
  }
  target.DrawText(text.data(), static_cast<UINT32>(text.size()), format, bounds, brush,
                  D2D1_DRAW_TEXT_OPTIONS_CLIP, DWRITE_MEASURING_MODE_NATURAL);
}

[[nodiscard]] bool make_format(IDWriteFactory* dwrite, const wchar_t* family, float size,
                               DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT alignment,
                               ComPtr<IDWriteTextFormat>& format) {
  const HRESULT created = dwrite->CreateTextFormat(family, nullptr, weight,
                                                   DWRITE_FONT_STYLE_NORMAL,
                                                   DWRITE_FONT_STRETCH_NORMAL, size, L"en-us",
                                                   format.GetAddressOf());
  if (FAILED(created)) {
    return false;
  }
  format->SetTextAlignment(alignment);
  format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

  DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
  ComPtr<IDWriteInlineObject> sign;
  if (SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(format.Get(), sign.GetAddressOf()))) {
    format->SetTrimming(&trimming, sign.Get());
  }
  return true;
}

[[nodiscard]] bool create_independent_resources(App& app) {
  if (!app.d2d) {
    const HRESULT created =
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, app.d2d.GetAddressOf());
    if (FAILED(created)) {
      return false;
    }
  }
  if (!app.dwrite) {
    const HRESULT created =
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(app.dwrite.GetAddressOf()));
    if (FAILED(created)) {
      return false;
    }
  }
  if (app.fmt_tab) {
    return true;
  }

  const bool formats =
      make_format(app.dwrite.Get(), L"Segoe UI", 12.0F, DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_TEXT_ALIGNMENT_LEADING, app.fmt_tab) &&
      make_format(app.dwrite.Get(), L"Consolas", 10.0F, DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_TEXT_ALIGNMENT_LEADING, app.fmt_chip_label) &&
      make_format(app.dwrite.Get(), L"Consolas", 12.0F, DWRITE_FONT_WEIGHT_BOLD,
                  DWRITE_TEXT_ALIGNMENT_TRAILING, app.fmt_chip_value) &&
      make_format(app.dwrite.Get(), L"Consolas", 9.5F, DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_TEXT_ALIGNMENT_TRAILING, app.fmt_axis) &&
      make_format(app.dwrite.Get(), L"Segoe UI", 11.5F, DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_TEXT_ALIGNMENT_CENTER, app.fmt_node) &&
      make_format(app.dwrite.Get(), L"Segoe UI", 9.5F, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                  DWRITE_TEXT_ALIGNMENT_LEADING, app.fmt_log_header) &&
      make_format(app.dwrite.Get(), L"Segoe UI", 11.0F, DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_TEXT_ALIGNMENT_LEADING, app.fmt_log_text) &&
      make_format(app.dwrite.Get(), L"Consolas", 10.5F, DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_TEXT_ALIGNMENT_TRAILING, app.fmt_log_time) &&
      make_format(app.dwrite.Get(), L"Consolas", 10.5F, DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_TEXT_ALIGNMENT_CENTER, app.fmt_pill) &&
      make_format(app.dwrite.Get(), L"Segoe UI", 11.0F, DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_TEXT_ALIGNMENT_CENTER, app.fmt_button) &&
      make_format(app.dwrite.Get(), L"Segoe UI", 10.0F, DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_TEXT_ALIGNMENT_TRAILING, app.fmt_hint);
  if (!formats) {
    return false;
  }

  const FLOAT dashes[2] = {1.5F, 3.0F};
  const D2D1_STROKE_STYLE_PROPERTIES properties = D2D1::StrokeStyleProperties(
      D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER, 10.0F,
      D2D1_DASH_STYLE_CUSTOM);
  app.d2d->CreateStrokeStyle(properties, dashes, 2, app.dotted.GetAddressOf());
  return true;
}

void discard_device_resources(App& app) {
  app.map_brush.Reset();
  app.solid.Reset();
  app.target.Reset();
  app.gradient_size = D2D1::SizeF(0.0F, 0.0F);
}

[[nodiscard]] bool create_gradient(ID2D1RenderTarget* target, D2D1_SIZE_F size,
                                   std::uint32_t top, std::uint32_t bottom,
                                   ComPtr<ID2D1LinearGradientBrush>& brush) {
  const D2D1_GRADIENT_STOP stops[2] = {{0.0F, rgb(top)}, {1.0F, rgb(bottom)}};
  ComPtr<ID2D1GradientStopCollection> collection;
  if (FAILED(target->CreateGradientStopCollection(stops, 2, collection.GetAddressOf()))) {
    return false;
  }
  return SUCCEEDED(target->CreateLinearGradientBrush(
      D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0F, 0.0F),
                                          D2D1::Point2F(0.0F, size.height)),
      collection.Get(), brush.ReleaseAndGetAddressOf()));
}

[[nodiscard]] bool create_device_resources(App& app) {
  if (!create_independent_resources(app)) {
    return false;
  }
  if (!app.target) {
    RECT bounds{};
    GetClientRect(app.window, &bounds);
    const auto width = static_cast<UINT32>(std::max<LONG>(1, bounds.right - bounds.left));
    const auto height = static_cast<UINT32>(std::max<LONG>(1, bounds.bottom - bounds.top));
    const D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_UNKNOWN),
        static_cast<float>(app.dpi), static_cast<float>(app.dpi));
    const HRESULT created = app.d2d->CreateHwndRenderTarget(
        properties, D2D1::HwndRenderTargetProperties(app.window, D2D1::SizeU(width, height)),
        app.target.GetAddressOf());
    if (FAILED(created)) {
      return false;
    }
    app.target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
  }

  if (!app.solid) {
    const HRESULT created =
        app.target->CreateSolidColorBrush(rgb(palette(app).text), app.solid.GetAddressOf());
    if (FAILED(created)) {
      return false;
    }
  }

  const D2D1_SIZE_F size = client_size(app);
  if (!app.map_brush || size.width != app.gradient_size.width ||
      size.height != app.gradient_size.height) {
    app.map_brush.Reset();
    if (!create_gradient(app.target.Get(), size, palette(app).map_top, palette(app).map_bottom,
                         app.map_brush)) {
      return false;
    }
    app.gradient_size = size;
  }
  return true;
}

[[nodiscard]] const LayoutNode* layout_node(const App& app, int body_id) {
  for (const LayoutNode& node : app.layout.nodes) {
    if (node.body_id == body_id) {
      return &node;
    }
  }
  return nullptr;
}

[[nodiscard]] const replace::gui::ClusterNode* snapshot_node(const App& app, int body_id) {
  for (const replace::gui::ClusterNode& node : app.snapshot.nodes) {
    if (node.body_id == body_id) {
      return &node;
    }
  }
  return nullptr;
}

[[nodiscard]] D2D1_POINT_2F world_point(const App& app, D2D1_POINT_2F screen) {
  return D2D1::Point2F((screen.x - app.pan.x) / app.zoom, (screen.y - app.pan.y) / app.zoom);
}

[[nodiscard]] int hit_test(const App& app, D2D1_POINT_2F screen) {
  const D2D1_POINT_2F world = world_point(app, screen);
  for (const LayoutNode& node : app.layout.nodes) {
    if (world.x >= node.x && world.x <= node.x + kNodeWidth && world.y >= node.y &&
        world.y <= node.y + kNodeHeight) {
      return node.body_id;
    }
  }
  return -1;
}

/// Rebuilds the drawing layout from the current snapshot. Every body keeps its
/// node: hiding acts on the module's windows, so the map always shows the whole
/// tree.
void apply_layout(App& app) {
  app.layout = replace::gui::compute_layout(app.snapshot, kNodeWidth, kNodeHeight, kGapX, kGapY);
}

void fit_view(App& app) {
  const D2D1_SIZE_F size = client_size(app);
  const D2D1_RECT_F map = map_rect(size, log_panel_height(app, size));
  const float width = std::max(app.layout.width, 1.0F);
  const float height = std::max(app.layout.height, 1.0F);
  // Fixed default scale (PRD FR-10): the map opens at 80 % and the operator
  // pans or zooms from there instead of the window shrinking the tree until the
  // captions are unreadable.
  app.zoom = kDefaultZoom;
  app.pan.x = map.left + (map.right - map.left - width * app.zoom) / 2.0F;
  app.pan.y = map.top + (map.bottom - map.top - height * app.zoom) / 2.0F;
  app.fitted_width = app.layout.width;
  app.fitted_height = app.layout.height;
}


/// Appends one entry, newest at the front. The panel walks the vector backwards,
/// so the oldest kept line is the top row and the newest is always the bottom row
/// (owner request: older above, recent below). Keeping the insertion order means
/// trimming the oldest entries is still a single `resize` at the back.
void push_log(App& app, bool warning, std::wstring text) {
  LogEntry entry;
  entry.id = app.next_log_id++;
  entry.warning = warning;
  entry.text = std::move(text);
  GetLocalTime(&entry.at);
  app.log.insert(app.log.begin(), std::move(entry));
  if (app.log.size() > kMaxLogEntries) {
    app.log.resize(kMaxLogEntries);
  }
}

/// Shows a banner over the map for `milliseconds`. The banner is for an instruction
/// that only matters while a task runs, so it always has a deadline: `Reload` and
/// `Start all` both take seconds, and a status line at the bottom of the window is
/// easy to miss. Setting a new notice replaces the old one rather than queueing.
void show_notice(App& app, std::wstring text, ULONGLONG milliseconds) {
  app.notice = std::move(text);
  const ULONGLONG now = GetTickCount64();
  app.notice_deadline = now + milliseconds;
  app.notice_hold_until = now + std::min(kNoticeMinimumMs, milliseconds);
  InvalidateRect(app.window, nullptr, FALSE);
}

/// Drops the banner. Called when the task it describes finishes, and by the clock
/// tick when its deadline passes.
///
/// A task can finish in the same tick it started — a reload against a small
/// database does — so the clear is deferred to `notice_hold_until` instead of
/// erasing a message the operator never had time to read. Deferring costs nothing
/// when the task is slow: the deadline has already passed by then.
void clear_notice(App& app) {
  if (app.notice.empty()) {
    return;
  }
  const ULONGLONG now = GetTickCount64();
  if (now < app.notice_hold_until) {
    // Ask the clock tick to do it, so the wait needs no timer of its own.
    app.notice_deadline = app.notice_hold_until;
    return;
  }
  app.notice.clear();
  app.notice_deadline = 0;
  app.notice_hold_until = 0;
  InvalidateRect(app.window, nullptr, FALSE);
}

[[nodiscard]] std::wstring node_label(const App& app, int body_id) {
  if (body_id == kSmcBodyId) {
    return L"SMC";
  }
  const replace::gui::ClusterNode* node = snapshot_node(app, body_id);
  if (node == nullptr) {
    return L"node";
  }
  return std::to_wstring(node->body_id) + L"-" + widen(node->module);
}

/// One line for the status row of either card. An adopted process is still
/// running, but the wording keeps it distinct from one this window launched.
[[nodiscard]] std::wstring run_state_text(const App& app, int body_id) {
  const auto state = app.modules.find(body_id);
  if (state == app.modules.end() || !state->second.running) {
    return L"not started here";
  }
  const std::wstring prefix = state->second.owned ? L"running, pid " :
                                                    L"running outside cluster, pid ";
  return prefix + std::to_wstring(state->second.pid);
}

/// Directory of the running executable, without a trailing separator.
[[nodiscard]] std::wstring executable_directory() {
  std::wstring path(MAX_PATH, L'\0');
  for (;;) {
    const DWORD written = GetModuleFileNameW(nullptr, path.data(),
                                             static_cast<DWORD>(path.size()));
    if (written == 0) {
      return {};
    }
    if (written < path.size()) {
      path.resize(written);
      break;
    }
    path.resize(path.size() * 2);
  }
  const std::size_t slash = path.find_last_of(L"\\/");
  return slash == std::wstring::npos ? std::wstring{} : path.substr(0, slash);
}

/// Path of the per-module executable overrides that `Browse` writes. It sits
/// beside the main configuration so a whole deployment moves as one folder.
[[nodiscard]] std::wstring module_overrides_path() {
  const std::wstring directory = executable_directory();
  if (directory.empty()) {
    return {};
  }
  return directory + L"\\Config\\Modules.json";
}

/// Class name the configuration editor registers its window under. Used to find
/// an editor that is already open, including one the operator started by hand.
constexpr wchar_t kEditorWindowClass[] = L"GenZCertConfigEditorWindow";

/// True when a configuration editor is already open, in which case that window is
/// brought to the front. Two editors would each edit `Config/Certification.json`
/// from their own in-memory copy, so the second one to save would silently
/// overwrite the first one's work. Both the process this dashboard started and
/// any window of the editor's class count, because the editor can also be started
/// from the file explorer.
[[nodiscard]] bool focus_running_editor(App& app) {
  const bool alive = app.editor_process != nullptr &&
                     WaitForSingleObject(app.editor_process, 0) == WAIT_TIMEOUT;
  const HWND window = FindWindowW(kEditorWindowClass, nullptr);
  if (!alive && window == nullptr) {
    // The editor from the last launch is gone; the handle is stale.
    if (app.editor_process != nullptr) {
      CloseHandle(app.editor_process);
      app.editor_process = nullptr;
    }
    return false;
  }
  if (window != nullptr) {
    if (IsIconic(window)) {
      ShowWindow(window, SW_RESTORE);
    }
    SetForegroundWindow(window);
  }
  return true;
}

/// Opens `GenZCertConfigEditor.exe` from this binary's folder, in the same
/// folder, so the editor edits the `Config/Certification.json` this process
/// reads. Only one editor is ever open: a second press focuses the running one
/// instead of starting another. `CreateProcessW` is used rather than the shell so
/// the dashboard does not gain a shell32 dependency.
void open_config_editor(App& app) {
  if (focus_running_editor(app)) {
    push_log(app, false, L"Setting: the configuration editor is already open.");
    return;
  }
  const std::wstring directory = executable_directory();
  if (directory.empty()) {
    push_log(app, true, L"Setting: the executable folder is unknown.");
    return;
  }
  const std::wstring editor = directory + L"\\GenZCertConfigEditor.exe";
  if (GetFileAttributesW(editor.c_str()) == INVALID_FILE_ATTRIBUTES) {
    push_log(app, true, L"Setting: " + editor + L" does not exist, nothing to open.");
    return;
  }
  std::wstring command = L"\"" + editor + L"\"";
  std::vector<wchar_t> buffer(command.begin(), command.end());
  buffer.push_back(L'\0');
  STARTUPINFOW start_info{};
  start_info.cb = sizeof(start_info);
  PROCESS_INFORMATION process{};
  if (CreateProcessW(editor.c_str(), buffer.data(), nullptr, nullptr, FALSE, 0, nullptr,
                     directory.c_str(), &start_info, &process) == FALSE) {
    push_log(app, true, L"Setting: could not start the configuration editor, error " +
                             std::to_wstring(GetLastError()) + L".");
    return;
  }
  // The process handle is kept so a second press can tell that the editor is
  // still alive while its window is still being created. It is closed when the
  // editor has exited, or when the dashboard closes.
  CloseHandle(process.hThread);
  app.editor_process = process.hProcess;
  push_log(app, false, L"Setting: opened " + editor);
}

[[nodiscard]] std::wstring utf8_to_wide(std::string_view text) {
  if (text.empty()) {
    return {};
  }
  const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0);
  if (length <= 0) {
    return {};
  }
  std::wstring result(static_cast<std::size_t>(length), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
  return result;
}

[[nodiscard]] std::string wide_to_utf8(std::wstring_view text) {
  if (text.empty()) {
    return {};
  }
  const int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0, nullptr, nullptr);
  if (length <= 0) {
    return {};
  }
  std::string result(static_cast<std::size_t>(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length,
                      nullptr, nullptr);
  return result;
}

/// Minimal RFC 8259 string body for the override file. Paths are the only values
/// written, so the escapes cover quotes, backslashes, and control bytes.
[[nodiscard]] std::string json_escape(std::string_view text) {
  std::string result;
  result.reserve(text.size() + 8);
  for (const char character : text) {
    const auto byte = static_cast<unsigned char>(character);
    if (character == '"' || character == '\\') {
      result.push_back('\\');
      result.push_back(character);
    } else if (byte < 0x20U) {
      constexpr char kHex[] = "0123456789abcdef";
      result += "\\u00";
      result.push_back(kHex[byte >> 4U]);
      result.push_back(kHex[byte & 0x0FU]);
    } else {
      result.push_back(character);
    }
  }
  return result;
}

/// Reads `Config/Modules.json` on first use. A missing file is not an error: the
/// operator starts with no overrides and `Browse` creates the file. A malformed
/// file stays unlatched, so fixing it in a text editor and pressing Start again
/// picks the new content up without a restart.
void load_module_overrides(App& app) {
  if (app.module_paths_loaded) {
    return;
  }
  const std::wstring path = module_overrides_path();
  if (path.empty()) {
    return;
  }
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return;
  }
  const std::string document((std::istreambuf_iterator<char>(file)),
                             std::istreambuf_iterator<char>());
  try {
    const replace::common::json::Value root = replace::common::json::parse(document);
    if (!root.is_object()) {
      return;
    }
    for (const auto& member : root.members) {
      if (!member.second.is_string()) {
        continue;
      }
      const std::wstring value = utf8_to_wide(member.second.text);
      if (!value.empty()) {
        app.module_paths[member.first] = value;
      }
    }
    app.module_paths_loaded = true;
  } catch (const replace::common::json::JsonError&) {
    push_log(app, true, L"Config\\Modules.json is unreadable; module executables start from "
                        L"this binary's folder until the file is fixed.");
  }
}

/// Rewrites the override file from the in-memory map, atomically enough for an
/// operator tool: a failed write leaves the previous file in place.
void save_module_overrides(const App& app) {
  const std::wstring path = module_overrides_path();
  if (path.empty()) {
    return;
  }
  std::string document("{\n");
  bool first = true;
  for (const auto& entry : app.module_paths) {
    if (!first) {
      document += ",\n";
    }
    first = false;
    document += "  \"" + json_escape(entry.first) + "\": \"" +
                json_escape(wide_to_utf8(entry.second)) + "\"";
  }
  document += first ? "}\n" : "\n}\n";

  const std::size_t slash = path.find_last_of(L"\\/");
  if (slash != std::wstring::npos) {
    CreateDirectoryW(path.substr(0, slash).c_str(), nullptr);
  }

  // Same sequence as the configuration editor's `write_config_file`: complete the
  // new document in a sibling `.tmp` file, then swap it in. The old file is only
  // touched once the replacement exists in full.
  const std::wstring temporary = path + L".tmp";
  {
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    if (!file) {
      return;
    }
    file.write(document.data(), static_cast<std::streamsize>(document.size()));
    if (!file) {
      return;
    }
  }

  std::error_code code;
  std::filesystem::rename(temporary, path, code);
  if (code) {
    // Windows refuses to rename onto an existing file, so the old one is removed
    // first. The new document is already complete on disk at that point.
    std::filesystem::remove(path, code);
    std::filesystem::rename(temporary, path, code);
  }
}

/// Asks for the executable this module should start and remembers the choice,
/// the way the reference window's `Browse...` button does. The pick starts in the
/// folder of the current choice so a sibling binary is one click away. SMC is an
/// external tool, so it takes the same path under its own reserved key.
void browse_module(App& app, int body_id) {
  const replace::gui::ClusterNode* node = snapshot_node(app, body_id);
  const bool smc = body_id == kSmcBodyId;
  if (!smc && node == nullptr) {
    return;
  }
  load_module_overrides(app);
  const std::wstring label = node_label(app, body_id);
  // The refresh timer keeps running while the file dialog's modal loop is open,
  // so `node` may dangle by the time the dialog returns. Keep the module name.
  const std::string module = smc ? "SMC" : node->module;

  std::wstring start = executable_directory();
  const auto override = app.module_paths.find(module);
  if (override != app.module_paths.end() && !override->second.empty()) {
    start = override->second;
  }

  std::vector<wchar_t> buffer(32768, L'\0');
  if (start.size() < buffer.size()) {
    std::copy(start.begin(), start.end(), buffer.begin());
  }
  OPENFILENAMEW dialog{};
  dialog.lStructSize = sizeof(dialog);
  dialog.hwndOwner = app.window;
  dialog.lpstrFilter = L"Programs (*.exe)\0*.exe\0All files (*.*)\0*.*\0";
  dialog.lpstrFile = buffer.data();
  dialog.nMaxFile = static_cast<DWORD>(buffer.size());
  dialog.lpstrTitle = smc ? L"Choose SMC.exe" : L"Choose the executable this module starts";
  dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
  if (GetOpenFileNameW(&dialog) == FALSE) {
    const DWORD failure = CommDlgExtendedError();
    if (failure != 0) {
      push_log(app, true, L"Browse " + label + L": the file dialog failed, error " +
                               std::to_wstring(failure) + L".");
    }
    return;
  }

  const std::wstring chosen(buffer.data());
  if (chosen.empty()) {
    return;
  }
  app.module_paths[module] = chosen;
  save_module_overrides(app);
  app.modules[body_id].executable = chosen;
  push_log(app, false, L"Browse " + label + L": " + chosen);
}

[[nodiscard]] bool same_text(std::wstring_view left, std::wstring_view right);
[[nodiscard]] bool is_certification_module(std::string_view module) noexcept;

/// Looks for `<module>.exe` under `root`, `max_depth` folders deep, ignoring case.
/// Unreadable folders are skipped and the walk stops after a fixed number of
/// entries, so a root that is a whole drive cannot freeze the window.
[[nodiscard]] std::wstring find_file_below(const std::filesystem::path& root,
                                           const std::wstring& wanted, int max_depth) {
  namespace fs = std::filesystem;
  std::error_code code;
  fs::recursive_directory_iterator walk(root, fs::directory_options::skip_permission_denied,
                                        code);
  std::size_t visited = 0;
  for (; !code && walk != fs::recursive_directory_iterator(); walk.increment(code)) {
    if (++visited > 20000) {
      break;
    }
    if (walk.depth() >= max_depth) {
      walk.disable_recursion_pending();
    }
    std::error_code type_code;
    if (!walk->is_regular_file(type_code)) {
      continue;
    }
    if (same_text(walk->path().filename().wstring(), wanted)) {
      return walk->path().wstring();
    }
  }
  return {};
}

/// Finds a module's executable without asking: first in this binary's folder and
/// below it, then in the parent folder and below it, which is where a server
/// tree with one folder per module keeps the siblings.
[[nodiscard]] std::wstring find_module_executable(const std::wstring& directory,
                                                  const std::string& module) {
  const std::wstring wanted = widen(module) + L".exe";
  const std::filesystem::path here(directory);
  std::wstring found = find_file_below(here, wanted, 4);
  if (found.empty() && here.has_parent_path() && here.parent_path() != here) {
    found = find_file_below(here.parent_path(), wanted, 4);
  }
  return found;
}

/// Starts the module's own executable from this binary's folder, the way the
/// reference window starts a sibling module. No configuration is invented: when
/// the file is absent the operator gets a logged warning instead of a fake start.
/// Launches the module's executable. Returns false when nothing was started, so
/// `Start all` can report how many nodes it really launched.
[[nodiscard]] bool start_module(App& app, int body_id, bool prompt_browse = true) {
  const replace::gui::ClusterNode* node = snapshot_node(app, body_id);
  const bool smc = body_id == kSmcBodyId;
  if (!smc && node == nullptr) {
    return false;
  }
  const std::string module = smc ? "SMC" : node->module;
  ModuleState& state = app.modules[body_id];
  const std::wstring label = node_label(app, body_id);
  if (!smc && is_certification_module(module)) {
    // This body is the running server itself, so there is no executable to find.
    push_log(app, false, L"Start " + label + L": this is the running server, nothing to start.");
    return false;
  }
  if (state.running) {
    push_log(app, false, L"Start " + label + L": already running (pid " +
                             std::to_wstring(state.pid) + L").");
    return false;
  }

  const std::wstring directory = executable_directory();
  if (directory.empty()) {
    push_log(app, true, L"Start " + label + L": the executable folder is unknown.");
    return false;
  }
  load_module_overrides(app);
  std::wstring executable = directory + L"\\" + widen(module) + L".exe";
  const auto override = app.module_paths.find(module);
  if (override != app.module_paths.end() && !override->second.empty()) {
    executable = override->second;
  }
  if (GetFileAttributesW(executable.c_str()) == INVALID_FILE_ATTRIBUTES) {
    // Not where it was expected (or chosen): look for it by name, and remember
    // what was found so the next Start needs no search.
    const std::wstring found = find_module_executable(directory, module);
    if (found.empty()) {
      push_log(app, true, L"Start " + label + L": " + widen(module) +
                               L".exe was not found next to this program or in the folder "
                               L"above it.");
      if (prompt_browse) {
        push_log(app, false, L"Start " + label + L": choose the file, then press Start again.");
        PostMessageW(app.window, kBrowseRequest,
                     static_cast<WPARAM>(static_cast<std::uint32_t>(body_id)), 0);
      } else {
        push_log(app, true, L"Start " + label + L": press Browse on its card to choose it.");
      }
      return false;
    }
    executable = found;
    app.module_paths[module] = found;
    save_module_overrides(app);
    push_log(app, false, L"Start " + label + L": found " + found);
  }

  // The child runs in the chosen executable's folder, so its own relative files
  // resolve the way they do when the operator double-clicks it.
  const std::size_t slash = executable.find_last_of(L"\\/");
  const std::wstring working_directory =
      slash == std::wstring::npos ? directory : executable.substr(0, slash);

  // CreateProcessW may rewrite the command line, so it gets a writable buffer.
  std::wstring command = L"\"" + executable + L"\"";
  std::vector<wchar_t> buffer(command.begin(), command.end());
  buffer.push_back(L'\0');
  STARTUPINFOW start_info{};
  start_info.cb = sizeof(start_info);
  PROCESS_INFORMATION process{};
  if (CreateProcessW(executable.c_str(), buffer.data(), nullptr, nullptr, FALSE, 0, nullptr,
                     working_directory.c_str(), &start_info, &process) == FALSE) {
    push_log(app, true, L"Start " + label + L" failed: " + executable + L", error " +
                             std::to_wstring(GetLastError()) + L".");
    return false;
  }
  CloseHandle(process.hThread);
  state.process = process.hProcess;
  state.pid = process.dwProcessId;
  state.running = true;
  state.owned = true;
  state.executable = executable;
  push_log(app, false, L"Started " + label + L" (pid " + std::to_wstring(state.pid) + L").");
  return true;
}

/// Ends the process behind a card, whether this window launched it or adopted
/// it from outside the cluster. Returns false when there was nothing to stop.
[[nodiscard]] bool stop_module(App& app, int body_id) {
  ModuleState& state = app.modules[body_id];
  const std::wstring label = node_label(app, body_id);
  if (!state.running || state.pid == 0) {
    push_log(app, false, L"Stop " + label + L": no process to stop.");
    return false;
  }
  HANDLE handle = state.process;
  const bool borrowed = handle == nullptr;
  if (borrowed) {
    handle = OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(state.pid));
    if (handle == nullptr) {
      push_log(app, true, L"Stop " + label + L": cannot open pid " +
                              std::to_wstring(state.pid) + L", error " +
                              std::to_wstring(GetLastError()) + L".");
      return false;
    }
  }
  TerminateProcess(handle, 0);
  if (borrowed) {
    CloseHandle(handle);
  } else {
    CloseHandle(state.process);
    state.process = nullptr;
  }
  state.running = false;
  state.pid = 0;
  app.hidden_windows.erase(body_id);
  push_log(app, false, L"Stopped " + label + L".");
  return true;
}

struct WindowSearch final {
  DWORD pid = 0;
  std::vector<HWND> windows;
};

BOOL CALLBACK collect_process_windows(HWND window, LPARAM parameter) {
  auto* search = reinterpret_cast<WindowSearch*>(parameter);
  DWORD pid = 0;
  GetWindowThreadProcessId(window, &pid);
  if (pid != search->pid) {
    return TRUE;
  }
  // Only visible, unowned top-level frames: hiding a tooltip or an owned popup
  // would leave the real window on screen.
  if (IsWindowVisible(window) == FALSE) {
    return TRUE;
  }
  if ((GetWindowLongW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0) {
    return TRUE;
  }
  if (GetWindow(window, GW_OWNER) != nullptr) {
    return TRUE;
  }
  search->windows.push_back(window);
  return TRUE;
}

/// Visible top-level windows of one module process.
[[nodiscard]] std::vector<HWND> process_windows(DWORD pid) {
  WindowSearch search;
  search.pid = pid;
  EnumWindows(collect_process_windows, reinterpret_cast<LPARAM>(&search));
  return search.windows;
}

/// True while at least one window this window hid still exists; a window the
/// module closed itself is dropped instead of being remembered forever.
[[nodiscard]] bool node_windows_hidden(App& app, int body_id) {
  const auto entry = app.hidden_windows.find(body_id);
  if (entry == app.hidden_windows.end()) {
    return false;
  }
  for (const HWND window : entry->second) {
    if (IsWindow(window) != FALSE) {
      return true;
    }
  }
  app.hidden_windows.erase(body_id);
  return false;
}

/// Hides the module's own windows, never the map icon. Returns false when the
/// module has nothing visible to hide.
[[nodiscard]] bool hide_module_windows(App& app, int body_id) {
  const auto state = app.modules.find(body_id);
  if (state == app.modules.end() || !state->second.running || state->second.pid == 0) {
    return false;
  }
  const std::vector<HWND> windows = process_windows(static_cast<DWORD>(state->second.pid));
  if (windows.empty()) {
    return false;
  }
  for (const HWND window : windows) {
    ShowWindowAsync(window, SW_HIDE);
  }
  app.hidden_windows[body_id] = windows;
  return true;
}

[[nodiscard]] bool unhide_module_windows(App& app, int body_id) {
  const auto entry = app.hidden_windows.find(body_id);
  if (entry == app.hidden_windows.end()) {
    return false;
  }
  // A window can be minimized as well as hidden; restore it so the operator
  // actually sees the module again.
  for (const HWND window : entry->second) {
    if (IsWindow(window) == FALSE) {
      continue;
    }
    ShowWindowAsync(window, IsIconic(window) != FALSE ? SW_RESTORE : SW_SHOW);
  }
  app.hidden_windows.erase(body_id);
  return true;
}

/// Every running module with a window is hidden by one click; a second click
/// brings back exactly the windows this window hid. The certification node is
/// this process, so it is never hidden: that would hide the cluster window.
[[nodiscard]] bool hide_or_unhide_all(App& app) {
  if (!app.hidden_windows.empty()) {
    bool restored = false;
    while (!app.hidden_windows.empty()) {
      const int body_id = app.hidden_windows.begin()->first;
      restored = unhide_module_windows(app, body_id) || restored;
    }
    return restored;
  }
  bool hidden = false;
  for (const auto& [body_id, state] : app.modules) {
    if (!state.running) {
      continue;
    }
    hidden = hide_module_windows(app, body_id) || hidden;
  }
  return hidden;
}

/// Lays every running module window out in a grid on the work area, so
/// `Start all` shows the whole set instead of a pile at the default position.
void arrange_module_windows(App& app) {
  std::vector<HWND> windows;
  for (const auto& [body_id, state] : app.modules) {
    if (!state.running || state.pid == 0) {
      continue;
    }
    const std::vector<HWND> found = process_windows(static_cast<DWORD>(state.pid));
    if (found.empty()) {
      continue;
    }
    windows.push_back(found.front());
  }
  if (windows.empty()) {
    return;
  }

  RECT work{};
  if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0) == FALSE) {
    work.left = 0;
    work.top = 0;
    work.right = GetSystemMetrics(SM_CXSCREEN);
    work.bottom = GetSystemMetrics(SM_CYSCREEN);
  }
  const LONG area_width = work.right - work.left;
  const LONG area_height = work.bottom - work.top;
  if (area_width <= 0 || area_height <= 0) {
    return;
  }

  const int count = static_cast<int>(windows.size());
  int columns = static_cast<int>(std::ceil(std::sqrt(static_cast<double>(count))));
  if (columns < 1) {
    columns = 1;
  }
  const int rows = (count + columns - 1) / columns;
  for (int index = 0; index < count; ++index) {
    const int column = index % columns;
    const int row = index / columns;
    const LONG left = work.left + area_width * column / columns;
    const LONG top = work.top + area_height * row / rows;
    const LONG right = work.left + area_width * (column + 1) / columns;
    const LONG bottom = work.top + area_height * (row + 1) / rows;
    ShowWindow(windows[static_cast<std::size_t>(index)], SW_RESTORE);
    SetWindowPos(windows[static_cast<std::size_t>(index)], nullptr, left, top, right - left,
                 bottom - top, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
  }
}

void start_next_queued_module(App& app);

void start_all_modules(App& app) {
  // Queue the bodies this pass still has to start, in ascending body-id order (the
  // number the map shows), then let a one-shot timer launch one every
  // kStartAllDelayMs. Sleeping here would freeze the window for as long as the
  // chain of launches takes.
  app.start_all_queue.clear();
  for (const int body_id : replace::gui::start_all_order(app.snapshot)) {
    const auto state = app.modules.find(body_id);
    if (state != app.modules.end() && state->second.running) {
      continue;
    }
    app.start_all_queue.push_back(body_id);
  }
  app.start_all_started = 0;
  app.start_all_skipped = 0;
  if (app.start_all_queue.empty()) {
    push_log(app, true, L"Start all: every node is already running.");
    return;
  }
  // The gap is a rule of the launch order, so it is stated where the operator
  // pressed the button, not only in the log.
  show_notice(app, L"Only " + std::to_wstring(kStartAllDelayMs / 1000) +
                       L" seconds between every module",
              kNoticeTimeoutMs);
  push_log(app, false, L"Start all: " + std::to_wstring(app.start_all_queue.size()) +
                           L" modules queued, one every " +
                           std::to_wstring(kStartAllDelayMs / 1000) + L" seconds.");
  start_next_queued_module(app);
}

/// Launches one queued module, then arms the timer for the next so the modules
/// come up in order instead of all at once.
void start_next_queued_module(App& app) {
  if (app.start_all_queue.empty()) {
    arrange_module_windows(app);
    // The chain is finished, so the "3 seconds between every module" instruction
    // has done its job.
    clear_notice(app);
    push_log(app, app.start_all_skipped != 0,
             L"Start all: " + std::to_wstring(app.start_all_started) + L" started, " +
                 std::to_wstring(app.start_all_skipped) + L" skipped.");
    return;
  }
  const int body_id = app.start_all_queue.front();
  app.start_all_queue.erase(app.start_all_queue.begin());
  if (start_module(app, body_id, false)) {
    ++app.start_all_started;
  } else {
    ++app.start_all_skipped;
  }
  if (!app.start_all_queue.empty()) {
    SetTimer(app.window, kStartAllTimer, kStartAllDelayMs, nullptr);
  } else {
    // The last launch has no successor to wait for, so finish now.
    arrange_module_windows(app);
    clear_notice(app);
    push_log(app, app.start_all_skipped != 0,
             L"Start all: " + std::to_wstring(app.start_all_started) + L" started, " +
                 std::to_wstring(app.start_all_skipped) + L" skipped.");
  }
}

void stop_all_modules(App& app) {
  // A pending `Start all` chain would relaunch what this click is stopping.
  app.start_all_queue.clear();
  KillTimer(app.window, kStartAllTimer);
  // Collect the bodies first: `stop_module` erases from `hidden_windows`, and a
  // range loop over `modules` must not see its entries change underneath.
  std::vector<int> bodies;
  for (const auto& [body_id, state] : app.modules) {
    if (state.running) {
      bodies.push_back(body_id);
    }
  }
  std::size_t stopped = 0;
  for (const int body_id : bodies) {
    stopped += stop_module(app, body_id) ? 1 : 0;
  }
  push_log(app, false, L"Stop all: " + std::to_wstring(stopped) + L" stopped.");
}

[[nodiscard]] bool is_certification_module(std::string_view module) noexcept;

struct ProcessInfo final {
  DWORD pid = 0;
  std::wstring name;
};

[[nodiscard]] std::vector<ProcessInfo> process_snapshot() {
  std::vector<ProcessInfo> result;
  const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) {
    return result;
  }
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (Process32FirstW(snapshot, &entry)) {
    do {
      result.push_back({entry.th32ProcessID, entry.szExeFile});
    } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);
  return result;
}

[[nodiscard]] bool same_text(std::wstring_view left, std::wstring_view right) {
  if (left.size() != right.size()) {
    return false;
  }
  for (std::size_t index = 0; index < left.size(); ++index) {
    if (std::towlower(left[index]) != std::towlower(right[index])) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::wstring file_name(std::wstring_view path) {
  const std::size_t slash = path.find_last_of(L"\\/");
  return slash == std::wstring_view::npos ? std::wstring(path)
                                          : std::wstring(path.substr(slash + 1));
}

[[nodiscard]] std::wstring process_image_path(DWORD pid) {
  const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (process == nullptr) {
    return {};
  }
  DWORD size = 32768;
  std::wstring buffer(size, L'\0');
  const BOOL queried = QueryFullProcessImageNameW(process, 0, buffer.data(), &size);
  CloseHandle(process);
  if (queried == FALSE) {
    return {};
  }
  buffer.resize(size);
  return buffer;
}

/// The image names a card may adopt: `<module>.exe`, plus the browsed override
/// whose full path is confirmed before an unrelated same-name process counts.
struct ModuleImages final {
  std::wstring default_name;
  std::wstring override_name;
  std::wstring override_path;
};

[[nodiscard]] ModuleImages module_images(const App& app, int body_id) {
  const replace::gui::ClusterNode* node = snapshot_node(app, body_id);
  const std::string module =
      body_id == kSmcBodyId ? "SMC" : (node == nullptr ? std::string{} : node->module);
  ModuleImages images;
  if (module.empty() || (body_id != kSmcBodyId && is_certification_module(module))) {
    return images;
  }
  images.default_name = widen(module) + L".exe";
  const auto override = app.module_paths.find(module);
  if (override != app.module_paths.end() && !override->second.empty()) {
    images.override_path = override->second;
    images.override_name = file_name(images.override_path);
  }
  return images;
}

[[nodiscard]] bool image_matches(const ProcessInfo& process, const ModuleImages& images) {
  if (same_text(process.name, images.default_name)) {
    return true;
  }
  return !images.override_name.empty() &&
         same_text(process.name, images.override_name) &&
         same_text(process_image_path(process.pid), images.override_path);
}

[[nodiscard]] DWORD external_pid_for(const App& app, int body_id,
                                     const std::vector<ProcessInfo>& processes) {
  const ModuleImages images = module_images(app, body_id);
  if (images.default_name.empty()) {
    return 0;
  }
  DWORD newest = 0;
  for (const ProcessInfo& process : processes) {
    // Several copies of a module can run at once. Prefer the newest pid: that is
    // the one the operator just opened outside the cluster.
    if (process.pid != GetCurrentProcessId() && process.pid > newest &&
        image_matches(process, images)) {
      newest = process.pid;
    }
  }
  return newest;
}

[[nodiscard]] bool external_still_running(const App& app, int body_id, DWORD pid,
                                          const std::vector<ProcessInfo>& processes) {
  const ModuleImages images = module_images(app, body_id);
  for (const ProcessInfo& process : processes) {
    if (process.pid == pid && image_matches(process, images)) {
      return true;
    }
  }
  return false;
}

/// Keeps both kinds of module state honest: owned handles are waited on, while
/// adopted processes are checked against the process list, then adopted for any
/// card that was still reporting "not started here".
void poll_modules(App& app) {
  const std::vector<ProcessInfo> processes = process_snapshot();
  for (auto& [body_id, state] : app.modules) {
    if (state.owned && state.process != nullptr) {
      if (WaitForSingleObject(state.process, 0) != WAIT_OBJECT_0) {
        continue;
      }
      DWORD exit_code = 0;
      GetExitCodeProcess(state.process, &exit_code);
      CloseHandle(state.process);
      state.process = nullptr;
      state.running = false;
      state.pid = 0;
      app.hidden_windows.erase(body_id);
      push_log(app, true, node_label(app, body_id) + L" exited (code " +
                               std::to_wstring(exit_code) + L").");
    } else if (!state.owned && state.pid != 0 &&
               !external_still_running(app, body_id, state.pid, processes)) {
      state.running = false;
      state.pid = 0;
      app.hidden_windows.erase(body_id);
      push_log(app, false, node_label(app, body_id) + L" is no longer running.");
    }
  }

  load_module_overrides(app);
  std::vector<int> bodies;
  for (const replace::gui::ClusterNode& node : app.snapshot.nodes) {
    if (!is_certification_module(node.module)) {
      bodies.push_back(node.body_id);
    }
  }
  bodies.push_back(kSmcBodyId);
  for (const int body_id : bodies) {
    const auto tracked = app.modules.find(body_id);
    if (tracked != app.modules.end() && (tracked->second.running || tracked->second.pid != 0)) {
      continue;
    }
    const DWORD pid = external_pid_for(app, body_id, processes);
    if (pid == 0) {
      continue;
    }
    ModuleState& state = app.modules[body_id];
    state.owned = false;
    state.running = true;
    state.pid = pid;
    state.process = nullptr;
    state.executable.clear();
    push_log(app, false, L"Found " + node_label(app, body_id) +
                             L" running outside the cluster (pid " +
                             std::to_wstring(pid) + L").");
  }
}

void close_modules(App& app) {
  for (auto& entry : app.modules) {
    if (entry.second.process != nullptr) {
      CloseHandle(entry.second.process);
      entry.second.process = nullptr;
      entry.second.running = false;
      entry.second.pid = 0;
    }
  }
  // The windows died with their processes, so the record of what was hidden
  // would only name dead handles.
  app.hidden_windows.clear();
}

/// Runs on the logging thread: copies the line into a heap block the window
/// thread will own. The window message carries the pointer, so the block must be
/// released by whichever side receives it.
void deliver_log_line(bool warning, std::string_view text) {
  auto* line = new (std::nothrow) replace::gui::DashboardLogLine();
  if (line == nullptr) {
    return;
  }
  line->warning = warning;
  const int length = MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0);
  if (length > 0) {
    line->text.resize(static_cast<std::size_t>(length));
    MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()), line->text.data(),
                        length);
  }

  HWND window = nullptr;
  {
    const std::lock_guard<std::mutex> guard(log_mutex);
    window = log_window;
    if (window == nullptr) {
      // Before the window exists: keep the line for the creation drain.
      if (log_backlog.size() < kMaxBacklog) {
        log_backlog.push_back(*line);
      }
      delete line;
      return;
    }
  }
  if (PostMessageW(window, kLogLine, 0, reinterpret_cast<LPARAM>(line)) == 0) {
    delete line;
  }
}

void worker_main(App& app) {
  // The window owns the sink: every line the server logs lands in the panel, in
  // the order the logging thread produced it.
  std::unique_lock lock(app.mutex);
  while (!app.stopping) {
    lock.unlock();
    ClusterSnapshot snapshot;
    std::string status;
    if (app.options.topology) {
      snapshot = app.options.topology(status);
    } else {
      snapshot = replace::gui::demo_snapshot();
      status = "no topology source";
    }
    if (snapshot.nodes.empty()) {
      snapshot = replace::gui::demo_snapshot();
      status = status.empty() ? "the graph holds no service bodies" : status;
    }
    const bool live = snapshot.from_database;
    if (!live && !app.options.startup_note.empty()) {
      status = replace::common::redact(app.options.startup_note) + " \xC2\xB7 " + status;
    }
    lock.lock();
    if (app.stopping) {
      break;
    }
    app.pending_snapshot = std::move(snapshot);
    app.pending_status = std::move(status);
    app.has_pending = true;
    lock.unlock();
    PostMessageW(app.window, kSnapshotReady, 0, 0);
    lock.lock();
    app.wake.wait_for(lock, std::chrono::seconds(std::max(1, app.options.refresh_seconds)),
                      [&app] { return app.stopping || app.refresh_requested; });
    app.refresh_requested = false;
  }
}

void request_refresh(App& app) {
  {
    const std::lock_guard<std::mutex> guard(app.mutex);
    app.refresh_requested = true;
  }
  app.wake.notify_one();
}

/// The `Reload` entry and F5: re-read the configuration file and the
/// certification database through `options.reload`, then re-read the topology so
/// the map shows the result immediately. The heavy work runs on the server's tick
/// thread; this only asks for it and writes the panel line.
///
/// The wait is visible: a banner over the map says a few seconds are needed, and
/// the server's own `certification graph reloaded:` line takes it down. That line
/// is used instead of the next topology snapshot because a periodic publish can
/// arrive while the reload is still running, which would lower the banner before
/// the work finished. The deadline is a backstop, so a reload that never answers
/// cannot leave the banner on screen for the rest of the session.
void reload_app(App& app) {
  if (!app.options.reload) {
    // Startup stopped before the server came up, so there is no graph to re-read.
    push_log(app, true, L"Reload is unavailable: the certification server is not running.");
    InvalidateRect(app.window, nullptr, FALSE);
    return;
  }
  app.options.reload();
  request_refresh(app);
  app.reload_pending = true;
  show_notice(app, L"Reloading: wait a few seconds while the certification database is "
                   L"re-read\u2026",
              kNoticeTimeoutMs);
  push_log(app, false,
           L"Reload requested: re-reading Config/Certification.json and the certification "
           L"database.");
  InvalidateRect(app.window, nullptr, FALSE);
}

/// Asks the worker to stop without waiting. The join happens after the message
/// loop, so closing the window is instant even when a database read is in
/// flight.
void signal_stop(App& app) {
  {
    const std::lock_guard<std::mutex> guard(app.mutex);
    app.stopping = true;
  }
  app.wake.notify_one();
}

void stop_worker(App& app) {
  signal_stop(app);
  if (app.worker.joinable()) {
    app.worker.join();
  }
}

[[nodiscard]] std::wstring clock_text(const SYSTEMTIME& time) {
  wchar_t buffer[16]{};
  swprintf_s(buffer, L"%02u:%02u:%02u", time.wHour, time.wMinute, time.wSecond);
  return buffer;
}

[[nodiscard]] std::wstring stamp_text(const SYSTEMTIME& time) {
  wchar_t buffer[24]{};
  swprintf_s(buffer, L"%04u-%02u-%02u %02u:%02u:%02u %03u", time.wYear, time.wMonth, time.wDay,
             time.wHour, time.wMinute, time.wSecond, time.wMilliseconds);
  return buffer;
}

void draw_tab_strip(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  app.solid->SetColor(rgb(palette(app).sidebar));
  target.FillRectangle(D2D1::RectF(0.0F, 0.0F, size.width, kTabHeight), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).border));
  target.FillRectangle(D2D1::RectF(0.0F, kTabHeight - 1.0F, size.width, kTabHeight),
                       app.solid.Get());

  // Every entry in the strip is the same flat text tab, one per page plus the
  // `Setting`, `Reload`, and theme actions. `Setting` and `Reload` act on the
  // process, and the theme entry switches the palette, so none of them is ever the
  // active page and each only lifts on hover; the cluster tab is the current page
  // and is highlighted exactly like `Application` and `Server`.
  const auto draw_page_tab = [&app, &target](Tab tab, const wchar_t* label, bool active) {
    const D2D1_RECT_F rect = tab_rect(tab);
    const bool hot = app.tab_hot == static_cast<int>(tab);
    if (active) {
      app.solid->SetColor(rgb(palette(app).active_fill));
      target.FillRoundedRectangle(D2D1::RoundedRect(rect, 3.0F, 3.0F), app.solid.Get());
    } else if (hot) {
      app.solid->SetColor(rgb(palette(app).hover_fill));
      target.FillRoundedRectangle(D2D1::RoundedRect(rect, 3.0F, 3.0F), app.solid.Get());
    }
    app.solid->SetColor(active ? rgb(palette(app).accent_text)
                               : (hot ? rgb(palette(app).text) : rgb(palette(app).muted)));
    draw_text(target, label, app.fmt_tab.Get(),
              D2D1::RectF(rect.left + 10.0F, 0.0F, rect.right - 8.0F, kTabHeight),
              app.solid.Get());
  };

  draw_page_tab(Tab::application, L"Application", app.page == Page::application);
  draw_page_tab(Tab::server, L"Server", app.page == Page::server);
  draw_page_tab(Tab::setting, L"Setting", false);
  draw_page_tab(Tab::cluster, L"CERTIFICATION / CLUSTER CONTROL", app.page == Page::cluster);
  draw_page_tab(Tab::reload, L"Reload", false);
  // The label names the theme the click selects, so the strip always states what
  // the button does rather than what is already on screen.
  draw_page_tab(Tab::theme, app.dark_theme ? L"Light" : L"Dark", false);

  app.solid->SetColor(rgb(palette(app).muted));
  draw_text(target, L"F5 reload \x00B7 F reset \x00B7 click a node", app.fmt_hint.Get(),
            D2D1::RectF(size.width - 430.0F, 0.0F, size.width - 96.0F, kTabHeight),
            app.solid.Get());
  // The right cap reports the map's source, not the theme: `live` means the
  // topology came from the certification database.
  draw_text(target, app.live ? L"Live \x00B7 DB" : L"Demo \x00B7 built-in", app.fmt_tab.Get(),
            D2D1::RectF(size.width - 88.0F, 0.0F, size.width - 12.0F, kTabHeight),
            app.solid.Get());
}

void draw_metric_strip(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  const float top = kTabHeight;
  const float bottom = kHeaderHeight;
  app.solid->SetColor(rgb(palette(app).card));
  target.FillRectangle(D2D1::RectF(0.0F, top, size.width, bottom), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).border));
  target.FillRectangle(D2D1::RectF(0.0F, bottom - 1.0F, size.width, bottom), app.solid.Get());

  // Two counters as chips across the top of the strip. They get their own row so
  // they cannot cover the y-axis labels or the trace underneath.
  struct Counter final {
    std::uint32_t bullet;
    const wchar_t* label;
    std::wstring value;
  };
  const Counter counters[2] = {
      {0x2F7CF6, L"Bodies", std::to_wstring(app.snapshot.nodes.size())},
      {0xE08B3C, L"Cords", std::to_wstring(app.snapshot.edges.size())},
  };
  constexpr float kChipWidth = 128.0F;
  constexpr float kChipHeight = 20.0F;
  constexpr float kChipTop = 5.0F;
  float chip_left = 12.0F;
  for (const Counter& counter : counters) {
    const D2D1_RECT_F chip =
        D2D1::RectF(chip_left, top + kChipTop, chip_left + kChipWidth, top + kChipTop + kChipHeight);
    app.solid->SetColor(rgb(palette(app).card_raised));
    target.FillRoundedRectangle(D2D1::RoundedRect(chip, 3.0F, 3.0F), app.solid.Get());
    app.solid->SetColor(rgb(palette(app).grid));
    target.DrawRoundedRectangle(D2D1::RoundedRect(chip, 3.0F, 3.0F), app.solid.Get(), 1.0F);
    app.solid->SetColor(rgb(counter.bullet));
    target.FillRectangle(D2D1::RectF(chip.left + 8.0F, chip.top + 7.0F, chip.left + 14.0F,
                                     chip.top + 13.0F),
                         app.solid.Get());
    app.solid->SetColor(rgb(palette(app).muted));
    draw_text(target, counter.label, app.fmt_chip_label.Get(),
              D2D1::RectF(chip.left + 20.0F, chip.top, chip.right - 42.0F, chip.bottom),
              app.solid.Get());
    app.solid->SetColor(rgb(palette(app).text));
    draw_text(target, counter.value, app.fmt_chip_value.Get(),
              D2D1::RectF(chip.right - 40.0F, chip.top, chip.right - 8.0F, chip.bottom),
              app.solid.Get());
    chip_left += kChipWidth + 6.0F;
  }

  // Chart grid behind the trace: four decades on a fixed ceiling, exactly the
  // scale the reference window uses. The left gutter is the y-axis labels only.
  constexpr float kCeiling = 120.0F;
  const float plot_left = 48.0F;
  // Leave room for the right-aligned "now" label so it is not clipped.
  const float plot_right = size.width - 52.0F;
  const float plot_top = top + 34.0F;
  const float plot_bottom = bottom - 22.0F;
  app.solid->SetColor(rgb(palette(app).grid));
  for (int step = 0; step <= 3; ++step) {
    const float fraction = static_cast<float>(step) / 3.0F;
    const float y = plot_bottom - (plot_bottom - plot_top) * fraction;
    target.DrawLine(D2D1::Point2F(plot_left, y), D2D1::Point2F(plot_right, y), app.solid.Get(),
                    1.0F, app.dotted.Get());
    app.solid->SetColor(rgb(palette(app).faint));
    const std::wstring label = std::to_wstring(static_cast<int>(kCeiling * fraction));
    draw_text(target, label, app.fmt_axis.Get(),
              D2D1::RectF(6.0F, y - 7.0F, plot_left - 6.0F, y + 7.0F), app.solid.Get());
    app.solid->SetColor(rgb(palette(app).grid));
  }

  // Samples: connections are not reported by the certification database, so the
  // trace is the number of service bodies the topology holds.
  if (app.samples.size() >= 2) {
    ComPtr<ID2D1PathGeometry> geometry;
    if (SUCCEEDED(app.d2d->CreatePathGeometry(geometry.GetAddressOf()))) {
      ComPtr<ID2D1GeometrySink> sink;
      if (SUCCEEDED(geometry->Open(sink.GetAddressOf()))) {
        bool started = false;
        const float span = static_cast<float>(kMaxSamples - 1);
        for (std::size_t index = 0; index < app.samples.size(); ++index) {
          const float x = plot_left + (plot_right - plot_left) *
                                         (static_cast<float>(index) / span);
          const float value = std::min(static_cast<float>(app.samples[index]), kCeiling);
          const float y = plot_bottom - (plot_bottom - plot_top) * (value / kCeiling);
          if (!started) {
            sink->BeginFigure(D2D1::Point2F(x, y), D2D1_FIGURE_BEGIN_HOLLOW);
            started = true;
          } else {
            sink->AddLine(D2D1::Point2F(x, y));
          }
        }
        if (started) {
          sink->EndFigure(D2D1_FIGURE_END_OPEN);
          if (SUCCEEDED(sink->Close())) {
            app.solid->SetColor(rgb(palette(app).accent));
            target.DrawGeometry(geometry.Get(), app.solid.Get(), 1.4F);
          }
        }
      }
    }
  }

  app.solid->SetColor(rgb(palette(app).faint));
  const std::wstring axis[] = {L"-228 s", L"-171 s", L"-114 s", L"-57 s", L"now"};
  for (std::size_t index = 0; index < 5; ++index) {
    const float fraction = static_cast<float>(index) / 4.0F;
    const float x = plot_left + (plot_right - plot_left) * fraction;
    // The last label is pulled inward so "now" stays inside the strip.
    const float right = index == 4 ? x + 12.0F : x + 20.0F;
    draw_text(target, axis[index], app.fmt_axis.Get(),
              D2D1::RectF(right - 40.0F, plot_bottom + 4.0F, right, plot_bottom + 18.0F),
              app.solid.Get());
  }

  // Legend on the top right of the strip.
  app.solid->SetColor(rgb(palette(app).muted));
  draw_text(target, L"CEILING 120  \x00B7  1 SAMPLE / SECOND", app.fmt_chip_label.Get(),
            D2D1::RectF(size.width - 330.0F, top + 4.0F, size.width - 96.0F, top + 20.0F),
            app.solid.Get());
  const D2D1_RECT_F badge =
      D2D1::RectF(size.width - 88.0F, top + 5.0F, size.width - 12.0F, top + 19.0F);
  app.solid->SetColor(rgb(palette(app).accent));
  target.FillRoundedRectangle(D2D1::RoundedRect(badge, 2.0F, 2.0F), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).on_accent));
  draw_text(target, L"SAMPLING", app.fmt_chip_label.Get(),
            D2D1::RectF(badge.left + 4.0F, badge.top, badge.right - 4.0F, badge.bottom),
            app.solid.Get());
}

void draw_edges(App& app, ID2D1RenderTarget& target) {
  if (app.snapshot.edges.empty()) {
    return;
  }
  ComPtr<ID2D1PathGeometry> geometry;
  if (FAILED(app.d2d->CreatePathGeometry(geometry.GetAddressOf()))) {
    return;
  }
  ComPtr<ID2D1GeometrySink> sink;
  if (FAILED(geometry->Open(sink.GetAddressOf()))) {
    return;
  }
  bool any = false;
  for (const ClusterEdge& edge : app.snapshot.edges) {
    const LayoutNode* parent = layout_node(app, edge.parent);
    const LayoutNode* child = layout_node(app, edge.child);
    if (parent == nullptr || child == nullptr) {
      continue;
    }
    // The tree grows left to right, so every edge is a parent-to-child step of
    // exactly one column. Each edge leaves the parent's screen from its right
    // side, runs to one vertical bus in the middle of the column gap, then enters
    // the child from its left side. Siblings share that bus line, which is what
    // turns a pile of elbows into one readable trunk instead of a tangle.
    const float start_y = parent->y + kIconHeight / 2.0F + 2.0F;
    const float end_y = child->y + kIconHeight / 2.0F + 2.0F;
    const float start_x = parent->x + (kNodeWidth + kIconWidth) / 2.0F;
    const float end_x = child->x + (kNodeWidth - kIconWidth) / 2.0F;
    const float bus = parent->x + kNodeWidth + kGapX * 0.5F;
    sink->BeginFigure(D2D1::Point2F(start_x, start_y), D2D1_FIGURE_BEGIN_HOLLOW);
    if (std::abs(bus - start_x) > 0.5F) {
      sink->AddLine(D2D1::Point2F(bus, start_y));
    }
    if (std::abs(end_y - start_y) > 0.5F) {
      sink->AddLine(D2D1::Point2F(bus, end_y));
    }
    sink->AddLine(D2D1::Point2F(end_x, end_y));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    any = true;
  }
  if (FAILED(sink->Close()) || !any) {
    return;
  }
  app.solid->SetColor(rgb(palette(app).edge));
  target.DrawGeometry(geometry.Get(), app.solid.Get(), 1.0F, app.dotted.Get());
}

void draw_monitor(App& app, ID2D1RenderTarget& target, D2D1_POINT_2F center, bool lit,
                  bool selected) {
  const float left = center.x - kIconWidth / 2.0F;
  const float top = center.y - kIconHeight / 2.0F;
  const D2D1_RECT_F screen = D2D1::RectF(left, top, left + kIconWidth, top + kIconHeight - 10.0F);

  app.solid->SetColor(rgb(palette(app).edge));
  target.FillRectangle(D2D1::RectF(center.x - 4.0F, screen.bottom, center.x + 5.0F,
                                   screen.bottom + 5.0F),
                       app.solid.Get());
  target.FillRoundedRectangle(
      D2D1::RoundedRect(D2D1::RectF(center.x - 13.0F, screen.bottom + 5.0F, center.x + 13.0F,
                                    screen.bottom + 8.0F),
                        1.5F, 1.5F),
      app.solid.Get());

  // A module this window did not start stays dark, as in the reference map: only
  // a running process lights the screen, so Machine Manager is not lit by
  // default (PRD FR-10). Lit is the lighter state, as in the reference window,
  // so a running module reads at a glance.
  if (lit) {
    app.solid->SetColor(rgb(palette(app).screen_lit));
  } else {
    app.solid->SetColor(rgb(palette(app).screen_off));
  }
  target.FillRoundedRectangle(D2D1::RoundedRect(screen, 2.0F, 2.0F), app.solid.Get());
  app.solid->SetColor(selected ? rgb(palette(app).accent) : rgb(palette(app).edge));
  target.DrawRoundedRectangle(D2D1::RoundedRect(screen, 2.0F, 2.0F), app.solid.Get(),
                              selected ? 2.0F : 1.0F);

  app.solid->SetColor(lit ? rgb(palette(app).screen_line_lit) : rgb(palette(app).screen_line));
  target.DrawRectangle(D2D1::RectF(screen.left + 4.0F, screen.top + 4.0F, screen.right - 4.0F,
                                   screen.bottom - 4.0F),
                       app.solid.Get());
}

/// The certification module is this process, so its own monitor is lit from the
/// first frame even though no child process was started for it.
[[nodiscard]] bool is_certification_module(std::string_view module) noexcept {
  constexpr std::string_view kName = "Certification";
  if (module.size() != kName.size()) {
    return false;
  }
  for (std::size_t index = 0; index < module.size(); ++index) {
    const char left = static_cast<char>(
        std::tolower(static_cast<unsigned char>(module[index])));
    const char right = static_cast<char>(
        std::tolower(static_cast<unsigned char>(kName[index])));
    if (left != right) {
      return false;
    }
  }
  return true;
}

/// The certification body is this process: it has no child executable to browse,
/// start, stop, or hide, so its card carries the node facts alone (owner request).
[[nodiscard]] bool card_has_actions(const App& app) {
  const replace::gui::ClusterNode* node = snapshot_node(app, app.popover_body);
  return node != nullptr && !is_certification_module(node->module);
}

void draw_nodes(App& app, ID2D1RenderTarget& target) {
  for (const LayoutNode& placed : app.layout.nodes) {
    const replace::gui::ClusterNode* node = snapshot_node(app, placed.body_id);
    if (node == nullptr) {
      continue;
    }
    const bool selected = app.selected_body == node->body_id;
    const bool hovered = !selected && app.hover_body == node->body_id;
    const auto state = app.modules.find(node->body_id);
    // The certification window is the running process itself, so its monitor is
    // lit from the first frame (owner request); every other node lights only
    // while this window has its process running.
    const bool lit = is_certification_module(node->module) ||
                     (state != app.modules.end() && state->second.running);

    if (hovered || selected) {
      app.solid->SetColor(selected ? rgb(palette(app).accent, 0.18F) : rgb(palette(app).accent, 0.09F));
      target.FillRoundedRectangle(
          D2D1::RoundedRect(D2D1::RectF(placed.x - 8.0F, placed.y - 6.0F,
                                        placed.x + kNodeWidth + 8.0F, placed.y + kNodeHeight),
                            6.0F, 6.0F),
          app.solid.Get());
    }

    draw_monitor(app, target,
                 D2D1::Point2F(placed.x + kNodeWidth / 2.0F, placed.y + kIconHeight / 2.0F + 2.0F),
                 lit, selected);

    const std::wstring label = std::to_wstring(node->body_id) + L"-" + widen(node->module);
    app.solid->SetColor(selected ? rgb(palette(app).accent_text) : rgb(palette(app).text));
    draw_text(target, label, app.fmt_node.Get(),
              D2D1::RectF(placed.x, placed.y + kIconHeight + 8.0F, placed.x + kNodeWidth,
                          placed.y + kNodeHeight),
              app.solid.Get());
  }
}

/// Identifies one pill of the map action row for hover bookkeeping.
enum class ActionPill : int {
  start_all = 0,
  stop_all = 1,
  hide_all = 2,
  smc = 3,
};

/// Left-hand action row on the map: `Start all`, `Stop all`, `Hide all`, and
/// `Open SMC.exe`. They act on the module processes and their windows, never on
/// the map itself.
struct ActionRow final {
  D2D1_RECT_F start_all{};
  D2D1_RECT_F stop_all{};
  D2D1_RECT_F hide_all{};
  D2D1_RECT_F smc{};
};

[[nodiscard]] ActionRow action_row(const App& app, D2D1_SIZE_F size) {
  const D2D1_RECT_F map = map_rect(size, log_panel_height(app, size));
  constexpr float kGap = 6.0F;
  constexpr float kHeight = 24.0F;
  // Stacked vertically (owner request): one column at the map's top-left corner,
  // each pill directly under the one above.
  const float left = map.left + 14.0F;
  const float right = left + 104.0F;
  const float top = map.top + 44.0F;
  ActionRow row;
  row.start_all = D2D1::RectF(left, top, right, top + kHeight);
  row.stop_all = D2D1::RectF(left, row.start_all.bottom + kGap, right,
                             row.start_all.bottom + kGap + kHeight);
  row.hide_all = D2D1::RectF(left, row.stop_all.bottom + kGap, right,
                             row.stop_all.bottom + kGap + kHeight);
  row.smc = D2D1::RectF(left, row.hide_all.bottom + kGap, right,
                        row.hide_all.bottom + kGap + kHeight);
  return row;
}

/// True when any module this window started is still running, which is what
/// makes `Stop all` and `Hide all` meaningful.
[[nodiscard]] bool any_module_running(const App& app) {
  for (const auto& [body_id, state] : app.modules) {
    if (state.running) {
      return true;
    }
  }
  return false;
}

/// Draws one action pill. A hovered, enabled pill lifts to a light accent tint so
/// the row answers the pointer the way the reference window's buttons do.
void draw_action_pill(App& app, ID2D1RenderTarget& target, const D2D1_RECT_F& pill,
                      std::wstring_view label, bool enabled, bool hot) {
  const bool lifted = enabled && hot;
  app.solid->SetColor(lifted ? rgb(palette(app).pill_hover_fill) : rgb(palette(app).pill_fill));
  target.FillRoundedRectangle(D2D1::RoundedRect(pill, 4.0F, 4.0F), app.solid.Get());
  app.solid->SetColor(lifted ? rgb(palette(app).accent) : rgb(palette(app).border_strong));
  target.DrawRoundedRectangle(D2D1::RoundedRect(pill, 4.0F, 4.0F), app.solid.Get(), 1.0F);
  app.solid->SetColor(!enabled ? rgb(palette(app).faint) : (lifted ? rgb(palette(app).accent_text) : rgb(palette(app).text)));
  const std::wstring text(label);
  draw_text(target, text, app.fmt_button.Get(),
            D2D1::RectF(pill.left + 4.0F, pill.top, pill.right - 4.0F, pill.bottom),
            app.solid.Get());
}

/// Pill under the cursor, or -1. Disabled pills stay inert so the pointer cannot
/// promise an action the click will refuse.
[[nodiscard]] int action_pill_at(const App& app, const ActionRow& row, D2D1_POINT_2F cursor) {
  const auto hits = [&cursor](const D2D1_RECT_F& rect) {
    return cursor.x >= rect.left && cursor.x <= rect.right && cursor.y >= rect.top &&
           cursor.y <= rect.bottom;
  };
  if (hits(row.start_all)) {
    return static_cast<int>(ActionPill::start_all);
  }
  if (hits(row.stop_all) && any_module_running(app)) {
    return static_cast<int>(ActionPill::stop_all);
  }
  if (hits(row.hide_all)) {
    return static_cast<int>(ActionPill::hide_all);
  }
  if (hits(row.smc)) {
    return static_cast<int>(ActionPill::smc);
  }
  return -1;
}

[[nodiscard]] bool any_window_hidden(App& app) {
  for (auto entry = app.hidden_windows.begin(); entry != app.hidden_windows.end();) {
    const int body_id = entry->first;
    ++entry;
    if (node_windows_hidden(app, body_id)) {
      return true;
    }
  }
  return false;
}

void draw_action_row(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  const ActionRow row = action_row(app, size);
  const bool running = any_module_running(app);
  draw_action_pill(app, target, row.start_all, L"Start all", true,
                   app.action_hot == static_cast<int>(ActionPill::start_all));
  draw_action_pill(app, target, row.stop_all, L"Stop all", running,
                   app.action_hot == static_cast<int>(ActionPill::stop_all));
  const bool hidden = any_window_hidden(app);
  draw_action_pill(app, target, row.hide_all, hidden ? L"Unhide all" : L"Hide all",
                   running || hidden, app.action_hot == static_cast<int>(ActionPill::hide_all));
  draw_action_pill(app, target, row.smc, L"Open SMC.exe", true,
                   app.action_hot == static_cast<int>(ActionPill::smc));
}

/// Screen rectangle of one placed node, at the current zoom and pan.
[[nodiscard]] D2D1_RECT_F node_screen_rect(const App& app, const LayoutNode& node) {
  return D2D1::RectF(app.pan.x + node.x * app.zoom, app.pan.y + node.y * app.zoom,
                     app.pan.x + (node.x + kNodeWidth) * app.zoom,
                     app.pan.y + (node.y + kNodeHeight) * app.zoom);
}

struct PopoverGeometry final {
  D2D1_RECT_F card{};
  D2D1_RECT_F buttons[4]{};
  /// False when no card is open, or for the certification body, whose card has
  /// no actions at all.
  bool actions = false;
};

/// One button row at the bottom of a card. Both the node popover and the SMC
/// card use it, so their hit targets stay exactly where they are painted.
void fill_card_buttons(const D2D1_RECT_F& card, D2D1_RECT_F (&buttons)[4]) {
  const float button_top = card.bottom - 34.0F;
  const float width = card.right - card.left;
  const float button_width = (width - 24.0F - 3.0F * 6.0F) / 4.0F;
  for (std::size_t index = 0; index < 4; ++index) {
    const float button_left = card.left + 12.0F +
                              static_cast<float>(index) * (button_width + 6.0F);
    buttons[index] = D2D1::RectF(button_left, button_top, button_left + button_width,
                                 button_top + 22.0F);
  }
}

[[nodiscard]] bool popover_geometry(const App& app, D2D1_SIZE_F size, PopoverGeometry& out) {
  if (app.popover_body < 0) {
    return false;
  }
  const LayoutNode* placed = layout_node(app, app.popover_body);
  if (placed == nullptr) {
    return false;
  }
  const D2D1_RECT_F anchor = node_screen_rect(app, *placed);
  const D2D1_RECT_F map = map_rect(size, log_panel_height(app, size));
  constexpr float kCardWidth = 276.0F;
  constexpr float kCardHeight = 150.0F;
  out.actions = card_has_actions(app);
  // The certification card ends below its last fact row instead of leaving room
  // for buttons that are not there (owner request).
  const float card_height = out.actions ? kCardHeight : kCardHeight - 44.0F;
  // Right of the node where it fits, else left, and always inside the map.
  float left = anchor.right + 14.0F;
  if (left + kCardWidth > map.right - 12.0F) {
    left = anchor.left - kCardWidth - 14.0F;
  }
  left = std::clamp(left, map.left + 12.0F, std::max(map.left + 12.0F, map.right - 12.0F - kCardWidth));
  float top = std::clamp(anchor.top - 24.0F, map.top + 12.0F,
                         std::max(map.top + 12.0F, map.bottom - 12.0F - card_height));
  out.card = D2D1::RectF(left, top, left + kCardWidth, top + card_height);
  if (!out.actions) {
    return true;
  }

  fill_card_buttons(out.card, out.buttons);
  return true;
}

/// One rule for all four card actions: `Browse` is always available, `Start` only
/// while the module is stopped, and `Stop`/`Hide` only once it is running (owner
/// request). Paint, hover, and click all read it, so a greyed button is inert.
[[nodiscard]] bool card_button_enabled(const App& app, int body_id, NodeAction action) {
  if (action == NodeAction::browse) {
    return true;
  }
  const auto state = app.modules.find(body_id);
  const bool running = state != app.modules.end() && state->second.running;
  return action == NodeAction::start ? !running : running;
}

/// Paints one card's four actions from the shared enable rule.
void draw_card_buttons(App& app, ID2D1RenderTarget& target, const D2D1_RECT_F (&buttons)[4],
                       const std::wstring (&labels)[4], int body_id, int hot) {
  for (std::size_t index = 0; index < 4; ++index) {
    const auto action = static_cast<NodeAction>(index);
    const bool enabled = card_button_enabled(app, body_id, action);
    const bool lifted = enabled && hot == static_cast<int>(index);
    app.solid->SetColor(lifted ? rgb(palette(app).accent) : rgb(palette(app).chip_fill));
    target.FillRoundedRectangle(D2D1::RoundedRect(buttons[index], 3.0F, 3.0F), app.solid.Get());
    app.solid->SetColor(!enabled ? rgb(palette(app).faint)
                                 : (lifted ? rgb(palette(app).on_accent)
                                           : rgb(palette(app).text)));
    draw_text(target, labels[index], app.fmt_button.Get(), buttons[index], app.solid.Get());
  }
}

/// SMC is not a graph node, so its card is anchored to the action pill that
/// opened it rather than to a map node. `actions` doubles as the open flag.
[[nodiscard]] PopoverGeometry smc_card_geometry(const App& app, D2D1_SIZE_F size) {
  PopoverGeometry out;
  if (!app.smc_card_open) {
    return out;
  }
  const D2D1_RECT_F map = map_rect(size, log_panel_height(app, size));
  constexpr float kCardWidth = 276.0F;
  constexpr float kCardHeight = 150.0F;
  const ActionRow row = action_row(app, size);
  const float left = std::clamp(row.smc.right + 12.0F, map.left + 12.0F,
                                std::max(map.left + 12.0F, map.right - 12.0F - kCardWidth));
  const float top = std::clamp(row.smc.top - 10.0F, map.top + 12.0F,
                               std::max(map.top + 12.0F, map.bottom - 12.0F - kCardHeight));
  out.card = D2D1::RectF(left, top, left + kCardWidth, top + kCardHeight);
  out.actions = true;
  fill_card_buttons(out.card, out.buttons);
  return out;
}

void draw_smc_card(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  const PopoverGeometry geometry = smc_card_geometry(app, size);
  if (!geometry.actions) {
    return;
  }
  app.solid->SetColor(rgb(palette(app).card_raised, 0.98F));
  target.FillRoundedRectangle(D2D1::RoundedRect(geometry.card, 6.0F, 6.0F), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).border_strong));
  target.DrawRoundedRectangle(D2D1::RoundedRect(geometry.card, 6.0F, 6.0F), app.solid.Get(), 1.0F);

  const float left = geometry.card.left + 12.0F;
  const float right = geometry.card.right - 12.0F;
  float y = geometry.card.top + 8.0F;
  app.solid->SetColor(rgb(palette(app).accent_text));
  draw_text(target, L"SMC", app.fmt_log_header.Get(),
            D2D1::RectF(left, y, right, y + 18.0F), app.solid.Get());
  y += 20.0F;

  load_module_overrides(app);
  const auto override = app.module_paths.find("SMC");
  const std::wstring directory = executable_directory();
  const std::wstring path =
      override != app.module_paths.end() && !override->second.empty()
          ? override->second
          : (directory.empty() ? L"SMC.exe" : directory + L"\\SMC.exe");
  const std::wstring rows[3] = {
      path,
      L"module SMC  \x00B7  external tool",
      run_state_text(app, kSmcBodyId),
  };
  app.solid->SetColor(rgb(palette(app).muted));
  for (const std::wstring& row : rows) {
    draw_text(target, row, app.fmt_log_text.Get(), D2D1::RectF(left, y, right, y + 17.0F),
              app.solid.Get());
    y += 18.0F;
  }

  const std::wstring labels[4] = {L"Browse", L"Start", L"Stop",
                                  node_windows_hidden(app, kSmcBodyId) ? L"Unhide" : L"Hide"};
  draw_card_buttons(app, target, geometry.buttons, labels, kSmcBodyId, app.smc_card_hot);
}

void draw_popover(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  PopoverGeometry geometry;
  if (!popover_geometry(app, size, geometry)) {
    return;
  }
  const replace::gui::ClusterNode* node = snapshot_node(app, app.popover_body);
  if (node == nullptr) {
    return;
  }
  app.solid->SetColor(rgb(palette(app).card_raised, 0.98F));
  target.FillRoundedRectangle(D2D1::RoundedRect(geometry.card, 6.0F, 6.0F), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).border_strong));
  target.DrawRoundedRectangle(D2D1::RoundedRect(geometry.card, 6.0F, 6.0F), app.solid.Get(), 1.0F);

  const float left = geometry.card.left + 12.0F;
  const float right = geometry.card.right - 12.0F;
  float y = geometry.card.top + 8.0F;
  app.solid->SetColor(rgb(palette(app).accent_text));
  draw_text(target, node_label(app, app.popover_body), app.fmt_log_header.Get(),
            D2D1::RectF(left, y, right, y + 18.0F), app.solid.Get());
  y += 20.0F;

  std::wstring machine = node->machine.empty() ? L"unassigned machine" : widen(node->machine);
  if (node->port > 0) {
    machine += L" :" + std::to_wstring(node->port);
  }
  const std::wstring rows[3] = {
      machine,
      L"module " + std::to_wstring(node->module_id) + L"  \x00B7  " +
          (node->shard.empty() ? L"-" : widen(node->shard)) + L" / " +
          (node->division.empty() ? L"-" : widen(node->division)),
      run_state_text(app, app.popover_body),
  };
  app.solid->SetColor(rgb(palette(app).muted));
  for (const std::wstring& row : rows) {
    draw_text(target, row, app.fmt_log_text.Get(), D2D1::RectF(left, y, right, y + 17.0F),
              app.solid.Get());
    y += 18.0F;
  }

  if (geometry.actions) {
    const std::wstring labels[4] = {
        L"Browse", L"Start", L"Stop",
        node_windows_hidden(app, app.popover_body) ? L"Unhide" : L"Hide"};
    draw_card_buttons(app, target, geometry.buttons, labels, app.popover_body, app.popover_hot);
  }
}

void draw_selection_bar(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {

  const replace::gui::ClusterNode* node = snapshot_node(app, app.selected_body);
  if (node == nullptr) {
    return;
  }
  const D2D1_RECT_F map = map_rect(size, log_panel_height(app, size));
  std::wstring text = L"body " + std::to_wstring(node->body_id) + L"  \x00B7  module " +
                      std::to_wstring(node->module_id) + L"  \x00B7  ";
  text += node->machine.empty() ? L"unassigned machine" : widen(node->machine);
  text += node->port > 0 ? L" :" + std::to_wstring(node->port) : L"";
  text += L"  \x00B7  ";
  text += node->shard.empty() ? L"-" : widen(node->shard);
  text += L" / ";
  text += node->division.empty() ? L"-" : widen(node->division);
  text += node->certifier_id == 0 ? L"  \x00B7  root" : L"";

  const D2D1_RECT_F bar = D2D1::RectF(map.left + 14.0F, map.top + 12.0F,
                                      map.left + 14.0F + 520.0F, map.top + 38.0F);
  app.solid->SetColor(rgb(palette(app).pill_fill, 0.94F));
  target.FillRoundedRectangle(D2D1::RoundedRect(bar, 4.0F, 4.0F), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).border_strong));
  target.DrawRoundedRectangle(D2D1::RoundedRect(bar, 4.0F, 4.0F), app.solid.Get(), 1.0F);
  app.solid->SetColor(rgb(palette(app).text));
  draw_text(target, text, app.fmt_log_text.Get(),
            D2D1::RectF(bar.left + 10.0F, bar.top, bar.right - 10.0F, bar.bottom), app.solid.Get());
}

[[nodiscard]] D2D1_RECT_F zoom_pill(const App& app, D2D1_SIZE_F size) {
  const D2D1_RECT_F map = map_rect(size, log_panel_height(app, size));
  return D2D1::RectF(map.right - 176.0F, map.top + 12.0F, map.right - 14.0F, map.top + 38.0F);
}

void draw_zoom_pill(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  const D2D1_RECT_F pill = zoom_pill(app, size);
  app.solid->SetColor(rgb(palette(app).pill_fill, 0.94F));
  target.FillRoundedRectangle(D2D1::RoundedRect(pill, 4.0F, 4.0F), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).border_strong));
  target.DrawRoundedRectangle(D2D1::RoundedRect(pill, 4.0F, 4.0F), app.solid.Get(), 1.0F);

  const float y = (pill.top + pill.bottom) / 2.0F;
  app.solid->SetColor(rgb(palette(app).muted));
  target.DrawLine(D2D1::Point2F(pill.left + 10.0F, y), D2D1::Point2F(pill.left + 20.0F, y),
                  app.solid.Get(), 1.4F);
  target.DrawLine(D2D1::Point2F(pill.right - 22.0F, y), D2D1::Point2F(pill.right - 12.0F, y),
                  app.solid.Get(), 1.4F);
  target.DrawLine(D2D1::Point2F(pill.right - 17.0F, y - 5.0F),
                  D2D1::Point2F(pill.right - 17.0F, y + 5.0F), app.solid.Get(), 1.4F);

  wchar_t percent[16]{};
  swprintf_s(percent, L"%d%%", static_cast<int>(std::lround(app.zoom * 100.0F)));
  app.solid->SetColor(rgb(palette(app).text));
  draw_text(target, percent, app.fmt_pill.Get(),
            D2D1::RectF(pill.left + 24.0F, pill.top, pill.right - 26.0F, pill.bottom),
            app.solid.Get());
}

/// Draws the transient instruction banner near the top of the map, centred, so it
/// reads the same whatever the window size. Nothing is drawn when no notice is
/// pending, which is the normal state.
void draw_notice(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  if (app.notice.empty()) {
    return;
  }
  const D2D1_RECT_F map = map_rect(size, log_panel_height(app, size));
  constexpr float kWidth = 560.0F;
  constexpr float kHeight = 34.0F;
  const float centre = (map.left + map.right) / 2.0F;
  const D2D1_RECT_F banner = D2D1::RectF(centre - kWidth / 2.0F, map.top + 14.0F,
                                         centre + kWidth / 2.0F, map.top + 14.0F + kHeight);
  app.solid->SetColor(rgb(palette(app).card_raised, 0.97F));
  target.FillRoundedRectangle(D2D1::RoundedRect(banner, 5.0F, 5.0F), app.solid.Get());
  // The accent edge states that this is an instruction, not part of the map.
  app.solid->SetColor(rgb(palette(app).accent));
  target.DrawRoundedRectangle(D2D1::RoundedRect(banner, 5.0F, 5.0F), app.solid.Get(), 1.5F);
  app.solid->SetColor(rgb(palette(app).accent_text));
  draw_text(target, app.notice, app.fmt_button.Get(),
            D2D1::RectF(banner.left + 12.0F, banner.top, banner.right - 12.0F, banner.bottom),
            app.solid.Get());
}

[[nodiscard]] D2D1_RECT_F log_search_rect(D2D1_SIZE_F size, float log_height) {
  const float top = size.height - log_height + kLogHandleHeight;
  return D2D1::RectF(10.0F, top + 3.0F, 320.0F, top + 25.0F);
}

[[nodiscard]] D2D1_RECT_F log_filter_rect(D2D1_SIZE_F size, float log_height) {
  const float top = size.height - log_height + kLogHandleHeight;
  return D2D1::RectF(size.width - 122.0F, top + 5.0F, size.width - 12.0F, top + 24.0F);
}

[[nodiscard]] bool log_visible(const App& app, const LogEntry& entry) {
  if (app.log_filter == 1 && entry.warning) {
    return false;
  }
  if (app.log_filter == 2 && !entry.warning) {
    return false;
  }
  if (app.log_search.empty()) {
    return true;
  }
  std::wstring haystack = entry.text;
  std::wstring needle = app.log_search;
  std::transform(haystack.begin(), haystack.end(), haystack.begin(),
                 [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
  std::transform(needle.begin(), needle.end(), needle.begin(),
                 [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
  return haystack.find(needle) != std::wstring::npos;
}

/// The band the log rows occupy: below the column header, above the panel edge.
[[nodiscard]] D2D1_RECT_F log_rows_rect(D2D1_SIZE_F size, float log_height) {
  const float top = size.height - log_height + kLogHandleHeight;
  return D2D1::RectF(0.0F, top + 52.0F, size.width - 14.0F, size.height - 4.0F);
}

/// The scroll bar's track, in the strip the rows leave free on the right.
[[nodiscard]] D2D1_RECT_F log_scrollbar_rect(D2D1_SIZE_F size, float log_height) {
  const D2D1_RECT_F rows = log_rows_rect(size, log_height);
  return D2D1::RectF(size.width - kLogScrollbarWidth - 8.0F, rows.top,
                     size.width - 8.0F, rows.bottom);
}

/// The grip band on the panel's top edge. Dragging it changes the panel height and
/// a double click toggles between the collapsed and expanded heights.
[[nodiscard]] D2D1_RECT_F log_grip_rect(D2D1_SIZE_F size, float log_height) {
  const float top = size.height - log_height;
  return D2D1::RectF(0.0F, top, size.width, top + kLogHandleHeight);
}

/// How many entries the current filter and search let through.
[[nodiscard]] std::size_t log_visible_count(const App& app) {
  std::size_t shown = 0;
  for (const LogEntry& entry : app.log) {
    if (log_visible(app, entry)) {
      ++shown;
    }
  }
  return shown;
}

/// Visible entries, oldest first, which is the order the rows are drawn in.
[[nodiscard]] std::vector<const LogEntry*> log_visible_entries(const App& app) {
  std::vector<const LogEntry*> rows;
  for (auto entry = app.log.rbegin(); entry != app.log.rend(); ++entry) {
    if (log_visible(app, *entry)) {
      rows.push_back(&*entry);
    }
  }
  return rows;
}

[[nodiscard]] bool log_has_selection(const App& app) {
  return app.log_sel_anchor != 0 && app.log_sel_end != 0;
}

[[nodiscard]] bool log_selected(const App& app, const LogEntry& entry) {
  if (!log_has_selection(app)) {
    return false;
  }
  const std::uint64_t low = std::min(app.log_sel_anchor, app.log_sel_end);
  const std::uint64_t high = std::max(app.log_sel_anchor, app.log_sel_end);
  return entry.id >= low && entry.id <= high;
}

/// Id of the visible entry under `y`, clamped to the first/last row when the
/// pointer is above or below the list (so a drag past the edge still extends).
/// Zero when nothing is visible.
[[nodiscard]] std::uint64_t log_id_at(const App& app, D2D1_SIZE_F size, float y) {
  const std::vector<const LogEntry*> rows = log_visible_entries(app);
  if (rows.empty()) {
    return 0;
  }
  const D2D1_RECT_F area = log_rows_rect(size, log_panel_height(app, size));
  const float total = static_cast<float>(rows.size()) * kLogRowHeight;
  const float first = area.bottom - total + app.log_scroll;
  const float index = std::floor((y - first) / kLogRowHeight);
  const auto clamped = static_cast<std::size_t>(
      std::clamp(index, 0.0F, static_cast<float>(rows.size() - 1)));
  return rows[clamped]->id;
}

/// Text of the selected lines, or of every visible line when nothing is selected,
/// one per line as `[time] type: text`. The full text is copied, not what fits
/// on screen, so a long error can be pasted whole.
[[nodiscard]] std::wstring log_copy_text(const App& app) {
  const bool selection = log_has_selection(app);
  std::wstring out;
  for (const LogEntry* entry : log_visible_entries(app)) {
    if (selection && !log_selected(app, *entry)) {
      continue;
    }
    out += L"[" + stamp_text(entry->at) + L"] " + (entry->warning ? L"warn" : L"notify") +
           L": " + entry->text + L"\r\n";
  }
  return out;
}

/// Puts the log text on the clipboard. Returns the number of lines copied.
std::size_t copy_log_to_clipboard(App& app) {
  const std::wstring text = log_copy_text(app);
  if (text.empty()) {
    return 0;
  }
  if (OpenClipboard(app.window) == FALSE) {
    push_log(app, true, L"Copy: the clipboard is busy, try again.");
    return 0;
  }
  EmptyClipboard();
  const std::size_t bytes = (text.size() + 1) * sizeof(wchar_t);
  HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
  if (memory != nullptr) {
    void* locked = GlobalLock(memory);
    if (locked != nullptr) {
      std::memcpy(locked, text.c_str(), bytes);
      GlobalUnlock(memory);
      if (SetClipboardData(CF_UNICODETEXT, memory) == nullptr) {
        GlobalFree(memory);
      }
    } else {
      GlobalFree(memory);
    }
  }
  CloseClipboard();
  return static_cast<std::size_t>(std::count(text.begin(), text.end(), L'\n'));
}

void select_all_log(App& app) {
  const std::vector<const LogEntry*> rows = log_visible_entries(app);
  if (rows.empty()) {
    return;
  }
  app.log_sel_anchor = rows.front()->id;
  app.log_sel_end = rows.back()->id;
}

[[nodiscard]] D2D1_RECT_F log_copy_rect(D2D1_SIZE_F size, float log_height) {
  const float top = size.height - log_height + kLogHandleHeight;
  return D2D1::RectF(size.width - 206.0F, top + 5.0F, size.width - 128.0F, top + 24.0F);
}

/// Scroll distance available beyond the first screenful of rows. Zero when every
/// visible entry already fits, which is what hides the bar.
[[nodiscard]] float log_scroll_limit(const App& app, D2D1_SIZE_F size) {
  const D2D1_RECT_F rows = log_rows_rect(size, log_panel_height(app, size));
  const float total = static_cast<float>(log_visible_count(app)) * kLogRowHeight;
  return std::max(0.0F, total - (rows.bottom - rows.top));
}

/// Thumb height for the log bar: proportional, with a floor so a long log still
/// shows something to grab.
[[nodiscard]] float log_thumb_height(float view, float limit) {
  if (limit <= 0.0F || view <= 0.0F) {
    return view;
  }
  const float proportional = view * (view / (view + limit));
  return std::clamp(proportional, 24.0F, view);
}

/// Scroll offset a press at `y` inside the track asks for, keeping the thumb's
/// centre under the pointer. The bottom of the track is offset zero (newest).
[[nodiscard]] float log_scroll_for_pointer(const D2D1_RECT_F& track, float y, float limit) {
  const float view = track.bottom - track.top;
  if (limit <= 0.0F || view <= 0.0F) {
    return 0.0F;
  }
  const float thumb = log_thumb_height(view, limit);
  const float travel = view - thumb;
  if (travel <= 0.0F) {
    return 0.0F;
  }
  const float relative = y - track.top - thumb * 0.5F;
  return std::clamp(limit * (travel - relative) / travel, 0.0F, limit);
}

void draw_log_panel(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  const float log_height = log_panel_height(app, size);
  const float top = size.height - log_height;
  app.solid->SetColor(rgb(palette(app).card));
  target.FillRectangle(D2D1::RectF(0.0F, top, size.width, size.height), app.solid.Get());

  // The grip band: a slightly lighter strip with a short bar in the middle, which
  // is the drag target that resizes the panel.
  const D2D1_RECT_F grip = log_grip_rect(size, log_height);
  app.solid->SetColor(rgb(app.log_height_drag ? palette(app).hover_fill : palette(app).sidebar));
  target.FillRectangle(grip, app.solid.Get());
  const float grip_centre = (grip.left + grip.right) / 2.0F;
  app.solid->SetColor(rgb(palette(app).border_strong));
  target.DrawLine(D2D1::Point2F(grip_centre - 18.0F, grip.top + 5.0F),
                  D2D1::Point2F(grip_centre + 18.0F, grip.top + 5.0F), app.solid.Get(), 2.0F);

  app.solid->SetColor(rgb(palette(app).border));
  target.FillRectangle(D2D1::RectF(0.0F, top, size.width, top + 1.0F), app.solid.Get());

  // Filter row: a clickable search field, the entry count, and the type filter.
  const float filter_top = top + kLogHandleHeight + 5.0F;
  const D2D1_RECT_F search = log_search_rect(size, log_height);
  app.solid->SetColor(app.log_search_focused ? rgb(palette(app).input_fill)
                                             : rgb(palette(app).input_fill_idle));
  target.FillRoundedRectangle(D2D1::RoundedRect(search, 3.0F, 3.0F), app.solid.Get());
  app.solid->SetColor(app.log_search_focused ? rgb(palette(app).accent) : rgb(palette(app).border));
  target.DrawRoundedRectangle(D2D1::RoundedRect(search, 3.0F, 3.0F), app.solid.Get(), 1.0F);

  app.solid->SetColor(rgb(palette(app).edge));
  target.DrawEllipse(D2D1::Ellipse(D2D1::Point2F(18.0F, filter_top + 8.0F), 5.0F, 5.0F),
                     app.solid.Get(), 1.2F);
  target.DrawLine(D2D1::Point2F(22.0F, filter_top + 12.0F),
                  D2D1::Point2F(26.0F, filter_top + 16.0F), app.solid.Get(), 1.4F);
  if (app.log_search.empty()) {
    app.solid->SetColor(rgb(palette(app).placeholder));
    draw_text(target, L"Search the log", app.fmt_log_text.Get(),
              D2D1::RectF(34.0F, filter_top, 240.0F, filter_top + 18.0F), app.solid.Get());
  } else {
    app.solid->SetColor(rgb(palette(app).text));
    draw_text(target, app.log_search,
              app.fmt_log_text.Get(),
              D2D1::RectF(34.0F, filter_top, search.right - 8.0F, filter_top + 18.0F),
              app.solid.Get());
    if (app.log_search_focused) {
      app.solid->SetColor(rgb(palette(app).accent));
      const float caret = 36.0F + static_cast<float>(app.log_search.size()) * 6.0F;
      target.DrawLine(D2D1::Point2F(caret, filter_top + 3.0F),
                      D2D1::Point2F(caret, filter_top + 15.0F), app.solid.Get(), 1.2F);
    }
  }

  const std::size_t shown = log_visible_count(app);
  const std::wstring count = shown == app.log.size()
                                 ? std::to_wstring(app.log.size()) + L" entries"
                                 : std::to_wstring(shown) + L" of " +
                                       std::to_wstring(app.log.size()) + L" entries";
  app.solid->SetColor(rgb(palette(app).faint));
  draw_text(target, count, app.fmt_log_text.Get(),
            D2D1::RectF(size.width - 420.0F, filter_top, size.width - 214.0F,
                        filter_top + 18.0F),
            app.solid.Get());
  const D2D1_RECT_F copy = log_copy_rect(size, log_height);
  app.solid->SetColor(rgb(palette(app).chip_fill));
  target.FillRoundedRectangle(D2D1::RoundedRect(copy, 3.0F, 3.0F), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).border_strong));
  target.DrawRoundedRectangle(D2D1::RoundedRect(copy, 3.0F, 3.0F), app.solid.Get(), 1.0F);
  app.solid->SetColor(rgb(palette(app).muted));
  draw_text(target, log_has_selection(app) ? L"Copy selected" : L"Copy all",
            app.fmt_button.Get(),
            D2D1::RectF(copy.left + 4.0F, copy.top, copy.right - 4.0F, copy.bottom),
            app.solid.Get());
  const D2D1_RECT_F filter = log_filter_rect(size, log_height);
  app.solid->SetColor(rgb(palette(app).chip_fill));
  target.FillRoundedRectangle(D2D1::RoundedRect(filter, 3.0F, 3.0F), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).border_strong));
  target.DrawRoundedRectangle(D2D1::RoundedRect(filter, 3.0F, 3.0F), app.solid.Get(), 1.0F);
  app.solid->SetColor(rgb(palette(app).muted));
  const wchar_t* filter_text =
      app.log_filter == 1 ? L"Notifications" : app.log_filter == 2 ? L"Warnings" : L"All types";
  draw_text(target, filter_text, app.fmt_button.Get(),
            D2D1::RectF(filter.left + 4.0F, filter.top, filter.right - 4.0F, filter.bottom),
            app.solid.Get());

  // Column header.
  const float header_top = top + kLogHandleHeight + 28.0F;
  app.solid->SetColor(rgb(palette(app).grid_header));
  target.FillRectangle(D2D1::RectF(0.0F, header_top, size.width, header_top + 20.0F),
                       app.solid.Get());
  app.solid->SetColor(rgb(palette(app).muted));
  draw_text(target, L"TYPE", app.fmt_log_header.Get(),
            D2D1::RectF(14.0F, header_top, 90.0F, header_top + 20.0F), app.solid.Get());
  draw_text(target, L"LOG", app.fmt_log_header.Get(),
            D2D1::RectF(100.0F, header_top, 300.0F, header_top + 20.0F), app.solid.Get());
  draw_text(target, L"TIME", app.fmt_log_header.Get(),
            D2D1::RectF(size.width - 240.0F, header_top, size.width - 14.0F, header_top + 20.0F),
            app.solid.Get());

  // Rows scroll inside their band. The log is stored newest-first, so walking it
  // backwards puts the oldest line at the top and the newest at the bottom; the
  // offset measures how far the view has moved up from the newest line.
  const D2D1_RECT_F rows_area = log_rows_rect(size, log_height);
  const float limit = log_scroll_limit(app, size);
  app.log_scroll = std::clamp(app.log_scroll, 0.0F, limit);
  const float total = static_cast<float>(log_visible_count(app)) * kLogRowHeight;

  target.PushAxisAlignedClip(rows_area, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  float y = rows_area.bottom - total + app.log_scroll;
  for (auto entry = app.log.rbegin(); entry != app.log.rend(); ++entry) {
    if (!log_visible(app, *entry)) {
      continue;
    }
    if (y + kLogRowHeight < rows_area.top) {
      y += kLogRowHeight;
      continue;
    }
    if (y > rows_area.bottom) {
      break;
    }
    if (log_selected(app, *entry)) {
      app.solid->SetColor(rgb(palette(app).accent, 0.22F));
      target.FillRectangle(D2D1::RectF(rows_area.left, y, rows_area.right, y + kLogRowHeight),
                           app.solid.Get());
    }
    app.solid->SetColor(entry->warning ? rgb(palette(app).warning) : rgb(palette(app).accent));
    target.FillEllipse(D2D1::Ellipse(D2D1::Point2F(20.0F, y + 9.0F), 3.0F, 3.0F),
                       app.solid.Get());
    app.solid->SetColor(rgb(palette(app).muted));
    draw_text(target, entry->warning ? L"warn" : L"notify", app.fmt_log_text.Get(),
              D2D1::RectF(30.0F, y, 92.0F, y + 18.0F), app.solid.Get());
    app.solid->SetColor(rgb(palette(app).text));
    draw_text(target, entry->text, app.fmt_log_text.Get(),
              D2D1::RectF(100.0F, y, size.width - 250.0F, y + 18.0F), app.solid.Get());
    app.solid->SetColor(rgb(palette(app).faint));
    draw_text(target, stamp_text(entry->at), app.fmt_log_time.Get(),
              D2D1::RectF(size.width - 240.0F, y, size.width - 14.0F, y + 18.0F),
              app.solid.Get());
    y += kLogRowHeight;
  }
  target.PopAxisAlignedClip();

  // The bar is drawn after the clip so its thumb is never clipped away with the
  // rows, and only when there is something to scroll.
  if (limit > 0.0F) {
    const D2D1_RECT_F track = log_scrollbar_rect(size, log_height);
    app.solid->SetColor(rgb(palette(app).chip_fill));
    target.FillRoundedRectangle(D2D1::RoundedRect(track, 3.0F, 3.0F), app.solid.Get());
    const float view = track.bottom - track.top;
    const float thumb = log_thumb_height(view, limit);
    const float travel = view - thumb;
    // Offset zero is the bottom of the list (the newest line), so the thumb
    // starts at the bottom of the track and moves up towards older entries.
    const float position = limit > 0.0F ? (limit - app.log_scroll) / limit : 0.0F;
    const float thumb_top = track.top + travel * position;
    app.solid->SetColor(rgb(palette(app).border_strong));
    target.FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(track.left, thumb_top, track.right, thumb_top + thumb),
                          3.0F, 3.0F),
        app.solid.Get());
  }
}

[[nodiscard]] std::wstring uptime_text(const App& app) {
  if (app.started_tick == 0) {
    return L"-";
  }
  const ULONGLONG elapsed = (GetTickCount64() - app.started_tick) / 1000ULL;
  const ULONGLONG hours = elapsed / 3600ULL;
  const ULONGLONG minutes = (elapsed % 3600ULL) / 60ULL;
  const ULONGLONG seconds = elapsed % 60ULL;
  wchar_t buffer[32]{};
  swprintf_s(buffer, L"%llu:%02llu:%02llu", hours, minutes, seconds);
  return buffer;
}

void draw_page_shell(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size,
                     const wchar_t* title) {
  const D2D1_RECT_F body = map_rect(size, log_panel_height(app, size));
  app.solid->SetColor(rgb(palette(app).card));
  target.FillRectangle(body, app.solid.Get());
  app.solid->SetColor(rgb(palette(app).muted));
  draw_text(target, title, app.fmt_log_header.Get(),
            D2D1::RectF(body.left + 20.0F, body.top + 14.0F, body.right - 20.0F,
                        body.top + 32.0F),
            app.solid.Get());
}

void draw_row_pair(App& app, ID2D1RenderTarget& target, float left, float right, float y,
                   std::wstring_view label, std::wstring_view value) {
  app.solid->SetColor(rgb(palette(app).faint));
  draw_text(target, label, app.fmt_log_text.Get(),
            D2D1::RectF(left, y, left + 150.0F, y + 20.0F), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).text));
  draw_text(target, value, app.fmt_log_text.Get(),
            D2D1::RectF(left + 158.0F, y, right, y + 20.0F), app.solid.Get());
}

/// The Application tab: facts about this process, filled by `main.cpp` so the
/// window never reads the configuration itself.
void draw_application_page(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  draw_page_shell(app, target, size, L"APPLICATION");
  const D2D1_RECT_F body = map_rect(size, log_panel_height(app, size));
  const float left = body.left + 24.0F;
  const float right = body.right - 24.0F;
  float y = body.top + 44.0F;

  draw_row_pair(app, target, left, right, y, L"Version", widen(app.options.version));
  y += 22.0F;
  draw_row_pair(app, target, left, right, y, L"PID", std::to_wstring(GetCurrentProcessId()));
  y += 22.0F;
  draw_row_pair(app, target, left, right, y, L"Uptime", uptime_text(app));
  y += 22.0F;
  draw_row_pair(app, target, left, right, y, L"Map",
                app.live ? L"live certification graph" : L"demo topology");
  y += 22.0F;
  draw_row_pair(app, target, left, right, y, L"Bodies / cords",
                std::to_wstring(app.snapshot.nodes.size()) + L" / " +
                    std::to_wstring(app.snapshot.edges.size()));
  y += 26.0F;
  for (const auto& [label, value] : app.options.application_rows) {
    if (y + 22.0F > body.bottom - 12.0F) {
      break;
    }
    // The panel is a screenshot surface, so a credential that reached a row is
    // masked here even though `main.cpp` does not put one there on purpose. This
    // is the same filter the log uses, so the two cannot disagree.
    draw_row_pair(app, target, left, right, y, widen(label),
                  widen(replace::common::redact(value)));
    y += 22.0F;
  }
}

/// The Server tab: every certification body the graph holds, as a table.
void draw_server_page(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  draw_page_shell(app, target, size, L"SERVER BODIES");
  const D2D1_RECT_F body = map_rect(size, log_panel_height(app, size));
  const float left = body.left + 24.0F;
  const float right = body.right - 24.0F;
  const float header_y = body.top + 44.0F;
  const float columns[6] = {left, left + 70.0F, left + 230.0F, left + 430.0F, left + 560.0F,
                            std::max(left + 690.0F, right - 150.0F)};
  const wchar_t* headers[6] = {L"BODY", L"MODULE", L"MACHINE", L"PORT", L"SHARD", L"CERTIFIER"};
  app.solid->SetColor(rgb(palette(app).muted));
  for (int column = 0; column < 6; ++column) {
    const float next = column < 5 ? columns[column + 1] : right;
    draw_text(target, headers[column], app.fmt_log_header.Get(),
              D2D1::RectF(columns[column], header_y, next, header_y + 18.0F), app.solid.Get());
  }
  app.solid->SetColor(rgb(palette(app).grid));
  target.DrawLine(D2D1::Point2F(left, header_y + 20.0F), D2D1::Point2F(right, header_y + 20.0F),
                  app.solid.Get(), 1.0F);

  float y = header_y + 26.0F;
  for (const replace::gui::ClusterNode& node : app.snapshot.nodes) {
    if (y + 20.0F > body.bottom - 12.0F) {
      break;
    }
    const std::wstring values[6] = {
        std::to_wstring(node.body_id),
        widen(node.module),
        node.machine.empty() ? L"-" : widen(node.machine),
        node.port > 0 ? std::to_wstring(node.port) : L"-",
        node.shard.empty() ? L"-" : widen(node.shard),
        node.certifier_id == 0 ? L"root" : std::to_wstring(node.certifier_id),
    };
    app.solid->SetColor(rgb(palette(app).text));
    for (int column = 0; column < 6; ++column) {
      const float next = column < 5 ? columns[column + 1] : right;
      draw_text(target, values[column], app.fmt_log_text.Get(),
                D2D1::RectF(columns[column], y, next - 6.0F, y + 18.0F), app.solid.Get());
    }
    y += 20.0F;
  }
  if (app.snapshot.nodes.empty()) {
    app.solid->SetColor(rgb(palette(app).muted));
    draw_text(target, L"The certification graph holds no bodies yet.", app.fmt_log_text.Get(),
              D2D1::RectF(left, y, right, y + 20.0F), app.solid.Get());
  }
}
void paint(App& app) {

  if (app.window == nullptr || !create_device_resources(app)) {
    return;
  }
  const D2D1_SIZE_F size = client_size(app);
  if (size.width < 1.0F || size.height < 1.0F) {
    return;
  }
  ID2D1RenderTarget& target = *app.target.Get();
  target.BeginDraw();
  target.Clear(rgb(palette(app).background));

  const D2D1_RECT_F map = map_rect(size, log_panel_height(app, size));
  if (app.page == Page::cluster) {
    if (app.map_brush) {
      target.FillRectangle(map, app.map_brush.Get());
    }

    // Dot grid: the reference window's faint paper texture.
    app.solid->SetColor(rgb(palette(app).dot));
    const float step = 26.0F;
    for (float y = map.top + step; y < map.bottom; y += step) {
      for (float x = step; x < map.right; x += step) {
        target.FillRectangle(D2D1::RectF(x, y, x + 1.0F, y + 1.0F), app.solid.Get());
      }
    }

    target.PushAxisAlignedClip(map, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    target.SetTransform(D2D1::Matrix3x2F::Scale(app.zoom, app.zoom) *
                        D2D1::Matrix3x2F::Translation(app.pan.x, app.pan.y));
    draw_edges(app, target);
    draw_nodes(app, target);
    target.SetTransform(D2D1::Matrix3x2F::Identity());
    target.PopAxisAlignedClip();

    if (app.layout.nodes.empty()) {
      app.solid->SetColor(rgb(palette(app).muted));
      draw_text(target, L"Waiting for the first topology\x2026", app.fmt_node.Get(),
                D2D1::RectF(map.left + 20.0F, (map.top + map.bottom) / 2.0F - 10.0F,
                            map.right - 20.0F, (map.top + map.bottom) / 2.0F + 10.0F),
                app.solid.Get());
    }

    draw_selection_bar(app, target, size);
    draw_action_row(app, target, size);
    draw_zoom_pill(app, target, size);
    draw_popover(app, target, size);
    draw_smc_card(app, target, size);
    draw_notice(app, target, size);
  } else if (app.page == Page::application) {
    draw_application_page(app, target, size);
  } else {
    draw_server_page(app, target, size);
  }

  draw_tab_strip(app, target, size);
  draw_metric_strip(app, target, size);
  draw_log_panel(app, target, size);

  const HRESULT result = target.EndDraw(nullptr, nullptr);
  if (result == D2DERR_RECREATE_TARGET) {
    discard_device_resources(app);
  }
}

/// Declares this process DPI aware, once, before any window exists. Without it
/// the system reports 96 DPI for a scaled display and then bitmap-stretches the
/// Direct2D output, which blurs the text and inflates every padding and gap.
/// Per-monitor v2 is the current behaviour; a system that refuses it falls back
/// to system DPI awareness, which is still better than none.
void enable_per_monitor_dpi() {
  const DPI_AWARENESS_CONTEXT context = DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2;
  if (SetProcessDpiAwarenessContext(context) == FALSE) {
    SetProcessDPIAware();
  }
}

/// Window chrome that matches the active palette, so the caption never disagrees
/// with the content. Attribute 20 (dark mode) only exists on Windows 10 1903+; 19
/// is the 1809 fallback. Both failures are ignored because the caption colors below
/// still apply, and 34/35/36 are the Windows 11 border, caption, and text colors.
void apply_title_bar_theme(HWND window, bool dark) {
  const BOOL dark_mode = dark ? TRUE : FALSE;
  if (FAILED(DwmSetWindowAttribute(window, 20, &dark_mode, sizeof(dark_mode)))) {
    DwmSetWindowAttribute(window, 19, &dark_mode, sizeof(dark_mode));
  }
  const Palette& theme = dark ? kDarkPalette : kLightPalette;
  const auto channel = [](std::uint32_t value, int shift) {
    return static_cast<BYTE>((value >> shift) & 0xFFU);
  };
  const auto to_color = [&channel](std::uint32_t value) {
    return RGB(channel(value, 16), channel(value, 8), channel(value, 0));
  };
  const COLORREF caption = to_color(theme.sidebar);
  const COLORREF text = to_color(theme.text);
  const COLORREF border = to_color(theme.border);
  DwmSetWindowAttribute(window, 35, &caption, sizeof(caption));
  DwmSetWindowAttribute(window, 36, &text, sizeof(text));
  DwmSetWindowAttribute(window, 34, &border, sizeof(border));
}

[[nodiscard]] App* app_of(HWND window) {
  return reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
}

[[nodiscard]] bool inside(D2D1_POINT_2F point, const D2D1_RECT_F& rect) {
  return point.x >= rect.left && point.x <= rect.right && point.y >= rect.top &&
         point.y <= rect.bottom;
}

void centre_node(App& app, int body_id) {
  const LayoutNode* placed = layout_node(app, body_id);
  if (placed == nullptr) {
    return;
  }
  const D2D1_SIZE_F size = client_size(app);
  const D2D1_RECT_F map = map_rect(size, log_panel_height(app, size));
  app.zoom = std::max(app.zoom, kDefaultZoom);
  app.pan.x = (map.left + map.right) / 2.0F - (placed->x + kNodeWidth / 2.0F) * app.zoom;
  app.pan.y = (map.top + map.bottom) / 2.0F - (placed->y + kNodeHeight / 2.0F) * app.zoom;
  app.manual_view = true;
}

/// The card button under the pointer, or -1. Disabled buttons are skipped so a
/// hover never promises an action the click would refuse.
[[nodiscard]] int card_button_at(const App& app, int body_id, const D2D1_RECT_F (&buttons)[4],
                                 D2D1_POINT_2F cursor) {
  for (std::size_t index = 0; index < 4; ++index) {
    const auto action = static_cast<NodeAction>(index);
    if (inside(cursor, buttons[index]) && card_button_enabled(app, body_id, action)) {
      return static_cast<int>(index);
    }
  }
  return -1;
}

/// Both cards close together: only one can be open, and a click on the map
/// chrome or another page retires whichever was showing.
void close_cards(App& app) {
  app.popover_body = kNoBody;
  app.popover_hot = -1;
  app.smc_card_open = false;
  app.smc_card_hot = -1;
}

void perform_action(App& app, int body_id, NodeAction action) {
  if (body_id == kNoBody || !card_button_enabled(app, body_id, action)) {
    return;
  }
  switch (action) {
    case NodeAction::browse: {
      // The picker is modal and pumps messages, so it is opened after this click
      // is fully handled rather than inside it.
      PostMessageW(app.window, kBrowseRequest,
                   static_cast<WPARAM>(static_cast<std::uint32_t>(body_id)), 0);
      break;
    }
    case NodeAction::start:
      static_cast<void>(start_module(app, body_id));
      break;
    case NodeAction::stop:
      static_cast<void>(stop_module(app, body_id));
      break;
    case NodeAction::hide: {
      // Hiding acts on the module's own windows, exactly like the reference
      // window: the map keeps every node so the tree stays complete.
      const std::wstring label = node_label(app, body_id);
      if (node_windows_hidden(app, body_id)) {
        static_cast<void>(unhide_module_windows(app, body_id));
        push_log(app, false, L"Showed " + label + L"'s windows again.");
      } else if (hide_module_windows(app, body_id)) {
        push_log(app, false, L"Hid " + label + L"'s windows.");
      } else {
        push_log(app, true, L"Hide " + label + L": no visible window to hide. The module may "
                                                  L"start without one.");
      }
      break;
    }
  }
}

/// One click hides every running module's windows; a second click brings back
/// exactly the windows this window hid.
void toggle_hide_all(App& app) {
  close_cards(app);
  if (!hide_or_unhide_all(app)) {
    push_log(app, true, L"No running module window to hide. A module started without a "
                        L"window has nothing to toggle.");
  }
}

/// Mouse press routing for the cluster page: open cards first, then the action
/// row, then the nodes. Returns true when the press was consumed.
[[nodiscard]] bool cluster_click(App& app, D2D1_POINT_2F cursor, D2D1_SIZE_F size) {
  const bool smc_was_open = app.smc_card_open;
  const PopoverGeometry smc = smc_card_geometry(app, size);
  if (smc.actions && inside(cursor, smc.card)) {
    const int button = card_button_at(app, kSmcBodyId, smc.buttons, cursor);
    if (button >= 0) {
      perform_action(app, kSmcBodyId, static_cast<NodeAction>(button));
    }
    InvalidateRect(app.window, nullptr, FALSE);
    return true;
  }

  PopoverGeometry popover;
  if (popover_geometry(app, size, popover) && inside(cursor, popover.card)) {
    if (popover.actions) {
      const int button = card_button_at(app, app.popover_body, popover.buttons, cursor);
      if (button >= 0) {
        perform_action(app, app.popover_body, static_cast<NodeAction>(button));
      }
    }
    InvalidateRect(app.window, nullptr, FALSE);
    return true;
  }

  // A press outside both cards closes them, as a menu does.
  close_cards(app);

  const ActionRow row = action_row(app, size);
  if (inside(cursor, row.start_all)) {
    start_all_modules(app);
    InvalidateRect(app.window, nullptr, FALSE);
    return true;
  }
  if (inside(cursor, row.stop_all)) {
    stop_all_modules(app);
    InvalidateRect(app.window, nullptr, FALSE);
    return true;
  }
  if (inside(cursor, row.hide_all)) {
    toggle_hide_all(app);
    InvalidateRect(app.window, nullptr, FALSE);
    return true;
  }
  if (inside(cursor, row.smc)) {
    // The pill is the card's switch: a second press closes it, the same way a
    // click outside the card does.
    app.smc_card_open = !smc_was_open;
    InvalidateRect(app.window, nullptr, FALSE);
    return true;
  }

  const int body = hit_test(app, cursor);
  if (body >= 0) {
    app.selected_body = body;
    app.popover_body = body;
    InvalidateRect(app.window, nullptr, FALSE);
    return true;
  }
  return false;
}

/// Switches the palette and repaints. The map gradient caches its two stops against
/// the client size, so it is dropped here; `create_device_resources` rebuilds it
/// from the palette in force on the next frame.
void toggle_theme(App& app) {
  app.dark_theme = !app.dark_theme;
  app.map_brush.Reset();
  app.gradient_size = D2D1::SizeF(0.0F, 0.0F);
  apply_title_bar_theme(app.window, app.dark_theme);
  InvalidateRect(app.window, nullptr, FALSE);
}

/// Mouse press routing for the tab strip. `Setting` and `Reload` are actions, not
/// pages, so they act on the process and leave the current page alone; `theme`
/// swaps the palette and redraws. Returns true when the press was consumed.
[[nodiscard]] bool tab_click(App& app, D2D1_POINT_2F cursor) {
  const int hit = tab_at(cursor);
  if (hit < 0) {
    return false;
  }
  Page next = app.page;
  switch (static_cast<Tab>(hit)) {
    case Tab::application:
      next = Page::application;
      break;
    case Tab::server:
      next = Page::server;
      break;
    case Tab::cluster:
      next = Page::cluster;
      break;
    case Tab::setting:
      open_config_editor(app);
      return true;
    case Tab::reload:
      reload_app(app);
      return true;
    case Tab::theme:
      toggle_theme(app);
      return true;
  }
  if (next != app.page) {
    app.page = next;
    close_cards(app);
    app.log_search_focused = false;
    InvalidateRect(app.window, nullptr, FALSE);
  }
  return true;
}

/// Mouse press routing for the log panel's own controls.
[[nodiscard]] bool log_panel_click(App& app, D2D1_POINT_2F cursor, D2D1_SIZE_F size) {
  const float log_height = log_panel_height(app, size);

  // The grip on the panel's top edge starts a resize, and is tested before the
  // bar so a press there never falls through to the map behind the panel.
  const D2D1_RECT_F grip = log_grip_rect(size, log_height);
  if (inside(cursor, grip)) {
    app.log_height_drag = true;
    app.log_height_drag_origin = cursor.y;
    app.log_height_drag_start = log_height;
    SetCapture(app.window);
    InvalidateRect(app.window, nullptr, FALSE);
    return true;
  }

  // The bar is tested next: its track sits beside the rows, and a press on it
  // has to start a drag rather than fall through to the map below the panel.
  const D2D1_RECT_F track = log_scrollbar_rect(size, log_height);
  if (inside(cursor, track)) {
    const float limit = log_scroll_limit(app, size);
    app.log_scroll = log_scroll_for_pointer(track, cursor.y, limit);
    app.log_drag = limit > 0.0F;
    if (app.log_drag) {
      SetCapture(app.window);
    }
    InvalidateRect(app.window, nullptr, FALSE);
    return true;
  }
  if (inside(cursor, log_search_rect(size, log_height))) {
    app.log_search_focused = true;
    SetFocus(app.window);
    InvalidateRect(app.window, nullptr, FALSE);
    return true;
  }
  if (inside(cursor, log_filter_rect(size, log_height))) {
    app.log_filter = (app.log_filter + 1) % 3;
    InvalidateRect(app.window, nullptr, FALSE);
    return true;
  }
  if (inside(cursor, log_copy_rect(size, log_height))) {
    const bool selected = log_has_selection(app);
    const std::size_t lines = copy_log_to_clipboard(app);
    if (lines != 0) {
      show_notice(app, L"Copied " + std::to_wstring(lines) +
                           (selected ? L" selected log line(s)" : L" log line(s)"), 2000);
    }
    return true;
  }
  // A press on the rows selects: a plain press starts a new selection (and a drag
  // extends it), shift extends the existing one.
  if (inside(cursor, log_rows_rect(size, log_height))) {
    const std::uint64_t id = log_id_at(app, size, cursor.y);
    if (id != 0) {
      const bool extend = (GetKeyState(VK_SHIFT) & 0x8000) != 0 && log_has_selection(app);
      if (!extend) {
        app.log_sel_anchor = id;
      }
      app.log_sel_end = id;
      app.log_select_drag = true;
      app.log_search_focused = false;
      SetCapture(app.window);
      SetFocus(app.window);
      InvalidateRect(app.window, nullptr, FALSE);
    }
    return true;
  }
  return false;
}

/// Right-click menu over the log rows: copy and selection commands.
void log_context_menu(App& app, POINT screen) {
  enum : UINT { kCopy = 1, kCopyAll = 2, kSelectAll = 3, kClear = 4 };
  HMENU menu = CreatePopupMenu();
  if (menu == nullptr) {
    return;
  }
  const UINT has_selection = log_has_selection(app) ? MF_ENABLED : MF_GRAYED;
  AppendMenuW(menu, MF_STRING | has_selection, kCopy, L"Copy selected\tCtrl+C");
  AppendMenuW(menu, MF_STRING, kCopyAll, L"Copy all visible lines");
  AppendMenuW(menu, MF_STRING, kSelectAll, L"Select all\tCtrl+A");
  AppendMenuW(menu, MF_STRING | has_selection, kClear, L"Clear selection");
  const UINT chosen = static_cast<UINT>(TrackPopupMenu(
      menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen.x, screen.y, 0, app.window, nullptr));
  DestroyMenu(menu);
  if (chosen == kCopy) {
    copy_log_to_clipboard(app);
  } else if (chosen == kCopyAll) {
    const std::uint64_t keep_a = app.log_sel_anchor;
    const std::uint64_t keep_b = app.log_sel_end;
    app.log_sel_anchor = app.log_sel_end = 0;
    copy_log_to_clipboard(app);
    app.log_sel_anchor = keep_a;
    app.log_sel_end = keep_b;
  } else if (chosen == kSelectAll) {
    select_all_log(app);
  } else if (chosen == kClear) {
    app.log_sel_anchor = app.log_sel_end = 0;
  }
  InvalidateRect(app.window, nullptr, FALSE);
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  App* app = app_of(window);

  switch (message) {
    case WM_CREATE: {
      const auto* created = reinterpret_cast<const CREATESTRUCTW*>(lparam);
      app = static_cast<App*>(created->lpCreateParams);
      SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
      app->window = window;
      const UINT dpi = GetDpiForWindow(window);
      app->dpi = dpi == 0 ? 96 : dpi;

      // Start from the demo topology so the window is never blank while the
      // first refresh runs; a live answer replaces it and refits.
      app->snapshot = replace::gui::demo_snapshot();
      apply_layout(*app);
      app->status = app->options.startup_note.empty()
                        ? std::string("connecting to the certification database...")
                        : replace::common::redact(app->options.startup_note);
      app->started_tick = GetTickCount64();
      fit_view(*app);
      app->view_initialized = true;

      // Take over the log sink before any worker starts, and drain what the
      // server logged before the window existed.
      {
        const std::lock_guard<std::mutex> guard(log_mutex);
        log_window = window;
        for (const replace::gui::DashboardLogLine& line : log_backlog) {
          push_log(*app, line.warning, line.text);
        }
        log_backlog.clear();
      }
      if (!app->options.startup_note.empty()) {
        push_log(*app, true, widen(replace::common::redact(app->options.startup_note)));
      }

      app->worker = std::thread([app] { worker_main(*app); });
      SetTimer(window, kClockTimer, 1000, nullptr);
      apply_title_bar_theme(window, app->dark_theme);
      return 0;
    }
    case WM_DESTROY:
      if (app != nullptr) {
        KillTimer(window, kClockTimer);
        KillTimer(window, kStartAllTimer);
        app->start_all_queue.clear();
        signal_stop(*app);
      }
      {
        // Detach the sink before the window dies so no logging thread posts to a
        // dead handle. Lines already in the queue are freed after the loop exits.
        const std::lock_guard<std::mutex> guard(log_mutex);
        if (log_window == window) {
          log_window = nullptr;
        }
      }
      PostQuitMessage(0);
      return 0;
    case WM_NCDESTROY:
      // Pending log lines are drained after the message loop exits, not here: a
      // PeekMessage from inside a window procedure during destruction clears the
      // thread's quit state, so PostQuitMessage from WM_DESTROY was ignored and
      // the process never exited.
      return DefWindowProcW(window, message, wparam, lparam);
    case kLogLine:
      if (app != nullptr) {
        auto* line = reinterpret_cast<replace::gui::DashboardLogLine*>(lparam);
        if (line != nullptr) {
          // The reload banner comes down on the server's own completion line, not
          // on the next snapshot: a periodic publish can arrive while the reload
          // still runs and would retire the banner early. Both the success and the
          // failure line mean the wait is over.
          if (app->reload_pending &&
              (line->text.find(L"certification graph reloaded") != std::wstring::npos ||
               line->text.find(L"reload failed") != std::wstring::npos)) {
            app->reload_pending = false;
            clear_notice(*app);
          }
          push_log(*app, line->warning, std::move(line->text));
          delete line;
          InvalidateRect(window, nullptr, FALSE);
        }
      }
      return 0;
    case kBrowseRequest:
      if (app != nullptr) {
        // SMC uses a negative key, so widen through the signed 32-bit type
        // instead of letting an unsigned WPARAM become a large positive int.
        browse_module(*app, static_cast<int>(static_cast<std::int32_t>(wparam)));
        InvalidateRect(window, nullptr, FALSE);
      }
      return 0;
    case WM_GETMINMAXINFO: {
      auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
      // The minimum is written in 96 DPI logical units, so it grows with the
      // monitor: at 150 % a fixed pixel minimum would clip the tab strip and the
      // log panel.
      const UINT dpi = (app != nullptr && app->dpi != 0) ? app->dpi : 96;
      const float scale = static_cast<float>(dpi) / 96.0F;
      info->ptMinTrackSize.x = static_cast<LONG>(980.0F * scale);
      info->ptMinTrackSize.y = static_cast<LONG>(640.0F * scale);
      return 0;
    }
    case WM_SIZE:
      if (app != nullptr && app->target) {
        const auto width = static_cast<UINT32>(std::max<int>(1, LOWORD(lparam)));
        const auto height = static_cast<UINT32>(std::max<int>(1, HIWORD(lparam)));
        app->target->Resize(D2D1::SizeU(width, height));
        app->map_brush.Reset();
        app->gradient_size = D2D1::SizeF(0.0F, 0.0F);
      }
      // The first WM_SIZE arrives after WM_CREATE, and the map fits against the
      // client area, so refit here: a maxed window otherwise keeps the fit it
      // computed at its initial size and draws nodes under the log panel.
      if (app != nullptr && app->view_initialized && !app->manual_view) {
        fit_view(*app);
      }
      InvalidateRect(window, nullptr, FALSE);
      return 0;
    case WM_DPICHANGED:
      if (app != nullptr) {
        app->dpi = HIWORD(wparam);
        discard_device_resources(*app);
      }
      SetWindowPos(window, nullptr, reinterpret_cast<RECT*>(lparam)->left,
                   reinterpret_cast<RECT*>(lparam)->top,
                   reinterpret_cast<RECT*>(lparam)->right - reinterpret_cast<RECT*>(lparam)->left,
                   reinterpret_cast<RECT*>(lparam)->bottom - reinterpret_cast<RECT*>(lparam)->top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
      return 0;
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT paint_state{};
      BeginPaint(window, &paint_state);
      if (app != nullptr) {
        paint(*app);
      }
      EndPaint(window, &paint_state);
      return 0;
    }
    case WM_TIMER:
      if (app != nullptr) {
        if (wparam == kStartAllTimer) {
          KillTimer(window, kStartAllTimer);
          start_next_queued_module(*app);
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }
        // One sample a second, as the strip advertises. The value is the body
        // count, which is all the certification database reports.
        app->samples.push_back(static_cast<std::uint32_t>(app->snapshot.nodes.size()));
        while (app->samples.size() > kMaxSamples) {
          app->samples.pop_front();
        }
        // A module started from this window may have exited since the last tick.
        poll_modules(*app);
        // A notice is an instruction about a task in flight, never a permanent
        // part of the map, so it goes when its deadline passes even if the task it
        // described never answered.
        if (!app->notice.empty() && GetTickCount64() >= app->notice_deadline) {
          clear_notice(*app);
        }
      }
      InvalidateRect(window, nullptr, FALSE);
      return 0;
    case kSnapshotReady:
      if (app != nullptr) {
        bool needs_fit = false;
        bool ok = false;
        {
          const std::lock_guard<std::mutex> guard(app->mutex);
          if (app->has_pending) {
            const bool live = app->pending_snapshot.from_database;
            const bool source_changed = app->live != live;
            app->snapshot = std::move(app->pending_snapshot);
            app->live = live;
            app->status = std::move(app->pending_status);
            ok = live;
            app->has_pending = false;
            GetLocalTime(&app->updated);
            // The map shows every body, so the layout is rebuilt here rather
            // than inside the worker.
            apply_layout(*app);
            if (app->popover_body > 0 && snapshot_node(*app, app->popover_body) == nullptr) {
              app->popover_body = -1;
            }
            // Refit when the source changes or the tree no longer fits the view
            // it was fitted for; a newly loaded graph can be larger than the
            // topology it replaced.
            const bool extents_changed =
                app->layout.width != app->fitted_width ||
                app->layout.height != app->fitted_height;
            needs_fit = !app->view_initialized || source_changed ||
                        (extents_changed && !app->manual_view);
          }
        }
        if (needs_fit) {
          fit_view(*app);
          app->view_initialized = true;
          if (app->selected_body > 0 && snapshot_node(*app, app->selected_body) == nullptr) {
            app->selected_body = -1;
          }
        }
        // Log the first result, then a transition or a changed failure reason.
        // The worker refreshes every five seconds and identical rows would bury
        // the real event.
        bool changed = !app->has_log_state;
        if (app->has_log_state) {
          changed = ok != app->logged_result || (!ok && app->status != app->logged_status);
        }
        if (changed) {
          if (ok) {
            push_log(*app, false,
                     L"Topology loaded: " + std::to_wstring(app->snapshot.nodes.size()) +
                         L" bodies, " + std::to_wstring(app->snapshot.edges.size()) + L" cords.");
          } else {
            push_log(*app, true,
                     L"Topology read failed, showing the demo map. " + widen(app->status));
          }
          app->logged_result = ok;
          app->logged_status = app->status;
          app->has_log_state = true;
        }
        InvalidateRect(window, nullptr, FALSE);
      }
      return 0;
    case WM_MOUSEMOVE:
      if (app == nullptr) {
        break;
      }
      if (app->log_height_drag) {
        // Dragging the grip up grows the panel: the height is the distance from
        // the pointer to the bottom edge, clamped by `log_panel_height`.
        const D2D1_SIZE_F size = client_size(*app);
        const float moved = mouse_point(*app, lparam).y - app->log_height_drag_origin;
        app->log_height = std::max(kLogHeightCollapsed, app->log_height_drag_start - moved);
        app->log_height = log_panel_height(*app, size);
        InvalidateRect(window, nullptr, FALSE);
        return 0;
      }
      if (app->log_select_drag) {
        const D2D1_SIZE_F size = client_size(*app);
        const D2D1_RECT_F rows = log_rows_rect(size, log_panel_height(*app, size));
        const float y = mouse_point(*app, lparam).y;
        // Dragging past the top or bottom edge scrolls, so a long span can be selected.
        const float limit = log_scroll_limit(*app, size);
        if (y < rows.top) {
          app->log_scroll = std::clamp(app->log_scroll + 6.0F, 0.0F, limit);
        } else if (y > rows.bottom) {
          app->log_scroll = std::clamp(app->log_scroll - 6.0F, 0.0F, limit);
        }
        const std::uint64_t id = log_id_at(*app, size, y);
        if (id != 0) {
          app->log_sel_end = id;
        }
        InvalidateRect(window, nullptr, FALSE);
        return 0;
      }
      if (app->log_drag) {
        const D2D1_SIZE_F size = client_size(*app);
        app->log_scroll = log_scroll_for_pointer(
            log_scrollbar_rect(size, log_panel_height(*app, size)),
            mouse_point(*app, lparam).y, log_scroll_limit(*app, size));
        InvalidateRect(window, nullptr, FALSE);
        return 0;
      }
      if (app->dragging) {
        const D2D1_POINT_2F current = mouse_point(*app, lparam);
        const float dx = current.x - app->drag_origin.x;
        const float dy = current.y - app->drag_origin.y;
        if (std::abs(dx) > 3.0F || std::abs(dy) > 3.0F) {
          app->drag_moved = true;
          app->manual_view = true;
        }
        app->pan = D2D1::Point2F(app->pan_origin.x + dx, app->pan_origin.y + dy);
        InvalidateRect(window, nullptr, FALSE);
        return 0;
      }
      {
        const D2D1_POINT_2F cursor = mouse_point(*app, lparam);
        const D2D1_SIZE_F size = client_size(*app);
        PopoverGeometry popover;
        int hot = -1;
        if (popover_geometry(*app, size, popover) && inside(cursor, popover.card) &&
            popover.actions) {
          hot = card_button_at(*app, app->popover_body, popover.buttons, cursor);
        }
        if (hot != app->popover_hot) {
          app->popover_hot = hot;
          InvalidateRect(window, nullptr, FALSE);
        }
        const bool popover_open = popover_geometry(*app, size, popover);
        const PopoverGeometry smc = smc_card_geometry(*app, size);
        int smc_hot = -1;
        if (smc.actions && inside(cursor, smc.card)) {
          smc_hot = card_button_at(*app, kSmcBodyId, smc.buttons, cursor);
        }
        if (smc_hot != app->smc_card_hot) {
          app->smc_card_hot = smc_hot;
          InvalidateRect(window, nullptr, FALSE);
        }
        const int pill = popover_open ? -1 : action_pill_at(*app, action_row(*app, size), cursor);
        if (pill != app->action_hot) {
          app->action_hot = pill;
          InvalidateRect(window, nullptr, FALSE);
        }
        const int body = (popover_open || smc.actions) ? -1 : hit_test(*app, cursor);
        if (body != app->hover_body) {
          app->hover_body = body;
          InvalidateRect(window, nullptr, FALSE);
        }
        const int tab = tab_at(cursor);
        if (tab != app->tab_hot) {
          app->tab_hot = tab;
          InvalidateRect(window, nullptr, FALSE);
        }
      }
      if (!app->tracking_mouse) {
        TRACKMOUSEEVENT track{sizeof(TRACKMOUSEEVENT), TME_LEAVE, window, 0};
        if (TrackMouseEvent(&track) != 0) {
          app->tracking_mouse = true;
        }
      }
      return 0;
    case WM_MOUSELEAVE:
      if (app != nullptr) {
        app->tracking_mouse = false;
        if (app->hover_body != -1 || app->action_hot != -1 || app->tab_hot != -1 ||
            app->smc_card_hot != -1) {
          app->hover_body = -1;
          app->action_hot = -1;
          app->tab_hot = -1;
          app->smc_card_hot = -1;
          InvalidateRect(window, nullptr, FALSE);
        }
      }
      return 0;
    case WM_LBUTTONDOWN:
      if (app != nullptr) {
        const D2D1_POINT_2F cursor = mouse_point(*app, lparam);
        const D2D1_SIZE_F size = client_size(*app);
        if (tab_click(*app, cursor)) {
          return 0;
        }
        if (log_panel_click(*app, cursor, size)) {
          return 0;
        }
        if (app->page != Page::cluster) {
          app->log_search_focused = false;
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }
        const D2D1_RECT_F pill = zoom_pill(*app, size);
        if (inside(cursor, pill)) {
          if (cursor.x < pill.left + 26.0F) {
            app->zoom = std::clamp(app->zoom / 1.12F, kMinZoom, kMaxZoom);
            app->manual_view = true;
          } else if (cursor.x > pill.right - 26.0F) {
            app->zoom = std::clamp(app->zoom * 1.12F, kMinZoom, kMaxZoom);
            app->manual_view = true;
          } else {
            fit_view(*app);
            app->manual_view = false;
          }
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }
        if (cursor.y < map_rect(size, log_panel_height(*app, size)).top) {
          return 0;
        }
        app->log_search_focused = false;
        if (cluster_click(*app, cursor, size)) {
          return 0;
        }
        SetCapture(window);
        SetFocus(window);
        app->dragging = true;
        app->drag_moved = false;
        app->drag_origin = cursor;
        app->pan_origin = app->pan;
      }
      return 0;
    case WM_LBUTTONUP:
      if (app != nullptr) {
        if (GetCapture() == window) {
          ReleaseCapture();
        }
        if (app->log_drag) {
          app->log_drag = false;
          InvalidateRect(window, nullptr, FALSE);
        }
        if (app->log_select_drag) {
          app->log_select_drag = false;
          InvalidateRect(window, nullptr, FALSE);
        }
        if (app->log_height_drag) {
          app->log_height_drag = false;
          // The fit is computed against the map, so a resize of the log must refit
          // a view the operator has not taken manual control of.
          if (!app->manual_view) {
            fit_view(*app);
          }
          InvalidateRect(window, nullptr, FALSE);
        }
        const bool was_dragging = app->dragging;
        app->dragging = false;
        if (was_dragging && !app->drag_moved) {
          app->selected_body = hit_test(*app, mouse_point(*app, lparam));
          InvalidateRect(window, nullptr, FALSE);
        }
      }
      return 0;
    case WM_CHAR:
      if (app != nullptr && app->log_search_focused) {
        const wchar_t typed = static_cast<wchar_t>(wparam);
        if (typed >= L' ' && typed != 0x7F && app->log_search.size() < 60) {
          app->log_search.push_back(typed);
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }
      }
      break;
    case WM_RBUTTONUP:
      if (app != nullptr) {
        const D2D1_SIZE_F size = client_size(*app);
        const D2D1_POINT_2F cursor = mouse_point(*app, lparam);
        if (cursor.y >= size.height - log_panel_height(*app, size) + kLogHandleHeight) {
          // Right-clicking a row outside the selection moves the selection to it.
          if (inside(cursor, log_rows_rect(size, log_panel_height(*app, size)))) {
            const std::uint64_t id = log_id_at(*app, size, cursor.y);
            if (id != 0 && !log_has_selection(*app)) {
              app->log_sel_anchor = app->log_sel_end = id;
            }
          }
          POINT screen{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
          ClientToScreen(window, &screen);
          log_context_menu(*app, screen);
          return 0;
        }
      }
      break;
    case WM_LBUTTONDBLCLK:
      if (app != nullptr) {
        const D2D1_SIZE_F size = client_size(*app);
        const D2D1_POINT_2F cursor = mouse_point(*app, lparam);
        // A double click on the grip toggles the panel between its collapsed and
        // expanded heights, so the log can be read without hunting for the edge.
        if (inside(cursor, log_grip_rect(size, log_panel_height(*app, size)))) {
          const bool expanded = log_panel_height(*app, size) > kLogHeightCollapsed;
          app->log_height = expanded ? kLogHeightCollapsed : kLogHeightExpanded;
          app->log_height = log_panel_height(*app, size);
          if (!app->manual_view) {
            fit_view(*app);
          }
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }
        if (hit_test(*app, cursor) < 0) {
          fit_view(*app);
          app->manual_view = false;
          InvalidateRect(window, nullptr, FALSE);
        }
      }
      return 0;
    case WM_MOUSEWHEEL:
      if (app != nullptr) {
        POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        ScreenToClient(window, &point);
        const float scale = 96.0F / static_cast<float>(app->dpi == 0 ? 96 : app->dpi);
        const D2D1_POINT_2F cursor = D2D1::Point2F(static_cast<float>(point.x) * scale,
                                                   static_cast<float>(point.y) * scale);
        const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
        // The wheel belongs to the log panel while the pointer is over it, so a
        // long log is readable without losing the map's zoom position.
        const D2D1_SIZE_F size = client_size(*app);
        if (cursor.y >= size.height - log_panel_height(*app, size)) {
          const float limit = log_scroll_limit(*app, size);
          if (limit > 0.0F) {
            // Wheel up (positive delta) moves towards older lines above.
            app->log_scroll =
                std::clamp(app->log_scroll + static_cast<float>(delta) / 120.0F *
                                               (kLogRowHeight * 3.0F),
                           0.0F, limit);
            InvalidateRect(window, nullptr, FALSE);
          }
          return 0;
        }
        const D2D1_POINT_2F world = world_point(*app, cursor);
        const float factor = delta > 0 ? 1.12F : 1.0F / 1.12F;
        app->zoom = std::clamp(app->zoom * factor, kMinZoom, kMaxZoom);
        app->pan = D2D1::Point2F(cursor.x - world.x * app->zoom,
                                 cursor.y - world.y * app->zoom);
        app->manual_view = true;
        InvalidateRect(window, nullptr, FALSE);
      }
      return 0;
    case WM_SETCURSOR:
      if (LOWORD(lparam) == HTCLIENT && app != nullptr && app->dragging) {
        SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
        return TRUE;
      }
      if (LOWORD(lparam) == HTCLIENT && app != nullptr) {
        // The log grip is a horizontal resize target, so the pointer says so
        // wherever the grip band is.
        POINT client{};
        GetCursorPos(&client);
        ScreenToClient(window, &client);
        const float scale = 96.0F / static_cast<float>(app->dpi == 0 ? 96 : app->dpi);
        const D2D1_POINT_2F cursor = D2D1::Point2F(static_cast<float>(client.x) * scale,
                                                   static_cast<float>(client.y) * scale);
        const D2D1_SIZE_F size = client_size(*app);
        if (inside(cursor, log_grip_rect(size, log_panel_height(*app, size)))) {
          SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
          return TRUE;
        }
      }
      break;
    case WM_KEYDOWN:
      if (app != nullptr) {
        const bool control = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (control && wparam == 'C' && (log_has_selection(*app) || !app->log_search_focused)) {
          const std::size_t lines = copy_log_to_clipboard(*app);
          if (lines != 0) {
            show_notice(*app, L"Copied " + std::to_wstring(lines) + L" log line(s)", 2000);
          }
          return 0;
        }
        if (control && wparam == 'A' && !app->log_search_focused) {
          select_all_log(*app);
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }
        if (wparam == VK_ESCAPE && log_has_selection(*app)) {
          app->log_sel_anchor = app->log_sel_end = 0;
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }
        if (app->log_search_focused) {
          if (wparam == VK_BACK) {
            if (!app->log_search.empty()) {
              app->log_search.pop_back();
              InvalidateRect(window, nullptr, FALSE);
            }
            return 0;
          }
          if (wparam == VK_ESCAPE) {
            app->log_search_focused = false;
            app->log_search.clear();
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          }
        }
        if (wparam == VK_F5) {
          // F5 is the shortcut for the `Reload` entry: it re-reads the
          // configuration and the certification database, then republishes.
          reload_app(*app);
          return 0;
        }
        if (wparam == VK_ESCAPE) {
          if (app->smc_card_open || app->popover_body >= 0) {
            close_cards(*app);
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          }
          DestroyWindow(window);
          return 0;
        }
        if (wparam == 'F' && !app->log_search_focused) {
          fit_view(*app);
          app->manual_view = false;
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }
        // Arrow keys pan the map, so a 90 % view whose bottom rows sit under the
        // log panel stays reachable without a mouse.
        const float step = (GetKeyState(VK_SHIFT) & 0x8000) != 0 ? 120.0F : 40.0F;
        D2D1_POINT_2F shift{0.0F, 0.0F};
        if (wparam == VK_LEFT) {
          shift.x = step;
        } else if (wparam == VK_RIGHT) {
          shift.x = -step;
        } else if (wparam == VK_UP) {
          shift.y = step;
        } else if (wparam == VK_DOWN) {
          shift.y = -step;
        }
        if (shift.x != 0.0F || shift.y != 0.0F) {
          app->pan = D2D1::Point2F(app->pan.x + shift.x, app->pan.y + shift.y);
          app->manual_view = true;
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }
      }
      break;
    default:
      break;
  }
  return DefWindowProcW(window, message, wparam, lparam);
}

}  // namespace

int replace::gui::run_dashboard(HINSTANCE instance, int show_command, DashboardOptions options) {
  // Declared before the class is registered so the very first frame is already at
  // the real monitor DPI.
  enable_per_monitor_dpi();

  App app;
  app.options = std::move(options);

  WNDCLASSEXW window_class{};
  window_class.cbSize = sizeof(WNDCLASSEXW);
  window_class.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
  window_class.lpfnWndProc = window_proc;
  window_class.hInstance = instance;
  window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  window_class.lpszClassName = kWindowClass;

  if (RegisterClassExW(&window_class) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
    return 1;
  }

  // The initial size is a 96 DPI logical size, so it is scaled to the system DPI:
  // 1440x900 must mean the same window on a 100 % and a 150 % display.
  const UINT system_dpi = GetDpiForSystem();
  const float initial_scale =
      (system_dpi == 0 ? 96.0F : static_cast<float>(system_dpi)) / 96.0F;
  app.window =
      CreateWindowExW(0, kWindowClass, window_title().c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                      CW_USEDEFAULT, static_cast<int>(1440.0F * initial_scale),
                      static_cast<int>(900.0F * initial_scale), nullptr, nullptr, instance, &app);
  if (app.window == nullptr) {
    UnregisterClassW(kWindowClass, instance);
    return 1;
  }

  ShowWindow(app.window, show_command);
  UpdateWindow(app.window);

  MSG message{};
  while (GetMessageW(&message, nullptr, 0, 0) > 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }

  // The window is gone; the worker may still be inside a topology read. Joining
  // here keeps `app` alive for it without making the close feel stuck.
  stop_worker(app);
  close_modules(app);

  // Release log lines that were posted but never dispatched. The window handle is
  // already invalid, so a plain `PeekMessage` with a null filter is used here,
  // outside any window procedure.
  MSG pending{};
  while (PeekMessageW(&pending, nullptr, kLogLine, kLogLine, PM_REMOVE) != 0) {
    delete reinterpret_cast<replace::gui::DashboardLogLine*>(pending.lParam);
  }

  // The editor is a separate process and is left running; only the handle this
  // dashboard owns is released here.
  if (app.editor_process != nullptr) {
    CloseHandle(app.editor_process);
    app.editor_process = nullptr;
  }

  UnregisterClassW(kWindowClass, instance);
  return static_cast<int>(message.wParam);
}

void replace::gui::publish_log_line(bool warning, std::string_view text) {
  deliver_log_line(warning, text);
}

replace::gui::TopologySource replace::gui::demo_topology_source() {
  return [](std::string& reason) {
    reason = "demo topology";
    return replace::gui::demo_snapshot();
  };
}
