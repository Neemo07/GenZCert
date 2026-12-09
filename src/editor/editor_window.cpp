#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "editor/editor_window.hpp"

#include "editor/editor_db_edit.hpp"
#include "editor/editor_model.hpp"

#include "common/config/certification_config.hpp"
#include "common/db/connection_string.hpp"
#include "common/db/odbc.hpp"
#include "common/version.hpp"

#include <d2d1.h>
#include <d2d1helper.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using replace::editor::ConfigForm;
using replace::editor::EditorOptions;
using replace::editor::Field;
using replace::editor::FormError;
using replace::editor::SqlTarget;
using replace::editor::auth_text;
using replace::editor::is_auth_field;
using replace::editor::is_password_field;
using replace::editor::kFieldCount;

constexpr wchar_t kWindowClass[] = L"GenZCertConfigEditorWindow";
constexpr UINT_PTR kCaretTimer = 1;
/// Polls whether `GenZCert.exe` is running, so the header button can read
/// `Start` or `Restart` without enumerating processes inside the paint.
constexpr UINT_PTR kServerTimer = 2;

/// Sidebar pages.
enum class Page : int {
  configuration = 0,
  database = 1,
};

// Layout constants in 96 DPI logical units.
constexpr float kSidebarWidth = 212.0F;
constexpr float kStatusHeight = 26.0F;
constexpr float kLabelHeight = 15.0F;
constexpr float kBoxHeight = 32.0F;
constexpr float kRowGap = 16.0F;
constexpr float kSectionGap = 22.0F;
constexpr float kPadding = 20.0F;
constexpr float kButtonHeight = 34.0F;
constexpr float kGridRowHeight = 24.0F;
constexpr float kGridHeaderHeight = 26.0F;
/// Width of a scroll bar's track. Narrow enough not to eat a cell, wide enough to
/// grab with the pointer.
constexpr float kScrollbarWidth = 6.0F;

/// One form row. `right` is `Field::count` for a full-width field.
struct FormRow final {
  Field left = Field::count;
  Field right = Field::count;
  bool section = false;
};

constexpr std::array<FormRow, 13> kFormRows{{
    {Field::certification_server, Field::certification_database, false},
    {Field::certification_auth, Field::count, false},
    {Field::certification_user, Field::certification_password, false},
    {Field::certification_options, Field::count, false},
    {Field::odbc_driver, Field::count, false},
    {Field::billing_ip, Field::billing_port, true},
    {Field::billing_server, Field::billing_database, false},
    {Field::billing_auth, Field::count, false},
    {Field::billing_user, Field::billing_password, false},
    {Field::billing_options, Field::count, false},
    {Field::billing_odbc_driver, Field::count, false},
    {Field::whitelist_hosts, Field::count, true},
    {Field::whitelist_ips, Field::count, false},
}};

[[nodiscard]] D2D1_COLOR_F rgb(std::uint32_t value, float alpha = 1.0F) {
  return D2D1::ColorF(value, alpha);
}

/// One complete theme. The names describe the role, so the drawing code reads the
/// same names whatever theme is active and the choice is made in `palette`, not at
/// each call site. The values match the dashboard's palettes so the two windows
/// read as one product.
struct Palette final {
  std::uint32_t background;
  std::uint32_t sidebar;
  std::uint32_t card;
  std::uint32_t border;
  std::uint32_t border_strong;
  std::uint32_t text;
  std::uint32_t muted;
  std::uint32_t faint;
  std::uint32_t accent;
  std::uint32_t accent_soft;
  std::uint32_t accent_hover;
  std::uint32_t danger;
  std::uint32_t grid_header;
  /// A disabled control's fill, and the hover tint of a secondary button.
  std::uint32_t disabled_fill;
  std::uint32_t secondary_hover;
  /// Label on an accent-filled control.
  std::uint32_t on_accent;
};

constexpr Palette kDarkPalette{
    0x14171B, 0x1A1E24, 0x21262D, 0x2E353D, 0x414A55, 0xE6EAEF, 0x9AA4B0, 0x6E7885,
    0x4D93FF, 0x243349, 0x6BA6FF, 0xE06A5A, 0x272D35, 0x272D35, 0x2A313A, 0xFFFFFF,
};

/// The light set keeps the same relationships the dark set has: a raised surface is
/// one step lighter than the page in dark and one step darker in light, text is the
/// opposite end of the ramp, and the accent darkens so it stays legible on white.
constexpr Palette kLightPalette{
    0xF4F6F9, 0xFFFFFF, 0xFFFFFF, 0xD8DEE6, 0xB4BECB, 0x1B2029, 0x5A6675, 0x8894A3,
    0x2F6FDB, 0xDDE9FB, 0x1F5FC8, 0xB03A28, 0xEDF1F6, 0xEDF1F6, 0xEDF1F6, 0xFFFFFF,
};

/// Declares this process DPI aware, once, before any window exists. Without it the
/// system reports 96 DPI for a scaled display and then bitmap-stretches the
/// Direct2D output, which blurs text and inflates every padding and gap. This
/// mirrors the dashboard's helper (PRD D-25).
void enable_per_monitor_dpi() {
  const DPI_AWARENESS_CONTEXT context = DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2;
  if (SetProcessDpiAwarenessContext(context) == FALSE) {
    SetProcessDPIAware();
  }
}

/// A table's contents as the grid shows them.
struct TableView final {
  std::string name;
  std::vector<std::string> columns;
  std::vector<std::vector<std::string>> rows;
};

/// Selection inside a text field as a half-open range, always ordered low to
/// high. Declared here because drawing and editing both need it.
struct Selection final {
  std::size_t begin = 0;
  std::size_t end = 0;
  [[nodiscard]] bool empty() const noexcept { return begin == end; }
};

struct App final {
  HWND window = nullptr;
  EditorOptions options;

  Page page = Page::configuration;

  /// Active theme. Light is the default look (owner request); the header's theme
  /// button switches it and the window chrome follows, so the caption never
  /// disagrees with the content.
  bool dark_theme = false;

  ConfigForm form;
  ConfigForm saved;

  Field focused = Field::count;
  /// Caret index in UTF-16 units of the field's text.
  std::size_t caret = 0;
  /// Selection anchor: the caret end that stays put. With `caret` this describes
  /// a range, so a field's text can be selected, replaced and copied.
  std::size_t selection_anchor = 0;
  /// True while dragging out a selection, so re-clicking does not reset the anchor.
  bool selecting = false;
  /// Caret phase, toggled by `kCaretTimer`.
  bool caret_on = true;
  float scroll = 0.0F;
  /// Horizontal scroll of the columns, moved by the grid's bottom bar, so a table
  /// wider than the card can still be read column by column.
  float grid_scroll = 0.0F;
  /// Vertical scroll of the row area. Without it, a table taller than the card
  /// would have rows that exist but cannot be reached or edited.
  float grid_vscroll = 0.0F;
  /// Scroll of the table list, which holds more tables than fit at the smallest
  /// window. Separate from `grid_vscroll`: the two are scrolled at different times.
  float table_vscroll = 0.0F;
  /// True while the pointer drags that band's scrollbar thumb. Cleared on release,
  /// on leaving the page, and when the mouse capture is lost.
  bool table_drag = false;
  bool grid_drag = false;
  bool grid_hdrag = false;

/// Database page: the instance and database are required before any table can
/// be opened, so an accidental click cannot query the wrong server.
  std::string db_instance;
  std::string db_database;
  std::string db_user;
  std::string db_password;
  /// Which connection input has focus, and where its caret is. The database page
  /// has its own fields, so it cannot borrow the form's `focused`.
  int db_field = -1;
  std::size_t db_caret = 0;
  std::size_t db_anchor = 0;
  bool database_ready = false;
  /// True once a connection is open, so the header button reads `Disconnect` and
  /// the table list becomes clickable.
  bool connected = false;
  /// Row/cell editing. `grid_row` and `grid_column` are -1 when nothing is being
  /// edited; `grid_edit` holds the draft text.
  int grid_row = -1;
  int grid_column = -1;
  std::wstring grid_edit;
  std::size_t grid_caret = 0;
  /// Selection anchor of the cell draft, the same way the form fields keep one,
  /// so a paste replaces the selected run instead of appending to it.
  std::size_t grid_anchor = 0;
  /// True while the open cell is a key column of a loaded row. Such a cell cannot
  /// be written, but it still selects and copies like the connection inputs, so
  /// `grid_edit` holds its value while every key that would change the draft is
  /// ignored.
  bool grid_read_only = false;
  /// Confirmation dialog the operator must answer before a write lands.
  bool confirming_write = false;
  std::string pending_write;
  std::string pending_write_description;
  /// Index in `table.rows` of the row the operator last clicked a cell in, or -1.
  /// `Edit row` and `Delete row` act on it, and the paint marks it so the target
  /// of those two buttons is never ambiguous.
  int grid_selected_row = -1;
  /// Open row form: the row being added (when `form_insert`) or the loaded row
  /// being edited, plus the draft of every column. The draft holds the whole row,
  /// so the form can show every field at once and write them in one statement.
  bool row_form_open = false;
  bool row_form_insert = false;
  int row_form_row = -1;
  std::vector<std::string> row_form_values;
  std::vector<bool> row_form_nulls;
  /// Which field of the row form has focus, and its caret and anchor. -1 is the
  /// form itself with nothing focused.
  int row_form_field = -1;
  std::size_t row_form_caret = 0;
  std::size_t row_form_anchor = 0;
  /// Scroll of the row form's field list, so a table with more columns than fit
  /// can still be filled in.
  float row_form_scroll = 0.0F;
  bool row_form_drag = false;
  /// Hot spots of the row form: the field under the pointer, the NULL box of a
  /// field, and the four buttons. -1 / false when none is under it.
  int row_form_hot = -1;
  int row_form_null_hot = -1;
  bool row_form_save_hot = false;
  bool row_form_cancel_hot = false;
  /// Set by the form when a required value is missing, so the paint can point at it.
  int row_form_error = -1;
  /// Shard-maintenance inputs. They drive the three stored procedures rather than
  /// a cell, so they live beside `table`, not in it.
  std::string maint_agent_count = "1";
  std::string maint_shard_id = "64";
  std::string maint_max_user = "1000";
  std::string maint_shard_name;

  Field hot_field = Field::count;
  int hot_nav = -1;
  int hot_db_field = -1;
  bool save_hot = false;
  bool reload_hot = false;
  bool connect_hot = false;
  /// True while the server button is under the pointer.
  bool server_hot = false;
  /// True while the theme switch is under the pointer.
  bool theme_hot = false;
  /// True while a `GenZCert.exe` from this editor's folder is running. Kept fresh
  /// by `kServerTimer` so the header button reads `Start` or `Restart`.
  bool server_running = false;
  int hot_table = -1;
  /// Which of the three maintenance buttons is under the pointer, or -1.
  int maint_hot = -1;
  /// Which of the three row buttons under the table list is under the pointer, or
  /// -1. They open the row form, or delete the selected row.
  int row_action_hot = -1;

  /// Field the last failed save complained about, cleared on the next edit.
  Field error_field = Field::count;
  /// True while `TME_LEAVE` is armed, so hover is not re-registered every move.
  bool tracking_mouse = false;
  /// Last client-space pointer position. `WM_SETCURSOR` fires without mouse
  /// coordinates, so the shape it picks is chosen from this.
  D2D1_POINT_2F last_cursor{0.0F, 0.0F};

  std::string status = "Ready.";
  bool status_warning = false;

  /// Connection the database page browses. It is a plain connection rather than
  /// `CertificationDatabase`: that type loads the nine modern tables on open and
  /// so refuses a server whose tables are named `_Shard` and so on, which is
  /// exactly the server whose maintenance procedures the page calls.
  std::unique_ptr<replace::common::db::OdbcConnection> database;
  std::string database_note = "Not connected.";
  TableView table;
  int selected_table = -1;

  UINT dpi = 96;

  ComPtr<ID2D1Factory> d2d;
  ComPtr<IDWriteFactory> dwrite;
  ComPtr<ID2D1HwndRenderTarget> target;
  ComPtr<ID2D1SolidColorBrush> solid;

  ComPtr<IDWriteTextFormat> fmt_title;
  ComPtr<IDWriteTextFormat> fmt_subtitle;
  ComPtr<IDWriteTextFormat> fmt_label;
  ComPtr<IDWriteTextFormat> fmt_field;
  ComPtr<IDWriteTextFormat> fmt_button;
  ComPtr<IDWriteTextFormat> fmt_nav;
  ComPtr<IDWriteTextFormat> fmt_grid;
  ComPtr<IDWriteTextFormat> fmt_grid_head;
  ComPtr<IDWriteTextFormat> fmt_status;
};

/// The focused field's selected range. Defined with the input helpers below and
/// declared here so `draw_field` can paint the selection.
[[nodiscard]] Selection selection_of(const App& app);

/// The same range for a connection input on the database page, declared here
/// because `draw_db_field` paints it before the input helpers are defined.
[[nodiscard]] Selection db_selection_of(const App& app);

/// The theme in force. One window, one UI thread, so the choice needs no lock.
[[nodiscard]] const Palette& palette(const App& app) {
  return app.dark_theme ? kDarkPalette : kLightPalette;
}

/// The open row form's field's selected range, declared here because the form
/// paints the selection before the input helpers are defined.
[[nodiscard]] Selection row_form_selection_of(const App& app);

/// Puts the row form's caret at `position`, declared here because the form's key
/// handling runs before the input helpers are defined.
void place_row_form_caret(App& app, std::size_t position);

/// The cell draft's selected range, declared here because the grid paints it
/// before the input helpers are defined.
[[nodiscard]] Selection grid_selection_of(const App& app);

// Helpers shared between the table loader, the drawing code and the click
// handler. Declared here because the loader runs before the drawing block.
void cancel_cell_edit(App& app);
[[nodiscard]] std::vector<float> grid_column_widths(const App& app);
[[nodiscard]] bool cell_at(const App& app, D2D1_SIZE_F size, D2D1_POINT_2F cursor,
                           int& row, int& column);
void begin_cell_edit(App& app, int row, int column);
void commit_cell_edit(App& app);

/// Closes the row form. Declared here because `load_table` and
/// `disconnect_database` both close it before the form's own code is defined.
void close_row_form(App& app, bool cancel);

// ---------------------------------------------------------------------------
// Conversions and small helpers
// ---------------------------------------------------------------------------

