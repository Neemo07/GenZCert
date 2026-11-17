#pragma once

#include "certification/server_data.hpp"
#include "common/net/async_interface.hpp"
#include "common/net/packet.hpp"

#include <cstdint>
#include <span>
#include <string_view>

namespace replace::certification {

/// Port of `Replace.Certification.ServerInterface`: the eight FR-8 handlers.
///
/// Every callback runs on the server's tick thread (PRD D-14), so the handler
/// state needs no lock of its own.
class ServerInterface final : public replace::common::IAsyncInterface {
 public:
  ServerInterface() = default;
  ~ServerInterface() override = default;

  [[nodiscard]] bool on_connect(replace::common::AsyncContext& context) override;
  [[nodiscard]] bool on_receive(replace::common::AsyncContext& context,
                                std::span<const std::uint8_t> buffer) override;
  void on_disconnect(replace::common::AsyncContext& context) override;
  void on_error(replace::common::AsyncContext& context) override;
  void on_tick(replace::common::AsyncContext& context) override;

  /// Dispatches one decrypted packet, mirroring the original `switch`. Returns
  /// `false` only when the original would throw and close the connection.
  ///
  /// Public so the handler bytes can be asserted without a socket; the value is
  /// always `true` today, and the return type keeps that contract explicit.
  /// `guid` is only used by the unknown-opcode log line.
  [[nodiscard]] bool dispatch(replace::common::Packet packet, ServerData& data,
                              std::string_view guid = {});

 private:
  void on_module_identification(replace::common::Packet& packet, ServerData& data);
  void on_certification_request(replace::common::Packet& packet, ServerData& data);
  void on_server_update(replace::common::Packet& packet, ServerData& data);
  void on_server_update_request(replace::common::Packet& packet, ServerData& data);
  void on_forward_request(replace::common::Packet& packet, ServerData& data);
  void on_shard_update(replace::common::Packet& request, replace::common::Packet& ack,
                       ServerData& data);
};

}  // namespace replace::certification
