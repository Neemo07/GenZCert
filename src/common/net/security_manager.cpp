#include "common/net/security_manager.hpp"

#include "common/util/endian.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace replace::common {
namespace {

#include "common/crypto/security_table.inc"

constexpr std::size_t kReceiveBufferLength = 8192;
constexpr std::size_t kMassiveChunkSize = 4089;
/// D-30: the C# original accumulated 0x600D continuation parts without a
/// limit, so a peer could grow the buffer until the process died.
constexpr std::size_t kMassivePayloadCap = 8 * 1024 * 1024;

/// `Buffer.BlockCopy` for possibly overlapping byte ranges.
void copy_bytes(std::span<const std::uint8_t> source, std::span<std::uint8_t> destination,
                std::size_t count) {
  if (count == 0) {
    return;
  }
  if (count > source.size() || count > destination.size()) {
    throw std::out_of_range("SecurityManager: buffer copy exceeds its range");
  }
  std::memmove(destination.data(), source.data(), count);
}

[[nodiscard]] std::uint64_t make_long_long(std::uint32_t low, std::uint32_t high) noexcept {
  return (static_cast<std::uint64_t>(high) << 32) | static_cast<std::uint64_t>(low);
}

/// C# `opcode.ToString("X4")` for the exception messages.
[[nodiscard]] std::string hex_code_of(std::uint16_t opcode) {
  static constexpr char kDigits[] = "0123456789ABCDEF";
  std::string text(4, '0');
  text[0] = kDigits[(opcode >> 12) & 0xF];
  text[1] = kDigits[(opcode >> 8) & 0xF];
  text[2] = kDigits[(opcode >> 4) & 0xF];
  text[3] = kDigits[opcode & 0xF];
  return text;
}

[[nodiscard]] std::array<std::uint8_t, 8> u64_bytes(std::uint64_t value) noexcept {
  std::array<std::uint8_t, 8> bytes{};
  store_le64(bytes.data(), value);
  return bytes;
}

/// Key bytes in the order `KeyTransformValue` consumes them.
[[nodiscard]] std::array<std::uint8_t, 8> key_transform_key_bytes(
    std::uint32_t key, std::uint8_t key_byte) noexcept {
  const auto low = static_cast<std::uint16_t>(key & 0xFFFF);
  const auto high = static_cast<std::uint16_t>((key >> 16) & 0xFFFF);
  const std::uint8_t low_low = static_cast<std::uint8_t>(low & 0xFF);
  const std::uint8_t low_high = static_cast<std::uint8_t>((low >> 8) & 0xFF);
  const std::uint8_t high_low = static_cast<std::uint8_t>(high & 0xFF);
  const std::uint8_t high_high = static_cast<std::uint8_t>((high >> 8) & 0xFF);
  static_cast<void>(key_byte);
  return {low_low, low_high, high_low, high_high, low_low, low_high, high_low, high_high};
}

/// A handshake body must hold every field its flags announce. Rejected here so
/// a short frame cannot surface as the packet layer's range error (D-35).
void require_handshake_length(const Packet& packet, std::size_t minimum) {
  if (packet.bytes().size() < minimum) {
    throw SecurityException("SecurityManager::Handshake->Truncated handshake packet.");
  }
}

}  // namespace

SecurityFlags SecurityFlags::from_byte(std::uint8_t value) noexcept {
  SecurityFlags flags;
  flags.none = static_cast<std::uint8_t>(value & 1);
  flags.blowfish = static_cast<std::uint8_t>((value >> 1) & 1);
  flags.security_bytes = static_cast<std::uint8_t>((value >> 2) & 1);
  flags.handshake = static_cast<std::uint8_t>((value >> 3) & 1);
  flags.handshake_response = static_cast<std::uint8_t>((value >> 4) & 1);
  flags.reserved_5 = static_cast<std::uint8_t>((value >> 5) & 1);
  flags.reserved_6 = static_cast<std::uint8_t>((value >> 6) & 1);
  flags.reserved_7 = static_cast<std::uint8_t>((value >> 7) & 1);
  return flags;
}

std::uint8_t SecurityFlags::to_byte() const noexcept {
  return static_cast<std::uint8_t>(none | (blowfish << 1) | (security_bytes << 2) |
                                   (handshake << 3) | (handshake_response << 4) |
                                   (reserved_5 << 5) | (reserved_6 << 6) | (reserved_7 << 7));
}

