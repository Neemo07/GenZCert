#include "common/log.hpp"
#include "common/util/diagnostics.hpp"
#include "common/util/hex.hpp"
#include "test_framework.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

class TempDirectory final {
 public:
  TempDirectory() {
    const auto unique =
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    path_ = std::filesystem::temp_directory_path() / ("replace_cpp_test_" + unique);
    std::filesystem::create_directories(path_);
  }

  ~TempDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  TempDirectory(const TempDirectory&) = delete;
  TempDirectory& operator=(const TempDirectory&) = delete;
  TempDirectory(TempDirectory&&) = delete;
  TempDirectory& operator=(TempDirectory&&) = delete;

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

[[nodiscard]] std::string read_file(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  return buffer.str();
}

[[nodiscard]] std::size_t count_occurrences(std::string_view text, std::string_view needle) {
  std::size_t count = 0;
  std::size_t position = text.find(needle);
  while (position != std::string_view::npos) {
    ++count;
    position = text.find(needle, position + needle.size());
  }
  return count;
}

void silence_logging() {
  replace::common::LogOptions quiet;
  quiet.console_enabled = false;
  quiet.file_enabled = false;
  replace::common::configure_logging(quiet);
}

}  // namespace

TEST_CASE("hex_dump of an empty buffer keeps the unflushed tail") {
  // ByteArrayExtensions.HexDump never appends the pending ASCII buffer unless a
  // multiple-of-16 offset above zero flushes it, so the final '.' is dropped.
  const std::vector<std::uint8_t> empty;
  CHECK_EQ(replace::common::hex_dump(empty), std::string_view("   "));
}

TEST_CASE("hex_dump pads offsets with zeros and renders CP1252 high bytes") {
  const std::vector<std::uint8_t> bytes{0xDE, 0xAD, 0xBE, 0xEF};
  std::string expected = "0000000000   DE AD BE EF ";
  expected.append(36, ' ');
  expected.append("  \xC3\x9E\xC2\xAD\xC2\xBE\xC3\xAF............\r\n   ");
  CHECK_EQ(replace::common::hex_dump(bytes), expected);
}

TEST_CASE("hex_dump starts a second line for the 17th byte") {
  std::vector<std::uint8_t> bytes;
  for (std::uint8_t value = 0; value < 17; ++value) {
    bytes.push_back(value);
  }
  const std::string dump = replace::common::hex_dump(bytes);
  // Offsets are rounded up to 16, so the final flush at 32 emits a second CRLF.
  CHECK_EQ(count_occurrences(dump, "\r\n"), std::size_t{2});
  const std::size_t break_position = dump.find("\r\n");
  CHECK(break_position != std::string::npos);
  CHECK_EQ(dump.compare(break_position + 2, 13, "0000000016   "), 0);
}

TEST_CASE("hex_dump of an offset slice matches a standalone buffer") {
  const std::vector<std::uint8_t> buffer{'X', 0x41, 0x42, 0x43, 'Y'};
  const std::vector<std::uint8_t> slice{0x41, 0x42, 0x43};
  CHECK_EQ(replace::common::hex_dump(buffer, 1, 2), replace::common::hex_dump(buffer, 1, 2));
  CHECK_EQ(replace::common::hex_dump(buffer, 1, 3), replace::common::hex_dump(slice));
}

TEST_CASE("hex_dump rejects a range past the buffer") {
  const std::vector<std::uint8_t> buffer{1, 2, 3};
  CHECK_THROWS_AS(replace::common::hex_dump(buffer, 1, 3), std::out_of_range);
}

TEST_CASE("level names match the NLog layout") {
  CHECK_EQ(replace::common::to_string(replace::common::LogLevel::trace),
           std::string_view("Trace"));
  CHECK_EQ(replace::common::to_string(replace::common::LogLevel::warn), std::string_view("Warn"));
  CHECK_EQ(replace::common::to_string(replace::common::LogLevel::fatal),
           std::string_view("Fatal"));
}

TEST_CASE("file sink writes the tab separated Warn line") {
  TempDirectory temp;
  replace::common::LogOptions options;
  options.console_enabled = false;
  options.file_enabled = true;
  options.file_level = replace::common::LogLevel::trace;
  options.directory = temp.path() / "logs";
  replace::common::configure_logging(options);

  replace::common::Logger::get("SmokeTest").warn("warn message");
  silence_logging();

  const std::filesystem::path logs_directory = temp.path() / "logs";
  std::vector<std::filesystem::path> entries;
  for (const auto& entry : std::filesystem::directory_iterator(logs_directory)) {
    entries.push_back(entry.path());
  }
  CHECK_EQ(entries.size(), std::size_t{1});
  const std::string file_name = entries.front().filename().string();
  CHECK(file_name.starts_with("SmokeTest_"));
  CHECK(file_name.ends_with(".log"));

  const std::string content = read_file(entries.front());
  CHECK(content.find("\tWarn\twarn message\n") != std::string::npos);
}

TEST_CASE("current_function reports the caller") {
  const std::string_view function = replace::common::current_function();
  CHECK(!function.empty());
  CHECK(function.find("current_function") != std::string_view::npos ||
        function.find("TEST_CASE") != std::string_view::npos ||
        function.find("replace_test_body") != std::string_view::npos);
}