[[nodiscard]] std::wstring widen_utf8(std::string_view text) {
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

/// The window title names the build, so a screenshot of the editor can be dated
/// against a release without opening the dashboard's `Application` tab.
[[nodiscard]] std::wstring window_title() {
  return L"GenZCert " + widen_utf8(replace::common::kVersion) + L" \x2014 Configuration";
}

[[nodiscard]] std::string narrow_utf8(std::wstring_view text) {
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

[[nodiscard]] bool inside(D2D1_POINT_2F point, const D2D1_RECT_F& rect) {
  return point.x >= rect.left && point.x <= rect.right && point.y >= rect.top &&
         point.y <= rect.bottom;
}

void draw_text(ID2D1RenderTarget& target, std::wstring_view text, IDWriteTextFormat* format,
               const D2D1_RECT_F& bounds, ID2D1Brush* brush) {
  if (text.empty() || format == nullptr) {
    return;
  }
  target.DrawText(text.data(), static_cast<UINT32>(text.size()), format, bounds, brush,
                  D2D1_DRAW_TEXT_OPTIONS_CLIP, DWRITE_MEASURING_MODE_NATURAL);
}

[[nodiscard]] const wchar_t* field_label(Field field) {
  switch (field) {
    case Field::certification_server:
      return L"Certification SQL server";
    case Field::certification_database:
      return L"Certification database";
    case Field::certification_auth:
      return L"Certification login type";
    case Field::certification_user:
      return L"Certification user";
    case Field::certification_password:
      return L"Certification password";
    case Field::certification_options:
      return L"Certification extra options";
    case Field::odbc_driver:
      return L"Certification ODBC driver";
    case Field::billing_ip:
      return L"Billing IP";
    case Field::billing_port:
      return L"Billing port";
    case Field::billing_server:
      return L"Billing SQL server";
    case Field::billing_database:
      return L"Billing database";
    case Field::billing_auth:
      return L"Billing login type";
    case Field::billing_user:
      return L"Billing user";
    case Field::billing_password:
      return L"Billing password";
    case Field::billing_options:
      return L"Billing extra options";
    case Field::billing_odbc_driver:
      return L"Billing ODBC driver";
    case Field::whitelist_hosts:
      return L"Whitelist hosts";
    case Field::whitelist_ips:
      return L"Whitelist IPs";
    case Field::count:
      break;
  }
  return L"";
}

[[nodiscard]] const wchar_t* field_hint(Field field) {
  switch (field) {
    case Field::odbc_driver:
    case Field::billing_odbc_driver:
      return L"auto-detect when empty";
    case Field::certification_server:
    case Field::billing_server:
      return L".\\SQLEXPRESS  or  127.0.0.1  or  1.2.3.4,1433";
    case Field::certification_database:
    case Field::billing_database:
      return L"database name";
    case Field::certification_user:
    case Field::billing_user:
      return L"SQL login name";
    case Field::certification_password:
    case Field::billing_password:
      return L"SQL login password";
    case Field::certification_options:
    case Field::billing_options:
      return L"optional, Key=Value;Key=Value";
    case Field::whitelist_hosts:
      return L"localhost, silk.example \x2014 comma separated, optional";
    case Field::whitelist_ips:
      return L"127.0.0.1 \x2014 comma separated, optional";
    case Field::billing_ip:
      return L"127.0.0.1";
    case Field::billing_port:
      return L"8080";
    case Field::certification_auth:
    case Field::billing_auth:
    case Field::count:
      break;
  }
  return L"";
}

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------

[[nodiscard]] D2D1_RECT_F content_rect(D2D1_SIZE_F size) {
  return D2D1::RectF(kSidebarWidth, 0.0F, size.width,
                     std::max(0.0F, size.height - kStatusHeight));
}

[[nodiscard]] D2D1_RECT_F status_rect(D2D1_SIZE_F size) {
  return D2D1::RectF(0.0F, std::max(0.0F, size.height - kStatusHeight), size.width,
                     size.height);
}

[[nodiscard]] D2D1_RECT_F nav_rect(std::size_t index) {
  const float top = 78.0F + static_cast<float>(index) * 40.0F;
  return D2D1::RectF(12.0F, top, kSidebarWidth - 12.0F, top + 34.0F);
}

[[nodiscard]] D2D1_RECT_F card_rect(D2D1_SIZE_F size) {
  const D2D1_RECT_F content = content_rect(size);
  return D2D1::RectF(content.left + 26.0F, content.top + 96.0F, content.right - 26.0F,
                     std::max(content.top + 97.0F, content.bottom - 20.0F));
}

/// Height of one form row, excluding any section gap before it.
constexpr float kRowHeight = kLabelHeight + 6.0F + kBoxHeight + kRowGap;

/// Un-scrolled top of a row relative to the card's top edge. A section gap is
/// inserted *before* the row that starts a section, so the divider sits inside it.
[[nodiscard]] float row_offset(std::size_t row) {
  float top = kPadding;
  for (std::size_t index = 0; index < row; ++index) {
    top += kRowHeight;
  }
  for (std::size_t index = 1; index <= row && index < kFormRows.size(); ++index) {
    if (kFormRows[index].section) {
      top += kSectionGap;
    }
  }
  return top;
}

/// Field box for one row, in screen space.
struct RowBoxes final {
  D2D1_RECT_F label{};
  D2D1_RECT_F left{};
  D2D1_RECT_F right{};
};

[[nodiscard]] RowBoxes row_boxes(const App& app, D2D1_SIZE_F size, std::size_t row) {
  const D2D1_RECT_F card = card_rect(size);
  const float top = card.top + row_offset(row) - app.scroll;
  const float left = card.left + kPadding;
  const float right = card.right - kPadding;

  RowBoxes boxes;
  boxes.label = D2D1::RectF(left, top, right, top + kLabelHeight);
  const float box_top = top + kLabelHeight + 6.0F;
  if (kFormRows[row].right == Field::count) {
    boxes.left = D2D1::RectF(left, box_top, right, box_top + kBoxHeight);
  } else {
    constexpr float kGutter = 14.0F;
    const float split = left + (right - left - kGutter) * 0.62F;
    boxes.left = D2D1::RectF(left, box_top, split, box_top + kBoxHeight);
    boxes.right = D2D1::RectF(split + kGutter, box_top, right, box_top + kBoxHeight);
  }
  return boxes;
}

[[nodiscard]] float form_content_height() {
  return row_offset(kFormRows.size()) + kPadding;
}

/// Action buttons in the content header: `Reload` then `Save` for the form page,
/// `Connect` for the database page, the server button to their left on both pages,
/// and the theme switch at the far left. Returned in draw order.
struct HeaderButtons final {
  D2D1_RECT_F theme{};
  D2D1_RECT_F server{};
  D2D1_RECT_F secondary{};
  D2D1_RECT_F primary{};
};

[[nodiscard]] HeaderButtons header_buttons(D2D1_SIZE_F size, bool two) {
  const D2D1_RECT_F content = content_rect(size);
  const float top = content.top + 30.0F;
  const float right = content.right - 26.0F;
  constexpr float kGap = 8.0F;
  HeaderButtons buttons;
  const float primary_width = 96.0F;
  buttons.primary = D2D1::RectF(right - primary_width, top, right, top + kButtonHeight);
  float leftmost = buttons.primary.left;
  if (two) {
    const float secondary_width = 88.0F;
    buttons.secondary = D2D1::RectF(leftmost - kGap - secondary_width, top,
                                    leftmost - kGap, top + kButtonHeight);
    leftmost = buttons.secondary.left;
  }
  // One width for both `Start` and `Restart`, so the row does not reflow when the
  // server starts or stops.
  constexpr float kServerWidth = 136.0F;
  buttons.server = D2D1::RectF(leftmost - kGap - kServerWidth, top, leftmost - kGap,
                               top + kButtonHeight);
  // Fixed width for both `Light theme` and `Dark theme`, so the rest of the row
  // stays put when the theme changes and the title's clip does not jump.
  constexpr float kThemeWidth = 104.0F;
  buttons.theme = D2D1::RectF(buttons.server.left - kGap - kThemeWidth, top,
                              buttons.server.left - kGap, top + kButtonHeight);
  return buttons;
}

/// Database page inputs, in draw order. The database cannot be opened until the
/// instance and the database name are both filled in, which is what keeps a stray
/// click from querying whatever server the file happened to name.
///
/// The first four open the connection; the last four feed the shard-maintenance
/// procedures. They share this enum so typing, caret, painting and hit-testing
/// need no separate code path.
enum class DbField : int {
  instance = 0,
  database = 1,
  user = 2,
  password = 3,
  agent_count = 4,
  shard_id = 5,
  max_user = 6,
  shard_name = 7,
  count = 8,
};

inline constexpr int kDbFieldCount = static_cast<int>(DbField::count);

/// Top of the connection block on the database page. Below the subtitle, so the
/// first label never overlaps the note under the title.
[[nodiscard]] float db_block_top(D2D1_SIZE_F size) {
  return content_rect(size).top + 108.0F;
}

/// Row of shard-maintenance buttons anchored under the browser. The block sits at
/// the bottom of the page so the database browser above it gets every pixel the
/// window has left; that is the section the operator uses most.
[[nodiscard]] float maintenance_buttons_top(D2D1_SIZE_F size) {
  return content_rect(size).bottom - 20.0F - kButtonHeight;
}

/// Field box for one connection input. Two per row, so the instance and the
/// database name are visible together and the credentials sit below them.
///
/// The first four are the connection block under the title. The last four belong
/// to the shard-maintenance sub-section and are measured up from the bottom of the
/// page, so the browser in between can take the remaining height at any window
/// size.
[[nodiscard]] D2D1_RECT_F db_field_rect(D2D1_SIZE_F size, int index) {
  const D2D1_RECT_F content = content_rect(size);
  const float left = content.left + 26.0F;
  const float right = content.right - 26.0F;
  constexpr float kGutter = 18.0F;
  constexpr float kRowPitch = 15.0F + 6.0F + kBoxHeight + 10.0F;
  const float width = (right - left - kGutter) / 2.0F;
  const int column = index % 2;
  float top = 0.0F;
  if (index < static_cast<int>(DbField::agent_count)) {
    const int row = index / 2;
    top = db_block_top(size) + static_cast<float>(row) * kRowPitch;
  } else {
    // Maintenance rows count down from the button row: row 1 is the last field
    // row, row 0 sits one pitch above it.
    const int row = index / 2 - static_cast<int>(DbField::agent_count) / 2;
    top = maintenance_buttons_top(size) - 18.0F - kBoxHeight -
          static_cast<float>(1 - row) * kRowPitch;
  }
  const float x = column == 0 ? left : left + width + kGutter;
  return D2D1::RectF(x, top, x + width, top + kBoxHeight);
}

/// Label above one connection input.
[[nodiscard]] D2D1_RECT_F db_label_rect(D2D1_SIZE_F size, int index) {
  const D2D1_RECT_F box = db_field_rect(size, index);
  return D2D1::RectF(box.left, box.top - kLabelHeight - 6.0F, box.right, box.top - 6.0F);
}

/// Bottom of the connection inputs, above the maintenance section header.
[[nodiscard]] float db_connection_bottom(D2D1_SIZE_F size) {
  const D2D1_RECT_F last = db_field_rect(size, static_cast<int>(DbField::password));
  return last.bottom;
}

/// Row of shard-maintenance buttons, under the maintenance inputs: three across,
/// the same width as the two-column input block above them.
inline constexpr int kMaintenanceButtonCount = 3;

/// One entry per button, in draw and click order.
inline constexpr replace::editor::MaintenanceAction kMaintenanceButtons[kMaintenanceButtonCount] = {
    replace::editor::MaintenanceAction::agent_count,
    replace::editor::MaintenanceAction::shard_max_user,
    replace::editor::MaintenanceAction::shard_name};

[[nodiscard]] const wchar_t* maintenance_button_label(int index) {
  switch (kMaintenanceButtons[index]) {
    case replace::editor::MaintenanceAction::agent_count:
      return L"Set agent count";
    case replace::editor::MaintenanceAction::shard_max_user:
      return L"Set shard max users";
    case replace::editor::MaintenanceAction::shard_name:
      return L"Set shard name";
  }
  return L"";
}

[[nodiscard]] D2D1_RECT_F maintenance_button_rect(D2D1_SIZE_F size, int index) {
  const D2D1_RECT_F content = content_rect(size);
  const float left = content.left + 26.0F;
  const float right = content.right - 26.0F;
  constexpr float kGutter = 12.0F;
  const float width = (right - left - kGutter * (kMaintenanceButtonCount - 1)) /
                      static_cast<float>(kMaintenanceButtonCount);
  const float top = maintenance_buttons_top(size);
  const float x = left + static_cast<float>(index) * (width + kGutter);
  return D2D1::RectF(x, top, x + width, top + kButtonHeight);
}

/// Divider and caption above the maintenance sub-section, below the browser.
[[nodiscard]] float maintenance_divider_top(D2D1_SIZE_F size) {
  return db_field_rect(size, static_cast<int>(DbField::agent_count)).top - 46.0F;
}

/// Top of the database browser: under the four connection inputs.
[[nodiscard]] float db_browser_top(D2D1_SIZE_F size) {
  return db_connection_bottom(size) + 18.0F;
}

/// Bottom of the browser, where the maintenance sub-section starts.
[[nodiscard]] float db_block_bottom(D2D1_SIZE_F size) {
  return maintenance_divider_top(size) - 14.0F;
}

[[nodiscard]] D2D1_RECT_F grid_rect(D2D1_SIZE_F size) {
  const D2D1_RECT_F content = content_rect(size);
  return D2D1::RectF(content.left + 26.0F, db_browser_top(size), content.right - 26.0F,
                     std::max(db_browser_top(size) + 1.0F, db_block_bottom(size)));
}

/// Table list on the database page, left of the grid.
[[nodiscard]] D2D1_RECT_F table_list_rect(D2D1_SIZE_F size) {
  const D2D1_RECT_F content = content_rect(size);
  return D2D1::RectF(content.left + 26.0F, db_browser_top(size), content.left + 216.0F,
                     std::max(db_browser_top(size) + 1.0F, db_block_bottom(size)));
}

// ---------------------------------------------------------------------------
// Table list and row actions
// ---------------------------------------------------------------------------

/// Height of the row-action band at the bottom of the table list: `Add row` and
/// `Edit row` on one line, `Delete row` under them, plus the gap above. The list
/// is too narrow to hold three labels side by side.
constexpr float row_action_band_height() { return 2.0F * kButtonHeight + 6.0F + 12.0F; }

/// One of the three row buttons under the table list. They are found by index
/// rather than by name, in draw and click order.
inline constexpr int kRowActionCount = 3;

/// Scrollable band of the table list, below the `TABLES` caption, above the row
/// action buttons. Rows are clipped to it and the wheel scrolls inside it.
[[nodiscard]] D2D1_RECT_F table_rows_view_rect(D2D1_SIZE_F size) {
  const D2D1_RECT_F list = table_list_rect(size);
  return D2D1::RectF(list.left + 6.0F, list.top + 38.0F, list.right - 14.0F,
                     std::max(list.top + 39.0F,
                              list.bottom - 6.0F - row_action_band_height()));
}

/// Row of one table in the list, already in screen space and offset by the list
/// scroll. Drawing and hit-testing share this one function so a row cannot be
/// painted somewhere it cannot be clicked. The list scrolls because the tables
/// outnumber the rows that fit at the smallest window.
[[nodiscard]] D2D1_RECT_F table_row_rect(const App& app, D2D1_SIZE_F size,
                                         std::size_t index) {
  const D2D1_RECT_F list = table_list_rect(size);
  const float top = list.top + 42.0F - app.table_vscroll +
                    static_cast<float>(index) * 28.0F;
  return D2D1::RectF(list.left + 8.0F, top, list.right - 16.0F, top + 26.0F);
}

/// How far the table list can scroll for `count` tables, never below zero.
[[nodiscard]] float table_scroll_limit(D2D1_SIZE_F size, std::size_t count) {
  const D2D1_RECT_F view = table_rows_view_rect(size);
  const float height = std::max(0.0F, view.bottom - (table_list_rect(size).top + 42.0F));
  return std::max(0.0F, static_cast<float>(count) * 28.0F + 28.0F - height);
}

[[nodiscard]] const wchar_t* row_action_label(int index) {
  switch (index) {
    case 0:
      return L"Add row";
    case 1:
      return L"Edit row";
    case 2:
      return L"Delete row";
    default:
      return L"";
  }
}

/// Button rectangle of one row action, in the band under the table list.
[[nodiscard]] D2D1_RECT_F row_action_rect(D2D1_SIZE_F size, int index) {
  const D2D1_RECT_F list = table_list_rect(size);
  constexpr float kGap = 6.0F;
  const float left = list.left + 8.0F;
  const float right = list.right - 8.0F;
  const float top = list.bottom - 6.0F - 2.0F * kButtonHeight - kGap;
  if (index >= 2) {
    return D2D1::RectF(left, top + kButtonHeight + kGap, right,
                       top + 2.0F * kButtonHeight + kGap);
  }
  const float width = (right - left - kGap) / 2.0F;
  const float x = left + static_cast<float>(index) * (width + kGap);
  return D2D1::RectF(x, top, x + width, top + kButtonHeight);
}

/// True when the table can be written at all: a key the editor knows. Without one
/// an add, an edit, and a delete would all be refused by the data layer, so the
/// buttons are drawn inert instead of failing after a confirmation.
[[nodiscard]] bool table_rows_writable(const App& app) {
  return app.connected && !app.table.columns.empty() &&
         !replace::editor::table_spec(app.table.name).key_columns.empty();
}

/// Whether one row action may run right now.
[[nodiscard]] bool row_action_enabled(const App& app, int index) {
  if (!table_rows_writable(app)) {
    return false;
  }
  switch (index) {
    case 0:
      return true;
    case 1:
    case 2:
      return app.grid_selected_row >= 0 &&
             static_cast<std::size_t>(app.grid_selected_row) < app.table.rows.size();
    default:
      return false;
  }
}

/// Grid area right of the table list.
[[nodiscard]] D2D1_RECT_F grid_area(D2D1_SIZE_F size) {
  const D2D1_RECT_F list = table_list_rect(size);
  const D2D1_RECT_F grid = grid_rect(size);
  return D2D1::RectF(list.right + 16.0F, grid.top, grid.right, grid.bottom);
}

// ---------------------------------------------------------------------------
// Row form: every column of one row, edited at once
// ---------------------------------------------------------------------------

/// Height of one row of the form: a label line above the input box.
constexpr float kRowFormPitch = 15.0F + 6.0F + kBoxHeight + 10.0F;

/// The card the form is drawn in. It covers everything below the connection
/// inputs, because the form is a modal task: the table list, the grid and the
/// shard maintenance block behind it take no clicks while it is open.
[[nodiscard]] D2D1_RECT_F row_form_rect(D2D1_SIZE_F size) {
  const D2D1_RECT_F content = content_rect(size);
  return D2D1::RectF(content.left + 26.0F, db_browser_top(size), content.right - 26.0F,
                     std::max(db_browser_top(size) + 1.0F, content.bottom - 20.0F));
}

/// The scrollable band of fields, between the caption and the button row.
[[nodiscard]] D2D1_RECT_F row_form_view_rect(D2D1_SIZE_F size) {
  const D2D1_RECT_F card = row_form_rect(size);
  return D2D1::RectF(card.left + 14.0F, card.top + 52.0F, card.right - 14.0F,
                     card.bottom - 60.0F);
}

/// One field's input box, already offset by the form's scroll. Drawing and
/// hit-testing share it so a field cannot be painted where it cannot be clicked.
/// The box stops short of the band's right edge, which the scroll bar owns.
[[nodiscard]] D2D1_RECT_F row_form_box_rect(const App& app, D2D1_SIZE_F size, int index) {
  const D2D1_RECT_F view = row_form_view_rect(size);
  const float top =
      view.top + 15.0F - app.row_form_scroll + static_cast<float>(index) * kRowFormPitch;
  return D2D1::RectF(view.left, top, view.right - kScrollbarWidth - 6.0F, top + kBoxHeight);
}

/// Width the `NULL` tick and its word take at the right end of every field box.
/// The value stays reserved inside the box even when the tick is not drawn.
constexpr float kRowFormNullWidth = 96.0F;

/// `NULL` tick of one field, at the right end of its box.
[[nodiscard]] D2D1_RECT_F row_form_null_rect(const App& app, D2D1_SIZE_F size, int index) {
  const D2D1_RECT_F box = row_form_box_rect(app, size, index);
  return D2D1::RectF(box.right - kRowFormNullWidth, box.top, box.right - 6.0F, box.bottom);
}

/// The field list's own scroll bar, on the right edge of the band.
[[nodiscard]] D2D1_RECT_F row_form_scrollbar_rect(D2D1_SIZE_F size) {
  const D2D1_RECT_F view = row_form_view_rect(size);
  return D2D1::RectF(view.right - kScrollbarWidth, view.top, view.right, view.bottom);
}

/// How far the field list can scroll: one pitch per field, minus the band.
[[nodiscard]] float row_form_scroll_limit(const App& app, D2D1_SIZE_F size) {
  const D2D1_RECT_F view = row_form_view_rect(size);
  const float visible = std::max(0.0F, view.bottom - view.top);
  const float total =
      static_cast<float>(app.row_form_values.size()) * kRowFormPitch + kBoxHeight;
  return std::max(0.0F, total - visible);
}

/// `Save row` / `Insert row`, at the bottom right of the card.
[[nodiscard]] D2D1_RECT_F row_form_save_rect(D2D1_SIZE_F size) {
  const D2D1_RECT_F card = row_form_rect(size);
  return D2D1::RectF(card.right - 14.0F - 112.0F, card.bottom - 46.0F, card.right - 14.0F,
                     card.bottom - 14.0F);
}

/// `Cancel`, left of the save button.
[[nodiscard]] D2D1_RECT_F row_form_cancel_rect(D2D1_SIZE_F size) {
  const D2D1_RECT_F save = row_form_save_rect(size);
  return D2D1::RectF(save.left - 10.0F - 92.0F, save.top, save.left - 10.0F, save.bottom);
}

/// Which field of the row form is under the pointer, or -1. A field scrolled out
/// of the band is not clickable, so the hit test stays inside the view.
[[nodiscard]] int row_form_field_at(const App& app, D2D1_SIZE_F size, D2D1_POINT_2F cursor) {
  const D2D1_RECT_F view = row_form_view_rect(size);
  if (!inside(cursor, view)) {
    return -1;
  }
  for (std::size_t index = 0; index < app.row_form_values.size(); ++index) {
    if (inside(cursor, row_form_box_rect(app, size, static_cast<int>(index)))) {
      return static_cast<int>(index);
    }
  }
  return -1;
}

// ---------------------------------------------------------------------------
// Scroll bars: drawn thumbs, wheel and drag
// ---------------------------------------------------------------------------
/// Shortest thumb, so a very long table keeps a visible handle rather than a dot.
constexpr float kScrollbarMinThumb = 24.0F;

/// Track of the table list's scroll bar, on the right edge of its band.
[[nodiscard]] D2D1_RECT_F table_scrollbar_rect(D2D1_SIZE_F size) {
  const D2D1_RECT_F view = table_rows_view_rect(size);
  return D2D1::RectF(view.right + 2.0F, view.top, view.right + 2.0F + kScrollbarWidth,
                     view.bottom);
}

/// Total width of every column, which is what the horizontal bar scrolls over.
[[nodiscard]] float grid_content_width(const App& app) {
  float total = 0.0F;
  for (const float width : grid_column_widths(app)) {
    total += width;
  }
  return total;
}

/// How far the grid's columns can scroll: their total width minus the width the
/// card shows. Zero when the columns fit, which is when the bar is not drawn.
[[nodiscard]] float grid_hscroll_limit(const App& app, D2D1_SIZE_F size) {
  const D2D1_RECT_F area = grid_area(size);
  const float visible =
      std::max(0.0F, area.right - area.left - 16.0F - kScrollbarWidth - 6.0F);
  return std::max(0.0F, grid_content_width(app) - visible);
}

/// Height the horizontal bar takes from the row band, zero when it is not drawn.
[[nodiscard]] float grid_bar_height(const App& app, D2D1_SIZE_F size) {
  return grid_hscroll_limit(app, size) > 0.0F ? kScrollbarWidth + 4.0F : 0.0F;
}

/// The band the rows paint in: below the header, above the horizontal bar.
[[nodiscard]] D2D1_RECT_F grid_rows_rect(const App& app, D2D1_SIZE_F size) {
  const D2D1_RECT_F area = grid_area(size);
  return D2D1::RectF(area.left, area.top + kGridHeaderHeight, area.right,
                     area.bottom - grid_bar_height(app, size));
}

/// How far the grid can scroll: its rows minus the rows that fit below the header.
/// Zero when the table fits, which is when the scroll bar is not drawn.
[[nodiscard]] float grid_vscroll_limit(const App& app, D2D1_SIZE_F size) {
  const D2D1_RECT_F rows = grid_rows_rect(app, size);
  const float visible = std::max(0.0F, rows.bottom - rows.top);
  const float total = static_cast<float>(app.table.rows.size()) * kGridRowHeight;
  return std::max(0.0F, total - visible);
}

/// Track of the grid's scroll bar, below the header band and inside the card,
/// stopping above the horizontal bar when one is drawn.
[[nodiscard]] D2D1_RECT_F grid_scrollbar_rect(const App& app, D2D1_SIZE_F size) {
  const D2D1_RECT_F area = grid_area(size);
  return D2D1::RectF(area.right - kScrollbarWidth - 4.0F, area.top + kGridHeaderHeight,
                     area.right - 4.0F,
                     std::max(area.top + kGridHeaderHeight + 1.0F,
                              area.bottom - grid_bar_height(app, size) - 4.0F));
}

/// Track of the grid's horizontal scroll bar, along the bottom of the card and
/// left of the vertical bar's lane.
[[nodiscard]] D2D1_RECT_F grid_hscrollbar_rect(D2D1_SIZE_F size) {
  const D2D1_RECT_F area = grid_area(size);
  const float bottom = area.bottom - 4.0F;
  return D2D1::RectF(area.left + 4.0F, bottom - kScrollbarWidth,
                     std::max(area.left + 5.0F, area.right - kScrollbarWidth - 10.0F), bottom);
}

/// Thumb length for a track `length` long: proportional to the visible fraction,
/// never shorter than `kScrollbarMinThumb`, and never longer than the track.
[[nodiscard]] float scrollbar_thumb_length(float length, float limit) {
  if (limit <= 0.0F) {
    return length;
  }
  return std::clamp(length * length / (length + limit), std::min(kScrollbarMinThumb, length),
                    length);
}

/// Distance the thumb has travelled along a track of `length` for `offset`.
[[nodiscard]] float scrollbar_thumb_travel(float length, float offset, float limit) {
  const float thumb = scrollbar_thumb_length(length, limit);
  const float travel = std::max(0.0F, length - thumb);
  return limit <= 0.0F ? 0.0F : travel * std::clamp(offset, 0.0F, limit) / limit;
}

/// Thumb rectangle of a vertical track for `offset` within `0..limit`.
[[nodiscard]] D2D1_RECT_F scrollbar_thumb_rect(const D2D1_RECT_F& track, float offset,
                                               float limit) {
  const float length = std::max(0.0F, track.bottom - track.top);
  const float top = track.top + scrollbar_thumb_travel(length, offset, limit);
  return D2D1::RectF(track.left, top, track.right,
                     top + scrollbar_thumb_length(length, limit));
}

/// Thumb rectangle of a horizontal track for `offset` within `0..limit`.
[[nodiscard]] D2D1_RECT_F scrollbar_hthumb_rect(const D2D1_RECT_F& track, float offset,
                                                float limit) {
  const float length = std::max(0.0F, track.right - track.left);
  const float left = track.left + scrollbar_thumb_travel(length, offset, limit);
  return D2D1::RectF(left, track.top, left + scrollbar_thumb_length(length, limit),
                     track.bottom);
}

/// Scroll offset that puts the thumb under `pointer` on a track `length` long
/// starting at `start`. A press centres the thumb on the pointer, which makes the
/// track behave like a native one.
[[nodiscard]] float scrollbar_offset_at(float start, float length, float pointer, float limit) {
  if (limit <= 0.0F) {
    return 0.0F;
  }
  const float thumb = scrollbar_thumb_length(length, limit);
  const float travel = std::max(0.0F, length - thumb);
  if (travel <= 0.0F) {
    return 0.0F;
  }
  const float position = std::clamp(pointer - start - thumb / 2.0F, 0.0F, travel);
  return limit * position / travel;
}

/// Vertical scroll offset for a press at `pointer_y`.
[[nodiscard]] float scrollbar_offset_for_pointer(const D2D1_RECT_F& track, float pointer_y,
                                                 float limit) {
  return scrollbar_offset_at(track.top, std::max(0.0F, track.bottom - track.top), pointer_y,
                             limit);
}

/// Horizontal scroll offset for a press at `pointer_x`.
[[nodiscard]] float scrollbar_offset_for_pointer_x(const D2D1_RECT_F& track, float pointer_x,
                                                   float limit) {
  return scrollbar_offset_at(track.left, std::max(0.0F, track.right - track.left), pointer_x,
                             limit);
}

// ---------------------------------------------------------------------------
// Direct2D resources
// ---------------------------------------------------------------------------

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
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, app.d2d.GetAddressOf()))) {
      return false;
    }
  }
  if (!app.dwrite) {
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(app.dwrite.GetAddressOf())))) {
      return false;
    }
  }
  if (app.fmt_field) {
    return true;
  }

  IDWriteFactory* factory = app.dwrite.Get();
  const bool formats =
      make_format(factory, L"Segoe UI", 19.0F, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                  DWRITE_TEXT_ALIGNMENT_LEADING, app.fmt_title) &&
      make_format(factory, L"Segoe UI", 11.5F, DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_TEXT_ALIGNMENT_LEADING, app.fmt_subtitle) &&
      make_format(factory, L"Segoe UI", 10.0F, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                  DWRITE_TEXT_ALIGNMENT_LEADING, app.fmt_label) &&
      make_format(factory, L"Consolas", 11.5F, DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_TEXT_ALIGNMENT_LEADING, app.fmt_field) &&
      make_format(factory, L"Segoe UI", 11.5F, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                  DWRITE_TEXT_ALIGNMENT_CENTER, app.fmt_button) &&
      make_format(factory, L"Segoe UI", 11.5F, DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_TEXT_ALIGNMENT_LEADING, app.fmt_nav) &&
      make_format(factory, L"Consolas", 10.5F, DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_TEXT_ALIGNMENT_LEADING, app.fmt_grid) &&
      make_format(factory, L"Segoe UI", 10.0F, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                  DWRITE_TEXT_ALIGNMENT_LEADING, app.fmt_grid_head) &&
      make_format(factory, L"Segoe UI", 10.5F, DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_TEXT_ALIGNMENT_LEADING, app.fmt_status);
  return formats;
}