const std::array<std::uint32_t, 0x10000>& SecurityManager::security_table() {
  static const std::array<std::uint32_t, 0x10000> table = [] {
    std::array<std::uint32_t, 0x10000> generated{};
    std::size_t index = 0;
    for (std::size_t cursor = 0; cursor < 1024; cursor += 4) {
      const std::uint32_t seed = load_le32(kBaseSecurityTable.data() + cursor);
      for (std::uint32_t counter = 0; counter < 256; ++counter) {
        std::uint32_t value = counter >> 1;
        if ((counter & 1) != 0) {
          value ^= seed;
        }
        for (int bit = 0; bit < 7; ++bit) {
          if ((value & 1) != 0) {
            value >>= 1;
            value ^= seed;
          } else {
            value >>= 1;
          }
        }
        generated[index++] = value;
      }
    }
    return generated;
  }();
  return table;
}

SecurityManager::SecurityManager() : SecurityManager(shared_random_source()) {}

SecurityManager::SecurityManager(RandomSource& source)
    : random_(&source),
      encrypted_opcodes_{0x2001, 0x6100, 0x6101, 0x6102, 0x6103, 0x6107},
      recv_buffer_(kReceiveBufferLength) {}

void SecurityManager::change_identity(std::string name, std::uint8_t flag) {
  identity_name_ = std::move(name);
  identity_flag_ = flag;
}

std::uint32_t SecurityManager::generate_value(std::uint32_t& val) noexcept {
  std::uint32_t value = val;
  for (int index = 0; index < 32; ++index) {
    // Each fold is `(previous >> n) ^ value`, where `value` is the loop-current
    // state; the C# expression folds five times and keeps only the lowest bit.
    std::uint32_t folded = (value >> 2) ^ value;
    folded = (folded >> 2) ^ value;
    folded = (folded >> 1) ^ value;
    folded = (folded >> 1) ^ value;
    folded = ((folded >> 1) ^ value) & 1u;
    const std::uint32_t rotated = (((value & 1u) << 31) | (value >> 1)) & 0xFFFFFFFEu;
    value = folded | rotated;
  }
  val = value;
  return value;
}

void SecurityManager::setup_count_byte(std::uint32_t seed) {
  if (seed == 0) {
    seed = 0x9ABFB3B6u;
  }
  std::uint32_t mut = seed;
  const std::uint32_t mut1 = generate_value(mut);
  const std::uint32_t mut2 = generate_value(mut);
  const std::uint32_t mut3 = generate_value(mut);
  static_cast<void>(generate_value(mut));
  std::uint8_t byte1 = static_cast<std::uint8_t>((mut & 0xFF) ^ (mut3 & 0xFF));
  std::uint8_t byte2 = static_cast<std::uint8_t>((mut1 & 0xFF) ^ (mut2 & 0xFF));
  if (byte1 == 0) {
    byte1 = 1;
  }
  if (byte2 == 0) {
    byte2 = 1;
  }
  count_byte_seeds_[0] = static_cast<std::uint8_t>(byte1 ^ byte2);
  count_byte_seeds_[1] = byte2;
  count_byte_seeds_[2] = byte1;
}

std::uint32_t SecurityManager::g_pow_x_mod_p(std::uint32_t p, std::uint32_t x,
                                             std::uint32_t g) noexcept {
  std::uint64_t result = 1;
  std::uint64_t mult = g;
  if (x == 0) {
    return 1;
  }
  std::uint32_t exponent = x;
  while (exponent != 0) {
    if ((exponent & 1) > 0) {
      result = (mult * result) % static_cast<std::uint64_t>(p);
    }
    exponent >>= 1;
    mult = (mult * mult) % static_cast<std::uint64_t>(p);
  }
  return static_cast<std::uint32_t>(result);
}

void SecurityManager::key_transform_value(std::uint64_t& val, std::uint32_t key,
                                          std::uint8_t key_byte) noexcept {
  std::array<std::uint8_t, 8> stream{};
  store_le64(stream.data(), val);
  const std::array<std::uint8_t, 8> parts = key_transform_key_bytes(key, key_byte);
  for (std::size_t index = 0; index < stream.size(); ++index) {
    stream[index] ^= static_cast<std::uint8_t>(stream[index] + parts[index] + key_byte);
  }
  val = load_le64(stream.data());
}

std::uint8_t SecurityManager::generate_count_byte(bool update) noexcept {
  const std::uint8_t seed0 = count_byte_seeds_[0];
  const auto inner = static_cast<int>(~static_cast<int>(seed0)) +
                     static_cast<int>(count_byte_seeds_[1]);
  std::uint8_t result =
      static_cast<std::uint8_t>(static_cast<int>(count_byte_seeds_[2]) * inner);
  result = static_cast<std::uint8_t>(result ^ (result >> 4));
  if (update) {
    count_byte_seeds_[0] = result;
  }
  return result;
}

