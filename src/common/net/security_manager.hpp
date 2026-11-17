#pragma once

#include "common/crypto/blowfish.hpp"
#include "common/net/packet.hpp"
#include "common/net/transfer_buffer.hpp"
#include "common/rng.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace replace::common {

/// Port of `Replace.Common.Security.SecurityException`.
class SecurityException : public std::runtime_error {
 public:
  explicit SecurityException(const std::string& message) : std::runtime_error(message) {}
};

/// The eight flag bits carried by the `0x5000` handshake byte.
struct SecurityFlags final {
  std::uint8_t none = 0;
  std::uint8_t blowfish = 0;
  std::uint8_t security_bytes = 0;
  std::uint8_t handshake = 0;
  std::uint8_t handshake_response = 0;
  std::uint8_t reserved_5 = 0;
  std::uint8_t reserved_6 = 0;
  std::uint8_t reserved_7 = 0;

  [[nodiscard]] static SecurityFlags from_byte(std::uint8_t value) noexcept;
  [[nodiscard]] std::uint8_t to_byte() const noexcept;
};

/// Port of `Replace.Common.Security.SecurityManager`.
///
/// One owner per connection: the C# class guarded every entry point with a
/// private lock, the port relies on the caller's thread ownership instead
/// (PRD D-12 note). Nothing here allocates per packet beyond the buffers the
/// protocol itself requires.
class SecurityManager final {
 public:
  /// Result pair returned by `TransferOutgoing`.
  struct Outgoing final {
    TransferBuffer buffer;
    Packet packet{0};

    Outgoing() = default;
    Outgoing(Outgoing&&) noexcept = default;
    Outgoing& operator=(Outgoing&&) noexcept = default;
    Outgoing(const Outgoing&) = delete;
    Outgoing& operator=(const Outgoing&) = delete;
    ~Outgoing() = default;
  };

  /// `new SecurityManager()`; uses the shared OS random source.
  SecurityManager();
  /// Test seam for D-8: handshake material comes from `source`, which must
  /// outlive the manager.
  explicit SecurityManager(RandomSource& source);

  SecurityManager(const SecurityManager&) = delete;
  SecurityManager& operator=(const SecurityManager&) = delete;
  SecurityManager(SecurityManager&&) = delete;
  SecurityManager& operator=(SecurityManager&&) = delete;
  ~SecurityManager() = default;

  [[nodiscard]] std::uint8_t identity_flag() const noexcept { return identity_flag_; }
  [[nodiscard]] const std::string& identity_name() const noexcept { return identity_name_; }

  /// Port of `ChangeIdentity`.
  void change_identity(std::string name, std::uint8_t flag);

  /// Port of `GenerateSecurity(bool, bool, bool)`: server role. Queues `0x5000`.
  void generate_security(bool blowfish, bool security_bytes, bool handshake);

  /// Port of `AddEncryptedPacket`; ignored when the opcode is already listed.
  void add_encrypted_packet(std::uint16_t opcode);

  /// Port of `Send`. Rejects `0x5000`/`0x9000`.
  void send(Packet packet);

  /// Port of `Recv(byte[], int, int)`.
  void recv(std::span<const std::uint8_t> buffer, std::size_t offset, std::size_t length);
  /// Port of `Recv(TransferBuffer)`.
  void recv(const TransferBuffer& raw_buffer);

  /// Port of `TransferOutgoing`. Empty when nothing can be sent yet.
  [[nodiscard]] std::vector<Outgoing> transfer_outgoing();

  /// Port of `TransferIncoming`. Empty when no packet is ready.
  [[nodiscard]] std::vector<Packet> transfer_incoming();

  /// Port of the private `FormatPacket`, exposed for parity tests.
  [[nodiscard]] std::vector<std::uint8_t> format_packet(std::uint16_t opcode,
                                                        std::span<const std::uint8_t> data,
                                                        bool encrypted);

  // ---- Test seams (mirror the private C# fields the fixtures pin) ----

  /// Installs the flags, seeds, and Blowfish key exactly as the golden
  /// generator's `MakeSecurityManager` does. No packets are queued.
  void set_test_state(SecurityFlags flags, std::uint64_t blowfish_key, std::uint32_t seed_count,
                      std::uint32_t crc_seed, bool client_security, bool accepted_handshake);

