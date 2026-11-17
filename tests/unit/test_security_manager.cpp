#include "common/net/packet.hpp"
#include "common/net/security_manager.hpp"
#include "common/net/transfer_buffer.hpp"
#include "common/rng.hpp"
#include "fixtures.hpp"
#include "sha256.hpp"
#include "test_framework.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace {

using replace::common::Packet;
using replace::common::RandomSource;
using replace::common::SecurityException;
using replace::common::SecurityFlags;
using replace::common::SecurityManager;
using replace::common::TransferBuffer;
using replace::testing::Fixture;
using replace::testing::sha256_hex_le32;

[[nodiscard]] std::uint16_t le16_at(std::span<const std::uint8_t> bytes) {
  return static_cast<std::uint16_t>(bytes[0] | (static_cast<std::uint16_t>(bytes[1]) << 8));
}

[[nodiscard]] std::uint32_t le32_at(std::span<const std::uint8_t> bytes) {
  return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
         (static_cast<std::uint32_t>(bytes[2]) << 16) |
         (static_cast<std::uint32_t>(bytes[3]) << 24);
}

[[nodiscard]] std::uint64_t le64_at(std::span<const std::uint8_t> bytes) {
  return static_cast<std::uint64_t>(le32_at(bytes)) |
         (static_cast<std::uint64_t>(le32_at(bytes.subspan(4))) << 32);
}

[[nodiscard]] std::vector<std::uint8_t> to_vector(std::span<const std::uint8_t> span) {
  return std::vector<std::uint8_t>(span.begin(), span.end());
}

/// Mirrors the generator's `MakeSecurityManager`: explicit private state, no
/// randomness, no queued packets.
[[nodiscard]] SecurityFlags flags_of(bool blowfish, bool security_bytes) {
  SecurityFlags flags;
  flags.none = static_cast<std::uint8_t>((blowfish || security_bytes) ? 0 : 1);
  flags.blowfish = static_cast<std::uint8_t>(blowfish ? 1 : 0);
  flags.security_bytes = static_cast<std::uint8_t>(security_bytes ? 1 : 0);
  return flags;
}

/// A source that never advances: handshake material must not be drawn in tests
/// that drive the state machine deterministically.
class FixedRandomSource final : public RandomSource {
 public:
  explicit FixedRandomSource(std::uint8_t value) : value_(value) {}
  void next_bytes(std::span<std::uint8_t> destination) override {
    for (std::uint8_t& byte : destination) {
      byte = value_;
    }
  }

 private:
  std::uint8_t value_;
};

}  // namespace

TEST_CASE("SHA-256 helper matches published vectors") {
  using replace::testing::sha256_hex;
  const std::string abc = "abc";
  CHECK_EQ(sha256_hex(std::span<const std::uint8_t>(
               reinterpret_cast<const std::uint8_t*>(abc.data()), abc.size())),
           std::string("BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD"));
  const std::string empty;
  CHECK_EQ(sha256_hex(std::span<const std::uint8_t>(
               reinterpret_cast<const std::uint8_t*>(empty.data()), empty.size())),
           std::string("E3B0C44298FC1C149AFBF4C8996FB92427AE41E4649B934CA495991B7852B855"));
}