std::uint8_t SecurityManager::generate_check_byte(std::span<const std::uint8_t> stream,
                                                  std::size_t offset,
                                                  std::size_t length) const {
  if (offset > stream.size() || length > stream.size() - offset) {
    throw std::out_of_range("SecurityManager::GenerateCheckByte: range exceeds the input");
  }
  const auto& table = security_table();
  std::uint32_t checksum = 0xFFFFFFFFu;
  const std::uint64_t modded_seed = static_cast<std::uint64_t>(crc_seed_) << 8;
  for (std::size_t index = offset; index < offset + length; ++index) {
    const std::uint64_t slot =
        modded_seed + ((static_cast<std::uint32_t>(stream[index]) ^ checksum) & 0xFFu);
    if (slot >= table.size()) {
      // C# indexed the array unchecked and threw IndexOutOfRange here.
      throw std::out_of_range("SecurityManager::GenerateCheckByte: table index out of range");
    }
    checksum = (checksum >> 8) ^ table[static_cast<std::size_t>(slot)];
  }
  return static_cast<std::uint8_t>(((checksum >> 24) & 0xFF) + ((checksum >> 8) & 0xFF) +
                                   ((checksum >> 16) & 0xFF) + (checksum & 0xFF));
}

std::uint8_t SecurityManager::generate_check_byte(std::span<const std::uint8_t> stream) const {
  return generate_check_byte(stream, 0, stream.size());
}

void SecurityManager::set_test_state(SecurityFlags flags, std::uint64_t blowfish_key,
                                     std::uint32_t seed_count, std::uint32_t crc_seed,
                                     bool client_security, bool accepted_handshake) {
  security_flags_ = flags;
  security_flag_ = flags.to_byte();
  client_security_ = client_security;
  accepted_handshake_ = accepted_handshake;
  if (flags.blowfish == 1) {
    initial_blowfish_key_ = blowfish_key;
    const std::array<std::uint8_t, 8> key = u64_bytes(blowfish_key);
    blowfish_.initialize(key);
  }
  if (flags.security_bytes == 1) {
    seed_count_ = seed_count;
    crc_seed_ = crc_seed;
    setup_count_byte(seed_count);
  }
}

void SecurityManager::add_encrypted_packet(std::uint16_t opcode) {
  if (std::find(encrypted_opcodes_.begin(), encrypted_opcodes_.end(), opcode) ==
      encrypted_opcodes_.end()) {
    encrypted_opcodes_.push_back(opcode);
  }
}

void SecurityManager::generate_security(bool blowfish, bool security_bytes, bool handshake) {
  SecurityFlags flags;
  if (blowfish) {
    flags.none = 0;
    flags.blowfish = 1;
  }
  if (security_bytes) {
    flags.none = 0;
    flags.security_bytes = 1;
  }
  if (handshake) {
    flags.none = 0;
    flags.handshake = 1;
  }
  if (!blowfish && !security_bytes && !handshake) {
    flags.none = 1;
  }
  generate_security(flags);
}

void SecurityManager::generate_security(SecurityFlags flags) {
  security_flag_ = flags.to_byte();
  security_flags_ = flags;
  client_security_ = true;

  Packet response(0x5000);
  response.write_byte(security_flag_);

  if (security_flags_.blowfish == 1) {
    initial_blowfish_key_ = random_->next_u64();
    const std::array<std::uint8_t, 8> key = u64_bytes(initial_blowfish_key_);
    blowfish_.initialize(key);
    response.write_ulong(initial_blowfish_key_);
  }
  if (security_flags_.security_bytes == 1) {
    seed_count_ = random_->next_u8();
    setup_count_byte(seed_count_);
    crc_seed_ = random_->next_u8();
    response.write_uint(seed_count_);
    response.write_uint(crc_seed_);
  }
  if (security_flags_.handshake == 1) {
    handshake_blowfish_key_ = random_->next_u64();
    value_x_ = random_->next_u32() & 0x7FFFFFFFu;
    value_g_ = random_->next_u32() & 0x7FFFFFFFu;
    value_p_ = random_->next_u32() & 0x7FFFFFFFu;
    value_a_ = g_pow_x_mod_p(value_p_, value_x_, value_g_);

    response.write_ulong(handshake_blowfish_key_);
    response.write_uint(value_g_);
    response.write_uint(value_p_);
    response.write_uint(value_a_);
  }

  outgoing_packets_.push_back(std::move(response));
}

