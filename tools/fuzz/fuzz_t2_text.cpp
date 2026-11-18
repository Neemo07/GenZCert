// Fuzzer T2: the pure text parsers — HTTP request head, JSON document,
// certification configuration, and the .NET-to-ODBC connection string
// translator.
//
// All four take untrusted bytes and return a value or throw one of their own
// exception types. That exception is the contract for rejecting input, so the
// harness catches `HttpParseError`, `JsonError`, and `ConfigError` and keeps
// going. Any other exception, memory error, or hang is a finding.
//
// Usage:
//   fuzz_t2_text.exe [--iterations N] [--seeds DIR] [--slot FILE]
//                    [--rng SEED] [--replay FILE] [--sweep]
//
// The seed corpus is whole files (real HTTP heads, real JSON, real connection
// strings), not the tab-separated golden fixtures: see seeds/text.

#include "fuzz_common.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "common/billing/http_request.hpp"
#include "common/config/certification_config.hpp"
#include "common/config/json.hpp"
#include "common/db/connection_string.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using replace::common::billing::HttpParseError;
using replace::common::billing::parse_http_request;
using replace::common::config::ConfigError;
using replace::common::config::parse_config;
using replace::common::db::map_connection_string;
using replace::common::db::redact_connection_string;
using replace::common::db::to_odbc_string;
using replace::common::json::JsonError;
using replace::common::json::Value;

/// Touches the accessors the configuration reader uses, so a malformed tree
/// cannot survive as a lazily-checked value.
void visit(const Value& value, int depth) {
  if (depth > 40) {
    return;
  }
  static_cast<void>(Value::type_name(value.type));
  static_cast<void>(value.is_object());
  static_cast<void>(value.is_string());
  static_cast<void>(value.is_number());
  static_cast<void>(value.is_array());
  for (const auto& member : value.members) {
    static_cast<void>(value.member(member.first));
    visit(member.second, depth + 1);
  }
  static_cast<void>(value.member("Port"));
}

void exercise(std::span<const std::uint8_t> input) {
  const std::string_view text(reinterpret_cast<const char*>(input.data()), input.size());

  try {
    const auto request = parse_http_request(text);
    static_cast<void>(request.query_value("JID"));
    static_cast<void>(request.path.size());
  } catch (const HttpParseError&) {
    // Malformed request line or header: the documented rejection.
  }

  try {
    visit(replace::common::json::parse(text), 0);
  } catch (const JsonError&) {
    // Not a JSON document, or outside the accepted subset.
  }

  try {
    const auto configuration = parse_config(text);
    static_cast<void>(configuration.billing.port);
    static_cast<void>(configuration.billing.whitelist_hosts.size());
    static_cast<void>(configuration.billing.whitelist_ips.size());
    static_cast<void>(configuration.odbc_driver.has_value());
    static_cast<void>(configuration.billing.odbc_driver.has_value());
  } catch (const ConfigError&) {
    // Not a configuration document.
  }

  // The translator accepts almost any text, so the interesting part is the
  // renderer that turns its result back into a string.
  const auto mapping = map_connection_string(text);
  const std::string rendered = to_odbc_string(mapping.entries, mapping.driver);
  static_cast<void>(redact_connection_string(rendered));
  static_cast<void>(mapping.warnings.size());
}

[[nodiscard]] std::vector<std::vector<std::uint8_t>> text_tokens() {
  return {{'G', 'E', 'T', ' '},
          {'H', 'T', 'T', 'P', '/', '1', '.', '1'},
          {'\r', '\n', '\r', '\n'},
          {'?', 'J', 'I', 'D', '='},
          {'{', '}'},
          {'[', ']'},
          {'"', ':', ','},
          {'\\', 'u', 'd', '8', '0', '0'},
          {';'},
          {'=', ' '},
          {'{', ' ', '}'}};
}

}  // namespace