TEST_CASE("Security table matches the generated C# table") {
  const Fixture fixture("security_table.txt");
  const auto& table = SecurityManager::security_table();

  CHECK_EQ(le32_at(fixture["security_table.length"]), static_cast<std::uint32_t>(table.size()));

  const std::uint32_t indices[] = {0, 1, 2, 3, 0x8000, 0x8001, 0x8002, 0x8003, 0xFFFC, 0xFFFD,
                                   0xFFFE, 0xFFFF};
  for (const std::uint32_t index : indices) {
    char key[32]{};
    std::snprintf(key, sizeof(key), "security_table.entry.%04x", static_cast<unsigned>(index));
    const std::vector<std::uint8_t>& expected = fixture[key];
    std::vector<std::uint8_t> actual(4);
    const std::uint32_t entry = table[static_cast<std::size_t>(index)];
    actual[0] = static_cast<std::uint8_t>(entry & 0xFF);
    actual[1] = static_cast<std::uint8_t>((entry >> 8) & 0xFF);
    actual[2] = static_cast<std::uint8_t>((entry >> 16) & 0xFF);
    actual[3] = static_cast<std::uint8_t>((entry >> 24) & 0xFF);
    CHECK_EQ(actual, expected);
  }

  // The fixture stores the digest as its 32 raw bytes, zero-padded to a fixed
  // 64-byte column, so compare the digest prefix only.
  const std::vector<std::uint8_t>& expected_digest = fixture["security_table.sha256"];
  CHECK(expected_digest.size() >= 32);
  const std::string actual_digest = sha256_hex_le32(table);
  std::vector<std::uint8_t> actual_bytes(32, 0);
  const auto digit = [](char value) -> std::uint8_t {
    return static_cast<std::uint8_t>(value <= '9' ? value - '0' : value - 'A' + 10);
  };
  for (std::size_t index = 0; index < actual_bytes.size() * 2; index += 2) {
    actual_bytes[index / 2] =
        static_cast<std::uint8_t>((digit(actual_digest[index]) << 4) | digit(actual_digest[index + 1]));
  }
  CHECK_EQ(actual_bytes,
           std::vector<std::uint8_t>(expected_digest.begin(), expected_digest.begin() + 32));
}

TEST_CASE("GenerateValue matches the C# fold") {
  const Fixture fixture("primitives.txt");
  const std::uint32_t inputs[] = {0u, 1u, 2u, 0xFFFFFFFFu, 0x9ABFB3B6u, 0x12345678u};

  for (const std::uint32_t input : inputs) {
    char key[48]{};
    std::snprintf(key, sizeof(key), "generate_value.output.%08x", input);
    const std::uint32_t expected = le32_at(fixture[key]);
    std::uint32_t value = input;
    CHECK_EQ(SecurityManager::generate_value(value), expected);
    CHECK_EQ(value, expected);
  }
}

TEST_CASE("SetupCountByte and GenerateCountByte match the golden sequence") {
  const Fixture fixture("primitives.txt");
  const std::uint32_t seeds[] = {0u, 1u, 0x9ABFB3B6u, 0xDEADBEEFu};

  for (const std::uint32_t seed : seeds) {
    SecurityManager manager;
    manager.setup_count_byte(seed);

    char key[64]{};
    std::snprintf(key, sizeof(key), "count_byte.seed.%08x.seeds", seed);
    CHECK_EQ(to_vector(manager.count_byte_seeds()), fixture[key]);

    std::snprintf(key, sizeof(key), "count_byte.seed.%08x.sequence", seed);
    std::vector<std::uint8_t> sequence(16);
    for (std::uint8_t& entry : sequence) {
      entry = manager.generate_count_byte(true);
    }
    CHECK_EQ(sequence, fixture[key]);

    std::snprintf(key, sizeof(key), "count_byte.seed.%08x.without_update", seed);
    std::vector<std::uint8_t> repeated(4);
    for (std::uint8_t& entry : repeated) {
      entry = manager.generate_count_byte(false);
    }
    CHECK_EQ(repeated, fixture[key]);
  }
}

TEST_CASE("GenerateCheckByte matches the golden CRC bytes") {
  const Fixture fixture("primitives.txt");
  const char* names[] = {"empty", "ascii_hello", "bytes_00_to_0f", "pattern_300"};

  for (const char* name : names) {
    SecurityManager manager;
    manager.set_crc_seed(0xA5u);
    const std::vector<std::uint8_t>& input = fixture[std::string("check_byte.") + name + ".input"];
    const std::vector<std::uint8_t> expected =
        fixture[std::string("check_byte.") + name + ".value"];
    CHECK_EQ(manager.generate_check_byte(input, 0, input.size()), expected[0]);
  }
}

TEST_CASE("G_pow_X_mod_P matches the golden modular exponentiations") {
  const Fixture fixture("primitives.txt");
  struct Case {
    std::uint32_t p;
    std::uint32_t x;
    std::uint32_t g;
  };
  const Case cases[] = {
      {0x7FFFFFFFu, 0u, 0x7FFFFFFFu},
      {0x7FFFFFFFu, 0x12345678u, 0x12345678u},
      {0x7FFFFFFFu, 1u, 2u},
      {0x7FFFFFFFu, 0x0BADF00Du, 0x00C0FFEEu},
  };

  for (const Case& entry : cases) {
    char key[80]{};
    std::snprintf(key, sizeof(key), "g_pow_x_mod_p.p%08x.x%08x.g%08x", entry.p, entry.x, entry.g);
    CHECK_EQ(SecurityManager::g_pow_x_mod_p(entry.p, entry.x, entry.g), le32_at(fixture[key]));
  }
}