void SecurityManager::handshake(std::uint16_t packet_id, Packet& packet_data,
                               bool packet_encrypted) {
  if (packet_encrypted) {
    throw SecurityException(
        "SecurityManager::Handshake->Received an illogical (encrypted) handshake packet.");
  }

  if (client_security_) {
    if (security_flags_.handshake == 0) {
      if (packet_id == 0x9000) {
        if (accepted_handshake_) {
          throw SecurityException(
              "SecurityManager::Handshake->Received an illogical handshake packet (duplicate "
              "0x9000).");
        }
        accepted_handshake_ = true;
        return;
      }
      if (packet_id == 0x5000) {
        throw SecurityException(
            "SecurityManager::Handshake->Received an illogical handshake packet (0x5000 with no "
            "handshake).");
      }
      throw SecurityException(
          "SecurityManager::Handshake->Received an illogical handshake packet (programmer error).");
    }

    if (packet_id == 0x9000) {
      if (!started_handshake_) {
        throw SecurityException(
            "SecurityManager::Handshake->Received an illogical handshake packet (out of order "
            "0x9000).");
      }
      if (accepted_handshake_) {
        throw SecurityException(
            "SecurityManager::Handshake->Received an illogical handshake packet (duplicate "
            "0x9000).");
      }
      accepted_handshake_ = true;
      return;
    }
    if (packet_id == 0x5000) {
      if (started_handshake_) {
        throw SecurityException(
            "SecurityManager::Handshake->Received an illogical handshake packet (duplicate "
            "0x5000).");
      }
      started_handshake_ = true;
    } else {
      throw SecurityException(
          "SecurityManager::Handshake->Received an illogical handshake packet (programmer error).");
    }

    require_handshake_length(packet_data, 12);  // uint + ulong
    value_b_ = packet_data.read_uint();
    client_key_ = packet_data.read_ulong();

    value_k_ = g_pow_x_mod_p(value_p_, value_x_, value_b_);

    std::uint64_t key_array = make_long_long(value_a_, value_b_);
    key_transform_value(key_array, value_k_,
                        static_cast<std::uint8_t>((value_k_ & 0xFF) & 0x03));
    {
      const std::array<std::uint8_t, 8> key = u64_bytes(key_array);
      blowfish_.initialize(key);
    }

    {
      const std::array<std::uint8_t, 8> client_bytes = u64_bytes(client_key_);
      const auto decoded = blowfish_.decode(client_bytes);
      if (!decoded) {
        throw SecurityException("SecurityManager::Handshake->Client key decode failed.");
      }
      client_key_ = load_le64(decoded->data());
    }

    key_array = make_long_long(value_b_, value_a_);
    key_transform_value(key_array, value_k_,
                        static_cast<std::uint8_t>((value_b_ & 0xFF) & 0x07));
    if (client_key_ != key_array) {
      throw SecurityException("SecurityManager::Handshake->Client signature error.");
    }

    key_array = make_long_long(value_a_, value_b_);
    key_transform_value(key_array, value_k_,
                        static_cast<std::uint8_t>((value_k_ & 0xFF) & 0x03));
    {
      const std::array<std::uint8_t, 8> key = u64_bytes(key_array);
      blowfish_.initialize(key);
    }

    challenge_key_ = make_long_long(value_a_, value_b_);
    key_transform_value(challenge_key_, value_k_,
                        static_cast<std::uint8_t>((value_a_ & 0xFF) & 0x07));
    {
      const std::array<std::uint8_t, 8> plain = u64_bytes(challenge_key_);
      const auto encoded = blowfish_.encode(plain);
      if (!encoded) {
        throw SecurityException("SecurityManager::Handshake->Challenge encode failed.");
      }
      challenge_key_ = load_le64(encoded->data());
    }

    key_transform_value(handshake_blowfish_key_, value_k_, 0x3);
    {
      const std::array<std::uint8_t, 8> key = u64_bytes(handshake_blowfish_key_);
      blowfish_.initialize(key);
    }

    SecurityFlags response_flags;
    response_flags.handshake_response = 1;

    Packet response(0x5000);
    response.write_byte(response_flags.to_byte());
    response.write_ulong(challenge_key_);
    outgoing_packets_.push_back(std::move(response));
    return;
  }

  if (packet_id != 0x5000) {
    throw SecurityException(
        "SecurityManager::Handshake->Received an illogical handshake packet (programmer error).");
  }

  require_handshake_length(packet_data, 1);
  const std::uint8_t flag = packet_data.read_byte();
  const SecurityFlags flags = SecurityFlags::from_byte(flag);

  // Flag byte plus the Blowfish key, the seed pair, and the group material.
  const std::size_t announced =
      std::size_t{1} + (flags.blowfish == 1 ? std::size_t{8} : std::size_t{0}) +
      (flags.security_bytes == 1 ? std::size_t{8} : std::size_t{0}) +
      (flags.handshake == 1 ? std::size_t{20} : std::size_t{0});
  require_handshake_length(packet_data, announced);

  if (security_flag_ == 0) {
    security_flag_ = flag;
    security_flags_ = flags;
  }

  if (flags.blowfish == 1) {
    initial_blowfish_key_ = packet_data.read_ulong();
    const std::array<std::uint8_t, 8> key = u64_bytes(initial_blowfish_key_);
    blowfish_.initialize(key);
  }

  if (flags.security_bytes == 1) {
    seed_count_ = packet_data.read_uint();
    crc_seed_ = packet_data.read_uint();
    setup_count_byte(seed_count_);
  }

  if (flags.handshake == 1) {
    handshake_blowfish_key_ = packet_data.read_ulong();
    value_g_ = packet_data.read_uint();
    value_p_ = packet_data.read_uint();
    value_a_ = packet_data.read_uint();

    value_x_ = random_->next_u32() & 0x7FFFFFFFu;

    value_b_ = g_pow_x_mod_p(value_p_, value_x_, value_g_);
    value_k_ = g_pow_x_mod_p(value_p_, value_x_, value_a_);

    std::uint64_t key_array = make_long_long(value_a_, value_b_);
    key_transform_value(key_array, value_k_,
                        static_cast<std::uint8_t>((value_k_ & 0xFF) & 0x03));
    {
      const std::array<std::uint8_t, 8> key = u64_bytes(key_array);
      blowfish_.initialize(key);
    }

    client_key_ = make_long_long(value_b_, value_a_);
    key_transform_value(client_key_, value_k_,
                        static_cast<std::uint8_t>((value_b_ & 0xFF) & 0x07));
    {
      const std::array<std::uint8_t, 8> plain = u64_bytes(client_key_);
      const auto encoded = blowfish_.encode(plain);
      if (!encoded) {
        throw SecurityException("SecurityManager::Handshake->Client key encode failed.");
      }
      client_key_ = load_le64(encoded->data());
    }
  }

  if (flags.handshake_response == 1) {
    challenge_key_ = packet_data.read_ulong();

    std::uint64_t expected = make_long_long(value_a_, value_b_);
    key_transform_value(expected, value_k_,
                        static_cast<std::uint8_t>((value_a_ & 0xFF) & 0x07));
    {
      const std::array<std::uint8_t, 8> plain = u64_bytes(expected);
      const auto encoded = blowfish_.encode(plain);
      if (!encoded) {
        throw SecurityException("SecurityManager::Handshake->Server challenge encode failed.");
      }
      expected = load_le64(encoded->data());
    }

    if (challenge_key_ != expected) {
      throw SecurityException("SecurityManager::Handshake->Server signature error.");
    }

    key_transform_value(handshake_blowfish_key_, value_k_, 0x3);
    {
      const std::array<std::uint8_t, 8> key = u64_bytes(handshake_blowfish_key_);
      blowfish_.initialize(key);
    }
  }

  if (flags.handshake == 1 && flags.handshake_response == 0) {
    if (started_handshake_ || accepted_handshake_) {
      throw SecurityException(
          "SecurityManager::Handshake->Received an illogical handshake packet (duplicate "
          "0x5000).");
    }

    Packet response(0x5000);
    response.write_uint(value_b_);
    response.write_ulong(client_key_);
    outgoing_packets_.insert(outgoing_packets_.begin(), std::move(response));

    started_handshake_ = true;
    return;
  }

  if (accepted_handshake_) {
    throw SecurityException(
        "SecurityManager::Handshake->Received an illogical handshake packet (duplicate "
        "0x5000).");
  }

  Packet response1(0x9000);
  Packet response2(0x2001, true, false);
  response2.write_ascii(identity_name_);
  response2.write_byte(identity_flag_);

  outgoing_packets_.insert(outgoing_packets_.begin(), std::move(response2));
  outgoing_packets_.insert(outgoing_packets_.begin(), std::move(response1));

  started_handshake_ = true;
  accepted_handshake_ = true;
}