void discard_device_resources(App& app) {
  app.solid.Reset();
  app.target.Reset();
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
    if (FAILED(app.d2d->CreateHwndRenderTarget(
            properties, D2D1::HwndRenderTargetProperties(app.window, D2D1::SizeU(width, height)),
            app.target.GetAddressOf()))) {
      return false;
    }
    app.target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
  }
  if (!app.solid) {
    if (FAILED(app.target->CreateSolidColorBrush(rgb(palette(app).text), app.solid.GetAddressOf()))) {
      return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// State actions
// ---------------------------------------------------------------------------

void set_status(App& app, bool warning, std::string text) {
  app.status = std::move(text);
  app.status_warning = warning;
}

/// Folder holding this editor, which is also where `GenZCert.exe` is expected:
/// the two binaries are built and run as a pair.
[[nodiscard]] std::wstring module_directory() {
  std::vector<wchar_t> path(32768);
  const DWORD written =
      GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
  if (written == 0 || written >= path.size()) {
    return {};
  }
  const std::wstring full(path.data(), written);
  const std::size_t slash = full.find_last_of(L"\\/");
  if (slash == std::wstring::npos) {
    return {};
  }
  return full.substr(0, slash);
}

[[nodiscard]] std::wstring server_executable() {
  const std::wstring directory = module_directory();
  return directory.empty() ? std::wstring() : directory + L"\\GenZCert.exe";
}

/// Case-insensitive comparison, because Windows paths are case-insensitive by
/// default and a process's recorded image path keeps whatever case it was started
/// with.
[[nodiscard]] bool same_text(std::wstring_view left, std::wstring_view right) {
  return left.size() == right.size() && _wcsicmp(left.data(), right.data()) == 0;
}

/// Image path a process was started from, or empty when it cannot be queried (for
/// example a process that exited between the snapshot and the open).
[[nodiscard]] std::wstring process_image_path(DWORD pid) {
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (process == nullptr) {
    return {};
  }
  std::vector<wchar_t> path(32768);
  DWORD length = static_cast<DWORD>(path.size());
  std::wstring result;
  if (QueryFullProcessImageNameW(process, 0, path.data(), &length) != FALSE) {
    result.assign(path.data(), length);
  }
  CloseHandle(process);
  return result;
}

/// Pids of `GenZCert.exe` processes started from this editor's folder. A copy of
/// the dashboard elsewhere on the machine is not this button's business, so the
/// image path is matched, not only the executable name.
[[nodiscard]] std::vector<DWORD> running_servers() {
  std::vector<DWORD> pids;
  const std::wstring expected = server_executable();
  if (expected.empty()) {
    return pids;
  }
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) {
    return pids;
  }
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (Process32FirstW(snapshot, &entry) != FALSE) {
    do {
      if (same_text(entry.szExeFile, L"GenZCert.exe") &&
          same_text(process_image_path(entry.th32ProcessID), expected)) {
        pids.push_back(entry.th32ProcessID);
      }
    } while (Process32NextW(snapshot, &entry) != FALSE);
  }
  CloseHandle(snapshot);
  return pids;
}

[[nodiscard]] bool server_running_now() { return !running_servers().empty(); }

struct WindowSearch final {
  DWORD pid = 0;
  HWND window = nullptr;
};

BOOL CALLBACK find_main_window(HWND window, LPARAM context) {
  auto* search = reinterpret_cast<WindowSearch*>(context);
  DWORD pid = 0;
  GetWindowThreadProcessId(window, &pid);
  if (pid != search->pid || IsWindowVisible(window) == FALSE ||
      GetWindow(window, GW_OWNER) != nullptr) {
    return TRUE;
  }
  search->window = window;
  return FALSE;
}

/// Ends one server process. The polite path comes first: a close message lets the
/// dashboard take its listener down, so clients see a clean disconnect. A process
/// that ignores it is terminated, because the operator asked for a restart and a
/// half-closed server is worse than a dead one.
void close_server(DWORD pid) {
  HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, pid);
  if (process == nullptr) {
    return;
  }
  WindowSearch search;
  search.pid = pid;
  EnumWindows(find_main_window, reinterpret_cast<LPARAM>(&search));
  if (search.window != nullptr) {
    PostMessageW(search.window, WM_CLOSE, 0, 0);
    if (WaitForSingleObject(process, 3000) == WAIT_OBJECT_0) {
      CloseHandle(process);
      return;
    }
  }
  TerminateProcess(process, 0);
  WaitForSingleObject(process, 2000);
  CloseHandle(process);
}

/// Starts `GenZCert.exe` from this editor's folder, in that folder, so the server
/// reads the `Config/Certification.json` beside it.
[[nodiscard]] bool start_server(App& app) {
  const std::wstring server = server_executable();
  const std::wstring directory = module_directory();
  if (server.empty() || directory.empty()) {
    set_status(app, true, "The executable folder is unknown, so GenZCert.exe cannot be started.");
    return false;
  }
  if (GetFileAttributesW(server.c_str()) == INVALID_FILE_ATTRIBUTES) {
    set_status(app, true, "GenZCert.exe is not next to this editor, nothing to start.");
    return false;
  }
  std::wstring command = L"\"" + server + L"\"";
  std::vector<wchar_t> buffer(command.begin(), command.end());
  buffer.push_back(L'\0');
  STARTUPINFOW start_info{};
  start_info.cb = sizeof(start_info);
  PROCESS_INFORMATION process{};
  if (CreateProcessW(server.c_str(), buffer.data(), nullptr, nullptr, FALSE, 0, nullptr,
                     directory.c_str(), &start_info, &process) == FALSE) {
    set_status(app, true, "Could not start GenZCert.exe, error " +
                              std::to_string(GetLastError()) + ".");
    return false;
  }
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return true;
}

/// Starts the server, or restarts the copy already running. A restart drops every
/// connected client, so it is confirmed first; a plain start is not destructive and
/// runs immediately.
void toggle_server(App& app) {
  const std::vector<DWORD> pids = running_servers();
  if (pids.empty()) {
    if (start_server(app)) {
      set_status(app, false, "Started GenZCert.exe.");
    }
    app.server_running = server_running_now();
    return;
  }
  const std::wstring message =
      L"Restart GenZCert.exe?\n\nThe running certification server closes, its clients "
      L"disconnect, and it starts again from the same folder.";
  if (MessageBoxW(app.window, message.c_str(), L"Restart the certification server?",
                  MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) {
    set_status(app, false, "Restart cancelled.");
    return;
  }
  for (const DWORD pid : pids) {
    close_server(pid);
  }
  if (start_server(app)) {
    set_status(app, false, "Restarted GenZCert.exe.");
  }
  app.server_running = server_running_now();
}

/// Edits the form without marking the file dirty: `saved` is the file's content,
/// and the footer compares against it.
void mark_edited(App& app) {
  app.error_field = Field::count;
}

/// Reloads the configuration from disk, discarding unsaved edits. A rejected
/// document leaves the form as it was, so a bad file cannot erase what the
/// operator typed.
void reload_config(App& app) {
  try {
    const auto configuration =
        replace::common::config::load_config(app.options.config_path);
    app.form = ConfigForm::from_config(configuration);
    app.saved = app.form;
    set_status(app, false,
               "Loaded " + app.options.config_path.string() + ".");
  } catch (const replace::common::config::ConfigError& error) {
    set_status(app, true, std::string("Cannot load: ") + error.what());
    return;
  }
  app.scroll = 0.0F;
  app.focused = Field::count;
  app.error_field = Field::count;
}

void save_config(App& app) {
  const std::optional<FormError> problem = app.form.validate();
  if (problem.has_value()) {
    app.error_field = problem->field;
    app.focused = problem->field;
    set_status(app, true, problem->message);
    return;
  }
  std::string error;
  if (!replace::editor::write_config_file(app.form.to_config(), app.options.config_path,
                                          error)) {
    set_status(app, true, error);
    return;
  }
  app.saved = app.form;
  app.error_field = Field::count;
  set_status(app, false, "Saved " + app.options.config_path.string() + ".");
}

[[nodiscard]] bool form_dirty(const App& app) { return !app.form.same_as(app.saved); }

/// Loads one table into `app.table`. Any row the operator was adding or editing is
/// dropped with it: the two belong to the table that was open before.
void load_table(App& app, int index) {
  const std::vector<std::string> tables = replace::editor::certification_tables();
  if (index < 0 || static_cast<std::size_t>(index) >= tables.size()) {
    return;
  }
  app.selected_table = index;
  app.table = TableView{};
  app.table.name = tables[static_cast<std::size_t>(index)];
  app.grid_scroll = 0.0F;
  app.grid_vscroll = 0.0F;
  app.table_vscroll = 0.0F;
  app.grid_selected_row = -1;
  close_row_form(app, false);
  cancel_cell_edit(app);

  if (!app.database || !app.database->is_open()) {
    set_status(app, true, "Not connected. Press Connect first.");
    return;
  }

  try {
    auto rows = app.database->query("SELECT TOP 200 * FROM " + app.table.name);
    const std::size_t columns = rows->column_count();
    for (std::size_t column = 0; column < columns; ++column) {
      app.table.columns.emplace_back(rows->column_name(column));
    }
    while (rows->next()) {
      std::vector<std::string> row;
      row.reserve(columns);
      for (std::size_t column = 0; column < columns; ++column) {
        // `NULL` is spelled out rather than left blank so an empty string and a
        // missing value stay distinguishable, which matters for certifier ids.
        row.emplace_back(rows->is_null(column) ? std::string("NULL")
                                               : std::string(rows->text(column)));
      }
      app.table.rows.push_back(std::move(row));
    }
    set_status(app, false, app.table.name + ": " + std::to_string(app.table.rows.size()) +
                               " row(s), up to 200.");
  } catch (const replace::common::db::OdbcError& error) {
    set_status(app, true, "Query failed: " + std::string(error.what()));
  }
}

/// Trims spaces around a database-page input.
[[nodiscard]] std::string trim_input(std::string_view text) {
  constexpr std::string_view kSpace = " \t\r\n";
  const std::size_t first = text.find_first_not_of(kSpace);
  if (first == std::string_view::npos) {
    return {};
  }
  const std::size_t last = text.find_last_not_of(kSpace);
  return std::string(text.substr(first, last - first + 1));
}

/// The .NET-spelled connection string the four database-page inputs describe.
/// `Integrated Security` is only added when no user is given, so an explicit
/// credential pair always wins over the Windows account.
[[nodiscard]] std::string database_connection_string(const App& app) {
  std::string text = "Data Source=" + trim_input(app.db_instance) + ";Initial Catalog=" +
                     trim_input(app.db_database);
  const std::string user = trim_input(app.db_user);
  if (user.empty()) {
    text += ";Integrated Security=True";
  } else {
    text += ";User ID=" + user + ";Password=" + app.db_password;
  }
  return text;
}

/// True when the database page has enough information to attempt a connection.
[[nodiscard]] bool database_inputs_complete(const App& app) {
  return !trim_input(app.db_instance).empty() && !trim_input(app.db_database).empty();
}

/// Fills the connection inputs from the certification connection string, so the
/// page starts on the server the server itself uses instead of blank.
void seed_database_inputs(App& app) {
  const auto& entries =
      replace::common::db::map_connection_string(app.form.connection_string(SqlTarget::certification))
          .entries;
  for (const auto& entry : entries) {
    if (entry.key == "SERVER") {
      app.db_instance = entry.value;
    } else if (entry.key == "DATABASE") {
      app.db_database = entry.value;
    } else if (entry.key == "UID") {
      app.db_user = entry.value;
    } else if (entry.key == "PWD") {
      app.db_password = entry.value;
    }
  }
  app.database_ready = database_inputs_complete(app);
}

/// Closes the connection and returns the page to its "not connected" state.
void disconnect_database(App& app) {
  app.database.reset();
  app.connected = false;
  app.table = TableView{};
  app.selected_table = -1;
  app.grid_scroll = 0.0F;
  app.grid_row = -1;
  app.grid_column = -1;
  app.grid_edit.clear();
  app.grid_read_only = false;
  app.grid_selected_row = -1;
  close_row_form(app, false);
  app.database_note = "Not connected.";
  set_status(app, false, "Disconnected.");
}

/// Which grid cell is under the pointer. Returns false outside the row area, in
/// the header band, or past the last column.
[[nodiscard]] bool cell_at(const App& app, D2D1_SIZE_F size, D2D1_POINT_2F cursor,
                           int& row, int& column) {
  const D2D1_RECT_F area = grid_area(size);
  const float rows_top = area.top + kGridHeaderHeight;
  if (cursor.y < rows_top || cursor.y > area.bottom || cursor.x < area.left ||
      cursor.x > area.right) {
    return false;
  }
  const int index =
      static_cast<int>((cursor.y - rows_top + app.grid_vscroll) / kGridRowHeight);
  if (index < 0 || static_cast<std::size_t>(index) >= app.table.rows.size()) {
    return false;
  }

  const std::vector<float> widths = grid_column_widths(app);
  float x = area.left + 8.0F - app.grid_scroll;
  for (std::size_t candidate = 0; candidate < widths.size(); ++candidate) {
    if (cursor.x >= x && cursor.x < x + widths[candidate]) {
      if (candidate >= app.table.rows[static_cast<std::size_t>(index)].size()) {
        return false;
      }
      row = index;
      column = static_cast<int>(candidate);
      return true;
    }
    x += widths[candidate];
  }
  return false;
}

/// Starts editing the cell under the pointer, unless the column is a key column:
/// a primary key is not writable, because rewriting one would orphan every row
/// that references it. A key cell still opens, in read-only mode, so its value can
/// be selected and copied like the connection inputs.
void begin_cell_edit(App& app, int row, int column) {
  const auto& columns = app.table.columns;
  if (column < 0 || static_cast<std::size_t>(column) >= columns.size()) {
    return;
  }
  const auto spec = replace::editor::table_spec(app.table.name);
  // Every row in the grid is a row the server returned, so its key is read-only:
  // changing one would orphan the rows that point at it. A new row is typed into
  // the row form instead, where every box including the key can be filled in.
  app.grid_read_only =
      std::find(spec.key_columns.begin(), spec.key_columns.end(),
                columns[static_cast<std::size_t>(column)]) != spec.key_columns.end();
  if (app.grid_read_only) {
    set_status(app, false,
               spec.key_columns.size() > 1
                   ? "Key columns are read-only; select one to copy its value."
                   : "The " + columns[static_cast<std::size_t>(column)] +
                         " key is read-only; select it to copy its value.");
  }

  app.grid_row = row;
  app.grid_column = column;
  // Editing a cell takes focus away from the connection inputs, so their caret
  // must not stay armed: leaving `db_field` set let a later Ctrl+V overwrite the
  // Agent count field while a grid cell was the control on screen.
  app.db_field = -1;
  app.grid_edit = widen_utf8(app.table.rows[static_cast<std::size_t>(row)]
                                        [static_cast<std::size_t>(column)]);
  // A cell that reads `NULL` starts empty: typing a value replaces the sentinel
  // rather than appending to it.
  if (replace::editor::is_null_text(narrow_utf8(app.grid_edit))) {
    app.grid_edit.clear();
  }
  app.grid_caret = app.grid_edit.size();
  app.grid_anchor = app.grid_caret;
}

void cancel_cell_edit(App& app) {
  app.grid_row = -1;
  app.grid_column = -1;
  app.grid_edit.clear();
  app.grid_caret = 0;
  app.grid_anchor = 0;
  app.grid_read_only = false;
}

/// Values of the row being edited that identify it, in key order.
[[nodiscard]] std::vector<std::string> row_key_values(const App& app, int row) {
  const auto spec = replace::editor::table_spec(app.table.name);
  std::vector<std::string> values;
  if (row < 0 || static_cast<std::size_t>(row) >= app.table.rows.size()) {
    return values;
  }
  const auto& loaded = app.table.rows[static_cast<std::size_t>(row)];
  for (const std::string& key : spec.key_columns) {
    const auto found = std::find(app.table.columns.begin(), app.table.columns.end(), key);
    if (found == app.table.columns.end()) {
      return {};
    }
    const auto index = static_cast<std::size_t>(found - app.table.columns.begin());
    if (index >= loaded.size()) {
      return {};
    }
    values.push_back(loaded[index]);
  }
  return values;
}

/// Asks before writing. A certification table drives a live server, so every write
/// is confirmed rather than applied on a stray double click.
[[nodiscard]] bool confirm_write(HWND window, const std::string& description) {
  const std::wstring message = widen_utf8(description);
  const std::wstring title = L"Write to the certification database?";
  return MessageBoxW(window, message.c_str(), title.c_str(),
                     MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) == IDOK;
}

/// Commits the cell being edited. The draft is written through the parameterised
/// path, and every attempt is logged with the old and the new value so a change
/// can be traced afterwards.
void commit_cell_edit(App& app) {
  // A read-only key cell has nothing to write: closing it is the whole commit.
  if (app.grid_read_only) {
    cancel_cell_edit(app);
    set_status(app, false, "Read-only key cell closed.");
    return;
  }
  if (app.grid_row < 0 || app.grid_column < 0 || !app.database) {
    cancel_cell_edit(app);
    return;
  }
  const auto& columns = app.table.columns;
  const auto row = static_cast<std::size_t>(app.grid_row);
  const auto column = static_cast<std::size_t>(app.grid_column);
  if (row >= app.table.rows.size() || column >= columns.size()) {
    cancel_cell_edit(app);
    return;
  }

  // Every row in the grid came from the server, so a draft is always a write.
  const std::string loaded = app.table.rows[row][column];
  const std::string draft = narrow_utf8(app.grid_edit);
  // An emptied cell becomes SQL NULL rather than the four characters `NULL`.
  const std::string written = draft.empty() ? std::string("NULL") : draft;
  if (written == loaded) {
    cancel_cell_edit(app);
    set_status(app, false, "No change.");
    return;
  }

  const std::string description =
      "Set " + app.table.name + "." + columns[column] + "\n\nfrom: " + loaded +
      "\nto:   " + written + "\n\nThis writes to the live certification database.";
  if (!confirm_write(app.window, description)) {
    cancel_cell_edit(app);
    set_status(app, false, "Write cancelled.");
    return;
  }

  replace::editor::CellWriteRequest request;
  request.spec = replace::editor::table_spec(app.table.name);
  request.columns = columns;
  request.row = app.table.rows[row];
  request.column_index = column;
  request.loaded_value = loaded;
  request.new_value = written;
  request.key_values = row_key_values(app, app.grid_row);

  const replace::editor::CellWriteReport report =
      replace::editor::write_cell(*app.database, request);
  if (report.outcome != replace::editor::WriteOutcome::written) {
    set_status(app, true, report.message);
    // A rejected write keeps the draft so the operator can adjust it; only a
    // successful one closes the editor.
    return;
  }

  app.table.rows[row][column] = written;
  cancel_cell_edit(app);
  set_status(app, false, "Updated " + app.table.name + "." + columns[column] + ": '" +
                             loaded + "' -> '" + written + "'.");
}

/// Reads a decimal input. Returns -1 for anything that is not a plain
/// non-negative number, so an empty box cannot silently become zero.
[[nodiscard]] int parse_count(std::string_view text) {
  const std::string trimmed = trim_input(text);
  if (trimmed.empty() || trimmed.size() > 5) {
    return -1;
  }
  int value = 0;
  for (const char character : trimmed) {
    if (character < '0' || character > '9') {
      return -1;
    }
    value = value * 10 + (character - '0');
    if (value > 32767) {
      return -1;
    }
  }
  return value;
}

/// Closes the row form without writing. `cancel` says whether the operator asked
/// for it, so a reload can close the form without a misleading status line.
void close_row_form(App& app, bool cancel) {
  if (!app.row_form_open) {
    return;
  }
  app.row_form_open = false;
  app.row_form_insert = false;
  app.row_form_row = -1;
  app.row_form_values.clear();
  app.row_form_nulls.clear();
  app.row_form_field = -1;
  app.row_form_caret = 0;
  app.row_form_anchor = 0;
  app.row_form_scroll = 0.0F;
  app.row_form_error = -1;
  app.row_form_hot = -1;
  app.row_form_null_hot = -1;
  app.row_form_save_hot = false;
  app.row_form_cancel_hot = false;
  if (cancel) {
    set_status(app, false, "Row form closed. Nothing was written.");
  }
}

/// True when `column` is one of the table's key columns, which the form shows but
/// never writes: changing a primary key is a delete plus an insert.
[[nodiscard]] bool row_form_key_column(const App& app, std::size_t column) {
  if (column >= app.table.columns.size()) {
    return false;
  }
  const auto spec = replace::editor::table_spec(app.table.name);
  return std::find(spec.key_columns.begin(), spec.key_columns.end(),
                   app.table.columns[column]) != spec.key_columns.end();
}

/// True when this form shows `column` but cannot be typed into: it is a key of the
/// loaded table and the form is editing an existing row. An add must be able to name
/// the key, because most keys in this schema have no identity and no default.
[[nodiscard]] bool row_form_locked_column(const App& app, std::size_t column) {
  return replace::editor::row_form_locked_column(replace::editor::table_spec(app.table.name),
                                                 app.table.columns, column,
                                                 app.row_form_insert);
}

/// Index of the first column the form can edit, or 0 when every column is locked.
/// Opening the form on a locked box would put the caret in a field that refuses text.
[[nodiscard]] int row_form_first_editable(const App& app) {
  for (std::size_t column = 0; column < app.table.columns.size(); ++column) {
    if (!row_form_locked_column(app, column)) {
      return static_cast<int>(column);
    }
  }
  return 0;
}

/// Opens the form on a new row of the current table. Every field starts empty,
/// which the insert path reads as "leave this column to the database".
void open_row_form_insert(App& app) {
  if (!app.connected || app.table.columns.empty()) {
    set_status(app, true, "Choose a table before adding a row.");
    return;
  }
  close_row_form(app, false);
  app.row_form_open = true;
  app.row_form_insert = true;
  app.row_form_row = -1;
  app.row_form_values.assign(app.table.columns.size(), std::string{});
  app.row_form_nulls.assign(app.table.columns.size(), false);
  app.row_form_field = row_form_first_editable(app);
  app.row_form_caret = 0;
  app.row_form_anchor = 0;
  app.row_form_scroll = 0.0F;
  app.row_form_error = -1;
  cancel_cell_edit(app);
  app.db_field = -1;
  set_status(app, false,
             "New row: fill in the boxes you want, then press Insert row. A box left empty "
             "is not written, so identity and default values apply.");
}

/// Opens the form on a loaded row. The key columns are shown but not editable,
/// which is why the whole-row update never names one.
void open_row_form_edit(App& app, int row) {
  if (row < 0 || static_cast<std::size_t>(row) >= app.table.rows.size()) {
    set_status(app, true, "Select a row in the grid first.");
    return;
  }
  close_row_form(app, false);
  const auto& loaded = app.table.rows[static_cast<std::size_t>(row)];
  app.row_form_open = true;
  app.row_form_insert = false;
  app.row_form_row = row;
  app.row_form_values.assign(app.table.columns.size(), std::string{});
  app.row_form_nulls.assign(app.table.columns.size(), false);
  for (std::size_t column = 0; column < app.table.columns.size() && column < loaded.size();
       ++column) {
    // `NULL` becomes a tick rather than the four characters, so saving a row with a
    // NULL cell writes NULL back instead of the word.
    if (replace::editor::is_null_text(loaded[column])) {
      app.row_form_nulls[column] = true;
      continue;
    }
    app.row_form_values[column] = loaded[column];
  }
  app.row_form_field = row_form_first_editable(app);
  app.row_form_caret = 0;
  app.row_form_anchor = 0;
  app.row_form_scroll = 0.0F;
  app.row_form_error = -1;
  cancel_cell_edit(app);
  app.db_field = -1;
  set_status(app, false, "Editing row " + std::to_string(row + 1) + " of " +
                             app.table.name + ". The key columns are not changed here.");
}

/// Sends the open form: an INSERT with the filled boxes, or one UPDATE of every
/// non-key column that changed.
void save_row_form(App& app) {
  if (!app.row_form_open) {
    return;
  }
  if (!app.database) {
    set_status(app, true, "Not connected. Press Connect first.");
    return;
  }

  const auto spec = replace::editor::table_spec(app.table.name);
  const std::size_t columns = app.table.columns.size();

  if (app.row_form_insert) {
    replace::editor::InsertRequest request;
    request.spec = spec;
    for (std::size_t column = 0; column < columns; ++column) {
      const bool is_null = app.row_form_nulls[column];
      // An empty box that is not ticked means "leave this column out", which is
      // what lets an identity or a defaulted column be filled by the database.
      if (!is_null && app.row_form_values[column].empty()) {
        continue;
      }
      request.columns.push_back(app.table.columns[column]);
      request.values.push_back(app.row_form_values[column]);
      request.nulls.push_back(is_null);
    }
    if (request.columns.empty()) {
      set_status(app, true, "Fill in at least one box of the new row first.");
      return;
    }

    std::string description = "Add a row to " + app.table.name + "?\n";
    for (std::size_t column = 0; column < request.columns.size(); ++column) {
      description += "\n  " + request.columns[column] + " = " +
                     (request.nulls[column] ? std::string("NULL")
                                            : request.values[column]);
    }
    description +=
        "\n\nBoxes left empty are not included, so identity and default values apply."
        "\nThis writes to the live certification database.";
    if (!confirm_write(app.window, description)) {
      set_status(app, false, "Insert cancelled. The form is still open.");
      return;
    }

    const replace::editor::InsertReport report =
        replace::editor::insert_row(*app.database, request);
    if (!report.ok) {
      // The form stays open so the operator can fix what the server rejected.
      set_status(app, true, report.message);
      return;
    }
    close_row_form(app, false);
    const int selected = app.selected_table;
    load_table(app, selected);
    set_status(app, false, report.message + " " + app.table.name + " now has " +
                               std::to_string(app.table.rows.size()) + " row(s).");
    return;
  }

  const auto row = static_cast<std::size_t>(app.row_form_row);
  if (row >= app.table.rows.size()) {
    close_row_form(app, false);
    set_status(app, true, "That row is no longer loaded. Reload the table.");
    return;
  }
  const auto& loaded = app.table.rows[row];

  replace::editor::RowWriteRequest request;
  request.spec = spec;
  request.columns = app.table.columns;
  request.key_values = row_key_values(app, app.row_form_row);
  for (std::size_t column = 0; column < columns; ++column) {
    // The key is not written and an untouched box is not named, so the statement
    // only carries what the operator actually changed.
    if (row_form_key_column(app, column) || column >= loaded.size()) {
      continue;
    }
    const bool is_null = app.row_form_nulls[column];
    const std::string draft = is_null ? std::string("NULL") : app.row_form_values[column];
    if (draft == loaded[column]) {
      continue;
    }
    request.set_columns.push_back(app.table.columns[column]);
    request.loaded_values.push_back(loaded[column]);
    request.new_values.push_back(app.row_form_values[column]);
    request.nulls.push_back(is_null);
  }
  if (request.set_columns.empty()) {
    close_row_form(app, false);
    set_status(app, false, "No change.");
    return;
  }

  std::string description = "Update row " + std::to_string(app.row_form_row + 1) + " of " +
                            app.table.name + "?\n";
  for (std::size_t column = 0; column < request.set_columns.size(); ++column) {
    const std::size_t loaded_index =
        static_cast<std::size_t>(std::find(app.table.columns.begin(), app.table.columns.end(),
                                           request.set_columns[column]) -
                                 app.table.columns.begin());
    description += "\n  " + request.set_columns[column] + "\n    from: " +
                   loaded[loaded_index] + "\n    to:   " +
                   (request.nulls[column] ? std::string("NULL")
                                          : request.new_values[column]);
  }
  description += "\n\nThis writes to the live certification database.";
  if (!confirm_write(app.window, description)) {
    set_status(app, false, "Save cancelled. The form is still open.");
    return;
  }

  const replace::editor::CellWriteReport report =
      replace::editor::write_row(*app.database, request);
  if (report.outcome != replace::editor::WriteOutcome::written) {
    set_status(app, true, report.message);
    return;
  }

  const std::string table = app.table.name;
  // The grid is re-read so it shows what the server now holds, including any
  // trigger the update fired.
  close_row_form(app, false);
  const int selected = app.selected_table;
  load_table(app, selected);
  set_status(app, false, report.message + " " + table + " re-read.");
}

/// Removes the selected row after confirmation. The probe in `delete_row` refuses
/// a key that matches nothing or more than one row, so a stale grid cannot delete
/// a different row than the one on screen.
void delete_selected_row(App& app) {
  if (!app.database) {
    set_status(app, true, "Not connected. Press Connect first.");
    return;
  }
  const int row = app.grid_selected_row;
  if (row < 0 || static_cast<std::size_t>(row) >= app.table.rows.size()) {
    set_status(app, true, "Select a row in the grid first.");
    return;
  }

  replace::editor::DeleteRequest request;
  request.spec = replace::editor::table_spec(app.table.name);
  request.key_values = row_key_values(app, row);
  if (request.key_values.empty()) {
    set_status(app, true, "This table's key is not known, so a row cannot be deleted.");
    return;
  }

  std::string description = "Delete row " + std::to_string(row + 1) + " from " +
                            app.table.name + "?\n";
  for (std::size_t index = 0; index < request.key_values.size(); ++index) {
    description += "\n  " + request.spec.key_columns[index] + " = " +
                   request.key_values[index];
  }
  description += "\n\nThe row is removed at once. Other rows may point at it."
                 "\nThis writes to the live certification database.";
  if (!confirm_write(app.window, description)) {
    set_status(app, false, "Delete cancelled.");
    return;
  }

  const replace::editor::DeleteReport report =
      replace::editor::delete_row(*app.database, request);
  if (!report.ok) {
    set_status(app, true, report.message);
    return;
  }
  close_row_form(app, false);
  const int selected = app.selected_table;
  load_table(app, selected);
  set_status(app, false, report.message + " " + app.table.name + " now has " +
                             std::to_string(app.table.rows.size()) + " row(s).");
}

/// Runs one shard-maintenance procedure. The values are validated here and again
/// in `run_maintenance`, and the write is confirmed like any other.
void run_maintenance_action(App& app, replace::editor::MaintenanceAction action) {
  if (!app.database || !app.connected) {
    set_status(app, true, "Connect to the certification database first.");
    return;
  }

  replace::editor::MaintenanceRequest request;
  request.action = action;
  // The procedure call and the sentence the operator reads afterwards. Both name
  // the action, so the status bar says what changed instead of reporting a generic
  // "modifications applied" for three different buttons. The name comes from the
  // engine, so the confirmation, the success line, and the failure line cannot
  // disagree about which procedure ran.
  const std::string procedure = replace::editor::maintenance_action_name(action);
  std::string description;
  std::string outcome;
  switch (action) {
    case replace::editor::MaintenanceAction::agent_count: {
      const int count = parse_count(app.maint_agent_count);
      if (count < 1 || count > 8) {
        set_status(app, true, "Agent count must be a whole number between 1 and 8.");
        return;
      }
      request.agent_count = count;
      description = procedure + " @count = " + std::to_string(count);
      outcome = "Agent count set to " + std::to_string(count);
      break;
    }
    case replace::editor::MaintenanceAction::shard_max_user: {
      const int id = parse_count(app.maint_shard_id);
      const int max_user = parse_count(app.maint_max_user);
      if (id < 0) {
        set_status(app, true, "Enter the shard id as a whole number.");
        return;
      }
      if (max_user < 1) {
        set_status(app, true, "Enter the max users as a whole number.");
        return;
      }
      request.shard_id = id;
      request.max_user = max_user;
      description = procedure + " @nID = " + std::to_string(id) +
                    ", @nMaxUser = " + std::to_string(max_user);
      outcome = "Shard " + std::to_string(id) + " max users set to " +
                std::to_string(max_user);
      break;
    }
    case replace::editor::MaintenanceAction::shard_name: {
      const int id = parse_count(app.maint_shard_id);
      const std::string name = trim_input(app.maint_shard_name);
      if (id < 0) {
        set_status(app, true, "Enter the shard id as a whole number.");
        return;
      }
      if (name.empty()) {
        set_status(app, true, "Enter the new shard name.");
        return;
      }
      request.shard_id = id;
      request.shard_name = name;
      description = procedure + " @nID = " + std::to_string(id) + ", @szName = '" + name + "'";
      outcome = "Shard " + std::to_string(id) + " renamed to '" + name + "'";
      break;
    }
  }

  if (!confirm_write(app.window, description +
                                        "\n\nThis runs against " +
                                        trim_input(app.db_database) +
                                        ", the live certification database.")) {
    set_status(app, false, "Maintenance cancelled.");
    return;
  }

  const replace::editor::MaintenanceReport report =
      replace::editor::run_maintenance(*app.database, request);
  if (!report.ok) {
    // The action is named on both outcomes: a failure that only echoed the driver
    // error left the operator unsure which of the three buttons had run.
    set_status(app, true, outcome + " failed. " + report.message);
    return;
  }
  // The procedures change shard rows, so an open copy of one is re-read rather
  // than left showing the values from before the call.
  if (app.selected_table >= 0) {
    load_table(app, app.selected_table);
  }
  set_status(app, false, outcome + ". " + procedure + " ran.");
}

/// Opens the certification database from the database page's own inputs, so the
/// page can browse another server without editing and saving the file first.
void connect_database(App& app) {
  if (!database_inputs_complete(app)) {
    app.database_ready = false;
    app.database_note = "Enter the instance and the database first.";
    set_status(app, true, app.database_note);
    return;
  }

  app.database.reset();
  app.connected = false;
  auto database = std::make_unique<replace::common::db::OdbcConnection>();
  try {
    replace::editor::open_browse_connection(*database, database_connection_string(app),
                                             app.form.odbc_driver);
  } catch (const replace::common::db::OdbcError& error) {
    app.database_note = std::string("Connection failed: ") + error.what();
    set_status(app, true, app.database_note);
    return;
  } catch (const std::exception& error) {
    app.database_note = std::string("Connection failed: ") + error.what();
    set_status(app, true, app.database_note);
    return;
  }

  app.database_note = "Catalog " + trim_input(app.db_database) + ".";
  app.database = std::move(database);
  app.connected = true;
  app.database_ready = true;
  // The confirmation is exactly what the operator asked to see, and it is green
  // because `status_warning == false` is the success colour.
  set_status(app, false, "Connected to database successfully. " + app.database_note);
  app.selected_table = -1;
  app.table = TableView{};
}

/// Toggles the connection: the header button reads `Connect` while closed and
/// `Disconnect` while open, so one button cannot disagree with the state.
void toggle_database(App& app) {
  if (app.connected) {
    disconnect_database(app);
    return;
  }
  connect_database(app);
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

void draw_sidebar(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  app.solid->SetColor(rgb(palette(app).sidebar));
  target.FillRectangle(D2D1::RectF(0.0F, 0.0F, kSidebarWidth, size.height), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).border));
  target.FillRectangle(D2D1::RectF(kSidebarWidth - 1.0F, 0.0F, kSidebarWidth, size.height),
                       app.solid.Get());

  // Wordmark and version.
  app.solid->SetColor(rgb(palette(app).text));
  draw_text(target, L"GenZCert", app.fmt_title.Get(),
            D2D1::RectF(16.0F, 18.0F, kSidebarWidth - 16.0F, 44.0F), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).faint));
  draw_text(target, widen_utf8(app.options.version), app.fmt_status.Get(),
            D2D1::RectF(16.0F, 44.0F, kSidebarWidth - 16.0F, 58.0F), app.solid.Get());

  constexpr std::array<const wchar_t*, 2> kPages{L"Configuration", L"Database"};
  for (std::size_t index = 0; index < kPages.size(); ++index) {
    const D2D1_RECT_F box = nav_rect(index);
    const bool active = static_cast<std::size_t>(app.page) == index;
    const bool hot = app.hot_nav == static_cast<int>(index);
    if (active) {
      app.solid->SetColor(rgb(palette(app).accent_soft));
      target.FillRoundedRectangle(D2D1::RoundedRect(box, 6.0F, 6.0F), app.solid.Get());
    } else if (hot) {
      app.solid->SetColor(rgb(palette(app).border, 0.7F));
      target.FillRoundedRectangle(D2D1::RoundedRect(box, 6.0F, 6.0F), app.solid.Get());
    }
    if (active) {
      // A left rail marks the active page without a second colour.
      app.solid->SetColor(rgb(palette(app).accent));
      target.FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(box.left + 6.0F,
                                                                box.top + 9.0F,
                                                                box.left + 9.0F,
                                                                box.bottom - 9.0F),
                                                    1.5F, 1.5F),
                                  app.solid.Get());
    }
    app.solid->SetColor(active ? rgb(palette(app).accent) : rgb(palette(app).text));
    draw_text(target, kPages[index], app.fmt_nav.Get(),
              D2D1::RectF(box.left + 18.0F, box.top, box.right - 10.0F, box.bottom),
              app.solid.Get());
  }

  // Footer hint, kept short because the sidebar is narrow.
  app.solid->SetColor(rgb(palette(app).faint));
  draw_text(target, L"Ctrl+S saves \x00B7  Tab moves", app.fmt_subtitle.Get(),
            D2D1::RectF(16.0F, size.height - kStatusHeight - 46.0F, kSidebarWidth - 16.0F,
                        size.height - kStatusHeight - 20.0F),
            app.solid.Get());
}