TEST_CASE("KeyTransformValue matches the golden transforms") {
  const Fixture fixture("primitives.txt");
  struct Case {
    std::uint64_t value;
    std::uint32_t key;
    std::uint8_t key_byte;
  };
  const Case cases[] = {
      {0x0123456789ABCDEFULL, 0xDEADBEEFu, 0x03},
      {0ULL, 0u, 0x00},
      {0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFu, 0xFF},
  };

  for (const Case& entry : cases) {
    char key[80]{};
    std::snprintf(key, sizeof(key), "key_transform.v%016llx.k%08x.b%02x",
                  static_cast<unsigned long long>(entry.value), entry.key, entry.key_byte);
    std::uint64_t value = entry.value;
    SecurityManager::key_transform_value(value, entry.key, entry.key_byte);
    CHECK_EQ(value, le64_at(fixture[key]));
  }
}

TEST_CASE("FormatPacket matches every golden mode") {
  const Fixture fixture("format_packet.txt");
  const auto opcode = static_cast<std::uint16_t>(le16_at(fixture["format_packet.opcode"]));
  const std::vector<std::uint8_t>& payload = fixture["format_packet.payload"];

  {
    SecurityManager manager;
    manager.set_test_state(flags_of(false, false), 0, 0, 0, false, false);
    CHECK_EQ(manager.format_packet(opcode, payload, false), fixture["format_packet.plain"]);
  }

  {
    const std::uint32_t seed_count = le32_at(fixture["format_packet.security_bytes.seed_count"]);
    const std::uint32_t crc_seed = le32_at(fixture["format_packet.security_bytes.crc_seed"]);
    SecurityManager manager;
    manager.set_test_state(flags_of(false, true), 0, seed_count, crc_seed, false, false);
    CHECK_EQ(manager.format_packet(opcode, payload, true),
             fixture["format_packet.security_bytes"]);
  }

  {
    const std::uint64_t key = le64_at(fixture["format_packet.blowfish.key"]);
    SecurityManager manager;
    manager.set_test_state(flags_of(true, false), key, 0, 0, false, false);
    CHECK_EQ(manager.format_packet(opcode, payload, true), fixture["format_packet.blowfish"]);
  }

  {
    const std::uint64_t key =
        le64_at(fixture["format_packet.encrypted_security_bytes.key"]);
    const std::uint32_t seed_count =
        le32_at(fixture["format_packet.encrypted_security_bytes.seed_count"]);
    const std::uint32_t crc_seed =
        le32_at(fixture["format_packet.encrypted_security_bytes.crc_seed"]);
    SecurityManager manager;
    manager.set_test_state(flags_of(true, true), key, seed_count, crc_seed, false, false);
    CHECK_EQ(manager.format_packet(opcode, payload, true),
             fixture["format_packet.encrypted_security_bytes"]);
  }
}

TEST_CASE("FormatPacket rejects payloads of 0x8000 bytes or more") {
  SecurityManager manager;
  manager.set_test_state(flags_of(false, false), 0, 0, 0, false, false);
  const std::vector<std::uint8_t> payload(0x8000, 0x5A);

  bool threw = false;
  try {
    static_cast<void>(manager.format_packet(0x600D, payload, false));
  } catch (const SecurityException& error) {
    threw = std::string(error.what()) == "SecurityManager::FormatPacket->Payload is too large!";
  }
  CHECK(threw);
}

