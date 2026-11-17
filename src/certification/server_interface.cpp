#include "certification/server_interface.hpp"

#include "common/log.hpp"
#include "common/net/async_context.hpp"
#include "common/util/hex.hpp"

#include <exception>
#include <memory>
#include <string>
#include <utility>

namespace replace::certification {
namespace {

using replace::common::CertificationError;
using replace::common::CertificationManager;
using replace::common::Logger;
using replace::common::Packet;
using replace::common::models::ServerBody;
using replace::common::models::ServerBodyState;
using replace::common::models::ServerCord;
using replace::common::models::ServerCordState;
using replace::common::models::ServerMachine;
using replace::common::models::ServerUpdateType;

[[nodiscard]] Logger& logger() { return Logger::get("ServerInterface"); }

// The C# enum values printed their names in the log lines. Only the text form is
// observable, so the names are reproduced here rather than on the wire enums.
[[nodiscard]] const char* body_state_name(ServerBodyState state) noexcept {
  switch (state) {
    case ServerBodyState::none:
      return "None";
    case ServerBodyState::wait:
      return "Wait";
    case ServerBodyState::busy:
      return "Busy";
    case ServerBodyState::cert:
      return "Cert";
    case ServerBodyState::gray:
      return "Gray";
    case ServerBodyState::blue:
      return "Blue";
    case ServerBodyState::red:
      return "Red";
    case ServerBodyState::exit:
      return "Exit";
    case ServerBodyState::hide:
      return "Hide";
  }
  return "Unknown";
}

[[nodiscard]] const char* cord_state_name(ServerCordState state) noexcept {
  switch (state) {
    case ServerCordState::blind:
      return "Blind";
    case ServerCordState::established:
      return "Established";
  }
  return "Unknown";
}

/// Port of `ServerMachineList.Single(p => p.ID == id)`, including the throw when
/// the row is absent.
[[nodiscard]] const ServerMachine& machine_by_id(const CertificationManager& manager,
                                                 std::uint32_t machine_id) {
  for (const ServerMachine& machine : manager.machines()) {
    if (machine.id == machine_id) {
      return machine;
    }
  }
  throw CertificationError("no ServerMachine with ID " + std::to_string(machine_id));
}

/// Port of `ModuleList.Single(p => p.ID == body.ModuleID)`.
[[nodiscard]] const replace::common::models::Module& module_by_id(const CertificationManager& manager,
                                                                 std::uint8_t module_id) {
  for (const replace::common::models::Module& module : manager.modules()) {
    if (module.id == module_id) {
      return module;
    }
  }
  throw CertificationError("no Module with ID " + std::to_string(module_id));
}

[[nodiscard]] std::string hex_code(std::uint16_t opcode) {
  constexpr char kDigits[] = "0123456789ABCDEF";
  std::string text(4, '0');
  text[0] = kDigits[(opcode >> 12) & 0xF];
  text[1] = kDigits[(opcode >> 8) & 0xF];
  text[2] = kDigits[(opcode >> 4) & 0xF];
  text[3] = kDigits[opcode & 0xF];
  return text;
}

}  // namespace

bool ServerInterface::on_connect(replace::common::AsyncContext& context) {
  auto data = std::make_shared<ServerData>();

  data->certification_manager = context.user_as<CertificationManager>();
  data->connected = true;

  context.set_user(std::move(data));
  return true;
}

bool ServerInterface::on_receive(replace::common::AsyncContext& context,
                                 std::span<const std::uint8_t> buffer) {
  auto* data = context.user_as<ServerData>();
  if (data == nullptr) {
    return false;
  }

  try {
    data->security.recv(buffer, 0, buffer.size());
    std::vector<Packet> packets = data->security.transfer_incoming();
    for (Packet& packet : packets) {
      if (!dispatch(std::move(packet), *data, context.guid().to_string())) {
        return false;
      }
    }
  } catch (const std::exception& error) {
    logger().error("ServerInterface::OnReceive", error.what());
    return false;
  }

  return true;
}

bool ServerInterface::dispatch(Packet packet, ServerData& data, std::string_view guid) {
  CertificationManager* manager = data.certification_manager;
  if (manager == nullptr) {
    // The original cast `context.User as CertificationManager` and crashed on the
    // first handler; failing the connection instead is the same outcome.
    throw CertificationError("connection has no certification manager");
  }

  switch (packet.opcode()) {
    case 0x5000:
    case 0x9000:
      break;

    case 0x2001:
      on_module_identification(packet, data);
      break;

    case 0x6003:
      on_certification_request(packet, data);
      break;

    case 0x2005:
      on_server_update(packet, data);
      break;

    case 0x6005:
      on_server_update_request(packet, data);
      break;

    case 0x6008:
      on_forward_request(packet, data);
      break;

    default: {
      const std::span<const std::uint8_t> payload = packet.bytes();
      std::string text = "[" + std::string(guid) + "][" + hex_code(packet.opcode()) + "][" +
                         std::to_string(payload.size()) + " bytes]";
      text += packet.encrypted() ? "[Encrypted]" : "";
      text += packet.massive() ? "[Massive]" : "";
      text += "\r\n";
      text += replace::common::hex_dump(payload);
      text += "\r\n";
      logger().info(text);
      break;
    }
  }

  return true;
}

void ServerInterface::on_module_identification(Packet& packet, ServerData& data) {
  const std::string module_name = packet.read_ascii();
  const std::uint8_t module_flag = packet.read_byte();

  if (module_name == "GlobalManager") {
    Packet ack(packet.opcode());
    ack.write_ascii(data.certification_manager->certification_module().name);
    ack.write_byte(module_flag);
    data.security.send(std::move(ack));
  } else {
    throw CertificationError("Unknown module identification: " + module_name + " [" +
                             std::to_string(module_flag) + "]");
  }
}

void ServerInterface::on_certification_request(Packet& packet, ServerData& data) {
  // The original skipped the socket-address comparison with a TODO; so does the
  // port (PRD FR-8 quirk list).
  const std::string module_name = packet.read_ascii();
  const std::string ip = packet.read_ascii();

  CertificationManager& cert = *data.certification_manager;
  const replace::common::models::Module& request_module = cert.module_by_name(module_name);

  const ServerBody* request_body = nullptr;
  for (const ServerCord& cord : cert.certification_cords()) {
    const ServerBody& body = cert.body_by_id(cord.child_id);

    if (body.module_id != request_module.id) {
      continue;
    }
    if (body.certifier_id != cert.certification_body().id) {
      continue;
    }

    const ServerMachine& machine = machine_by_id(cert, body.machine_id);
    if (machine.ip(cord.bind_type) != ip) {
      continue;
    }

    request_body = &body;
    break;
  }

  Packet ack(0xA003, false, true);
  if (request_body != nullptr) {
    ack.write_byte(1);
    cert.write_acknowledge(ack);
  } else {
    ack.write_byte(2);
    logger().error("Can not certify " + module_name + " [" + ip + "]");
  }
  data.security.send(std::move(ack));
}

void ServerInterface::on_server_update(Packet& packet, ServerData& data) {
  const auto update_type = static_cast<ServerUpdateType>(packet.read_byte());

  if ((static_cast<std::uint32_t>(update_type) &
       static_cast<std::uint32_t>(ServerUpdateType::body)) != 0) {
    static_cast<void>(packet.read_byte());  // unknown check byte, always 0
    while (true) {
      const std::uint8_t entry_flag = packet.read_byte();
      if (entry_flag == 2) {
        break;
      }

      const std::uint16_t body_id = packet.read_ushort();
      const auto state = static_cast<ServerBodyState>(packet.read_uint());

      ServerBody& body = data.certification_manager->body_by_id(body_id);
      const replace::common::models::Module& module =
          module_by_id(*data.certification_manager, body.module_id);
      body.state = state;
      logger().info("ServerBody#" + std::to_string(body.id) + " [" + module.name + "] changed to " +
                    body_state_name(state));
    }
  }

  if ((static_cast<std::uint32_t>(update_type) &
       static_cast<std::uint32_t>(ServerUpdateType::cord)) != 0) {
    static_cast<void>(packet.read_byte());  // unknown check byte, always 0
    while (true) {
      const std::uint8_t entry_flag = packet.read_byte();
      if (entry_flag == 2) {
        break;
      }

      const std::uint32_t cord_id = packet.read_uint();
      const auto state = static_cast<ServerCordState>(packet.read_uint());

      // Original bug preserved: the cord state is read and logged but never
      // stored (PRD FR-8).
      const ServerCord& cord = data.certification_manager->cord_by_id(cord_id);
      logger().info("ServerCord#" + std::to_string(cord.id) + " changed to " +
                    cord_state_name(state));
    }
  }
}

void ServerInterface::on_server_update_request(Packet& packet, ServerData& data) {
  const auto update_flag = static_cast<ServerUpdateType>(packet.read_byte());
  if ((static_cast<std::uint32_t>(update_flag) &
       static_cast<std::uint32_t>(ServerUpdateType::body)) != 0) {
    Packet server_update(0x2005, false, true);
    server_update.write_byte(static_cast<std::uint8_t>(ServerUpdateType::body));

    const std::uint8_t unknown_byte = packet.read_byte();
    server_update.write_byte(unknown_byte);
    while (true) {
      const std::uint8_t entry_flag = packet.read_byte();
      server_update.write_byte(entry_flag);
      if (entry_flag == 2) {
        break;
      }

      const std::uint16_t body_id = packet.read_ushort();
      const ServerBody& body = data.certification_manager->body_by_id(body_id);

      server_update.write_ushort(body.id);
      server_update.write_uint(static_cast<std::uint32_t>(body.state));
    }

    data.security.send(std::move(server_update));
  }

  if ((static_cast<std::uint32_t>(update_flag) &
       static_cast<std::uint32_t>(ServerUpdateType::cord)) != 0) {
    Packet server_update(0x2005, false, true);
    server_update.write_byte(static_cast<std::uint8_t>(ServerUpdateType::cord));

    const std::uint8_t unknown_byte = packet.read_byte();
    server_update.write_byte(unknown_byte);
    while (true) {
      const std::uint8_t entry_flag = packet.read_byte();
      server_update.write_byte(entry_flag);
      if (entry_flag == 2) {
        break;
      }

      const std::uint32_t cord_id = packet.read_uint();
      const ServerCord& cord = data.certification_manager->cord_by_id(cord_id);

      server_update.write_uint(cord.id);
      server_update.write_uint(static_cast<std::uint32_t>(cord.state));
    }

    data.security.send(std::move(server_update));
  }
}

void ServerInterface::on_forward_request(Packet& packet, ServerData& data) {
  const std::uint32_t forwarding_id = packet.read_uint();
  const std::uint16_t forwarding_destination = packet.read_ushort();
  const std::uint16_t forwarded_opcode = packet.read_ushort();

  Packet forward_ack(0xA008, packet.encrypted(), packet.massive());

  const bool result =
      forwarding_destination == data.certification_manager->certification_body().id;
  if (result) {
    forward_ack.write_byte(1);
    forward_ack.write_uint(forwarding_id);
    switch (forwarded_opcode) {
      case 0x6310:
        on_shard_update(packet, forward_ack, data);
        break;

      case 0x631C:
        // Original bug preserved: it returns before sending, so the peer gets no
        // reply at all (PRD FR-8).
        logger().debug("forwarded opcode 0x631C dropped without a reply");
        return;

      default:
        logger().warn("Unknown forwardedOpcode [" + hex_code(forwarded_opcode) + "]");
        break;
    }
  } else {
    forward_ack.write_byte(2);
    forward_ack.write_uint(forwarding_id);
    forward_ack.write_ushort(0);
  }
  data.security.send(std::move(forward_ack));
}

void ServerInterface::on_shard_update(Packet& request, Packet& ack, ServerData& data) {
  ack.write_ushort(0xA310);

  const std::int16_t shard_id = request.read_short();
  const std::uint8_t update_type = request.read_byte();
  std::string shard_name;
  std::int16_t shard_max_user = 0;
  bool result = false;

  if (update_type == 0) {
    shard_name = request.read_ascii();
    result = data.certification_manager->update_shard_name(static_cast<std::uint16_t>(shard_id),
                                                           shard_name);
  } else if (update_type == 1) {
    shard_max_user = request.read_short();
    result = data.certification_manager->update_shard_max_user(static_cast<std::uint16_t>(shard_id),
                                                               shard_max_user);
  }

  ack.write_byte(result ? 1 : 2);
  ack.write_short(shard_id);
  ack.write_byte(update_type);
  if (update_type == 0) {
    ack.write_ascii(shard_name);
  } else if (update_type == 1) {
    ack.write_short(shard_max_user);
  }
}

void ServerInterface::on_disconnect(replace::common::AsyncContext& context) {
  auto* data = context.user_as<ServerData>();
  if (data != nullptr) {
    data->connected = false;
  }
}

void ServerInterface::on_error(replace::common::AsyncContext& context) {
  auto* data = context.user_as<ServerData>();
  if (data != nullptr) {
    data->connected = false;
  }
}

void ServerInterface::on_tick(replace::common::AsyncContext& context) {
  auto* data = context.user_as<ServerData>();
  if (data == nullptr || !data->connected) {
    return;
  }

  for (const replace::common::SecurityManager::Outgoing& frame :
       data->security.transfer_outgoing()) {
    context.send(frame.buffer.buffer(), 0, frame.buffer.size());
  }
}

}  // namespace replace::certification