std::vector<std::uint8_t> SecurityManager::format_packet(std::uint16_t opcode,
                                                         std::span<const std::uint8_t> data,
                                                         bool encrypted) {
  return format_packet_impl(opcode, data, encrypted);
}

std::vector<std::uint8_t> SecurityManager::format_packet_impl(std::uint16_t opcode,
                                                             std::span<const std::uint8_t> data,
                                                             bool encrypted) {
  if (data.size() >= 0x8000) {
    throw SecurityException("SecurityManager::FormatPacket->Payload is too large!");
  }

  const auto data_length = static_cast<std::uint16_t>(data.size());

  std::vector<std::uint8_t> raw;
  raw.reserve(data.size() + 6);
  raw.resize(6);
  store_le16(raw.data(), data_length);
  store_le16(raw.data() + 2, opcode);
  store_le16(raw.data() + 4, 0);
  raw.insert(raw.end(), data.begin(), data.end());

  if (encrypted &&
      (security_flags_.blowfish == 1 ||
       (security_flags_.security_bytes == 1 && security_flags_.blowfish == 0))) {
    store_le16(raw.data(), static_cast<std::uint16_t>(data_length | 0x8000));
  }

  if (!client_security_ && security_flags_.security_bytes == 1) {
    const std::uint8_t count = generate_count_byte(true);
    raw[4] = count;
    const std::uint8_t crc = generate_check_byte(raw);
    raw[5] = crc;
  }

  if (encrypted && security_flags_.blowfish == 1) {
    const auto encoded = blowfish_.encode(std::span<const std::uint8_t>(raw).subspan(2));
    if (!encoded) {
      throw SecurityException("SecurityManager::FormatPacket->Blowfish encode failed.");
    }
    raw.resize(2);
    raw.insert(raw.end(), encoded->begin(), encoded->end());
    return raw;
  }

  if (encrypted && (security_flags_.security_bytes == 1 && security_flags_.blowfish == 0)) {
    store_le16(raw.data(), data_length);
  }

  return raw;
}

