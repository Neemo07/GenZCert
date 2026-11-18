// Fuzzer T1: the raw wire entry point of the certification protocol.
//
// Feeds arbitrary bytes into `SecurityManager::recv`, then drains the decoded
// packets and the queued outgoing frames. Anything that reaches the packet
// reader has passed framing and (when the state says so) the checksum, so this
// harness exercises the decoder, the massive reassembly, and the accessors the
// handlers use.
//
// Expected exceptions (`SecurityException`, `PacketException`) are the design's
// way of rejecting input: the harness catches them and moves on. Only memory
// errors, hangs, and uncaught exits are findings.
//
// Usage:
//   fuzz_t1_security.exe [--iterations N] [--seeds DIR] [--slot FILE]
//                        [--rng SEED] [--replay FILE]
//
// With no `--iterations`, the loop runs until interrupted and prints progress.

#include "fuzz_common.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "common/net/packet.hpp"
#include "common/net/security_manager.hpp"
#include "common/net/transfer_buffer.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using replace::common::Packet;
using replace::common::PacketException;
using replace::common::SecurityException;
using replace::common::SecurityFlags;
using replace::common::SecurityManager;

/// One connection state to run the same bytes through.
struct Variant final {
  SecurityFlags flags;
  std::uint64_t blowfish_key;
  std::uint32_t seed_count;
  std::uint32_t crc_seed;
  bool accepted_handshake;
};

[[nodiscard]] SecurityFlags flags_of(bool blowfish, bool security_bytes) {
  SecurityFlags flags;
  flags.none = static_cast<std::uint8_t>((blowfish || security_bytes) ? 0 : 1);
  flags.blowfish = static_cast<std::uint8_t>(blowfish ? 1 : 0);
  flags.security_bytes = static_cast<std::uint8_t>(security_bytes ? 1 : 0);
  return flags;
}

/// Plaintext before and after the handshake, then the Blowfish paths with and
/// without the security bytes, which is where decryption of arbitrary
/// ciphertext runs.
const Variant kVariantTable[] = {
    {SecurityFlags{}, 0, 0, 0, true},
    {SecurityFlags{}, 0, 0, 0, false},
    {flags_of(true, false), 0x0123456789ABCDEFull, 0, 0, true},
    {flags_of(true, true), 0x0123456789ABCDEFull, 0x00A5u, 0x12345678u, true},
};

void exercise(std::span<const std::uint8_t> input) {
  for (const Variant& variant : kVariantTable) {
    // Encrypted frames are bounded in practice (a massive payload cannot be
    // encrypted), and Blowfish over a megabyte costs seconds; skip those pairs
    // rather than let them dominate the campaign. Bytes without the encrypted
    // bit in the header cannot reach the decrypt path either.
    if (variant.flags.blowfish == 1 &&
        (input.size() > 4096 || input.size() < 2 || (input[1] & 0x80u) == 0)) {
      continue;
    }
    SecurityManager manager;
    manager.set_test_state(variant.flags, variant.blowfish_key, variant.seed_count,
                           variant.crc_seed, false, variant.accepted_handshake);
    try {
      manager.recv(input, 0, input.size());
    } catch (const SecurityException&) {
      return;
    } catch (const PacketException&) {
      return;
    }
    try {
      for (const Packet& packet : manager.transfer_incoming()) {
        // Touch the accessors the handlers use so a bad state shows up here.
        static_cast<void>(packet.opcode());
        static_cast<void>(packet.bytes().size());
        static_cast<void>(packet.encrypted());
        static_cast<void>(packet.bytes());
      }
      for (const auto& outgoing : manager.transfer_outgoing()) {
        static_cast<void>(outgoing.buffer.length());
      }
    } catch (const SecurityException&) {
      return;
    } catch (const PacketException&) {
      return;
    }
  }
}

[[nodiscard]] std::vector<std::vector<std::uint8_t>> protocol_tokens() {
  // Little-endian opcodes and framing bytes that matter to this decoder.
  return {{0x05, 0x00},
          {0x0D, 0x60},
          {0x05, 0x00, 0x0D, 0x60},
          {0x1C, 0x63},
          {0x03, 0x60},
          {0x0D, 0x60, 0xFF, 0xFF, 0xFF, 0x0F},
          {0xFF, 0xFF, 0xFF, 0xFF},
          {0x00, 0x00, 0x00, 0x00},
          {0x0D, 0x60, 0x00, 0x00, 0x00, 0x00}};
}

}  // namespace

int main(int argc, char** argv) {
  // Unbuffered: a crash must not swallow the lines that say what was running.
  std::setvbuf(stdout, nullptr, _IONBF, 0);

  std::uint64_t iterations = 0;  // 0 = unlimited
  std::string seeds_dir = "tests/golden";
  std::string slot_path = "build/fuzz/last_input.bin";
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

  if (!replay_path.empty()) {    const std::vector<std::uint8_t> input = fuzz::read_file(replay_path);
    std::printf("replay: %zu bytes\n", input.size());
    try {
      exercise(input);
    } catch (const std::exception& error) {
      std::printf("uncaught exception during replay: %s\n", error.what());
      return 3;
    }
    std::printf("replay finished without a crash\n");
    return 0;
  }

  std::vector<fuzz::Seed> seeds = fuzz::load_seeds(seeds_dir);
  if (seeds.empty()) {
    std::fprintf(stderr, "no seeds found in %s\n", seeds_dir.c_str());
    return 2;
  }
  std::printf("seeds: %zu\n", seeds.size());

  if (sweep) {
    // Runs every recorded fixture once: a seed that escapes an exception is a
    // real recorded C# frame the port cannot decode, which matters more than
    // any mutation.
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

  const std::vector<std::vector<std::uint8_t>> tokens = protocol_tokens();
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
      // An exception type the decoder does not throw for bad input is a
      // robustness finding of its own: report the first few and keep going.
      if (escapes < 20) {
        std::printf("escaped exception (%zu-byte input): %s\n", input.size(), error.what());
        const std::string path = "build/fuzz/escape-" + std::to_string(escapes) + ".bin";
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
      std::printf("iterations: %llu  rate: %.0f/s\n",
                  static_cast<unsigned long long>(executed), rate);
      std::fflush(stdout);
    }
  }
  std::printf("done: %llu iterations in %llums\n", static_cast<unsigned long long>(executed),
              static_cast<unsigned long long>(GetTickCount64()) - started);
  return 0;
}