TEST_CASE("Massive packets split, frame, and reassemble like C#") {
  const Fixture fixture("massive.txt");

  for (const int length : {4088, 4089, 4090}) {
    const std::string prefix = "massive.p" + std::to_string(length);
    const std::vector<std::uint8_t>& payload = fixture[prefix + ".payload"];

    SecurityManager sender;
    sender.set_test_state(flags_of(false, false), 0, 0, 0, false, true);
    Packet packet(0x600D, false, true);
    packet.write_bytes(payload);
    sender.send(std::move(packet));

    const std::vector<SecurityManager::Outgoing> buffers = sender.transfer_outgoing();
    CHECK_EQ(buffers.size(), std::size_t{1});
    CHECK_EQ(to_vector(buffers[0].buffer.window()), fixture[prefix + ".stream"]);

    const std::vector<std::uint8_t>& frame_lengths = fixture[prefix + ".frame_lengths"];
    std::vector<std::vector<std::uint8_t>> frames;
    std::size_t offset = 0;
    for (std::size_t index = 0; index < frame_lengths.size(); index += 2) {
      const std::size_t size = le16_at(std::span<const std::uint8_t>(frame_lengths).subspan(index));
      frames.emplace_back(fixture[prefix + ".stream"].begin() + static_cast<std::ptrdiff_t>(offset),
                          fixture[prefix + ".stream"].begin() +
                              static_cast<std::ptrdiff_t>(offset + size));
      offset += size;
    }
    CHECK_EQ(offset, fixture[prefix + ".stream"].size());

    for (std::size_t index = 0; index < frames.size(); ++index) {
      CHECK_EQ(frames[index], fixture[prefix + ".frame." + std::to_string(index)]);
    }

    SecurityManager receiver;
    receiver.set_test_state(flags_of(false, false), 0, 0, 0, false, false);
    for (std::size_t index = 0; index < frames.size(); ++index) {
      receiver.recv(TransferBuffer(frames[index], 0, frames[index].size(), true));

      const std::string remaining_key =
          prefix + ".after_part." + std::to_string(index) + ".remaining";
      CHECK_EQ(receiver.massive_count(), le16_at(fixture[remaining_key]));

      const std::string accumulated_key =
          prefix + ".after_part." + std::to_string(index) + ".accumulated";
      const std::vector<std::uint8_t>& expected_accumulated = fixture[accumulated_key];
      const Packet* partial = receiver.massive_packet();
      // C# recorded an empty array both for "no packet yet" and for a header
      // that has not received a data part, so compare the accumulated bytes.
      const std::vector<std::uint8_t> accumulated =
          partial == nullptr ? std::vector<std::uint8_t>{} : to_vector(partial->bytes());
      CHECK_EQ(accumulated, expected_accumulated);
    }

    const std::vector<Packet> delivered = receiver.transfer_incoming();
    CHECK_EQ(delivered.size(), std::size_t{1});
    CHECK_EQ(delivered[0].opcode(), static_cast<std::uint16_t>(0x600D));
    CHECK_EQ(to_vector(delivered[0].bytes()), fixture[prefix + ".assembled"]);
  }
}

TEST_CASE("Recv rejects a massive payload that exceeds the 8 MiB cap") {
  // D-30: endless mode-0 continuation frames must not grow the buffer forever.
  constexpr std::size_t kMassiveCap = 8 * 1024 * 1024;
  constexpr std::size_t kPartData = 0x7FFE;  // 0x7FFF frame payload minus the mode byte

  SecurityManager receiver;
  receiver.set_test_state(flags_of(false, false), 0, 0, 0, false, false);

  // Mode 1 starts the message: mode, part count, contained opcode.
  const std::vector<std::uint8_t> header{1, 0xFF, 0xFF, 0x0D, 0x60};
  const std::vector<std::uint8_t> header_frame = receiver.format_packet(0x600D, header, false);
  receiver.recv(header_frame, 0, header_frame.size());
  CHECK_EQ(receiver.massive_count(), static_cast<std::uint16_t>(0xFFFF));

  // Mode 0 continuation parts, each at the maximum frame payload size.
  std::vector<std::uint8_t> part(kPartData + 1, 0x5A);
  part[0] = 0;
  const std::vector<std::uint8_t> part_frame = receiver.format_packet(0x600D, part, false);

  const std::size_t frames_before_cap = kMassiveCap / kPartData;
  for (std::size_t index = 0; index < frames_before_cap; ++index) {
    receiver.recv(part_frame, 0, part_frame.size());
  }
  const Packet* accumulated = receiver.massive_packet();
  CHECK(accumulated != nullptr);
  if (accumulated != nullptr) {
    CHECK_EQ(accumulated->bytes().size(), frames_before_cap * kPartData);
  }

  bool threw = false;
  try {
    receiver.recv(part_frame, 0, part_frame.size());
  } catch (const SecurityException& error) {
    threw = std::string(error.what()) ==
            "SecurityManager::Recv->The massive packet exceeds the 8 MiB limit.";
  }
  CHECK(threw);
}