void draw_button(App& app, ID2D1RenderTarget& target, const D2D1_RECT_F& box,
                 std::wstring_view label, bool primary, bool hot, bool enabled) {
  const std::uint32_t fill = !enabled ? palette(app).disabled_fill
                                      : primary ? (hot ? palette(app).accent_hover : palette(app).accent)
                                                : (hot ? palette(app).secondary_hover : palette(app).card);
  app.solid->SetColor(rgb(fill));
  target.FillRoundedRectangle(D2D1::RoundedRect(box, 6.0F, 6.0F), app.solid.Get());
  app.solid->SetColor(primary && enabled ? rgb(palette(app).accent)
                                         : rgb(enabled ? palette(app).border_strong : palette(app).border));
  target.DrawRoundedRectangle(D2D1::RoundedRect(box, 6.0F, 6.0F), app.solid.Get(), 1.0F);
  app.solid->SetColor(!enabled ? rgb(palette(app).faint)
                               : primary ? rgb(palette(app).on_accent) : rgb(palette(app).text));
  const std::wstring text(label);
  draw_text(target, text, app.fmt_button.Get(), box, app.solid.Get());
}

/// A drawn scroll bar: a faint track and a solid thumb. `horizontal` picks the
/// axis. Nothing is drawn when the content fits, so a short table does not show a
/// full-length bar that cannot move.
void draw_scrollbar(App& app, ID2D1RenderTarget& target, const D2D1_RECT_F& track,
                    float offset, float limit, bool horizontal) {
  if (limit <= 0.0F) {
    return;
  }
  const float radius = kScrollbarWidth / 2.0F;
  app.solid->SetColor(rgb(palette(app).border));
  target.FillRoundedRectangle(D2D1::RoundedRect(track, radius, radius), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).muted));
  const D2D1_RECT_F thumb = horizontal ? scrollbar_hthumb_rect(track, offset, limit)
                                       : scrollbar_thumb_rect(track, offset, limit);
  target.FillRoundedRectangle(D2D1::RoundedRect(thumb, radius, radius), app.solid.Get());
}

void draw_header(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  const D2D1_RECT_F content = content_rect(size);
  const bool database_page = app.page == Page::database;
  const HeaderButtons buttons = header_buttons(size, !database_page);
  // The title and subtitle stop where the button row begins, which is now the theme
  // switch at the row's left end, so a long configuration path is clipped by the
  // row instead of running under it.
  const float text_right = buttons.theme.left - 12.0F;

  app.solid->SetColor(rgb(palette(app).text));
  draw_text(target,
            database_page ? L"Certification database" : L"Configuration",
            app.fmt_title.Get(),
            D2D1::RectF(content.left + 26.0F, content.top + 26.0F, text_right,
                        content.top + 54.0F),
            app.solid.Get());

  const std::wstring subtitle =
      database_page
          ? widen_utf8(app.database_ready || app.connected
                           ? app.database_note
                           : std::string("Enter the instance and the database, then press "
                                         "Connect."))
          : widen_utf8(app.options.config_path.string());
  app.solid->SetColor(rgb(palette(app).muted));
  draw_text(target, subtitle, app.fmt_subtitle.Get(),
            D2D1::RectF(content.left + 26.0F, content.top + 54.0F, text_right,
                        content.top + 74.0F),
            app.solid.Get());

  // One button on both pages: it starts the server when nothing runs from this
  // folder, and restarts it when the server is up.
  draw_button(app, target, buttons.theme, app.dark_theme ? L"Light theme" : L"Dark theme",
              false, app.theme_hot, true);
  draw_button(app, target, buttons.server,
              app.server_running ? L"Restart GenZCert.exe" : L"Start GenZCert.exe", false,
              app.server_hot, true);

  if (database_page) {
    // One button, two states: `Connect` while closed, `Disconnect` while open.
    const bool enabled = app.connected || app.database_ready;
    draw_button(app, target, buttons.primary, app.connected ? L"Disconnect" : L"Connect",
                true, app.connect_hot, enabled);
    return;
  }

  draw_button(app, target, buttons.secondary, L"Reload", false, app.reload_hot,
              form_dirty(app));
  draw_button(app, target, buttons.primary, L"Save", true, app.save_hot, form_dirty(app));
}

/// Horizontal offset of `prefix_length` UTF-16 units of `text`, measured in the
/// field's font. Used for both the caret and the selection rectangle so the two
/// cannot disagree.
[[nodiscard]] float prefix_width(App& app, const std::wstring& text, std::size_t prefix_length,
                                 float origin) {
  if (prefix_length == 0 || text.empty() || app.dwrite == nullptr) {
    return origin;
  }
  const std::size_t length = std::min(prefix_length, text.size());
  ComPtr<IDWriteTextLayout> layout;
  DWRITE_TEXT_METRICS metrics{};
  if (FAILED(app.dwrite->CreateTextLayout(text.data(), static_cast<UINT32>(length),
                                          app.fmt_field.Get(), 8192.0F, kBoxHeight,
                                          layout.GetAddressOf())) ||
      FAILED(layout->GetMetrics(&metrics))) {
    return origin;
  }
  return origin + metrics.widthIncludingTrailingWhitespace;
}

/// Which SQL block a field belongs to. Only meaningful for the block's own fields.
[[nodiscard]] SqlTarget target_of(Field field) noexcept {
  return static_cast<int>(field) >= static_cast<int>(Field::billing_server) &&
                 static_cast<int>(field) <= static_cast<int>(Field::billing_options)
             ? SqlTarget::billing
             : SqlTarget::certification;
}

/// A Windows login carries no user or password, so those two boxes switch off
/// instead of inviting values that would be ignored.
[[nodiscard]] bool field_enabled(const App& app, Field field) {
  if (field == Field::certification_user || field == Field::certification_password ||
      field == Field::billing_user || field == Field::billing_password) {
    return app.form.auth_mode(target_of(field)) !=
           replace::common::db::SqlAuthMode::windows_login;
  }
  return true;
}

/// Fields the keyboard and the caret can reach: typed text that is switched on.
[[nodiscard]] bool field_focusable(const App& app, Field field) {
  return !is_auth_field(field) && field_enabled(app, field);
}

constexpr int kAuthChoiceCount = 3;

[[nodiscard]] const wchar_t* auth_choice_label(int index) {
  switch (index) {
    case 0:
      return L"Windows login";
    case 1:
      return L"SQL login (user + password)";
    default:
      return L"Remote SQL (IP, encrypted)";
  }
}

[[nodiscard]] D2D1_RECT_F auth_choice_rect(const D2D1_RECT_F& box, int index) {
  const float width = (box.right - box.left) / static_cast<float>(kAuthChoiceCount);
  return D2D1::RectF(box.left + width * static_cast<float>(index), box.top,
                     box.left + width * static_cast<float>(index + 1), box.bottom);
}

/// The login-type field: three connected buttons, the active one filled.
void draw_auth_field(App& app, ID2D1RenderTarget& target, Field field, const D2D1_RECT_F& box) {
  const int active = static_cast<int>(app.form.auth_mode(target_of(field)));
  for (int index = 0; index < kAuthChoiceCount; ++index) {
    const D2D1_RECT_F part = auth_choice_rect(box, index);
    const bool on = index == active;
    app.solid->SetColor(rgb(on ? palette(app).accent : palette(app).card));
    target.FillRoundedRectangle(D2D1::RoundedRect(part, 5.0F, 5.0F), app.solid.Get());
    app.solid->SetColor(rgb(on ? palette(app).accent : palette(app).border_strong));
    target.DrawRoundedRectangle(D2D1::RoundedRect(part, 5.0F, 5.0F), app.solid.Get(), 1.0F);
    app.solid->SetColor(rgb(on ? palette(app).on_accent : palette(app).text));
    draw_text(target, auth_choice_label(index), app.fmt_field.Get(),
              D2D1::RectF(part.left + 8.0F, part.top, part.right - 6.0F, part.bottom),
              app.solid.Get());
  }
}

void draw_field(App& app, ID2D1RenderTarget& target, Field field, const D2D1_RECT_F& box) {
  if (is_auth_field(field)) {
    draw_auth_field(app, target, field, box);
    return;
  }
  const bool enabled = field_enabled(app, field);
  if (!enabled) {
    app.solid->SetColor(rgb(palette(app).disabled_fill));
    target.FillRoundedRectangle(D2D1::RoundedRect(box, 5.0F, 5.0F), app.solid.Get());
    app.solid->SetColor(rgb(palette(app).border));
    target.DrawRoundedRectangle(D2D1::RoundedRect(box, 5.0F, 5.0F), app.solid.Get(), 1.0F);
    app.solid->SetColor(rgb(palette(app).faint));
    draw_text(target, L"not used for a Windows login", app.fmt_field.Get(),
              D2D1::RectF(box.left + 10.0F, box.top, box.right - 10.0F, box.bottom),
              app.solid.Get());
    return;
  }
  const bool focused = app.focused == field;
  const bool failed = app.error_field == field;
  const bool hot = app.hot_field == field;

  std::uint32_t border = palette(app).border_strong;
  std::uint32_t fill = palette(app).card;
  if (failed) {
    border = palette(app).danger;
  } else if (focused) {
    border = palette(app).accent;
  } else if (hot) {
    // A light accent lift on hover. The old darker grey border read as a
    // rendering glitch: the box changed shade the moment the pointer crossed it
    // and looked broken rather than interactive.
    border = palette(app).accent;
    fill = palette(app).accent_soft;
  }
  app.solid->SetColor(rgb(fill));
  target.FillRoundedRectangle(D2D1::RoundedRect(box, 5.0F, 5.0F), app.solid.Get());
  // A focused field gets a second inset ring, the usual focus affordance.
  if (focused) {
    app.solid->SetColor(rgb(palette(app).accent, 0.22F));
    target.DrawRoundedRectangle(D2D1::RoundedRect(
                                    D2D1::RectF(box.left - 2.0F, box.top - 2.0F,
                                                box.right + 2.0F, box.bottom + 2.0F),
                                    6.5F, 6.5F),
                                app.solid.Get(), 2.0F);
  }
  app.solid->SetColor(rgb(border));
  target.DrawRoundedRectangle(D2D1::RoundedRect(box, 5.0F, 5.0F), app.solid.Get(), 1.0F);

  const D2D1_RECT_F text_box =
      D2D1::RectF(box.left + 10.0F, box.top, box.right - 10.0F, box.bottom);
  const std::string& value = app.form.text(field);
  // A password shows one dot per character; the caret and the selection are
  // measured on the dots so they line up with what is on screen.
  std::wstring wide = widen_utf8(value);
  if (is_password_field(field)) {
    wide.assign(wide.size(), L'\x2022');
  }

  // Selected run: painted behind the text, which is what makes the field's
  // contents visibly selectable instead of looking like a static label.
  const Selection selection = focused ? selection_of(app) : Selection{};
  if (!selection.empty()) {
    const float begin = prefix_width(app, wide, selection.begin, text_box.left);
    const float end = prefix_width(app, wide, selection.end, text_box.left);
    // A selection that reaches past the last glyph still needs a visible sliver.
    const float right = std::min(std::max(end, begin + 1.0F), box.right - 2.0F);
    app.solid->SetColor(rgb(palette(app).accent, 0.28F));
    target.FillRectangle(D2D1::RectF(std::min(begin, box.right - 2.0F), box.top + 5.0F,
                                     right, box.bottom - 5.0F),
                         app.solid.Get());
  }

  if (value.empty()) {
    app.solid->SetColor(rgb(palette(app).faint));
    draw_text(target, field_hint(field), app.fmt_field.Get(), text_box, app.solid.Get());
  } else {
    app.solid->SetColor(rgb(palette(app).text));
    draw_text(target, wide, app.fmt_field.Get(), text_box, app.solid.Get());
  }

  if (focused && app.caret_on) {
    const std::size_t position = std::min(app.caret, wide.size());
    const float caret_x =
        std::min(prefix_width(app, wide, position, text_box.left), text_box.right - 1.0F);
    app.solid->SetColor(rgb(palette(app).accent));
    target.FillRectangle(D2D1::RectF(caret_x, box.top + 7.0F, caret_x + 1.0F,
                                     box.bottom - 7.0F),
                         app.solid.Get());
  }

  if (failed) {
    app.solid->SetColor(rgb(palette(app).danger));
    draw_text(target, L"required", app.fmt_subtitle.Get(),
              D2D1::RectF(box.right - 70.0F, box.top - kLabelHeight, box.right, box.top),
              app.solid.Get());
  }
}

