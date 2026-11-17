#pragma once

#include <cstdint>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace replace::testing {

/// One golden TSV fixture: `name<TAB>hex` records produced by the C# generator.
/// `-` means an empty byte sequence; `#` starts a comment line.
class Fixture final {
 public:
  explicit Fixture(std::string_view name) {
    const std::string path = std::string(REPLACE_GOLDEN_DIR) + "/" + std::string(name);
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
      throw std::runtime_error("cannot open golden fixture: " + path);
    }
    std::string line;
    while (std::getline(stream, line)) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      if (line.empty() || line[0] == '#') {
        continue;
      }
      const auto tab = line.find('\t');
      if (tab == std::string::npos) {
        throw std::runtime_error("malformed golden fixture line: " + line);
      }
      entries_.emplace(line.substr(0, tab), hex_to_bytes(line.substr(tab + 1)));
    }
  }

  [[nodiscard]] const std::vector<std::uint8_t>& operator[](std::string_view key) const {
    const auto found = entries_.find(std::string(key));
    if (found == entries_.end()) {
      throw std::runtime_error("missing golden fixture entry: " + std::string(key));
    }
    return found->second;
  }

  [[nodiscard]] bool contains(std::string_view key) const {
    return entries_.find(std::string(key)) != entries_.end();
  }

  [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }

 private:
  [[nodiscard]] static std::vector<std::uint8_t> hex_to_bytes(std::string_view text) {
    if (text == "-") {
      return {};
    }
    if (text.size() % 2 != 0) {
      throw std::runtime_error("golden fixture hex has an odd length");
    }
    const auto digit = [](char value) -> std::uint8_t {
      if (value >= '0' && value <= '9') {
        return static_cast<std::uint8_t>(value - '0');
      }
      if (value >= 'A' && value <= 'F') {
        return static_cast<std::uint8_t>(value - 'A' + 10);
      }
      if (value >= 'a' && value <= 'f') {
        return static_cast<std::uint8_t>(value - 'a' + 10);
      }
      throw std::runtime_error("golden fixture hex has a non-hex character");
    };
    std::vector<std::uint8_t> bytes;
    bytes.reserve(text.size() / 2);
    for (std::size_t index = 0; index < text.size(); index += 2) {
      bytes.push_back(static_cast<std::uint8_t>((digit(text[index]) << 4) | digit(text[index + 1])));
    }
    return bytes;
  }

  std::map<std::string, std::vector<std::uint8_t>, std::less<>> entries_;
};

}  // namespace replace::testing