TEST_CASE("Recv rejects a 0x600D frame shorter than its mode") {
  // D-34: a truncated mode header must raise the decoder's own exception, not
  // the packet layer's range error.
  SecurityManager receiver;
  receiver.set_test_state(flags_of(false, false), 0, 0, 0, false, false);

  const auto truncated = [&](const std::vector<std::uint8_t>& payload) {
    const std::vector<std::uint8_t> frame = receiver.format_packet(0x600D, payload, false);
    try {
      receiver.recv(frame, 0, frame.size());
    } catch (const SecurityException& error) {
      return std::string(error.what()) == "SecurityManager::Recv->Truncated 0x600D packet.";
    }
    return false;
  };

  CHECK(truncated({}));                    // no mode byte at all
  CHECK(truncated({1}));                   // mode 1 without its ushorts
  CHECK(truncated({1, 0x02, 0x00, 0x0D})); // mode 1 one byte short
}

TEST_CASE("Recv rejects a 0x5000 frame shorter than its flags announce") {
  // D-35: a handshake body that announces fields it does not carry must raise
  // the decoder's own exception, not the packet layer's range error.
  SecurityManager receiver;
  receiver.set_test_state(flags_of(false, false), 0, 0, 0, false, false);

  const auto truncated = [&](const std::vector<std::uint8_t>& payload) {
    const std::vector<std::uint8_t> frame = receiver.format_packet(0x5000, payload, false);
    try {
      receiver.recv(frame, 0, frame.size());
    } catch (const SecurityException& error) {
      return std::string(error.what()) ==
             "SecurityManager::Handshake->Truncated handshake packet.";
    }
    return false;
  };

  CHECK(truncated({}));   // no flag byte at all
  CHECK(truncated({0x02}));  // blowfish announced, no key behind it
  CHECK(truncated({0x04}));  // security bytes announced, no seed pair behind it
  CHECK(truncated({0x08}));  // handshake announced, no key material behind it
}

TEST_CASE("Server role queues 0x5000 flag 0x01 and waits for 0x9000") {
  FixedRandomSource source(0x5A);
  SecurityManager manager(source);
  manager.generate_security(false, false, false);

  const std::vector<SecurityManager::Outgoing> outgoing = manager.transfer_outgoing();
  CHECK_EQ(outgoing.size(), std::size_t{1});
  // 0x5000 with no security: the whole packet is the opcode plus the flag byte.
  CHECK_EQ(to_vector(outgoing[0].buffer.window()),
           (std::vector<std::uint8_t>{0x01, 0x00, 0x00, 0x50, 0x00, 0x00, 0x01}));
  CHECK_EQ(outgoing[0].packet.opcode(), static_cast<std::uint16_t>(0x5000));

  // Nothing else may leave the socket before the peer answers.
  Packet pending(0x6003);
  pending.write_uint(0);
  manager.send(std::move(pending));
  CHECK(manager.transfer_outgoing().empty());

  // A non-handshake opcode before acceptance is fatal.
  Packet early(0x6003);
  early.write_uint(0);
  early.lock();
  std::vector<std::uint8_t> early_frame{0x04, 0x00, 0x03, 0x60, 0x00, 0x00, 0, 0, 0, 0};
  bool threw = false;
  try {
    manager.recv(early_frame, 0, early_frame.size());
  } catch (const SecurityException& error) {
    threw = std::string(error.what()) ==
            "SecurityManager::Recv->The client has not accepted the handshake.";
  }
  CHECK(threw);

  CHECK_EQ(manager.transfer_incoming().size(), std::size_t{0});
}