void draw_form(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  const D2D1_RECT_F card = card_rect(size);
  app.solid->SetColor(rgb(palette(app).card));
  target.FillRoundedRectangle(D2D1::RoundedRect(card, 8.0F, 8.0F), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).border));
  target.DrawRoundedRectangle(D2D1::RoundedRect(card, 8.0F, 8.0F), app.solid.Get(), 1.0F);

  target.PushAxisAlignedClip(card, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  for (std::size_t index = 0; index < kFormRows.size(); ++index) {
    const RowBoxes boxes = row_boxes(app, size, index);
    if (boxes.left.bottom < card.top || boxes.label.top > card.bottom) {
      continue;
    }
    if (kFormRows[index].section) {
      app.solid->SetColor(rgb(palette(app).border));
      const float y = boxes.label.top - kSectionGap * 0.5F;
      target.FillRectangle(D2D1::RectF(boxes.label.left, y, boxes.label.right, y + 1.0F),
                           app.solid.Get());
    }
    app.solid->SetColor(rgb(palette(app).muted));
    draw_text(target, field_label(kFormRows[index].left), app.fmt_label.Get(), boxes.label,
              app.solid.Get());
    draw_field(app, target, kFormRows[index].left, boxes.left);
    if (kFormRows[index].right != Field::count) {
      draw_text(target, field_label(kFormRows[index].right), app.fmt_label.Get(),
                D2D1::RectF(boxes.right.left, boxes.label.top, boxes.right.right,
                            boxes.label.bottom),
                app.solid.Get());
      draw_field(app, target, kFormRows[index].right, boxes.right);
    }
  }

  // An empty form explains itself rather than looking broken.
  if (app.form.certification.server.empty() && app.form.billing.server.empty()) {
    app.solid->SetColor(rgb(palette(app).faint));
    draw_text(target, L"Fill in both SQL servers, then Save.",
              app.fmt_status.Get(),
              D2D1::RectF(card.left + kPadding, card.bottom - 30.0F, card.right - kPadding,
                          card.bottom - 12.0F),
              app.solid.Get());
  }
  target.PopAxisAlignedClip();
}

/// Column widths from the widest cell, capped so one long value cannot push every
/// other column off screen. Shared by drawing and by wheel scrolling.
[[nodiscard]] std::vector<float> grid_column_widths(const App& app) {
  const std::size_t columns = app.table.columns.size();
  std::vector<float> widths(columns, 90.0F);
  if (app.dwrite == nullptr) {
    return widths;
  }
  const auto measure = [&app](const std::wstring& text, IDWriteTextFormat* format) {
    ComPtr<IDWriteTextLayout> layout;
    DWRITE_TEXT_METRICS metrics{};
    if (text.empty() ||
        FAILED(app.dwrite->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()),
                                            format, 4096.0F, 40.0F, layout.GetAddressOf())) ||
        FAILED(layout->GetMetrics(&metrics))) {
      return 0.0F;
    }
    return metrics.width;
  };
  for (std::size_t column = 0; column < columns; ++column) {
    widths[column] = std::clamp(measure(widen_utf8(app.table.columns[column]),
                                        app.fmt_grid_head.Get()) +
                                    24.0F,
                                90.0F, 280.0F);
  }
  for (const std::vector<std::string>& row : app.table.rows) {
    for (std::size_t column = 0; column < columns && column < row.size(); ++column) {
      widths[column] = std::clamp(std::max(widths[column],
                                           measure(widen_utf8(row[column]),
                                                   app.fmt_grid.Get()) +
                                               24.0F),
                                  90.0F, 280.0F);
    }
  }
  return widths;
}

/// Screen rectangle of one grid cell, computed the same way the row loop paints
/// it, so a press, a drag, and the painted highlight all agree. `area` is the
/// grid's own rectangle, which the caller already has.
[[nodiscard]] D2D1_RECT_F grid_cell_rect(const App& app, const D2D1_RECT_F& area, int row,
                                         int column) {
  const std::vector<float> widths = grid_column_widths(app);
  const auto index = static_cast<std::size_t>(column);
  if (column < 0 || index >= widths.size()) {
    return {};
  }
  float x = area.left + 8.0F - app.grid_scroll;
  for (std::size_t previous = 0; previous < index; ++previous) {
    x += widths[previous];
  }
  const float y =
      area.top + kGridHeaderHeight - app.grid_vscroll + static_cast<float>(row) * kGridRowHeight;
  return D2D1::RectF(x, y, x + widths[index], y + kGridRowHeight);
}

/// Label of a database-page input.
[[nodiscard]] const wchar_t* db_field_label(int index) {
  switch (static_cast<DbField>(index)) {
    case DbField::instance:
      return L"Instance";
    case DbField::database:
      return L"Database";
    case DbField::user:
      return L"User (blank = Windows account)";
    case DbField::password:
      return L"Password";
    case DbField::agent_count:
      return L"Agent count (1-8)";
    case DbField::shard_id:
      return L"Shard id for both shard actions";
    case DbField::max_user:
      return L"Shard max users (1-32767)";
    case DbField::shard_name:
      return L"Shard name (up to 32 characters)";
    case DbField::count:
      break;
  }
  return L"";
}

[[nodiscard]] const std::string& db_field_text(const App& app, int index) {
  switch (static_cast<DbField>(index)) {
    case DbField::instance:
      return app.db_instance;
    case DbField::database:
      return app.db_database;
    case DbField::user:
      return app.db_user;
    case DbField::password:
      return app.db_password;
    case DbField::agent_count:
      return app.maint_agent_count;
    case DbField::shard_id:
      return app.maint_shard_id;
    case DbField::max_user:
      return app.maint_max_user;
    case DbField::shard_name:
      return app.maint_shard_name;
    case DbField::count:
      break;
  }
  return app.db_instance;
}

void set_db_field_text(App& app, int index, std::string_view value) {
  switch (static_cast<DbField>(index)) {
    case DbField::instance:
      app.db_instance.assign(value);
      break;
    case DbField::database:
      app.db_database.assign(value);
      break;
    case DbField::user:
      app.db_user.assign(value);
      break;
    case DbField::password:
      app.db_password.assign(value);
      break;
    case DbField::agent_count:
      app.maint_agent_count.assign(value);
      break;
    case DbField::shard_id:
      app.maint_shard_id.assign(value);
      break;
    case DbField::max_user:
      app.maint_max_user.assign(value);
      break;
    case DbField::shard_name:
      app.maint_shard_name.assign(value);
      break;
    case DbField::count:
      return;
  }
  app.database_ready = database_inputs_complete(app);
}

/// Which connection input is under the pointer, or -1.
[[nodiscard]] int db_field_at(D2D1_SIZE_F size, D2D1_POINT_2F cursor) {
  for (int index = 0; index < kDbFieldCount; ++index) {
    if (inside(cursor, db_field_rect(size, index))) {
      return index;
    }
  }
  return -1;
}

/// Paints one connection input. The password is dotted: the page is a live
/// connection form, and a shoulder-surfer should not read the credential that the
/// file already stores encrypted.
void draw_db_field(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size, int index) {
  const D2D1_RECT_F box = db_field_rect(size, index);
  const D2D1_RECT_F label = db_label_rect(size, index);
  const bool focused = app.page == Page::database && app.db_field == index;
  const bool hot = focused || app.hot_db_field == index;

  app.solid->SetColor(rgb(palette(app).muted));
  draw_text(target, db_field_label(index), app.fmt_label.Get(), label, app.solid.Get());

  app.solid->SetColor(rgb(hot && !focused ? palette(app).accent_soft : palette(app).card));
  target.FillRoundedRectangle(D2D1::RoundedRect(box, 5.0F, 5.0F), app.solid.Get());
  app.solid->SetColor(rgb(focused || hot ? palette(app).accent : palette(app).border_strong));
  target.DrawRoundedRectangle(D2D1::RoundedRect(box, 5.0F, 5.0F), app.solid.Get(), 1.0F);

  const D2D1_RECT_F text_box =
      D2D1::RectF(box.left + 10.0F, box.top, box.right - 10.0F, box.bottom);
  std::wstring text = widen_utf8(db_field_text(app, index));
  const bool secret = static_cast<DbField>(index) == DbField::password;
  if (secret) {
    text.assign(text.size(), L'\u2022');
  }

  // Selected run, painted behind the text. Masked characters keep their width, so
  // the highlight lines up with the dots the password field draws.
  const Selection selection = focused ? db_selection_of(app) : Selection{};
  if (!selection.empty()) {
    const float begin = prefix_width(app, text, selection.begin, text_box.left);
    const float end = prefix_width(app, text, selection.end, text_box.left);
    const float right = std::min(std::max(end, begin + 1.0F), box.right - 2.0F);
    app.solid->SetColor(rgb(palette(app).accent, 0.28F));
    target.FillRectangle(D2D1::RectF(std::min(begin, box.right - 2.0F), box.top + 5.0F,
                                     right, box.bottom - 5.0F),
                         app.solid.Get());
  }

  if (text.empty()) {
    app.solid->SetColor(rgb(palette(app).faint));
    draw_text(target, db_field_label(index), app.fmt_field.Get(), text_box, app.solid.Get());
  } else {
    app.solid->SetColor(rgb(palette(app).text));
    draw_text(target, text, app.fmt_field.Get(), text_box, app.solid.Get());
  }

  if (focused && app.caret_on) {
    const std::size_t position = std::min(app.db_caret, text.size());
    const float caret_x =
        std::min(prefix_width(app, text, position, text_box.left), text_box.right - 1.0F);
    app.solid->SetColor(rgb(palette(app).accent));
    target.FillRectangle(
        D2D1::RectF(caret_x, box.top + 7.0F, caret_x + 1.0F, box.bottom - 7.0F),
        app.solid.Get());
  }
}

/// Draws the row form: every column of the row as one box, a NULL tick per box, and
/// the save and cancel buttons. The form replaces the browser while it is open.
void draw_row_form(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  const D2D1_RECT_F card = row_form_rect(size);
  app.solid->SetColor(rgb(palette(app).card));
  target.FillRoundedRectangle(D2D1::RoundedRect(card, 8.0F, 8.0F), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).border));
  target.DrawRoundedRectangle(D2D1::RoundedRect(card, 8.0F, 8.0F), app.solid.Get(), 1.0F);

  app.solid->SetColor(rgb(palette(app).text));
  const std::wstring title =
      widen_utf8((app.row_form_insert ? "Add a row to " : "Edit row of ") + app.table.name);
  draw_text(target, title, app.fmt_title.Get(),
            D2D1::RectF(card.left + 14.0F, card.top + 12.0F, card.right - 14.0F,
                        card.top + 34.0F),
            app.solid.Get());
  app.solid->SetColor(rgb(palette(app).muted));
  draw_text(target,
            app.row_form_insert
                ? L"Fill the key. Other empty boxes are left out of the INSERT, so identity "
                  L"and default values apply."
                : app.table.columns.empty()
                      ? L""
                      : L"The key columns are shown but not changed here.",
            app.fmt_subtitle.Get(),
            D2D1::RectF(card.left + 14.0F, card.top + 34.0F, card.right - 14.0F,
                        card.top + 50.0F),
            app.solid.Get());

  const D2D1_RECT_F view = row_form_view_rect(size);
  target.PushAxisAlignedClip(view, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  for (std::size_t index = 0; index < app.row_form_values.size(); ++index) {
    const int field = static_cast<int>(index);
    const D2D1_RECT_F box = row_form_box_rect(app, size, field);
    if (box.bottom < view.top || box.top > view.bottom) {
      continue;
    }
    const bool key = row_form_key_column(app, index);
    const bool locked = row_form_locked_column(app, index);
    const bool focused = app.row_form_field == field && !locked;
    const bool hot = app.row_form_hot == field && !locked;
    const bool failed = app.row_form_error == field;

    app.solid->SetColor(rgb(palette(app).muted));
    draw_text(target, widen_utf8(app.table.columns[index]), app.fmt_label.Get(),
              D2D1::RectF(box.left, box.top - kLabelHeight - 3.0F,
                          box.right - kRowFormNullWidth, box.top - 3.0F),
              app.solid.Get());
    if (key) {
      app.solid->SetColor(rgb(palette(app).faint));
      draw_text(target, L"key", app.fmt_label.Get(),
                D2D1::RectF(box.right - kRowFormNullWidth, box.top - kLabelHeight - 3.0F,
                            box.right, box.top - 3.0F),
                app.solid.Get());
    }

    app.solid->SetColor(rgb(locked ? palette(app).grid_header
                                   : hot ? palette(app).accent_soft : palette(app).card));
    target.FillRoundedRectangle(D2D1::RoundedRect(box, 5.0F, 5.0F), app.solid.Get());
    app.solid->SetColor(rgb(failed ? palette(app).danger
                                   : focused || hot ? palette(app).accent
                                                    : palette(app).border_strong));
    target.DrawRoundedRectangle(D2D1::RoundedRect(box, 5.0F, 5.0F), app.solid.Get(), 1.0F);

    const bool is_null = app.row_form_nulls[index];
    const D2D1_RECT_F text_box =
        D2D1::RectF(box.left + 8.0F, box.top, box.right - kRowFormNullWidth - 2.0F, box.bottom);
    if (is_null) {
      app.solid->SetColor(rgb(palette(app).faint));
      draw_text(target, L"NULL", app.fmt_field.Get(), text_box, app.solid.Get());
    } else if (app.row_form_values[index].empty()) {
      app.solid->SetColor(rgb(palette(app).faint));
      draw_text(target, key ? L"Required." : L"Empty.", app.fmt_subtitle.Get(), text_box,
                app.solid.Get());
    } else {
      app.solid->SetColor(rgb(palette(app).text));
      draw_text(target, widen_utf8(app.row_form_values[index]), app.fmt_field.Get(), text_box,
                app.solid.Get());
    }

    // Caret and selection, so the form edits like every other text box in the
    // window rather than being a set of labels.
    if (focused) {
      const std::wstring wide = widen_utf8(app.row_form_values[index]);
      const std::size_t low = std::min(app.row_form_caret, app.row_form_anchor);
      const std::size_t high = std::max(app.row_form_caret, app.row_form_anchor);
      if (low != high) {
        const float begin = prefix_width(app, wide, low, text_box.left);
        const float end = prefix_width(app, wide, high, text_box.left);
        app.solid->SetColor(rgb(palette(app).accent, 0.28F));
        target.FillRectangle(
            D2D1::RectF(begin, box.top + 5.0F, std::min(std::max(end, begin + 1.0F), box.right - 2.0F),
                        box.bottom - 5.0F),
            app.solid.Get());
      }
      if (app.caret_on) {
        const float caret_x =
            std::min(prefix_width(app, wide, std::min(app.row_form_caret, wide.size()),
                                  text_box.left),
                     text_box.right - 1.0F);
        app.solid->SetColor(rgb(palette(app).accent));
        target.FillRectangle(
            D2D1::RectF(caret_x, box.top + 6.0F, caret_x + 1.0F, box.bottom - 6.0F),
            app.solid.Get());
      }
    }

    // The NULL tick. Drawn as a small box and a tick mark, because the window has
    // no child controls to host a real checkbox.
    const D2D1_RECT_F tick = row_form_null_rect(app, size, field);
    const bool tick_hot = app.row_form_null_hot == field;
    const float tick_box = 13.0F;
    const D2D1_RECT_F square =
        D2D1::RectF(tick.left, box.top + (kBoxHeight - tick_box) / 2.0F,
                    tick.left + tick_box, box.top + (kBoxHeight + tick_box) / 2.0F);
    app.solid->SetColor(rgb(tick_hot ? palette(app).accent_soft : palette(app).card));
    target.FillRectangle(square, app.solid.Get());
    app.solid->SetColor(rgb(is_null ? palette(app).accent : palette(app).border_strong));
    target.DrawRectangle(square, app.solid.Get(), 1.0F);
    if (is_null) {
      app.solid->SetColor(rgb(palette(app).accent));
      target.DrawLine(D2D1::Point2F(square.left + 3.0F, square.top + 7.0F),
                      D2D1::Point2F(square.left + 6.0F, square.bottom - 4.0F),
                      app.solid.Get(), 1.6F);
      target.DrawLine(D2D1::Point2F(square.left + 6.0F, square.bottom - 4.0F),
                      D2D1::Point2F(square.right - 3.0F, square.top + 4.0F),
                      app.solid.Get(), 1.6F);
    }
    app.solid->SetColor(rgb(palette(app).muted));
    draw_text(target, L"NULL", app.fmt_subtitle.Get(),
              D2D1::RectF(square.right + 4.0F, box.top, tick.right, box.bottom),
              app.solid.Get());
  }
  target.PopAxisAlignedClip();

  draw_scrollbar(app, target, row_form_scrollbar_rect(size), app.row_form_scroll,
                 row_form_scroll_limit(app, size), false);
  draw_button(app, target, row_form_cancel_rect(size), L"Cancel", false, app.row_form_cancel_hot,
              true);
  draw_button(app, target, row_form_save_rect(size),
              app.row_form_insert ? L"Insert row" : L"Save row", true, app.row_form_save_hot,
              true);
}