bool SecurityManager::has_packet_to_send() const {
  if (outgoing_packets_.empty()) {
    return false;
  }
  if (accepted_handshake_) {
    return true;
  }
  const std::uint16_t opcode = outgoing_packets_.front().opcode();
  return opcode == 0x5000 || opcode == 0x9000;
}

SecurityManager::Outgoing SecurityManager::get_packets_to_send() {
  if (outgoing_packets_.empty()) {
    throw SecurityException("SecurityManager::GetPacketsToSend->No packets are avaliable to send.");
  }

  Packet packet = std::move(outgoing_packets_.front());
  outgoing_packets_.erase(outgoing_packets_.begin());

  if (packet.massive()) {
    std::uint16_t parts = 0;
    std::vector<std::uint8_t> final_data;

    const std::span<const std::uint8_t> input_data = packet.bytes();
    TransferBuffer workspace(kMassiveChunkSize, 0, input_data.size());
    while (workspace.size() > 0) {
      const std::size_t cur_size =
          workspace.size() > kMassiveChunkSize ? kMassiveChunkSize : workspace.size();

      std::vector<std::uint8_t> part_data;
      part_data.reserve(cur_size + 1);
      part_data.push_back(0);
      part_data.insert(part_data.end(),
                       input_data.begin() + static_cast<std::ptrdiff_t>(workspace.offset()),
                       input_data.begin() +
                           static_cast<std::ptrdiff_t>(workspace.offset() + cur_size));

      workspace.set_offset(workspace.offset() + cur_size);
      workspace.set_size(workspace.size() - cur_size);

      const std::vector<std::uint8_t> frame = format_packet_impl(0x600D, part_data, false);
      final_data.insert(final_data.end(), frame.begin(), frame.end());

      ++parts;
    }

    std::vector<std::uint8_t> header(5, 0);
    header[0] = 1;
    store_le16(header.data() + 1, parts);
    store_le16(header.data() + 3, packet.opcode());

    std::vector<std::uint8_t> final;
    const std::vector<std::uint8_t> header_frame = format_packet_impl(0x600D, header, false);
    final.reserve(header_frame.size() + final_data.size());
    final.insert(final.end(), header_frame.begin(), header_frame.end());
    final.insert(final.end(), final_data.begin(), final_data.end());

    packet.lock();
    Outgoing outgoing;
    outgoing.buffer = TransferBuffer(final, 0, final.size(), true);
    outgoing.packet = std::move(packet);
    return outgoing;
  }

  bool encrypted = packet.encrypted();
  if (!client_security_) {
    if (std::find(encrypted_opcodes_.begin(), encrypted_opcodes_.end(), packet.opcode()) !=
        encrypted_opcodes_.end()) {
      encrypted = true;
    }
  }
  const std::vector<std::uint8_t> raw = format_packet_impl(packet.opcode(), packet.bytes(), encrypted);
  packet.lock();
  Outgoing outgoing;
  outgoing.buffer = TransferBuffer(raw, 0, raw.size(), true);
  outgoing.packet = std::move(packet);
  return outgoing;
}

void SecurityManager::send(Packet packet) {
  if (packet.opcode() == 0x5000 || packet.opcode() == 0x9000) {
    throw SecurityException(
        "SecurityManager::Send->Handshake packets cannot be sent through this function.");
  }
  outgoing_packets_.push_back(std::move(packet));
}

void SecurityManager::recv(std::span<const std::uint8_t> buffer, std::size_t offset,
                           std::size_t length) {
  recv(TransferBuffer(buffer, offset, length, true));
}