TEST_CASE("Server role accepts 0x9000 and rejects duplicates") {
  FixedRandomSource source(0x11);
  SecurityManager manager(source);
  manager.generate_security(false, false, false);
  CHECK_EQ(manager.transfer_outgoing().size(), std::size_t{1});

  const std::vector<std::uint8_t> accepted{0x00, 0x00, 0x00, 0x90, 0x00, 0x00};
  manager.recv(accepted, 0, accepted.size());

  const std::vector<Packet> incoming = manager.transfer_incoming();
  CHECK_EQ(incoming.size(), std::size_t{1});
  CHECK_EQ(incoming[0].opcode(), static_cast<std::uint16_t>(0x9000));

  bool threw = false;
  try {
    manager.recv(accepted, 0, accepted.size());
  } catch (const SecurityException&) {
    threw = true;
  }
  CHECK(threw);
}

TEST_CASE("Send rejects handshake opcodes") {
  SecurityManager manager;
  bool threw = false;
  try {
    manager.send(Packet(0x5000));
  } catch (const SecurityException& error) {
    threw = std::string(error.what()) ==
            "SecurityManager::Send->Handshake packets cannot be sent through this function.";
  }
  CHECK(threw);
}

TEST_CASE("Recv and TransferOutgoing round-trip a plain packet") {
  SecurityManager manager;
  manager.set_test_state(flags_of(false, false), 0, 0, 0, false, true);

  Packet payload(0x631B);
  payload.write_uint(0xDEADBEEF);
  const std::vector<std::uint8_t> payload_bytes = to_vector(payload.bytes());
  manager.send(std::move(payload));

  const std::vector<SecurityManager::Outgoing> outgoing = manager.transfer_outgoing();
  CHECK_EQ(outgoing.size(), std::size_t{1});
  const std::vector<std::uint8_t> frame = to_vector(outgoing[0].buffer.window());
  CHECK_EQ(frame.size(), payload_bytes.size() + 6);

  SecurityManager receiver;
  receiver.set_test_state(flags_of(false, false), 0, 0, 0, false, true);
  receiver.recv(frame, 0, frame.size());

  const std::vector<Packet> incoming = receiver.transfer_incoming();
  CHECK_EQ(incoming.size(), std::size_t{1});
  CHECK_EQ(incoming[0].opcode(), static_cast<std::uint16_t>(0x631B));
  CHECK_EQ(to_vector(incoming[0].bytes()), payload_bytes);
}

TEST_CASE("Recv buffers a split packet until it is complete") {
  SecurityManager manager;
  manager.set_test_state(flags_of(false, false), 0, 0, 0, false, true);

  Packet payload(0x6100);
  payload.write_uint(0x01020304);
  const std::vector<std::uint8_t> payload_bytes = to_vector(payload.bytes());
  manager.send(std::move(payload));
  const std::vector<std::uint8_t> frame =
      to_vector(manager.transfer_outgoing().at(0).buffer.window());

  SecurityManager receiver;
  receiver.set_test_state(flags_of(false, false), 0, 0, 0, false, true);
  receiver.recv(frame, 0, 3);
  CHECK_EQ(receiver.transfer_incoming().size(), std::size_t{0});

  // `Recv(byte[], offset, length)` builds `TransferBuffer(buffer, offset, length)` and then
  // takes `size - offset` bytes, so the caller always passes offset 0. Pass the
  // tail as its own buffer.
  receiver.recv(std::span<const std::uint8_t>(frame).subspan(3), 0, frame.size() - 3);
  const std::vector<Packet> incoming = receiver.transfer_incoming();
  CHECK_EQ(incoming.size(), std::size_t{1});
  CHECK_EQ(to_vector(incoming[0].bytes()), payload_bytes);
}

TEST_CASE("Deterministic random source is reproducible and independent of order") {
  replace::common::DeterministicRandomSource first(0x1234);
  replace::common::DeterministicRandomSource second(0x1234);

  CHECK_EQ(first.next_u64(), second.next_u64());
  CHECK_EQ(first.next_u32(), second.next_u32());
  CHECK_EQ(first.next_u16(), second.next_u16());
  CHECK_EQ(first.next_u8(), second.next_u8());
}

namespace {

/// Delivery helper: drains one side's outgoing buffers into the other side.
void pump(SecurityManager& from, SecurityManager& to) {
  for (const SecurityManager::Outgoing& outgoing : from.transfer_outgoing()) {
    const std::span<const std::uint8_t> bytes = outgoing.buffer.window();
    to.recv(bytes, 0, bytes.size());
  }
}

}  // namespace