void draw_database(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  // The connection inputs at the top, the database browser in the middle, and the
  // shard-maintenance sub-section at the bottom. The two input blocks look alike,
  // so the divider and its caption keep a connection setting from being mistaken
  // for a maintenance one.
  for (int index = 0; index <= static_cast<int>(DbField::password); ++index) {
    draw_db_field(app, target, size, index);
  }
  const D2D1_RECT_F content = content_rect(size);
  const float divider = maintenance_divider_top(size);
  app.solid->SetColor(rgb(palette(app).border));
  target.FillRectangle(
      D2D1::RectF(content.left + 26.0F, divider, content.right - 26.0F, divider + 1.0F),
      app.solid.Get());
  app.solid->SetColor(rgb(palette(app).muted));
  draw_text(target, L"SHARD MAINTENANCE \x2014 stored procedures", app.fmt_grid_head.Get(),
            D2D1::RectF(content.left + 26.0F, divider + 5.0F, content.right - 26.0F,
                        divider + 23.0F),
            app.solid.Get());
  for (int index = static_cast<int>(DbField::agent_count); index < kDbFieldCount; ++index) {
    draw_db_field(app, target, size, index);
  }

  // One button per procedure. They are inert until a connection is open, which is
  // why the disabled fill is drawn rather than the buttons being hidden: the
  // operator can see what the page will offer.
  for (int index = 0; index < kMaintenanceButtonCount; ++index) {
    draw_button(app, target, maintenance_button_rect(size, index),
                maintenance_button_label(index), false, app.maint_hot == index, app.connected);
  }

  // The row form is the page's task while it is open, so it replaces the browser
  // entirely: nothing behind it takes a click, and the fields get the full width.
  if (app.row_form_open) {
    draw_row_form(app, target, size);
    return;
  }

  // The note under the title already says why the button is inert, so the block
  // does not draw a second hint over the table list.
  const D2D1_RECT_F list = table_list_rect(size);
  app.solid->SetColor(rgb(palette(app).card));
  target.FillRoundedRectangle(D2D1::RoundedRect(list, 8.0F, 8.0F), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).border));
  target.DrawRoundedRectangle(D2D1::RoundedRect(list, 8.0F, 8.0F), app.solid.Get(), 1.0F);

  app.solid->SetColor(rgb(palette(app).muted));
  draw_text(target, L"TABLES", app.fmt_grid_head.Get(),
            D2D1::RectF(list.left + 14.0F, list.top + 12.0F, list.right - 14.0F,
                        list.top + 30.0F),
            app.solid.Get());
  // `Add row` opens the form on a blank row; `Edit row` and `Delete row` act on the
  // row the operator last clicked. They replace the old header button that turned
  // itself into `Insert row`, because the form now owns the whole insert.
  for (int index = 0; index < kRowActionCount; ++index) {
    draw_button(app, target, row_action_rect(size, index), row_action_label(index), false,
                app.row_action_hot == index, row_action_enabled(app, index));
  }

  const std::vector<std::string> tables = replace::editor::certification_tables();
  const D2D1_RECT_F rows_view = table_rows_view_rect(size);
  target.PushAxisAlignedClip(rows_view, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  for (std::size_t index = 0; index < tables.size(); ++index) {
    const D2D1_RECT_F row = table_row_rect(app, size, index);
    if (row.bottom < rows_view.top || row.top > rows_view.bottom) {
      continue;
    }
    const bool active = app.selected_table == static_cast<int>(index);
    // The list is inert until a connection is open: clicking a table then would
    // only produce a "not connected" message.
    const bool enabled = app.connected;
    const bool hot = enabled && app.hot_table == static_cast<int>(index);
    if (active && enabled) {
      app.solid->SetColor(rgb(palette(app).accent_soft));
      target.FillRoundedRectangle(D2D1::RoundedRect(row, 5.0F, 5.0F), app.solid.Get());
    } else if (hot) {
      app.solid->SetColor(rgb(palette(app).background));
      target.FillRoundedRectangle(D2D1::RoundedRect(row, 5.0F, 5.0F), app.solid.Get());
    }
    app.solid->SetColor(!enabled ? rgb(palette(app).faint)
                                 : active ? rgb(palette(app).accent) : rgb(palette(app).text));
    draw_text(target, widen_utf8(tables[index]), app.fmt_nav.Get(),
              D2D1::RectF(row.left + 10.0F, row.top, row.right - 8.0F, row.bottom),
              app.solid.Get());
  }
  target.PopAxisAlignedClip();

  // The list's own scroll bar sits in the band reserved to the right of the rows.
  // Drawn after the clip so the thumb is never clipped away with them.
  draw_scrollbar(app, target, table_scrollbar_rect(size), app.table_vscroll,
                 table_scroll_limit(size, tables.size()), false);

  const D2D1_RECT_F area = grid_area(size);
  app.solid->SetColor(rgb(palette(app).card));
  target.FillRoundedRectangle(D2D1::RoundedRect(area, 8.0F, 8.0F), app.solid.Get());
  app.solid->SetColor(rgb(palette(app).border));
  target.DrawRoundedRectangle(D2D1::RoundedRect(area, 8.0F, 8.0F), app.solid.Get(), 1.0F);

  if (app.table.columns.empty()) {
    app.solid->SetColor(rgb(palette(app).faint));
    draw_text(target,
              app.database ? L"Choose a table on the left."
                           : L"Press Connect, then choose a table.",
              app.fmt_status.Get(),
              D2D1::RectF(area.left + 16.0F, (area.top + area.bottom) / 2.0F - 10.0F,
                          area.right - 16.0F, (area.top + area.bottom) / 2.0F + 10.0F),
              app.solid.Get());
    return;
  }

  // Column widths from the widest cell, capped so one long string cannot push
  // every other column off screen.
  const std::size_t columns = app.table.columns.size();
  const std::vector<float> widths = grid_column_widths(app);

  target.PushAxisAlignedClip(area, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

  // Header band, then striped rows.
  app.solid->SetColor(rgb(palette(app).grid_header));
  target.FillRectangle(D2D1::RectF(area.left, area.top, area.right,
                                   area.top + kGridHeaderHeight),
                       app.solid.Get());

  float x = area.left + 8.0F - app.grid_scroll;
  for (std::size_t column = 0; column < columns; ++column) {
    app.solid->SetColor(rgb(palette(app).muted));
    draw_text(target, widen_utf8(app.table.columns[column]), app.fmt_grid_head.Get(),
              D2D1::RectF(x + 8.0F, area.top, x + widths[column] - 6.0F,
                          area.top + kGridHeaderHeight),
              app.solid.Get());
    x += widths[column];
  }

  // Rows are offset by the vertical scroll, so a row is reachable by scrolling to
  // it rather than only by having it near the top of the table. The band below the
  // header is clipped separately: a row only half scrolled out still paints its
  // whole rectangle, and the outer clip stops at the card's top edge, so without
  // this it covered the header and the rows under it.
  const D2D1_RECT_F rows = grid_rows_rect(app, size);
  target.PushAxisAlignedClip(rows, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  float y = rows.top - app.grid_vscroll;
  for (std::size_t index = 0; index < app.table.rows.size(); ++index) {
    if (y + kGridRowHeight < rows.top) {
      y += kGridRowHeight;
      continue;
    }
    if (y > rows.bottom) {
      break;
    }
    const bool editing_row = app.grid_row == static_cast<int>(index);
    const bool selected_row = app.grid_selected_row == static_cast<int>(index);
    if (editing_row) {
      app.solid->SetColor(rgb(palette(app).accent_soft));
      target.FillRectangle(D2D1::RectF(area.left, y, area.right, y + kGridRowHeight),
                           app.solid.Get());
    } else if (selected_row) {
      // The row `Edit row` and `Delete row` act on. Painted on any band, so a
      // striped row still shows the selection clearly.
      app.solid->SetColor(rgb(palette(app).accent, 0.14F));
      target.FillRectangle(D2D1::RectF(area.left, y, area.right, y + kGridRowHeight),
                           app.solid.Get());
    } else if (index % 2 == 1) {
      app.solid->SetColor(rgb(palette(app).background, 0.6F));
      target.FillRectangle(D2D1::RectF(area.left, y, area.right, y + kGridRowHeight),
                           app.solid.Get());
    }
    for (std::size_t column = 0; column < columns && column < app.table.rows[index].size();
         ++column) {
      const D2D1_RECT_F raw =
          grid_cell_rect(app, area, static_cast<int>(index), static_cast<int>(column));
      const D2D1_RECT_F cell =
          D2D1::RectF(raw.left + 4.0F, raw.top, raw.right - 2.0F, raw.bottom);
      if (editing_row && app.grid_column == static_cast<int>(column)) {
        // An editable cell shows the draft over a white box, so the operator sees
        // exactly what will be written. A read-only key cell keeps the header
        // colour behind a muted border, so it reads as selectable, not writable.
        app.solid->SetColor(
            rgb(app.grid_read_only ? palette(app).grid_header : palette(app).card));
        target.FillRectangle(cell, app.solid.Get());
        app.solid->SetColor(
            rgb(app.grid_read_only ? palette(app).muted : palette(app).accent));
        target.DrawRectangle(cell, app.solid.Get(), 1.0F);
        // Selected run of the draft, drawn before the text so the glyphs stay on
        // top of the highlight, exactly as the form and connection fields do it.
        const Selection selection = grid_selection_of(app);
        if (!selection.empty()) {
          const float begin =
              prefix_width(app, app.grid_edit, selection.begin, cell.left + 4.0F);
          const float end = prefix_width(app, app.grid_edit, selection.end, cell.left + 4.0F);
          const float right = std::min(std::max(end, begin + 1.0F), cell.right - 2.0F);
          app.solid->SetColor(rgb(palette(app).accent, 0.28F));
          target.FillRectangle(
              D2D1::RectF(std::min(begin, cell.right - 2.0F), cell.top + 3.0F, right,
                          cell.bottom - 3.0F),
              app.solid.Get());
        }
        app.solid->SetColor(rgb(palette(app).text));
        draw_text(target, app.grid_edit, app.fmt_grid.Get(),
                  D2D1::RectF(cell.left + 4.0F, cell.top, cell.right - 2.0F, cell.bottom),
                  app.solid.Get());
        if (app.caret_on) {
          const std::size_t position = std::min(app.grid_caret, app.grid_edit.size());
          const float caret_x =
              std::min(prefix_width(app, app.grid_edit, position, cell.left + 4.0F),
                       cell.right - 2.0F);
          target.FillRectangle(
              D2D1::RectF(caret_x, cell.top + 3.0F, caret_x + 1.0F, cell.bottom - 3.0F),
              app.solid.Get());
        }
      } else {
        const std::string& value = app.table.rows[index][column];
        app.solid->SetColor(value == "NULL" ? rgb(palette(app).faint) : rgb(palette(app).text));
        draw_text(target, widen_utf8(value), app.fmt_grid.Get(),
                  D2D1::RectF(cell.left + 4.0F, cell.top, cell.right, cell.bottom),
                  app.solid.Get());
      }
    }
    y += kGridRowHeight;
  }

  target.PopAxisAlignedClip();
  target.PopAxisAlignedClip();

  // The grid's scroll bars replace the old "scroll for more" hint: the thumbs show
  // both that there is more and how much of the table is on screen.
  draw_scrollbar(app, target, grid_scrollbar_rect(app, size), app.grid_vscroll,
                 grid_vscroll_limit(app, size), false);
  draw_scrollbar(app, target, grid_hscrollbar_rect(size), app.grid_scroll,
                 grid_hscroll_limit(app, size), true);
}

void draw_status(App& app, ID2D1RenderTarget& target, D2D1_SIZE_F size) {
  const D2D1_RECT_F bar = status_rect(size);
  app.solid->SetColor(rgb(palette(app).card));
  target.FillRectangle(bar, app.solid.Get());
  app.solid->SetColor(rgb(palette(app).border));
  target.FillRectangle(D2D1::RectF(bar.left, bar.top, bar.right, bar.top + 1.0F),
                       app.solid.Get());

  app.solid->SetColor(app.status_warning ? rgb(palette(app).danger) : rgb(palette(app).muted));
  draw_text(target, widen_utf8(app.status), app.fmt_status.Get(),
            D2D1::RectF(bar.left + 16.0F, bar.top, bar.right - 220.0F, bar.bottom),
            app.solid.Get());

  if (app.page == Page::configuration) {
    app.solid->SetColor(rgb(form_dirty(app) ? palette(app).accent : palette(app).faint));
    draw_text(target, form_dirty(app) ? L"Unsaved changes" : L"Saved",
              app.fmt_status.Get(),
              D2D1::RectF(bar.right - 200.0F, bar.top, bar.right - 16.0F, bar.bottom),
              app.solid.Get());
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

  draw_sidebar(app, target, size);
  draw_header(app, target, size);
  if (app.page == Page::configuration) {
    draw_form(app, target, size);
  } else {
    draw_database(app, target, size);
  }
  draw_status(app, target, size);

  if (target.EndDraw(nullptr, nullptr) == D2DERR_RECREATE_TARGET) {
    discard_device_resources(app);
  }
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

/// Clamps the caret and the anchor to the field's current text length.
void clamp_caret(App& app) {
  if (app.focused == Field::count) {
    return;
  }
  const std::size_t length = widen_utf8(app.form.text(app.focused)).size();
  app.caret = std::min(app.caret, length);
  app.selection_anchor = std::min(app.selection_anchor, length);
}

/// Selection as a half-open range, always ordered low to high.
[[nodiscard]] Selection selection_of(const App& app) {
  const std::size_t low = std::min(app.caret, app.selection_anchor);
  const std::size_t high = std::max(app.caret, app.selection_anchor);
  return Selection{low, high};
}

/// The same range for a connection input on the database page. Those inputs keep
/// their own caret and anchor, so they cannot borrow `selection_of`.
[[nodiscard]] Selection db_selection_of(const App& app) {
  const std::size_t low = std::min(app.db_caret, app.db_anchor);
  const std::size_t high = std::max(app.db_caret, app.db_anchor);
  return Selection{low, high};
}

/// Clamps both connection-input ends to the field's current length.
void clamp_db_caret(App& app) {
  if (app.db_field < 0) {
    return;
  }
  const std::size_t length = widen_utf8(db_field_text(app, app.db_field)).size();
  app.db_caret = std::min(app.db_caret, length);
  app.db_anchor = std::min(app.db_anchor, length);
}

/// Puts the connection input's caret at `position` and collapses the selection.
void place_db_caret(App& app, std::size_t position) {
  app.db_caret = position;
  app.db_anchor = position;
  clamp_db_caret(app);
}

void select_all_db(App& app) {
  if (app.db_field < 0) {
    return;
  }
  app.db_anchor = 0;
  app.db_caret = widen_utf8(db_field_text(app, app.db_field)).size();
}

/// Replaces the connection input's selection with `insert`, so typing and pasting
/// overwrite what is selected instead of appending.
void replace_db_selection(App& app, const std::wstring& insert) {
  if (app.db_field < 0) {
    return;
  }
  std::wstring text = widen_utf8(db_field_text(app, app.db_field));
  const Selection selection = db_selection_of(app);
  const std::size_t begin = std::min(selection.begin, text.size());
  const std::size_t end = std::min(selection.end, text.size());
  text.replace(begin, end - begin, insert);
  set_db_field_text(app, app.db_field, narrow_utf8(text));
  place_db_caret(app, std::min(begin + insert.size(), text.size()));
}

/// The connection input's selected text, for Ctrl+C.
[[nodiscard]] std::wstring db_selected_text(const App& app) {
  if (app.db_field < 0) {
    return {};
  }
  const std::wstring text = widen_utf8(db_field_text(app, app.db_field));
  const Selection selection = db_selection_of(app);
  if (selection.empty() || selection.begin >= text.size()) {
    return {};
  }
  const std::size_t end = std::min(selection.end, text.size());
  return text.substr(selection.begin, end - selection.begin);
}

/// Selection of the cell draft being edited, mirroring `selection_of`. The grid
/// keeps its own caret and anchor because a cell edit is not a form field.
[[nodiscard]] Selection grid_selection_of(const App& app) {
  const std::size_t low = std::min(app.grid_caret, app.grid_anchor);
  const std::size_t high = std::max(app.grid_caret, app.grid_anchor);
  return Selection{low, high};
}

/// Selection of the open row form's field, mirroring `selection_of`.
[[nodiscard]] Selection row_form_selection_of(const App& app) {
  const std::size_t low = std::min(app.row_form_caret, app.row_form_anchor);
  const std::size_t high = std::max(app.row_form_caret, app.row_form_anchor);
  return Selection{low, high};
}

/// Puts the cell draft's caret at `position` and collapses its selection.
void place_grid_caret(App& app, std::size_t position) {
  app.grid_caret = std::min(position, app.grid_edit.size());
  app.grid_anchor = app.grid_caret;
}

void select_all_grid(App& app) {
  app.grid_anchor = 0;
  app.grid_caret = app.grid_edit.size();
}

/// Replaces the cell draft's selection with `insert`, so Ctrl+V overwrites the
/// selected run instead of appending to the value.
void replace_grid_selection(App& app, const std::wstring& insert) {
  const Selection selection = grid_selection_of(app);
  const std::size_t begin = std::min(selection.begin, app.grid_edit.size());
  const std::size_t end = std::min(selection.end, app.grid_edit.size());
  app.grid_edit.replace(begin, end - begin, insert);
  place_grid_caret(app, begin + insert.size());
}

/// The cell draft's selected text, for Ctrl+C.
[[nodiscard]] std::wstring grid_selected_text(const App& app) {
  const Selection selection = grid_selection_of(app);
  if (selection.empty() || selection.begin >= app.grid_edit.size()) {
    return {};
  }
  const std::size_t end = std::min(selection.end, app.grid_edit.size());
  return app.grid_edit.substr(selection.begin, end - selection.begin);
}

/// The row form's selected text, for Ctrl+C. The caret and anchor are in UTF-16
/// units, so the value is widened before it is sliced.
[[nodiscard]] std::wstring row_form_selected_text(const App& app) {
  if (app.row_form_field < 0 ||
      static_cast<std::size_t>(app.row_form_field) >= app.row_form_values.size()) {
    return {};
  }
  const std::wstring text =
      widen_utf8(app.row_form_values[static_cast<std::size_t>(app.row_form_field)]);
  const Selection selection = row_form_selection_of(app);
  if (selection.empty() || selection.begin >= text.size()) {
    return {};
  }
  const std::size_t end = std::min(selection.end, text.size());
  return text.substr(selection.begin, end - selection.begin);
}

/// Puts the row form's caret at `position` and collapses the selection there.
void place_row_form_caret(App& app, std::size_t position) {
  std::size_t length = 0;
  if (app.row_form_field >= 0 &&
      static_cast<std::size_t>(app.row_form_field) < app.row_form_values.size()) {
    length = widen_utf8(app.row_form_values[static_cast<std::size_t>(app.row_form_field)]).size();
  }
  app.row_form_caret = std::min(position, length);
  app.row_form_anchor = app.row_form_caret;
}

/// Replaces the row form's selection with `insert`, so typing and pasting
/// overwrite what is selected instead of appending to it.
void replace_row_form_selection(App& app, const std::wstring& insert) {
  if (app.row_form_field < 0 ||
      static_cast<std::size_t>(app.row_form_field) >= app.row_form_values.size()) {
    return;
  }
  const auto field = static_cast<std::size_t>(app.row_form_field);
  std::wstring text = widen_utf8(app.row_form_values[field]);
  const Selection selection = row_form_selection_of(app);
  const std::size_t begin = std::min(selection.begin, text.size());
  const std::size_t end = std::min(selection.end, text.size());
  text.replace(begin, end - begin, insert);
  app.row_form_values[field] = narrow_utf8(text);
  place_row_form_caret(app, begin + insert.size());
}

/// Puts the caret at `position` and collapses the selection there.
void place_caret(App& app, std::size_t position) {
  app.caret = position;
  app.selection_anchor = position;
  clamp_caret(app);
}

void select_all(App& app) {
  if (app.focused == Field::count) {
    return;
  }
  app.selection_anchor = 0;
  app.caret = widen_utf8(app.form.text(app.focused)).size();
}

/// Replaces the selection with `insert`, which is what typing and pasting do.
void replace_selection(App& app, const std::wstring& insert) {
  if (app.focused == Field::count) {
    return;
  }
  std::wstring text = widen_utf8(app.form.text(app.focused));
  const Selection selection = selection_of(app);
  const std::size_t begin = std::min(selection.begin, text.size());
  const std::size_t end = std::min(selection.end, text.size());
  text.replace(begin, end - begin, insert);
  app.form.set_text(app.focused, narrow_utf8(text));
  mark_edited(app);
  place_caret(app, std::min(begin + insert.size(), text.size()));
}

/// The selected text, for Ctrl+C.
[[nodiscard]] std::wstring selected_text(const App& app) {
  if (app.focused == Field::count) {
    return {};
  }
  const std::wstring text = widen_utf8(app.form.text(app.focused));
  const Selection selection = selection_of(app);
  if (selection.empty() || selection.begin >= text.size()) {
    return {};
  }
  const std::size_t end = std::min(selection.end, text.size());
  return text.substr(selection.begin, end - selection.begin);
}

/// Copies `text` to the clipboard. Returns false when the clipboard is busy, which
/// is a normal transient state and not worth an error dialog.
[[nodiscard]] bool copy_to_clipboard(HWND window, const std::wstring& text) {
  if (text.empty() || OpenClipboard(window) == FALSE) {
    return false;
  }
  EmptyClipboard();
  const std::size_t bytes = (text.size() + 1) * sizeof(wchar_t);
  HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
  if (memory == nullptr) {
    CloseClipboard();
    return false;
  }
  void* destination = GlobalLock(memory);
  if (destination == nullptr) {
    GlobalFree(memory);
    CloseClipboard();
    return false;
  }
  std::memcpy(destination, text.c_str(), bytes);
  GlobalUnlock(memory);
  if (SetClipboardData(CF_UNICODETEXT, memory) == nullptr) {
    GlobalFree(memory);
    CloseClipboard();
    return false;
  }
  // The clipboard owns the block now.
  CloseClipboard();
  return true;
}

/// Clipboard text, or empty when there is none or it is not text.
[[nodiscard]] std::wstring paste_from_clipboard(HWND window) {
  if (OpenClipboard(window) == FALSE) {
    return {};
  }
  std::wstring text;
  HANDLE data = GetClipboardData(CF_UNICODETEXT);
  if (data != nullptr) {
    const auto* source = static_cast<const wchar_t*>(GlobalLock(data));
    if (source != nullptr) {
      text.assign(source);
      GlobalUnlock(data);
    }
  }
  CloseClipboard();
  // A pasted value must not smuggle a newline into a single-line field.
  text.erase(std::remove_if(text.begin(), text.end(),
                            [](wchar_t character) {
                              return character == L'\r' || character == L'\n' ||
                                     character == L'\t';
                            }),
             text.end());
  return text;
}

void focus_field(App& app, Field field) {
  app.focused = field;
  if (field == Field::count) {
    return;
  }
  // A click that focuses a field places the caret at the end; a click that merely
  // moves between fields keeps the previous offset clamped to the new text.
  place_caret(app, widen_utf8(app.form.text(field)).size());
  // Keep the focused row inside the card, so Tab cannot hide the caret.
  const D2D1_SIZE_F size = client_size(app);
  const D2D1_RECT_F card = card_rect(size);
  for (std::size_t row = 0; row < kFormRows.size(); ++row) {
    if (kFormRows[row].left != field && kFormRows[row].right != field) {
      continue;
    }
    const RowBoxes boxes = row_boxes(app, size, row);
    if (boxes.left.top < card.top + kPadding) {
      app.scroll = std::max(0.0F, row_offset(row) - kPadding);
    } else if (boxes.left.bottom > card.bottom - kPadding) {
      app.scroll = row_offset(row) + kLabelHeight + 6.0F + kBoxHeight + kPadding -
                   (card.bottom - card.top);
    }
    break;
  }
}

/// Handles one typed character. Control characters arrive as WM_CHAR too, so the
/// printable range is filtered here rather than in the message handler.
void type_character(App& app, wchar_t character) {
  if (app.focused == Field::count) {
    return;
  }
  if (character < 0x20 || character == 0x7F) {
    return;
  }
  replace_selection(app, std::wstring(1, character));
}

void backspace(App& app) {
  if (app.focused == Field::count) {
    return;
  }
  if (!selection_of(app).empty()) {
    replace_selection(app, {});
    return;
  }
  std::wstring text = widen_utf8(app.form.text(app.focused));
  const std::size_t position = std::min(app.caret, text.size());
  if (position == 0) {
    return;
  }
  text.erase(position - 1, 1);
  app.form.set_text(app.focused, narrow_utf8(text));
  mark_edited(app);
  place_caret(app, position - 1);
}

void delete_forward(App& app) {
  if (app.focused == Field::count) {
    return;
  }
  if (!selection_of(app).empty()) {
    replace_selection(app, {});
    return;
  }
  std::wstring text = widen_utf8(app.form.text(app.focused));
  const std::size_t position = std::min(app.caret, text.size());
  if (position >= text.size()) {
    return;
  }
  text.erase(position, 1);
  app.form.set_text(app.focused, narrow_utf8(text));
  mark_edited(app);
  clamp_caret(app);
}

/// Moves focus between fields the way Tab does, wrapping at the ends.
void move_focus(App& app, bool backwards) {
  int next = app.focused == Field::count ? -1 : static_cast<int>(app.focused);
  // Skip the login-type buttons and any switched-off box; at most one lap, so a
  // form with nothing focusable cannot spin.
  for (int step = 0; step < kFieldCount; ++step) {
    next = backwards ? (next <= 0 ? kFieldCount - 1 : next - 1)
                     : (next + 1 >= kFieldCount ? 0 : next + 1);
    if (field_focusable(app, static_cast<Field>(next))) {
      focus_field(app, static_cast<Field>(next));
      return;
    }
  }
}

[[nodiscard]] bool field_at(const App& app, D2D1_SIZE_F size, D2D1_POINT_2F cursor,
                            Field& field) {
  for (std::size_t row = 0; row < kFormRows.size(); ++row) {
    const RowBoxes boxes = row_boxes(app, size, row);
    if (inside(cursor, boxes.left)) {
      field = kFormRows[row].left;
      return true;
    }
    if (kFormRows[row].right != Field::count && inside(cursor, boxes.right)) {
      field = kFormRows[row].right;
      return true;
    }
  }
  return false;
}

/// Caret position for a click at `x`, approximated by the measured prefix width.
/// Shared by the form fields, the database page's connection inputs, and the grid
/// cells, which inset their text and choose their format differently.
[[nodiscard]] std::size_t caret_for_text(App& app, const std::wstring& text,
                                         IDWriteTextFormat* format, float inset,
                                         const D2D1_RECT_F& box, float x) {
  if (text.empty() || app.dwrite == nullptr) {
    return 0;
  }
  for (std::size_t length = 1; length <= text.size(); ++length) {
    ComPtr<IDWriteTextLayout> layout;
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(app.dwrite->CreateTextLayout(text.data(), static_cast<UINT32>(length),
                                            format, 4096.0F, kBoxHeight,
                                            layout.GetAddressOf())) ||
        FAILED(layout->GetMetrics(&metrics))) {
      return text.size();
    }
    if (box.left + inset + metrics.widthIncludingTrailingWhitespace > x) {
      return length - 1;
    }
  }
  return text.size();
}

/// Caret position for a click in a form field.
[[nodiscard]] std::size_t caret_for_click(App& app, Field field, const D2D1_RECT_F& box,
                                          float x) {
  return caret_for_text(app, widen_utf8(app.form.text(field)), app.fmt_field.Get(), 10.0F,
                        box, x);
}

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------

[[nodiscard]] App* app_of(HWND window) {
  return reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
}

/// Window chrome that matches the active palette, so the caption never disagrees
/// with the content. Attribute 20 (dark mode) only exists on Windows 10 1903+; 19 is
/// the 1809 fallback. Both failures are ignored because the caption colors below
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

/// Switches the palette and repaints. Nothing in this window caches a colour — the
/// solid brush is reset to `palette(app).text` on every frame that recreates it, and
/// every drawing function reads the palette itself — so the title bar is the only
/// state outside the draw pass that has to follow.
void toggle_theme(App& app) {
  app.dark_theme = !app.dark_theme;
  apply_title_bar_theme(app.window, app.dark_theme);
  InvalidateRect(app.window, nullptr, FALSE);
}

/// Runs the header buttons and sidebar for one click. Returns true when the click
/// was consumed here.
[[nodiscard]] bool chrome_click(App& app, D2D1_POINT_2F cursor, D2D1_SIZE_F size) {
  for (std::size_t index = 0; index < 2; ++index) {
    if (inside(cursor, nav_rect(index))) {
      app.page = static_cast<Page>(index);
      app.focused = Field::count;
      InvalidateRect(app.window, nullptr, FALSE);
      return true;
    }
  }

  // The theme switch and the server button live in the header on both pages, so
  // they are tested before either page's own controls.
  const HeaderButtons header = header_buttons(size, app.page != Page::database);
  if (inside(cursor, header.theme)) {
    toggle_theme(app);
    return true;
  }
  if (inside(cursor, header.server)) {
    toggle_server(app);
    InvalidateRect(app.window, nullptr, FALSE);
    return true;
  }

  if (app.page == Page::database) {
    if (inside(cursor, header.primary)) {
      // One button for both directions, so it cannot disagree with the state.
      toggle_database(app);
      InvalidateRect(app.window, nullptr, FALSE);
      return true;
    }
    // The row form is modal over everything below the connection inputs, so it is
    // tested before the maintenance buttons, the scroll bars, the table list and
    // the grid: none of those are visible while it is open, and none may take a
    // click that was meant for a form box.
    if (app.row_form_open) {
      if (inside(cursor, row_form_save_rect(size))) {
        save_row_form(app);
        InvalidateRect(app.window, nullptr, FALSE);
        return true;
      }
      if (inside(cursor, row_form_cancel_rect(size))) {
        close_row_form(app, true);
        InvalidateRect(app.window, nullptr, FALSE);
        return true;
      }
      if (inside(cursor, row_form_scrollbar_rect(size))) {
        app.row_form_drag = true;
        app.row_form_scroll = scrollbar_offset_for_pointer(
            row_form_scrollbar_rect(size), cursor.y, row_form_scroll_limit(app, size));
        SetCapture(app.window);
        InvalidateRect(app.window, nullptr, FALSE);
        return true;
      }
      const int field = row_form_field_at(app, size, cursor);
      if (field >= 0) {
        // A NULL box takes the press before the field does, so a click that lands
        // on the tick clears the value instead of placing a caret in it.
        if (inside(cursor, row_form_null_rect(app, size, field))) {
          app.row_form_nulls[static_cast<std::size_t>(field)] =
              !app.row_form_nulls[static_cast<std::size_t>(field)];
          InvalidateRect(app.window, nullptr, FALSE);
          return true;
        }
        if (row_form_locked_column(app, static_cast<std::size_t>(field))) {
          set_status(app, false, "A key column is not changed here: delete the row and add "
                                 "a new one instead.");
          app.row_form_field = -1;
          InvalidateRect(app.window, nullptr, FALSE);
          return true;
        }
        app.row_form_field = field;
        app.row_form_caret =
            caret_for_text(app, widen_utf8(app.row_form_values[static_cast<std::size_t>(field)]),
                           app.fmt_field.Get(), 8.0F, row_form_box_rect(app, size, field),
                           cursor.x);
        app.row_form_anchor = app.row_form_caret;
        app.selecting = true;
        SetCapture(app.window);
        InvalidateRect(app.window, nullptr, FALSE);
        return true;
      }
      return true;
    }
    // A press that does not land on one of the connection inputs takes focus away
    // from them, so their caret is disarmed here rather than only in the
    // not-yet-connected branch below. Otherwise a stale `db_field` stayed set while
    // a grid cell or a maintenance button was the control on screen.
    if (db_field_at(size, cursor) < 0) {
      app.db_field = -1;
    }
    // The maintenance buttons are part of the block above the table list, so they
    // are tested before the list and the grid.
    for (int index = 0; index < kMaintenanceButtonCount; ++index) {
      if (inside(cursor, maintenance_button_rect(size, index))) {
        run_maintenance_action(app, kMaintenanceButtons[index]);
        InvalidateRect(app.window, nullptr, FALSE);
        return true;
      }
    }
    // The connection inputs own the top of the page. A press places the caret
    // where it landed and arms a drag, so the text can be selected with the mouse
    // the same way a form field on the other page can.
    const int db_index = db_field_at(size, cursor);
    if (db_index >= 0) {
      app.db_field = db_index;
      place_db_caret(app, caret_for_text(app, widen_utf8(db_field_text(app, db_index)),
                                         app.fmt_field.Get(), 10.0F,
                                         db_field_rect(size, db_index), cursor.x));
      app.selecting = true;
      SetCapture(app.window);
      return true;
    }
    if (!app.connected) {
      // Nothing below the connection block is clickable until the database is
      // open, so a table cannot be chosen before the inputs are complete.
      if (db_field_at(size, cursor) < 0) {
        app.db_field = -1;
      }
      return false;
    }
    const std::vector<std::string> tables = replace::editor::certification_tables();
    // The two scroll bars come before the list and the grid: their tracks overlap
    // the last few pixels of each band, and a drag has to start on the bar.
    if (inside(cursor, table_scrollbar_rect(size))) {
      const D2D1_RECT_F track = table_scrollbar_rect(size);
      app.table_drag = true;
      app.table_vscroll = scrollbar_offset_for_pointer(
          track, cursor.y, table_scroll_limit(size, tables.size()));
      SetCapture(app.window);
      InvalidateRect(app.window, nullptr, FALSE);
      return true;
    }
    if (inside(cursor, grid_scrollbar_rect(app, size))) {
      const D2D1_RECT_F track = grid_scrollbar_rect(app, size);
      app.grid_drag = true;
      app.grid_vscroll =
          scrollbar_offset_for_pointer(track, cursor.y, grid_vscroll_limit(app, size));
      SetCapture(app.window);
      InvalidateRect(app.window, nullptr, FALSE);
      return true;
    }
    if (grid_hscroll_limit(app, size) > 0.0F && inside(cursor, grid_hscrollbar_rect(size))) {
      const D2D1_RECT_F track = grid_hscrollbar_rect(size);
      app.grid_hdrag = true;
      app.grid_scroll =
          scrollbar_offset_for_pointer_x(track, cursor.x, grid_hscroll_limit(app, size));
      SetCapture(app.window);
      InvalidateRect(app.window, nullptr, FALSE);
      return true;
    }
    // While the row form is open it owns the browser: nothing behind it takes a
    // click, so a stray press cannot load a table under the box being typed in.
    // The three row buttons sit in the band under the table list, so they are
    // tested before the list rows: their rectangles overlap the list's bottom.
    for (int index = 0; index < kRowActionCount; ++index) {
      if (!inside(cursor, row_action_rect(size, index))) {
        continue;
      }
      if (!row_action_enabled(app, index)) {
        set_status(app, true, index == 0 ? "Choose a table with a known key first."
                                         : "Select a row in the grid first.");
        InvalidateRect(app.window, nullptr, FALSE);
        return true;
      }
      switch (index) {
        case 0:
          open_row_form_insert(app);
          break;
        case 1:
          open_row_form_edit(app, app.grid_selected_row);
          break;
        default:
          delete_selected_row(app);
          break;
      }
      InvalidateRect(app.window, nullptr, FALSE);
      return true;
    }
    for (std::size_t index = 0; index < tables.size(); ++index) {
      // A row scrolled out of the band is not clickable, so the hit test is
      // bounded by the same rectangle the drawing is clipped to.
      if (inside(cursor, table_rows_view_rect(size)) &&
          inside(cursor, table_row_rect(app, size, index))) {
        load_table(app, static_cast<int>(index));
        InvalidateRect(app.window, nullptr, FALSE);
        return true;
      }
    }
    // A click in the grid starts editing that cell. A click elsewhere in the row
    // area commits what is already open, which is what a click-away should do.
    int row = -1;
    int column = -1;
    if (cell_at(app, size, cursor, row, column)) {
      // The pressed row is what `Edit row` and `Delete row` act on, so it is
      // recorded even when the cell itself is a read-only key.
      app.grid_selected_row = row;
      if (app.grid_row >= 0 && (app.grid_row != row || app.grid_column != column)) {
        commit_cell_edit(app);
      }
      if (app.grid_row < 0) {
        begin_cell_edit(app, row, column);
      }
      // Every cell behaves like a text box: the press puts the caret where it
      // landed and arms a drag, so the value can be selected with the pointer
      // whether or not the cell is writable.
      if (app.grid_row >= 0 && app.grid_column >= 0) {
        place_grid_caret(app, caret_for_text(app, app.grid_edit, app.fmt_grid.Get(), 4.0F,
                                            grid_cell_rect(app, grid_area(size), app.grid_row,
                                                           app.grid_column),
                                            cursor.x));
        app.selecting = true;
        SetCapture(app.window);
      }
      InvalidateRect(app.window, nullptr, FALSE);
      return true;
    }
    if (app.grid_row >= 0) {
      commit_cell_edit(app);
      InvalidateRect(app.window, nullptr, FALSE);
      return true;
    }
    return false;
  }

  if (inside(cursor, header.primary)) {
    save_config(app);
    InvalidateRect(app.window, nullptr, FALSE);
    return true;
  }
  if (inside(cursor, header.secondary)) {
    reload_config(app);
    InvalidateRect(app.window, nullptr, FALSE);
    return true;
  }
  return false;
}

/// One press of the primary button. `WM_LBUTTONDOWN` and the second press of a
/// double click outside a connection input both run through this, so asking the
/// window class for `CS_DBLCLKS` cannot change any control's press behaviour.
void handle_press(App& app, HWND window, D2D1_POINT_2F cursor) {
  if (GetFocus() != window) {
    SetFocus(window);
  }
  const D2D1_SIZE_F size = client_size(app);
  if (!chrome_click(app, cursor, size)) {
    Field field = Field::count;
    if (app.page == Page::configuration && field_at(app, size, cursor, field) &&
        is_auth_field(field)) {
      // The login-type buttons: pick the mode under the pointer.
      for (std::size_t row = 0; row < kFormRows.size(); ++row) {
        if (kFormRows[row].left != field) {
          continue;
        }
        for (int index = 0; index < kAuthChoiceCount; ++index) {
          if (inside(cursor, auth_choice_rect(row_boxes(app, size, row).left, index))) {
            const std::string mode = auth_text(static_cast<replace::common::db::SqlAuthMode>(index));
            if (app.form.text(field) != mode) {
              app.form.set_text(field, mode);
              app.error_field = Field::count;
              if (!field_enabled(app, app.focused)) {
                app.focused = Field::count;
              }
            }
          }
        }
      }
      app.selecting = false;
    } else if (app.page == Page::configuration && field_at(app, size, cursor, field) &&
               !field_enabled(app, field)) {
      app.focused = Field::count;
    } else if (app.page == Page::configuration && field_at(app, size, cursor, field)) {
      const bool same_field = app.focused == field;
      if (!same_field) {
        focus_field(app, field);
      }
      // The press sets the caret; a drag from here extends it. Pressing in the
      // field that already has focus behaves the same way, which matches a
      // native edit control closely enough for a configuration form.
      for (std::size_t row = 0; row < kFormRows.size(); ++row) {
        const RowBoxes boxes = row_boxes(app, size, row);
        if (kFormRows[row].left == field && inside(cursor, boxes.left)) {
          place_caret(app, caret_for_click(app, field, boxes.left, cursor.x));
        } else if (kFormRows[row].right == field && inside(cursor, boxes.right)) {
          place_caret(app, caret_for_click(app, field, boxes.right, cursor.x));
        }
      }
      // A press starts a potential drag selection.
      app.selecting = true;
      SetCapture(window);
    } else if (app.page == Page::configuration) {
      app.focused = Field::count;
    }
  }
  InvalidateRect(window, nullptr, FALSE);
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
      SetTimer(window, kCaretTimer, 530, nullptr);
      SetTimer(window, kServerTimer, 1000, nullptr);
      app->server_running = server_running_now();
      apply_title_bar_theme(window, app->dark_theme);
      return 0;
    }
    case WM_DESTROY:
      KillTimer(window, kCaretTimer);
      KillTimer(window, kServerTimer);
      PostQuitMessage(0);
      return 0;
    case WM_SIZE:
      if (app != nullptr && app->target) {
        app->target->Resize(D2D1::SizeU(std::max<UINT32>(1, LOWORD(lparam)),
                                        std::max<UINT32>(1, HIWORD(lparam))));
      }
      // A narrower window hides more columns, so the clamp keeps the grid from
      // scrolled past the new limit and leaving an empty strip on the right.
      if (app != nullptr) {
        const D2D1_SIZE_F size = client_size(*app);
        app->grid_scroll = std::min(app->grid_scroll, grid_hscroll_limit(*app, size));
        app->grid_vscroll = std::min(app->grid_vscroll, grid_vscroll_limit(*app, size));
      }
      InvalidateRect(window, nullptr, FALSE);
      return 0;
    case WM_GETMINMAXINFO: {
      auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
      // Written in 96 DPI logical units and scaled, so the minimum never clips a
      // panel on a high-DPI monitor.
      const UINT dpi = (app != nullptr && app->dpi != 0) ? app->dpi : 96;
      const float scale = static_cast<float>(dpi) / 96.0F;
      info->ptMinTrackSize.x = static_cast<LONG>(900.0F * scale);
      info->ptMinTrackSize.y = static_cast<LONG>(620.0F * scale);
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_DPICHANGED:
      if (app != nullptr) {
        app->dpi = HIWORD(wparam);
        const auto* suggested = reinterpret_cast<const RECT*>(lparam);
        SetWindowPos(window, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left, suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        discard_device_resources(*app);
        InvalidateRect(window, nullptr, FALSE);
      }
      return 0;
    case WM_TIMER:
      if (app != nullptr && wparam == kCaretTimer) {
        app->caret_on = !app->caret_on;
        if (app->focused != Field::count || app->db_field >= 0 || app->grid_row >= 0 ||
            app->row_form_open) {
          InvalidateRect(window, nullptr, FALSE);
        }
      }
      if (app != nullptr && wparam == kServerTimer) {
        // The button is labelled from this flag, so only a change repaints. A
        // server the operator closed from its own window therefore flips the
        // button back to `Start` within a second.
        const bool running = server_running_now();
        if (running != app->server_running) {
          app->server_running = running;
          InvalidateRect(window, nullptr, FALSE);
        }
      }
      return 0;
    case WM_PAINT: {
      PAINTSTRUCT paint_struct{};
      BeginPaint(window, &paint_struct);
      if (app != nullptr) {
        paint(*app);
      }
      EndPaint(window, &paint_struct);
      return 0;
    }
    case WM_CHAR:
      if (app != nullptr) {
        // Ctrl+key arrives as a control character; routing it here would insert
        // garbage, so those are handled in WM_KEYDOWN instead.
        if (wparam < 0x20 && wparam != L'\t' && wparam != L'\b') {
          return 0;
        }
        // The row form takes text before the grid does: it is modal, so a cell
        // draft cannot be open underneath it.
        if (app->row_form_open) {
          if (app->row_form_field < 0 ||
              static_cast<std::size_t>(app->row_form_field) >= app->row_form_values.size()) {
            return 0;
          }
          const auto field = static_cast<std::size_t>(app->row_form_field);
          // A locked box takes no text: it is shown so it can be read and copied,
          // and writing it would move the row out from under everything that
          // points at it.
          if (row_form_locked_column(*app, field)) {
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          }
          std::wstring wide = widen_utf8(app->row_form_values[field]);
          if (wparam == L'\b') {
            const std::size_t low = std::min(app->row_form_caret, app->row_form_anchor);
            const std::size_t high = std::max(app->row_form_caret, app->row_form_anchor);
            if (low != high) {
              wide.erase(low, std::min(high, wide.size()) - low);
              place_row_form_caret(*app, low);
            } else if (app->row_form_caret > 0 && app->row_form_caret <= wide.size()) {
              wide.erase(app->row_form_caret - 1, 1);
              place_row_form_caret(*app, app->row_form_caret - 1);
            }
          } else if (wparam >= 0x20 && wparam != 0x7F) {
            const std::size_t low = std::min(app->row_form_caret, app->row_form_anchor);
            const std::size_t high = std::max(app->row_form_caret, app->row_form_anchor);
            wide.replace(low, std::min(high, wide.size()) - low,
                         std::wstring(1, static_cast<wchar_t>(wparam)));
            app->row_form_values[field] = narrow_utf8(wide);
            place_row_form_caret(*app, low + 1);
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          }
          app->row_form_values[field] = narrow_utf8(wide);
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }
        if (app->grid_row >= 0) {
          // A cell draft is a single-line value: Enter commits, Escape abandons.
          if (wparam == L'\r') {
            commit_cell_edit(*app);
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          }
          // A read-only key cell takes no text: only the Enter and Escape above
          // apply, so nothing can turn its value into a draft to be written.
          if (app->grid_read_only) {
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          }
          if (wparam == L'\b') {
            if (!grid_selection_of(*app).empty()) {
              replace_grid_selection(*app, {});
            } else if (app->grid_caret > 0 && app->grid_caret <= app->grid_edit.size()) {
              app->grid_edit.erase(app->grid_caret - 1, 1);
              place_grid_caret(*app, app->grid_caret - 1);
            }
          } else if (wparam >= 0x20 && wparam != 0x7F) {
            // A selection is replaced, so typing over a selected run behaves like a
            // native edit control.
            replace_grid_selection(*app, std::wstring(1, static_cast<wchar_t>(wparam)));
          }
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }
        if (app->page == Page::database && app->db_field >= 0) {
          // The connection block is a small set of single-line inputs: typing
          // inserts at the caret, and backspace deletes the character before it.
          // A selection is replaced, which is what makes Ctrl+A then paste behave
          // like a native edit control.
          if (wparam == L'\b') {
            const Selection selection = db_selection_of(*app);
            if (!selection.empty()) {
              replace_db_selection(*app, {});
            } else if (app->db_caret > 0) {
              std::wstring wide = widen_utf8(db_field_text(*app, app->db_field));
              wide.erase(app->db_caret - 1, 1);
              set_db_field_text(*app, app->db_field, narrow_utf8(wide));
              place_db_caret(*app, app->db_caret - 1);
            }
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          }
          if (wparam >= 0x20 && wparam != 0x7F) {
            replace_db_selection(*app, std::wstring(1, static_cast<wchar_t>(wparam)));
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          }
          return 0;
        }
        if (wparam == L'\t') {
          move_focus(*app, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
        } else if (wparam == L'\b') {
          backspace(*app);
        } else {
          type_character(*app, static_cast<wchar_t>(wparam));
        }
        InvalidateRect(window, nullptr, FALSE);
      }
      return 0;
    case WM_KEYDOWN:
      if (app != nullptr) {
        if ((GetKeyState(VK_CONTROL) & 0x8000) != 0 && wparam == 'S') {
          save_config(*app);
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }
        const bool control = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        // Clipboard shortcuts are handled here rather than in WM_CHAR: Windows sends
        // 0x01/0x03/0x16 for Ctrl+A/C/V, so a `wparam == 'A'` test in WM_CHAR never
        // matched and none of the three ever ran.
        if (control && (wparam == 'A' || wparam == 'C' || wparam == 'V')) {
          // A cell edit comes first: it is the control the operator is looking at,
          // and `db_field` is only cleared when a press lands outside the inputs,
          // which a click on a grid cell does not do. Testing `db_field` first sent
          // every paste into an Agent count box that still looked unfocused.
          if (app->row_form_open) {
            if (app->row_form_field >= 0 &&
                static_cast<std::size_t>(app->row_form_field) < app->row_form_values.size()) {
              if (wparam == 'A') {
                app->row_form_anchor = 0;
                app->row_form_caret =
                    widen_utf8(app->row_form_values[static_cast<std::size_t>(
                        app->row_form_field)]).size();
              } else if (wparam == 'C') {
                static_cast<void>(
                    copy_to_clipboard(window, row_form_selected_text(*app)));
              } else if (!row_form_locked_column(
                             *app, static_cast<std::size_t>(app->row_form_field))) {
                if (const std::wstring clipboard = paste_from_clipboard(window);
                    !clipboard.empty()) {
                  replace_row_form_selection(*app, clipboard);
                }
              }
            }
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          }
          if (app->grid_row >= 0) {
            if (wparam == 'A') {
              select_all_grid(*app);
            } else if (wparam == 'C') {
              static_cast<void>(copy_to_clipboard(window, grid_selected_text(*app)));
            } else if (app->grid_read_only) {
              // Nothing is pasted into a key cell: it is read-only, so the
              // clipboard is left alone rather than silently changing the draft.
            } else if (const std::wstring clipboard = paste_from_clipboard(window);
                       !clipboard.empty()) {
              replace_grid_selection(*app, clipboard);
            }
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          }
          if (app->page == Page::database && app->db_field >= 0) {
            if (wparam == 'A') {
              select_all_db(*app);
            } else if (wparam == 'C') {
              static_cast<void>(copy_to_clipboard(window, db_selected_text(*app)));
            } else if (const std::wstring clipboard = paste_from_clipboard(window);
                       !clipboard.empty()) {
              replace_db_selection(*app, clipboard);
            }
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          }
          if (app->page == Page::configuration && app->focused != Field::count) {
            if (wparam == 'A') {
              select_all(*app);
            } else if (wparam == 'C') {
              static_cast<void>(copy_to_clipboard(window, selected_text(*app)));
            } else if (const std::wstring clipboard = paste_from_clipboard(window);
                       !clipboard.empty()) {
              replace_selection(*app, clipboard);
            }
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          }
        }
        if (app->row_form_open) {
          if (app->row_form_field >= 0 &&
              static_cast<std::size_t>(app->row_form_field) < app->row_form_values.size()) {
            const std::size_t length =
                widen_utf8(app->row_form_values[static_cast<std::size_t>(app->row_form_field)])
                    .size();
            switch (wparam) {
              case VK_ESCAPE:
                close_row_form(*app, true);
                InvalidateRect(window, nullptr, FALSE);
                return 0;
              case VK_RETURN:
                save_row_form(*app);
                InvalidateRect(window, nullptr, FALSE);
                return 0;
              case VK_LEFT:
                if (shift) {
                  if (app->row_form_caret > 0) {
                    --app->row_form_caret;
                  }
                } else {
                  const Selection selection = row_form_selection_of(*app);
                  place_row_form_caret(
                      *app, selection.empty()
                                ? (app->row_form_caret > 0 ? app->row_form_caret - 1 : 0)
                                : selection.begin);
                }
                InvalidateRect(window, nullptr, FALSE);
                return 0;
              case VK_RIGHT:
                if (shift) {
                  app->row_form_caret = std::min(app->row_form_caret + 1, length);
                } else {
                  const Selection selection = row_form_selection_of(*app);
                  place_row_form_caret(
                      *app, selection.empty() ? app->row_form_caret + 1 : selection.end);
                }
                InvalidateRect(window, nullptr, FALSE);
                return 0;
              case VK_HOME:
                if (shift) {
                  app->row_form_caret = 0;
                } else {
                  place_row_form_caret(*app, 0);
                }
                InvalidateRect(window, nullptr, FALSE);
                return 0;
              case VK_END:
                if (shift) {
                  app->row_form_caret = length;
                } else {
                  place_row_form_caret(*app, length);
                }
                InvalidateRect(window, nullptr, FALSE);
                return 0;
              case VK_DELETE:
                if (!row_form_locked_column(*app,
                                            static_cast<std::size_t>(app->row_form_field))) {
                  if (!row_form_selection_of(*app).empty()) {
                    replace_row_form_selection(*app, {});
                  } else if (app->row_form_caret < length) {
                    std::wstring wide = widen_utf8(
                        app->row_form_values[static_cast<std::size_t>(app->row_form_field)]);
                    wide.erase(app->row_form_caret, 1);
                    app->row_form_values[static_cast<std::size_t>(app->row_form_field)] =
                        narrow_utf8(wide);
                    place_row_form_caret(*app, app->row_form_caret);
                  }
                }
                InvalidateRect(window, nullptr, FALSE);
                return 0;
              case VK_TAB: {
                // Tab walks the boxes, a key column included so it can be read and
                // copied, and wraps at both ends of the list.
                const int count = static_cast<int>(app->row_form_values.size());
                const int next = shift ? (app->row_form_field + count - 1) % count
                                       : (app->row_form_field + 1) % count;
                app->row_form_field = next;
                app->row_form_caret = 0;
                app->row_form_anchor = 0;
                InvalidateRect(window, nullptr, FALSE);
                return 0;
              }
              default:
                break;
            }
            if (control) {
              return 0;
            }
          }
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }
        if (app->grid_row >= 0) {
          switch (wparam) {
            case VK_ESCAPE: {
              const bool read_only = app->grid_read_only;
              cancel_cell_edit(*app);
              set_status(*app, false,
                         read_only ? "Read-only key cell closed." : "Edit cancelled.");
              InvalidateRect(window, nullptr, FALSE);
              return 0;
            }
            case VK_RETURN:
              commit_cell_edit(*app);
              InvalidateRect(window, nullptr, FALSE);
              return 0;
            case VK_LEFT:
              if (shift) {
                if (app->grid_caret > 0) {
                  --app->grid_caret;
                }
              } else {
                const Selection selection = grid_selection_of(*app);
                place_grid_caret(*app, selection.empty()
                                            ? (app->grid_caret > 0 ? app->grid_caret - 1 : 0)
                                            : selection.begin);
              }
              InvalidateRect(window, nullptr, FALSE);
              return 0;
            case VK_RIGHT:
              if (shift) {
                app->grid_caret = std::min(app->grid_caret + 1, app->grid_edit.size());
              } else {
                const Selection selection = grid_selection_of(*app);
                place_grid_caret(*app, selection.empty() ? app->grid_caret + 1 : selection.end);
              }
              InvalidateRect(window, nullptr, FALSE);
              return 0;
            case VK_HOME:
              if (shift) {
                app->grid_caret = 0;
              } else {
                place_grid_caret(*app, 0);
              }
              InvalidateRect(window, nullptr, FALSE);
              return 0;
            case VK_END:
              if (shift) {
                app->grid_caret = app->grid_edit.size();
              } else {
                place_grid_caret(*app, app->grid_edit.size());
              }
              InvalidateRect(window, nullptr, FALSE);
              return 0;
            case VK_DELETE:
              if (app->grid_read_only) {
                InvalidateRect(window, nullptr, FALSE);
                return 0;
              }
              if (!grid_selection_of(*app).empty()) {
                replace_grid_selection(*app, {});
              } else if (app->grid_caret < app->grid_edit.size()) {
                app->grid_edit.erase(app->grid_caret, 1);
                place_grid_caret(*app, app->grid_caret);
              }
              InvalidateRect(window, nullptr, FALSE);
              return 0;
            default:
              break;
          }
          return 0;
        }
        if (app->page == Page::database && app->db_field >= 0) {
          // Only the keys a single-line connection input needs; the rest keeps
          // its normal meaning for the window. Shift extends the selection from the
          // anchor and a plain arrow collapses it, exactly as on the form fields.
          const std::size_t length = widen_utf8(db_field_text(*app, app->db_field)).size();
          switch (wparam) {
            case VK_ESCAPE:
            case VK_RETURN:
              app->db_field = -1;
              InvalidateRect(window, nullptr, FALSE);
              return 0;
            case VK_LEFT:
              if (shift) {
                if (app->db_caret > 0) {
                  --app->db_caret;
                }
              } else {
                const Selection selection = db_selection_of(*app);
                place_db_caret(*app, selection.empty() ? (app->db_caret > 0 ? app->db_caret - 1 : 0)
                                                       : selection.begin);
              }
              InvalidateRect(window, nullptr, FALSE);
              return 0;
            case VK_RIGHT:
              if (shift) {
                ++app->db_caret;
                clamp_db_caret(*app);
              } else {
                const Selection selection = db_selection_of(*app);
                place_db_caret(*app, selection.empty() ? app->db_caret + 1 : selection.end);
              }
              InvalidateRect(window, nullptr, FALSE);
              return 0;
            case VK_HOME:
              if (shift) {
                app->db_caret = 0;
                clamp_db_caret(*app);
              } else {
                place_db_caret(*app, 0);
              }
              InvalidateRect(window, nullptr, FALSE);
              return 0;
            case VK_END:
              if (shift) {
                app->db_caret = length;
              } else {
                place_db_caret(*app, length);
              }
              InvalidateRect(window, nullptr, FALSE);
              return 0;
            case VK_DELETE: {
              const Selection selection = db_selection_of(*app);
              if (!selection.empty()) {
                replace_db_selection(*app, {});
              } else if (app->db_caret < length) {
                std::wstring wide = widen_utf8(db_field_text(*app, app->db_field));
                wide.erase(app->db_caret, 1);
                set_db_field_text(*app, app->db_field, narrow_utf8(wide));
                place_db_caret(*app, app->db_caret);
              }
              InvalidateRect(window, nullptr, FALSE);
              return 0;
            }
            case VK_TAB: {
              const int next = shift ? (app->db_field + kDbFieldCount - 1) % kDbFieldCount
                                     : (app->db_field + 1) % kDbFieldCount;
              app->db_field = next;
              place_db_caret(*app, widen_utf8(db_field_text(*app, next)).size());
              InvalidateRect(window, nullptr, FALSE);
              return 0;
            }
            default:
              break;
          }
          if (control) {
            return 0;
          }
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }
        switch (wparam) {
          case VK_ESCAPE:
            app->focused = Field::count;
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          case VK_LEFT:
            // Shift extends the selection from the anchor; a plain arrow collapses
            // it and moves from the edge it was nearest to.
            if (shift) {
              if (app->caret > 0) {
                --app->caret;
              }
            } else {
              const Selection selection = selection_of(*app);
              place_caret(*app, selection.empty() ? (app->caret > 0 ? app->caret - 1 : 0)
                                                  : selection.begin);
            }
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          case VK_RIGHT:
            if (shift) {
              ++app->caret;
              clamp_caret(*app);
            } else {
              const Selection selection = selection_of(*app);
              place_caret(*app, selection.empty()
                                     ? app->caret + 1
                                     : selection.end);
            }
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          case VK_HOME:
            if (shift) {
              app->caret = 0;
              clamp_caret(*app);
            } else {
              place_caret(*app, 0);
            }
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          case VK_END:
            if (shift) {
              app->caret = widen_utf8(app->form.text(app->focused)).size();
            } else {
              place_caret(*app, widen_utf8(app->form.text(app->focused)).size());
            }
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          case VK_DELETE:
            delete_forward(*app);
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          case VK_DOWN:
          case VK_UP:
            if (app->page == Page::database) {
              const int delta = wparam == VK_DOWN ? 1 : -1;
              // The arrows move the grid vertically, clamped like the wheel
              // path, so repeated presses cannot scroll past the last row.
              const D2D1_SIZE_F size = client_size(*app);
              app->grid_vscroll = std::clamp(
                  app->grid_vscroll + static_cast<float>(delta) * kGridRowHeight * 3.0F, 0.0F,
                  grid_vscroll_limit(*app, size));
              InvalidateRect(window, nullptr, FALSE);
              return 0;
            }
            move_focus(*app, wparam == VK_UP);
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          default:
            break;
        }
      }
      break;
    case WM_MOUSEWHEEL:
      if (app != nullptr) {
        const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
        if (app->page == Page::configuration) {
          const D2D1_SIZE_F size = client_size(*app);
          const float view = card_rect(size).bottom - card_rect(size).top;
          const float limit = std::max(0.0F, form_content_height() - view);
          app->scroll = std::clamp(app->scroll - static_cast<float>(delta) / 120.0F * 48.0F,
                                   0.0F, limit);
        } else {
          const D2D1_SIZE_F size = client_size(*app);
          const float step = static_cast<float>(delta) / 120.0F * 48.0F;
          const bool shift = (GET_KEYSTATE_WPARAM(wparam) & MK_SHIFT) != 0;
          // A wheel over the open row form scrolls its field list, which is the
          // only thing on the page that can move while it is up.
          if (app->row_form_open) {
            app->row_form_scroll =
                std::clamp(app->row_form_scroll - step, 0.0F,
                           row_form_scroll_limit(*app, size));
            InvalidateRect(window, nullptr, FALSE);
            return 0;
          }
          // The pointer picks which of the two scrollable bands moves: the table
          // list on the left, or the grid on the right. Shift turns the wheel into
          // the grid's horizontal scroll, the same axis the bottom bar moves.
          if (inside(app->last_cursor, table_list_rect(size))) {
            app->table_vscroll =
                std::clamp(app->table_vscroll - step, 0.0F,
                           table_scroll_limit(size,
                                              replace::editor::certification_tables().size()));
          } else if (shift) {
            app->grid_scroll =
                std::clamp(app->grid_scroll - step, 0.0F, grid_hscroll_limit(*app, size));
          } else {
            app->grid_vscroll =
                std::clamp(app->grid_vscroll - step, 0.0F, grid_vscroll_limit(*app, size));
          }
        }
        InvalidateRect(window, nullptr, FALSE);
      }
      return 0;
    case WM_MOUSEHWHEEL:
      // A tilt wheel or a touchpad's horizontal gesture moves the grid's columns,
      // the same way the bottom bar does. Positive delta tilts right.
      if (app != nullptr && app->page == Page::database) {
        const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
        const D2D1_SIZE_F size = client_size(*app);
        app->grid_scroll =
            std::clamp(app->grid_scroll + static_cast<float>(delta) / 120.0F * 48.0F, 0.0F,
                       grid_hscroll_limit(*app, size));
        InvalidateRect(window, nullptr, FALSE);
        return 0;
      }
      break;
    case WM_MOUSEMOVE:
      if (app != nullptr) {
        const D2D1_POINT_2F cursor = mouse_point(*app, lparam);
        app->last_cursor = cursor;
        const D2D1_SIZE_F size = client_size(*app);

        // A scroll-bar drag owns the pointer until release: the thumb follows it
        // even past the track, which is how a native bar behaves. The row form's
        // own bar behaves the same way, and it is checked first because the form
        // covers the browser while it is open.
        if (app->row_form_open && app->row_form_drag) {
          app->row_form_scroll = scrollbar_offset_for_pointer(
              row_form_scrollbar_rect(size), cursor.y, row_form_scroll_limit(*app, size));
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }
        if (app->page == Page::database && (app->table_drag || app->grid_drag || app->grid_hdrag)) {
          if (app->table_drag) {
            app->table_vscroll = scrollbar_offset_for_pointer(
                table_scrollbar_rect(size), cursor.y,
                table_scroll_limit(size, replace::editor::certification_tables().size()));
          }
          if (app->grid_drag) {
            app->grid_vscroll = scrollbar_offset_for_pointer(
                grid_scrollbar_rect(*app, size), cursor.y, grid_vscroll_limit(*app, size));
          }
          if (app->grid_hdrag) {
            app->grid_scroll = scrollbar_offset_for_pointer_x(
                grid_hscrollbar_rect(size), cursor.x, grid_hscroll_limit(*app, size));
          }
          InvalidateRect(window, nullptr, FALSE);
          return 0;
        }

        // Dragging inside a focused field extends the selection: the anchor stays
        // where the press put it and the caret follows the pointer, clamped to the
        // text so a drag past the end selects to the end.
        if (app->selecting && app->page == Page::configuration &&
            app->focused != Field::count) {
          const Field drag_field = app->focused;
          for (std::size_t row = 0; row < kFormRows.size(); ++row) {
            const RowBoxes boxes = row_boxes(*app, size, row);
            if (kFormRows[row].left == drag_field) {
              app->caret = caret_for_click(*app, drag_field, boxes.left, cursor.x);
              clamp_caret(*app);
            } else if (kFormRows[row].right == drag_field) {
              app->caret = caret_for_click(*app, drag_field, boxes.right, cursor.x);
              clamp_caret(*app);
            }
          }
          InvalidateRect(window, nullptr, FALSE);
        }

        // The same drag on a connection input. The pointer may leave the box, so
        // the extent is clamped to the field's own text rather than to the hit test.
        if (app->selecting && app->page == Page::database && app->db_field >= 0) {
          const D2D1_RECT_F box = db_field_rect(size, app->db_field);
          app->db_caret = caret_for_text(*app, widen_utf8(db_field_text(*app, app->db_field)),
                                         app->fmt_field.Get(), 10.0F, box, cursor.x);
          clamp_db_caret(*app);
          InvalidateRect(window, nullptr, FALSE);
        }

        // The same drag on an open cell: the anchor stays where the press put it
        // and the caret follows the pointer, clamped to the value. A writable and
        // a read-only cell select the same way.
        if (app->selecting && app->page == Page::database && app->grid_row >= 0 &&
            app->grid_column >= 0) {
          const D2D1_RECT_F cell =
              grid_cell_rect(*app, grid_area(size), app->grid_row, app->grid_column);
          app->grid_caret =
              std::min(caret_for_text(*app, app->grid_edit, app->fmt_grid.Get(), 4.0F, cell,
                                      cursor.x),
                       app->grid_edit.size());
          InvalidateRect(window, nullptr, FALSE);
        }
        // The row form selects by dragging in a box the same way a cell does.
        if (app->selecting && app->row_form_open && app->row_form_field >= 0 &&
            static_cast<std::size_t>(app->row_form_field) < app->row_form_values.size()) {
          app->row_form_caret = caret_for_text(
              *app, widen_utf8(app->row_form_values[static_cast<std::size_t>(
                        app->row_form_field)]),
              app->fmt_field.Get(), 8.0F, row_form_box_rect(*app, size, app->row_form_field),
              cursor.x);
          InvalidateRect(window, nullptr, FALSE);
        }

        Field field = Field::count;
        if (app->page == Page::configuration && !field_at(*app, size, cursor, field)) {
          field = Field::count;
        }
        const int db_hot =
            app->page == Page::database ? db_field_at(size, cursor) : -1;
        int nav = -1;
        for (std::size_t index = 0; index < 2; ++index) {
          if (inside(cursor, nav_rect(index))) {
            nav = static_cast<int>(index);
          }
        }
        int table = -1;
        if (app->page == Page::database && app->connected &&
            inside(cursor, table_rows_view_rect(size))) {
          const std::size_t count = replace::editor::certification_tables().size();
          for (std::size_t index = 0; index < count; ++index) {
            if (inside(cursor, table_row_rect(*app, size, index))) {
              table = static_cast<int>(index);
            }
          }
        }
        int maintenance = -1;
        if (app->page == Page::database) {
          for (int index = 0; index < kMaintenanceButtonCount; ++index) {
            if (inside(cursor, maintenance_button_rect(size, index))) {
              maintenance = index;
            }
          }
        }
        int row_action = -1;
        if (app->page == Page::database && !app->row_form_open) {
          for (int index = 0; index < kRowActionCount; ++index) {
            if (inside(cursor, row_action_rect(size, index))) {
              row_action = index;
            }
          }
        }
        int form_field = -1;
        int form_null = -1;
        bool form_save = false;
        bool form_cancel = false;
        if (app->page == Page::database && app->row_form_open) {
          form_field = row_form_field_at(*app, size, cursor);
          if (form_field >= 0 && inside(cursor, row_form_null_rect(*app, size, form_field))) {
            form_null = form_field;
          }
          form_save = inside(cursor, row_form_save_rect(size));
          form_cancel = inside(cursor, row_form_cancel_rect(size));
        }

        const HeaderButtons buttons = header_buttons(size, app->page == Page::configuration);
        const bool save = inside(cursor, buttons.primary);
        const bool secondary =
            app->page == Page::configuration && inside(cursor, buttons.secondary);
        const bool server = inside(cursor, buttons.server);
        const bool theme = inside(cursor, buttons.theme);

        if (field != app->hot_field || nav != app->hot_nav || table != app->hot_table ||
            save != app->save_hot || secondary != app->reload_hot ||
            server != app->server_hot || theme != app->theme_hot ||
            row_action != app->row_action_hot ||
            form_field != app->row_form_hot || form_null != app->row_form_null_hot ||
            form_save != app->row_form_save_hot || form_cancel != app->row_form_cancel_hot ||
            maintenance != app->maint_hot || db_hot != app->hot_db_field) {
          app->hot_field = field;
          app->hot_nav = nav;
          app->hot_table = table;
          app->hot_db_field = db_hot;
          app->save_hot = save;
          app->reload_hot = secondary;
          app->connect_hot = save;
          app->server_hot = server;
          app->theme_hot = theme;
          app->row_action_hot = row_action;
          app->row_form_hot = form_field;
          app->row_form_null_hot = form_null;
          app->row_form_save_hot = form_save;
          app->row_form_cancel_hot = form_cancel;
          app->maint_hot = maintenance;
          InvalidateRect(window, nullptr, FALSE);
        }
        // The pointer shape is chosen in `WM_SETCURSOR`, not here: setting it on
        // every move fought the window class cursor and made a text box flicker
        // between the I-beam and the arrow.

        if (!app->tracking_mouse) {
          TRACKMOUSEEVENT track{};
          track.cbSize = sizeof(track);
          track.dwFlags = TME_LEAVE;
          track.hwndTrack = window;
          if (TrackMouseEvent(&track)) {
            app->tracking_mouse = true;
          }
        }
      }
      return 0;
    case WM_MOUSELEAVE:
      if (app != nullptr) {
        app->tracking_mouse = false;
        app->hot_field = Field::count;
        app->hot_nav = -1;
        app->hot_db_field = -1;
        app->hot_table = -1;
        app->save_hot = false;
        app->reload_hot = false;
        app->connect_hot = false;
        app->server_hot = false;
        app->theme_hot = false;
        app->row_action_hot = -1;
        app->row_form_hot = -1;
        app->row_form_null_hot = -1;
        app->row_form_save_hot = false;
        app->row_form_cancel_hot = false;
        app->maint_hot = -1;
        InvalidateRect(window, nullptr, FALSE);
      }
      return 0;
    case WM_SETCURSOR: {
      // The pointer shape is decided here, once per hover, instead of on every
      // mouse move: an I-beam over a text box, the arrow everywhere else. The
      // message carries no coordinates and can arrive before `WM_MOUSEMOVE`
      // updates `last_cursor`, so the saved position can still be the previous
      // hover target — an I-beam stuck over a button after leaving a field,
      // until the next move. Ask the system where the pointer is now instead.
      if (app != nullptr && LOWORD(lparam) == HTCLIENT) {
        POINT screen{};
        if (GetCursorPos(&screen) && ScreenToClient(window, &screen)) {
          const float scale = 96.0F / static_cast<float>(app->dpi == 0 ? 96 : app->dpi);
          const D2D1_POINT_2F cursor = D2D1::Point2F(static_cast<float>(screen.x) * scale,
                                                      static_cast<float>(screen.y) * scale);
          app->last_cursor = cursor;
          const D2D1_SIZE_F size = client_size(*app);
          Field field = Field::count;
          // A locked key box takes no text, so it must not offer the I-beam: the
          // pointer would promise an edit the press then refuses. The `NULL`
          // tick at the right end of a row-form box is a button, not text either.
          const int form_field =
              app->page == Page::database && app->row_form_open
                  ? row_form_field_at(*app, size, cursor)
                  : -1;
          const bool over_form =
              form_field >= 0 &&
              !row_form_locked_column(*app, static_cast<std::size_t>(form_field)) &&
              !inside(cursor, row_form_null_rect(*app, size, form_field));
          // The login-type segments are buttons drawn inside a field box, and a
          // switched-off box (user/password under a Windows login) takes no
          // text: neither may offer the I-beam.
          const bool over_text =
              over_form || (app->page == Page::configuration
                                ? field_at(*app, size, cursor, field) && !is_auth_field(field) &&
                                      field_enabled(*app, field)
                                : (app->page == Page::database && db_field_at(size, cursor) >= 0));
          SetCursor(LoadCursorW(nullptr, over_text ? IDC_IBEAM : IDC_ARROW));
        }
        return TRUE;
      }
      break;
    }
    case WM_LBUTTONDOWN:
      if (app != nullptr) {
        handle_press(*app, window, mouse_point(*app, lparam));
      }
      return 0;
    case WM_LBUTTONDBLCLK: {
      // `CS_DBLCLKS` means the second press of a double click arrives here
      // *instead of* as another `WM_LBUTTONDOWN`. Every control keeps the press
      // behaviour it had by running the same helper, except a connection input,
      // where the second press selects the whole value.
      if (app == nullptr) {
        break;
      }
      const D2D1_SIZE_F size = client_size(*app);
      const D2D1_POINT_2F cursor = mouse_point(*app, lparam);
      const int db_index = app->page == Page::database ? db_field_at(size, cursor) : -1;
      if (db_index < 0) {
        handle_press(*app, window, cursor);
        // A double click on a grid cell selects the whole value, the same gesture
        // the connection inputs answer to.
        if (app->grid_row >= 0) {
          select_all_grid(*app);
          app->selecting = true;
          SetCapture(window);
          InvalidateRect(window, nullptr, FALSE);
        }
        return 0;
      }
      if (GetFocus() != window) {
        SetFocus(window);
      }
      // A cell draft may be open when the second press lands, so it is committed
      // here rather than abandoned: taking the focus away from the grid must not
      // lose the edit the operator had not yet confirmed.
      if (app->grid_row >= 0) {
        commit_cell_edit(*app);
      }
      app->db_field = db_index;
      // Anchoring at zero and then selecting, so a drag from the second press
      // extends from the start of the value instead of from a collapsed caret.
      place_db_caret(*app, 0);
      select_all_db(*app);
      app->selecting = true;
      SetCapture(window);
      InvalidateRect(window, nullptr, FALSE);
      return 0;
    }
    case WM_LBUTTONUP:
      if (app != nullptr) {
        const bool was_dragging = app->selecting || app->table_drag || app->grid_drag ||
                                  app->grid_hdrag || app->row_form_drag;
        app->selecting = false;
        app->table_drag = false;
        app->grid_drag = false;
        app->grid_hdrag = false;
        app->row_form_drag = false;
        if (was_dragging && GetCapture() == window) {
          ReleaseCapture();
        }
        if (was_dragging) {
          InvalidateRect(window, nullptr, FALSE);
        }
      }
      return 0;
    case WM_CAPTURECHANGED:
      // Something else took the pointer. Drop the drag flags, or the next move
      // would keep scrolling a bar the operator is no longer holding.
      if (app != nullptr) {
        app->selecting = false;
        app->table_drag = false;
        app->grid_drag = false;
        app->grid_hdrag = false;
        app->row_form_drag = false;
      }
      return 0;
    default:
      break;
  }
  return DefWindowProcW(window, message, wparam, lparam);
}

}  // namespace

int replace::editor::run_editor(HINSTANCE instance, int show_command, EditorOptions options) {
  // Declared before the class is registered so the first frame is already at the
  // real monitor DPI (PRD D-25).
  enable_per_monitor_dpi();

  App app;
  app.options = std::move(options);
  app.form = ConfigForm{};
  app.saved = app.form;

  // Read the file before the window exists, so the first frame is never empty and
  // a rejected document is reported rather than silently starting blank.
  if (std::error_code code; std::filesystem::exists(app.options.config_path, code)) {
    try {
      const auto configuration =
          replace::common::config::load_config(app.options.config_path);
      app.form = ConfigForm::from_config(configuration);
      app.saved = app.form;
      set_status(app, false, "Loaded " + app.options.config_path.string() + ".");
    } catch (const replace::common::config::ConfigError& error) {
      set_status(app, true, std::string("Cannot load: ") + error.what());
    }
  } else {
    set_status(app, true, "No configuration yet: fill in the form, then Save.");
  }
  if (!app.options.startup_note.empty()) {
    set_status(app, true, app.options.startup_note);
  }

  // The database page starts on the server the configuration names, so the
  // operator does not retype what is already in the file.
  seed_database_inputs(app);

  WNDCLASSEXW window_class{};
  window_class.cbSize = sizeof(WNDCLASSEXW);
  // `CS_DBLCLKS` is what turns a second press inside the double-click time into
  // `WM_LBUTTONDBLCLK`. Without it the second press arrives as another
  // `WM_LBUTTONDOWN`, which collapses the selection the first press began.
  window_class.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
  window_class.lpfnWndProc = window_proc;
  window_class.hInstance = instance;
  window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  window_class.lpszClassName = kWindowClass;

  if (RegisterClassExW(&window_class) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
    return 1;
  }

  // The initial size is a 96 DPI logical size and is scaled to the system DPI, so
  // it means the same window on a 100 % and a 150 % display.
  const UINT system_dpi = GetDpiForSystem();
  const float initial_scale =
      (system_dpi == 0 ? 96.0F : static_cast<float>(system_dpi)) / 96.0F;
  app.window = CreateWindowExW(0, kWindowClass, window_title().c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                               CW_USEDEFAULT, static_cast<int>(1120.0F * initial_scale),
                               static_cast<int>(780.0F * initial_scale), nullptr, nullptr, instance,
                               &app);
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

  UnregisterClassW(kWindowClass, instance);
  return static_cast<int>(message.wParam);
}
