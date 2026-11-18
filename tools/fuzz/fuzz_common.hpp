#pragma once
// Shared pieces of the out-of-tree fuzz harnesses: seed loading, a small
// deterministic mutator, and the crash slot that keeps the last input.
//
// The harnesses are deliberately not part of the product build: they need
// AddressSanitizer, they live outside `src/`, and nothing in `src/` includes
// them. See tools/fuzz/README.md.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace fuzz {

/// xorshift64*. Deterministic so a crash can be reproduced from its seed.
class Rng final {
 public:
  explicit Rng(std::uint64_t seed = 0x9E3779B97F4A7C15ull) : state_(seed ? seed : 1) {}

  [[nodiscard]] std::uint64_t next() noexcept {
    state_ ^= state_ >> 12;
    state_ ^= state_ << 25;
    state_ ^= state_ >> 27;
    return state_ * 0x2545F4914F6CDD1Dull;
  }

  /// Uniform value in [0, bound). `bound` must be non-zero.
  [[nodiscard]] std::size_t below(std::size_t bound) noexcept {
    return static_cast<std::size_t>(next() % bound);
  }

  [[nodiscard]] bool chance(std::uint32_t percent) noexcept {
    return below(100) < percent;
  }

 private:
  std::uint64_t state_;
};

[[nodiscard]] inline int hex_digit(char character) noexcept {
  if (character >= '0' && character <= '9') {
    return character - '0';
  }
  if (character >= 'a' && character <= 'f') {
    return character - 'a' + 10;
  }
  if (character >= 'A' && character <= 'F') {
    return character - 'A' + 10;
  }
  return -1;
}

[[nodiscard]] inline std::vector<std::uint8_t> from_hex(std::string_view text) {
  std::vector<std::uint8_t> bytes;
  if (text.size() % 2 != 0) {
    return bytes;
  }
  bytes.reserve(text.size() / 2);
  for (std::size_t index = 0; index < text.size(); index += 2) {
    const int high = hex_digit(text[index]);
    const int low = hex_digit(text[index + 1]);
    if (high < 0 || low < 0) {
      bytes.clear();
      return bytes;
    }
    bytes.push_back(static_cast<std::uint8_t>((high << 4) | low));
  }
  return bytes;
}

/// One fixture value and the key it was recorded under.
struct Seed final {
  std::string name;
  std::vector<std::uint8_t> bytes;
};

/// Reads every `key<TAB>hex` fixture in `directory` and keeps the hex values
/// that are long enough to be a frame. The golden recordings are real wire
/// bytes, which makes them the best available starting corpus.
[[nodiscard]] inline std::vector<Seed> load_seeds(const std::filesystem::path& directory) {
  std::vector<Seed> seeds;
  std::error_code error;
  for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
    if (error || !entry.is_regular_file()) {
      continue;
    }
    std::ifstream file(entry.path());
    std::string line;
    while (std::getline(file, line)) {
      if (line.empty() || line.front() == '#') {
        continue;
      }
      const std::size_t tab = line.find('\t');
      if (tab == std::string::npos) {
        continue;
      }
      std::vector<std::uint8_t> bytes = from_hex(std::string_view(line).substr(tab + 1));
      if (bytes.size() >= 4) {
        seeds.push_back(Seed{line.substr(0, tab), std::move(bytes)});
      }
    }
  }
  return seeds;
}

[[nodiscard]] inline std::vector<std::uint8_t> read_file(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(file),
                                   std::istreambuf_iterator<char>());
}

/// Reads every regular file in `directory` as one whole seed. The text parsers
/// take a single document, so the golden tab-separated fixtures do not apply:
/// the corpus here is real HTTP heads, real JSON, and real connection strings.
[[nodiscard]] inline std::vector<Seed> load_text_seeds(const std::filesystem::path& directory) {
  std::vector<Seed> seeds;
  std::error_code error;
  for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
    if (error || !entry.is_regular_file()) {
      continue;
    }
    std::vector<std::uint8_t> bytes = read_file(entry.path());
    if (bytes.empty() || bytes.size() > (1u << 20)) {
      continue;
    }
    seeds.push_back(Seed{entry.path().filename().string(), std::move(bytes)});
  }
  return seeds;
}