  [[nodiscard]] const std::array<std::uint8_t, 3>& count_byte_seeds() const noexcept {
    return count_byte_seeds_;
  }
  [[nodiscard]] std::uint32_t crc_seed() const noexcept { return crc_seed_; }
  [[nodiscard]] std::uint16_t massive_count() const noexcept { return massive_count_; }
  [[nodiscard]] const Packet* massive_packet() const noexcept {
    return has_massive_packet_ ? &massive_packet_ : nullptr;
  }

  /// Port of `GenerateValue`, exposed for the golden primitive vectors.
  [[nodiscard]] static std::uint32_t generate_value(std::uint32_t& val) noexcept;
  /// Port of `G_pow_X_mod_P`, exposed for the golden primitive vectors.
  [[nodiscard]] static std::uint32_t g_pow_x_mod_p(std::uint32_t p, std::uint32_t x,
                                                   std::uint32_t g) noexcept;
  /// Port of `KeyTransformValue`, exposed for the golden primitive vectors.
  static void key_transform_value(std::uint64_t& val, std::uint32_t key,
                                  std::uint8_t key_byte) noexcept;

  /// Port of `SetupCountByte`; test seam for the golden primitive vectors.
  void setup_count_byte(std::uint32_t seed);
  /// Port of `GenerateCountByte`; test seam for the golden primitive vectors.
  [[nodiscard]] std::uint8_t generate_count_byte(bool update) noexcept;
  /// Port of `GenerateCheckByte`; test seam for the golden primitive vectors.
  [[nodiscard]] std::uint8_t generate_check_byte(std::span<const std::uint8_t> stream,
                                                 std::size_t offset, std::size_t length) const;
  [[nodiscard]] std::uint8_t generate_check_byte(std::span<const std::uint8_t> stream) const;

  /// Sets `m_crc_seed`; test seam for the golden primitive vectors.
  void set_crc_seed(std::uint32_t seed) noexcept { crc_seed_ = seed; }

  /// The generated 0x10000-entry table, exposing the C# `global_security_table`.
  [[nodiscard]] static const std::array<std::uint32_t, 0x10000>& security_table();

 private:
  void generate_security(SecurityFlags flags);
  void handshake(std::uint16_t packet_id, Packet& packet_data, bool packet_encrypted);

  [[nodiscard]] bool has_packet_to_send() const;
  [[nodiscard]] Outgoing get_packets_to_send();
  [[nodiscard]] std::vector<std::uint8_t> format_packet_impl(std::uint16_t opcode,
                                                             std::span<const std::uint8_t> data,
                                                             bool encrypted);

  RandomSource* random_;

  std::uint32_t value_x_ = 0;
  std::uint32_t value_g_ = 0;
  std::uint32_t value_p_ = 0;
  std::uint32_t value_a_ = 0;
  std::uint32_t value_b_ = 0;
  std::uint32_t value_k_ = 0;
  std::uint32_t seed_count_ = 0;
  std::uint32_t crc_seed_ = 0;
  std::uint64_t initial_blowfish_key_ = 0;
  std::uint64_t handshake_blowfish_key_ = 0;
  std::array<std::uint8_t, 3> count_byte_seeds_{};
  std::uint64_t client_key_ = 0;
  std::uint64_t challenge_key_ = 0;

  bool client_security_ = false;
  std::uint8_t security_flag_ = 0;
  SecurityFlags security_flags_{};
  bool accepted_handshake_ = false;
  bool started_handshake_ = false;
  bool identity_send_ = false;

  std::uint8_t identity_flag_ = 0;
  std::string identity_name_ = "None";

  std::vector<Packet> incoming_packets_;
  std::vector<Packet> outgoing_packets_;
  std::vector<std::uint16_t> encrypted_opcodes_;

  crypto::Blowfish blowfish_;

  TransferBuffer recv_buffer_;
  bool has_current_buffer_ = false;
  TransferBuffer current_buffer_;

  std::uint16_t massive_count_ = 0;
  bool has_massive_packet_ = false;
  Packet massive_packet_{0};
};

}  // namespace replace::common