void SecurityManager::recv(const TransferBuffer& raw_buffer) {
  std::vector<TransferBuffer> incoming_buffers;

  if (raw_buffer.size() < raw_buffer.offset()) {
    throw SecurityException("SecurityManager::Recv->Invalid buffer window.");
  }
  std::size_t remaining = raw_buffer.size() - raw_buffer.offset();
  std::size_t index = 0;

  while (remaining > 0) {
    std::size_t max_length = remaining;
    const std::size_t calc_length = recv_buffer_.length() - recv_buffer_.size();
    if (max_length > calc_length) {
      max_length = calc_length;
    }
    if (max_length == 0) {
      throw SecurityException("SecurityManager::Recv->Receive buffer is full.");
    }
    remaining -= max_length;

    copy_bytes(raw_buffer.buffer().subspan(raw_buffer.offset() + index),
               recv_buffer_.buffer().subspan(recv_buffer_.size()), max_length);

    recv_buffer_.set_size(recv_buffer_.size() + max_length);
    index += max_length;

    while (recv_buffer_.size() > 0) {
      if (!has_current_buffer_) {
        if (recv_buffer_.size() < 2) {
          break;
        }

        const std::span<const std::uint8_t> received = recv_buffer_.buffer();
        std::uint32_t packet_size =
            static_cast<std::uint32_t>(received[1]) << 8 | static_cast<std::uint32_t>(received[0]);

        if ((packet_size & 0x8000) > 0) {
          packet_size &= 0x7FFF;
          if (security_flags_.blowfish == 1) {
            packet_size = 2 + static_cast<std::uint32_t>(
                                  crypto::Blowfish::output_length(packet_size + 4));
          } else {
            packet_size += 6;
          }
        } else {
          packet_size += 6;
        }

        current_buffer_ = TransferBuffer(packet_size, 0, packet_size);
        has_current_buffer_ = true;
      }

      std::size_t max_copy_count = current_buffer_.size() - current_buffer_.offset();
      if (max_copy_count > recv_buffer_.size()) {
        max_copy_count = recv_buffer_.size();
      }

      copy_bytes(recv_buffer_.buffer().subspan(0),
                 current_buffer_.buffer().subspan(current_buffer_.offset()), max_copy_count);

      current_buffer_.set_offset(current_buffer_.offset() + max_copy_count);
      recv_buffer_.set_size(recv_buffer_.size() - max_copy_count);

      if (recv_buffer_.size() > 0) {
        copy_bytes(recv_buffer_.buffer().subspan(max_copy_count), recv_buffer_.buffer(),
                   recv_buffer_.size());
      }

      if (current_buffer_.size() == current_buffer_.offset()) {
        current_buffer_.set_offset(0);
        incoming_buffers.push_back(std::move(current_buffer_));
        has_current_buffer_ = false;
        current_buffer_ = TransferBuffer();
      } else {
        break;
      }
    }
  }

  for (TransferBuffer& buffer : incoming_buffers) {
    bool packet_encrypted = false;

    std::uint32_t packet_size =
        static_cast<std::uint32_t>(buffer.buffer()[1]) << 8 | static_cast<std::uint32_t>(buffer.buffer()[0]);
    if ((packet_size & 0x8000) > 0) {
      if (security_flags_.blowfish == 1) {
        packet_size &= 0x7FFF;
        packet_encrypted = true;
      } else {
        packet_size &= 0x7FFF;
      }
    }

    if (packet_encrypted) {
      const auto decrypted =
          blowfish_.decode(std::span<const std::uint8_t>(buffer.buffer()).subspan(2),
                          0, buffer.size() - 2);
      if (!decrypted) {
        throw SecurityException("SecurityManager::Recv->Blowfish decode failed.");
      }
      if (decrypted->size() < 4 + packet_size) {
        throw SecurityException("SecurityManager::Recv->Decrypted payload is too short.");
      }
      std::vector<std::uint8_t> new_buffer(6 + packet_size, 0);
      store_le16(new_buffer.data(), static_cast<std::uint16_t>(packet_size));
      std::copy_n(decrypted->begin(), static_cast<std::ptrdiff_t>(4 + packet_size),
                  new_buffer.begin() + 2);
      buffer.set_buffer(std::move(new_buffer));
    }

    const std::span<std::uint8_t> bytes = buffer.buffer();
    if (bytes.size() < 6) {
      throw SecurityException("SecurityManager::Recv->Truncated packet header.");
    }

    packet_size = load_le16(bytes.data());
    if ((packet_size & 0x8000) != 0) {
      // Only the plaintext path can still carry the encrypted flag here: the
      // Blowfish branch above rewrote the header to its plain length. A peer
      // that sets the flag in a session without a key is rejected explicitly,
      // so the failure stays inside the documented SecurityException contract
      // instead of surfacing as std::out_of_range from the Packet constructor
      // (D-33). The connection is dropped either way.
      throw SecurityException("SecurityManager::Recv->Encrypted frame without Blowfish.");
    }
    const std::uint16_t packet_opcode = load_le16(bytes.data() + 2);
    const std::uint8_t packet_security_count = bytes[4];
    const std::uint8_t packet_security_crc = bytes[5];

    if (client_security_ && security_flags_.security_bytes == 1) {
      const std::uint8_t expected_count = generate_count_byte(true);
      if (packet_security_count != expected_count) {
        throw SecurityException("[SecurityAPI::Recv] Count byte mismatch on " +
                                hex_code_of(packet_opcode) + ".");
      }

      const auto mark_encrypted = [&] {
        const std::uint32_t flagged = packet_size | 0x8000;
        store_le16(bytes.data(), static_cast<std::uint16_t>(flagged));
      };
      const auto unmark_encrypted = [&] {
        const std::uint32_t clear = packet_size & 0x7FFF;
        store_le16(bytes.data(), static_cast<std::uint16_t>(clear));
      };
      const bool opcode_encrypted =
          std::find(encrypted_opcodes_.begin(), encrypted_opcodes_.end(), packet_opcode) !=
          encrypted_opcodes_.end();

      if (packet_encrypted || (security_flags_.security_bytes == 1 && security_flags_.blowfish == 0)) {
        if (packet_encrypted || opcode_encrypted) {
          mark_encrypted();
        }
      }

      bytes[5] = 0;
      const std::uint8_t expected_crc = generate_check_byte(bytes);
      if (packet_security_crc != expected_crc) {
        throw SecurityException("SecurityManager::Recv->CRC byte mismatch on " +
                                hex_code_of(packet_opcode) + ".");
      }

      bytes[4] = 0;

      if (packet_encrypted || (security_flags_.security_bytes == 1 && security_flags_.blowfish == 0)) {
        if (packet_encrypted || opcode_encrypted) {
          unmark_encrypted();
        }
      }
    }

    if (packet_opcode == 0x5000 || packet_opcode == 0x9000) {
      // The C# code reads the handshake fields from the shared reader, then
      // builds a fresh packet for the caller. Two objects keep that split.
      Packet reader_packet(packet_opcode, packet_encrypted, false, bytes, 6, packet_size);
      reader_packet.lock();
      handshake(packet_opcode, reader_packet, packet_encrypted);

      Packet packet(packet_opcode, packet_encrypted, false, bytes, 6, packet_size);
      packet.lock();
      incoming_packets_.push_back(std::move(packet));
      continue;
    }

    if (client_security_ && !accepted_handshake_) {
      throw SecurityException("SecurityManager::Recv->The client has not accepted the handshake.");
    }

    if (identity_flag_ == 1 && packet_opcode == 0x2001) {
      if (identity_send_) {
        throw SecurityException("SecurityManager::Recv->Identity already send.");
      }

      Packet packet(packet_opcode, true);
      packet.write_ascii(identity_name_);
      packet.write_byte(identity_flag_);
      packet.lock();
      outgoing_packets_.push_back(std::move(packet));
      identity_send_ = true;
    }

    if (packet_opcode == 0x600D) {
      // The mode byte, and for mode 1 the two ushorts behind it, must fit in
      // the declared body. Without this guard the reads below would surface as
      // the packet layer's range error instead of the decoder's own exception
      // (D-34). The connection is dropped either way.
      if (packet_size < 1) {
        throw SecurityException("SecurityManager::Recv->Truncated 0x600D packet.");
      }
      Packet packet(packet_opcode, packet_encrypted, false, bytes, 6, packet_size);
      packet.lock();
      const std::uint8_t mode = packet.read_byte();
      if (mode == 1) {
        if (packet_size < 5) {
          throw SecurityException("SecurityManager::Recv->Truncated 0x600D packet.");
        }
        massive_count_ = packet.read_ushort();
        const std::uint16_t contained_opcode = packet.read_ushort();
        massive_packet_ = Packet(contained_opcode, packet_encrypted, true);
        has_massive_packet_ = true;
      } else {
        if (!has_massive_packet_) {
          throw SecurityException("SecurityManager::Recv->A malformed 0x600D packet was received.");
        }
        const std::size_t part_size = static_cast<std::size_t>(packet_size - 1);
        if (massive_packet_.bytes().size() + part_size > kMassivePayloadCap) {
          throw SecurityException(
              "SecurityManager::Recv->The massive packet exceeds the 8 MiB limit.");
        }
        massive_packet_.write_bytes(packet.read_bytes(packet_size - 1));
        --massive_count_;
        if (massive_count_ == 0) {
          massive_packet_.lock();
          incoming_packets_.push_back(std::move(massive_packet_));
          massive_packet_ = Packet(0);
          has_massive_packet_ = false;
        }
      }
      continue;
    }

    Packet packet(packet_opcode, packet_encrypted, false, bytes, 6, packet_size);
    packet.lock();
    incoming_packets_.push_back(std::move(packet));
  }
}

std::vector<SecurityManager::Outgoing> SecurityManager::transfer_outgoing() {
  std::vector<Outgoing> buffers;
  if (!has_packet_to_send()) {
    return buffers;
  }
  while (has_packet_to_send()) {
    buffers.push_back(get_packets_to_send());
  }
  return buffers;
}

std::vector<Packet> SecurityManager::transfer_incoming() {
  std::vector<Packet> packets = std::move(incoming_packets_);
  incoming_packets_.clear();
  return packets;
}

}  // namespace replace::common