TEST_CASE("Full handshake with blowfish and security bytes completes in both roles") {
  replace::common::DeterministicRandomSource initiator_random(0xA5A5A5A5ULL);
  replace::common::DeterministicRandomSource responder_random(0x5A5A5A5AULL);

  // Role 1: the certification-server role (client_security == true after
  // GenerateSecurity). Role 2: the peer that answers.
  SecurityManager initiator(initiator_random);
  SecurityManager responder(responder_random);
  initiator.generate_security(true, true, true);

  // 1. Initiator -> responder: 0x5000 carrying the security flag and material.
  pump(initiator, responder);
  CHECK_EQ(responder.transfer_incoming().size(), std::size_t{1});

  // 2. Responder -> initiator: 0x5000 challenge (B, encrypted client key).
  pump(responder, initiator);

  // 3. Initiator -> responder: 0x5000 challenge response.
  pump(initiator, responder);

  // 4. Responder -> initiator: 0x9000 accepted, then 0x2001 identity.
  pump(responder, initiator);

  const std::vector<Packet> accepted = initiator.transfer_incoming();
  CHECK_EQ(accepted.size(), std::size_t{3});
  if (accepted.size() == 3) {
    CHECK_EQ(accepted[0].opcode(), static_cast<std::uint16_t>(0x5000));
    CHECK_EQ(accepted[1].opcode(), static_cast<std::uint16_t>(0x9000));
    CHECK_EQ(accepted[2].opcode(), static_cast<std::uint16_t>(0x2001));
  }
  CHECK_EQ(responder.transfer_incoming().size(), std::size_t{1});  // the 0x5000 challenge response

  // After acceptance both sides can carry encrypted traffic. 0x6100 is in the
  // default encrypted-opcode list, so it is Blowfish-encrypted on the wire.
  Packet payload(0x6100);
  payload.write_uint(0x0BADF00D);
  const std::vector<std::uint8_t> payload_bytes = to_vector(payload.bytes());
  responder.send(Packet(payload));  // copy: `send` takes ownership

  const std::vector<SecurityManager::Outgoing> frames = responder.transfer_outgoing();
  CHECK_EQ(frames.size(), std::size_t{1});
  const std::vector<std::uint8_t> frame = to_vector(frames[0].buffer.window());
  // Size field bit 15 marks the physical encryption.
  CHECK_EQ((frame[1] & 0x80) != 0, true);

  const std::span<const std::uint8_t> frame_span(frame);
  initiator.recv(frame_span, 0, frame.size());
  const std::vector<Packet> delivered = initiator.transfer_incoming();
  CHECK_EQ(delivered.size(), std::size_t{1});
  if (delivered.size() == 1) {
    CHECK_EQ(delivered[0].opcode(), static_cast<std::uint16_t>(0x6100));
    CHECK_EQ(to_vector(delivered[0].bytes()), payload_bytes);
  }
}

TEST_CASE("Repeated handshakes and packets stay stable") {
  for (int round = 0; round < 32; ++round) {
    replace::common::DeterministicRandomSource initiator_random(
        static_cast<std::uint64_t>(0x1000 + round));
    replace::common::DeterministicRandomSource responder_random(
        static_cast<std::uint64_t>(0x2000 + round));

    SecurityManager initiator(initiator_random);
    SecurityManager responder(responder_random);
    initiator.generate_security(true, true, true);

    pump(initiator, responder);
    pump(responder, initiator);
    pump(initiator, responder);
    pump(responder, initiator);

    for (int index = 0; index < 8; ++index) {
      Packet packet(0x631B);
      packet.write_uint(static_cast<std::uint32_t>(round * 8 + index));
      responder.send(std::move(packet));
      pump(responder, initiator);
    }

    CHECK_EQ(responder.transfer_incoming().size(), std::size_t{2});
    const std::vector<Packet> received = initiator.transfer_incoming();
    CHECK_EQ(received.size(), std::size_t{11});  // 0x5000, 0x9000, 0x2001, then eight payloads
    if (received.size() == 11) {
      for (int index = 0; index < 8; ++index) {
        CHECK_EQ(received[static_cast<std::size_t>(3 + index)].opcode(),
                 static_cast<std::uint16_t>(0x631B));
      }
    }
  }
}