/// One mutation of a seed. `tokens` are inserted verbatim now and then, so the
/// mutator rediscovers protocol keywords it has never been told about.
[[nodiscard]] inline std::uint8_t interesting_byte(Rng& rng) {
  static constexpr std::uint8_t kInteresting[] = {0x00, 0x01, 0x02, 0x0D, 0x7F,
                                                 0x80, 0xFE, 0xFF, 0x05, 0x60};
  return kInteresting[rng.below(std::size(kInteresting))];
}

[[nodiscard]] inline std::vector<std::uint8_t> mutate(
    Rng& rng, const std::vector<Seed>& seeds,
    const std::vector<std::vector<std::uint8_t>>& tokens) {
  std::vector<std::uint8_t> data = seeds[rng.below(seeds.size())].bytes;
  const std::size_t rounds = 1 + rng.below(8);
  for (std::size_t round = 0; round < rounds; ++round) {
    const std::size_t op = rng.below(7);
    if (data.empty()) {
      data.push_back(interesting_byte(rng));
      continue;
    }
    switch (op) {
      case 0: {  // flip one bit
        const std::size_t index = rng.below(data.size());
        data[index] ^= static_cast<std::uint8_t>(1u << rng.below(8));
        break;
      }
      case 1: {  // interesting byte
        data[rng.below(data.size())] = interesting_byte(rng);
        break;
      }
      case 2: {  // insert a block of random bytes
        const std::size_t count = 1 + rng.below(16);
        const std::size_t at = rng.below(data.size() + 1);
        std::vector<std::uint8_t> block(count);
        for (auto& byte : block) {
          byte = static_cast<std::uint8_t>(rng.next());
        }
        data.insert(data.begin() + static_cast<std::ptrdiff_t>(at), block.begin(), block.end());
        break;
      }
      case 3: {  // delete a block
        const std::size_t at = rng.below(data.size());
        const std::size_t count = 1 + rng.below(std::min<std::size_t>(32, data.size() - at));
        data.erase(data.begin() + static_cast<std::ptrdiff_t>(at),
                   data.begin() + static_cast<std::ptrdiff_t>(at + count));
        break;
      }
      case 4: {  // insert a token
        if (tokens.empty()) {
          break;
        }
        const auto& token = tokens[rng.below(tokens.size())];
        const std::size_t at = rng.below(data.size() + 1);
        data.insert(data.begin() + static_cast<std::ptrdiff_t>(at), token.begin(), token.end());
        break;
      }
      case 5: {  // splice with another seed
        const auto& other = seeds[rng.below(seeds.size())].bytes;
        if (other.empty()) {
          break;
        }
        const std::size_t take = 1 + rng.below(other.size());
        const std::size_t at = rng.below(data.size() + 1);
        data.insert(data.begin() + static_cast<std::ptrdiff_t>(at), other.begin(),
                    other.begin() + static_cast<std::ptrdiff_t>(take));
        break;
      }
      default: {  // overwrite a run with one repeated byte
        const std::size_t at = rng.below(data.size());
        const std::size_t count = 1 + rng.below(std::min<std::size_t>(32, data.size() - at));
        const std::uint8_t value = interesting_byte(rng);
        for (std::size_t index = at; index < at + count; ++index) {
          data[index] = value;
        }
        break;
      }
    }
    if (data.size() > (1u << 20)) {  // A megabyte is far past any real frame.
      data.resize(1u << 20);
    }
  }
  return data;
}

/// Last executed input, kept in a file-backed mapping so a crash leaves the
/// bytes behind without a write on every iteration.
class CrashSlot final {
 public:
  CrashSlot() = default;
  ~CrashSlot();
  CrashSlot(const CrashSlot&) = delete;
  CrashSlot& operator=(const CrashSlot&) = delete;

  [[nodiscard]] bool open(const std::filesystem::path& path);
  void write(std::span<const std::uint8_t> input) noexcept;
  [[nodiscard]] bool healthy() const noexcept { return view_ != nullptr; }

 private:
  static constexpr std::uint64_t kCapacity = 1u << 20;

  void* file_ = nullptr;
  void* mapping_ = nullptr;
  std::uint8_t* view_ = nullptr;
};

}  // namespace fuzz