int main(int argc, char** argv) {
  // Unbuffered: a crash must not swallow the lines that say what was running.
  std::setvbuf(stdout, nullptr, _IONBF, 0);

  std::uint64_t iterations = 0;  // 0 = unlimited
  std::string seeds_dir = "tools/fuzz/seeds/text";
  std::string slot_path = "build/fuzz/last_text_input.bin";
  std::uint64_t rng_seed = 1;
  std::string replay_path;
  bool sweep = false;

  for (int index = 1; index < argc; ++index) {
    const std::string_view argument = argv[index];
    const auto value = [&](const char* name) -> const char* {
      if (index + 1 >= argc) {
        std::fprintf(stderr, "%s needs a value\n", name);
        std::exit(2);
      }
      return argv[++index];
    };
    if (argument == "--iterations") {
      iterations = std::strtoull(value("--iterations"), nullptr, 10);
    } else if (argument == "--seeds") {
      seeds_dir = value("--seeds");
    } else if (argument == "--slot") {
      slot_path = value("--slot");
    } else if (argument == "--rng") {
      rng_seed = std::strtoull(value("--rng"), nullptr, 10);
    } else if (argument == "--replay") {
      replay_path = value("--replay");
    } else if (argument == "--sweep") {
      sweep = true;
    } else {
      std::fprintf(stderr, "unknown argument: %s\n", argv[index]);
      return 2;
    }
  }

  if (!replay_path.empty()) {
    const std::vector<std::uint8_t> input = fuzz::read_file(replay_path);
    std::printf("replay: %zu bytes\n", input.size());
    try {
      exercise(input);
    } catch (const std::exception& error) {
      std::printf("unexpected exception during replay: %s\n", error.what());
      return 3;
    }
    std::printf("replay finished without a crash\n");
    return 0;
  }

  std::vector<fuzz::Seed> seeds = fuzz::load_text_seeds(seeds_dir);
  if (seeds.empty()) {
    std::fprintf(stderr, "no seeds found in %s\n", seeds_dir.c_str());
    return 2;
  }
  std::printf("seeds: %zu\n", seeds.size());

  if (sweep) {
    std::size_t escapes = 0;
    for (std::size_t index = 0; index < seeds.size(); ++index) {
      try {
        exercise(seeds[index].bytes);
      } catch (const std::exception& error) {
        ++escapes;
        std::printf("seed %zu %s (%zu bytes): %s\n", index, seeds[index].name.c_str(),
                    seeds[index].bytes.size(), error.what());
      }
    }
    std::printf("sweep: %zu seeds, %zu escaped\n", seeds.size(), escapes);
    return escapes == 0 ? 0 : 3;
  }

  fuzz::CrashSlot slot;
  if (!slot.open(slot_path)) {
    std::fprintf(stderr, "cannot open the crash slot %s\n", slot_path.c_str());
    return 2;
  }
  std::printf("crash slot: %s\n", slot_path.c_str());

  const std::vector<std::vector<std::uint8_t>> tokens = text_tokens();
  fuzz::Rng rng(rng_seed);
  std::uint64_t executed = 0;
  std::uint64_t escapes = 0;
  const std::uint64_t started = static_cast<std::uint64_t>(GetTickCount64());
  while (iterations == 0 || executed < iterations) {
    const std::vector<std::uint8_t> input = fuzz::mutate(rng, seeds, tokens);
    slot.write(input);
    try {
      exercise(input);
    } catch (const std::exception& error) {
      if (escapes < 20) {
        std::printf("escaped exception (%zu-byte input): %s\n", input.size(), error.what());
        const std::string path = "build/fuzz/text-escape-" + std::to_string(escapes) + ".bin";
        std::ofstream dump(path, std::ios::binary);
        dump.write(reinterpret_cast<const char*>(input.data()),
                   static_cast<std::streamsize>(input.size()));
      }
      ++escapes;
    }
    ++executed;
    if (executed % 100000 == 0) {
      const std::uint64_t elapsed_ms = static_cast<std::uint64_t>(GetTickCount64()) - started;
      const double rate = elapsed_ms == 0 ? 0.0
                                          : static_cast<double>(executed) * 1000.0 /
                                                static_cast<double>(elapsed_ms);
      std::printf("iterations: %llu  escapes: %llu  rate: %.0f/s\n",
                  static_cast<unsigned long long>(executed),
                  static_cast<unsigned long long>(escapes), rate);
    }
  }
  std::printf("done: %llu iterations, %llu escapes in %llums\n",
              static_cast<unsigned long long>(executed),
              static_cast<unsigned long long>(escapes),
              static_cast<unsigned long long>(GetTickCount64()) - started);
  return escapes == 0 ? 0 : 3;
}
