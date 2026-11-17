#include "common/models/certification.hpp"
#include "common/models/write_list.hpp"
#include "common/net/packet.hpp"
#include "common/net/transfer_buffer.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace {

using replace::common::Packet;
using replace::common::TransferBuffer;
using replace::testing::Fixture;

namespace models = replace::common::models;

[[nodiscard]] std::string text_from(const std::vector<std::uint8_t>& bytes) {
  return std::string(bytes.begin(), bytes.end());
}

[[nodiscard]] std::uint16_t le16_at(const std::vector<std::uint8_t>& bytes) {
  return static_cast<std::uint16_t>(bytes[0] | (static_cast<std::uint16_t>(bytes[1]) << 8));
}

[[nodiscard]] std::uint32_t le32_at(const std::vector<std::uint8_t>& bytes) {
  return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
         (static_cast<std::uint32_t>(bytes[2]) << 16) |
         (static_cast<std::uint32_t>(bytes[3]) << 24);
}

[[nodiscard]] std::vector<std::uint8_t> to_vector(std::span<const std::uint8_t> span) {
  return std::vector<std::uint8_t>(span.begin(), span.end());
}

template <std::size_t N>
[[nodiscard]] std::array<std::uint8_t, N> array_from(const std::vector<std::uint8_t>& bytes) {
  std::array<std::uint8_t, N> result{};
  for (std::size_t index = 0; index < N && index < bytes.size(); ++index) {
    result[index] = bytes[index];
  }
  return result;
}

}  // namespace

TEST_CASE("Model wire sizes match Marshal.SizeOf") {
  static_assert(models::Module::wire_size == 65);
  static_assert(models::Content::wire_size == 65);
  static_assert(models::Division::wire_size == 291);
  static_assert(models::Farm::wire_size == 290);
  static_assert(models::FarmContent::wire_size == 6);
  static_assert(models::Shard::wire_size == 559);
  static_assert(models::ServerMachine::wire_size == 71);
  static_assert(models::ServerBody::wire_size == 40);
  static_assert(models::ServerCord::wire_size == 17);
  CHECK(true);
}

TEST_CASE("Module and Content serialize like the C# marshaller") {
  const Fixture fixture("marshal.txt");

  const models::Module module{fixture["marshal.module.id"][0],
                              text_from(fixture["marshal.module.name"])};
  CHECK_EQ(module.to_bytes(), fixture["marshal.module.bytes"]);

  const models::Content content{fixture["marshal.content.id"][0],
                                text_from(fixture["marshal.content.name"])};
  CHECK_EQ(content.to_bytes(), fixture["marshal.content.bytes"]);
}

TEST_CASE("Division and Farm serialize like the C# marshaller") {
  const Fixture fixture("marshal.txt");

  models::Division division;
  division.id = fixture["marshal.division.id"][0];
  division.name = text_from(fixture["marshal.division.name"]);
  division.db_config = text_from(fixture["marshal.division.dbconfig"]);
  division.global_manager_id = le16_at(fixture["marshal.division.globalmanagerid"]);
  CHECK_EQ(division.to_bytes(), fixture["marshal.division.bytes"]);

  models::Farm farm;
  farm.id = fixture["marshal.farm.id"][0];
  farm.division_id = fixture["marshal.farm.divisionid"][0];
  farm.name = text_from(fixture["marshal.farm.name"]);
  farm.db_config = text_from(fixture["marshal.farm.dbconfig"]);
  CHECK_EQ(farm.to_bytes(), fixture["marshal.farm.bytes"]);
}

TEST_CASE("FarmContent and Shard serialize like the C# marshaller") {
  const Fixture fixture("marshal.txt");

  models::FarmContent farm_content;
  farm_content.farm_id = fixture["marshal.farmcontent.farmid"][0];
  farm_content.content_id = fixture["marshal.farmcontent.contentid"][0];
  farm_content.unknown = array_from<4>(fixture["marshal.farmcontent.unk"]);
  CHECK_EQ(farm_content.to_bytes(), fixture["marshal.farmcontent.bytes"]);

  models::Shard shard;
  shard.id = le16_at(fixture["marshal.shard.id"]);
  shard.farm_id = fixture["marshal.shard.farmid"][0];
  shard.content_id = fixture["marshal.shard.contentid"][0];
  shard.name = text_from(fixture["marshal.shard.name"]);
  shard.db_config = text_from(fixture["marshal.shard.dbconfig"]);
  shard.log_db_config = text_from(fixture["marshal.shard.logdbconfig"]);
  shard.max_user = le16_at(fixture["marshal.shard.maxuser"]);
  shard.shard_manager_id = le16_at(fixture["marshal.shard.shardmanagerid"]);
  shard.unknown = array_from<7>(fixture["marshal.shard.unk"]);
  CHECK_EQ(shard.to_bytes(), fixture["marshal.shard.bytes"]);
}

TEST_CASE("ServerMachine, ServerBody and ServerCord serialize like the C# marshaller") {
  const Fixture fixture("marshal.txt");

  models::ServerMachine machine;
  machine.id = le32_at(fixture["marshal.servermachine.id"]);
  machine.division_id = fixture["marshal.servermachine.divisionid"][0];
  machine.name = text_from(fixture["marshal.servermachine.name"]);
  machine.public_ip = text_from(fixture["marshal.servermachine.publicip"]);
  machine.private_ip = text_from(fixture["marshal.servermachine.privateip"]);
  machine.machine_manager_id = le16_at(fixture["marshal.servermachine.machinemanagerid"]);
  CHECK_EQ(machine.to_bytes(), fixture["marshal.servermachine.bytes"]);
  CHECK_EQ(machine.ip(models::ServerCordBindType::public_bind), machine.public_ip);
  CHECK_EQ(machine.ip(models::ServerCordBindType::private_bind), machine.private_ip);

  models::ServerBody body;
  body.id = le16_at(fixture["marshal.serverbody.id"]);
  body.division_id = fixture["marshal.serverbody.divisionid"][0];
  body.farm_id = fixture["marshal.serverbody.farmid"][0];
  body.shard_id = le16_at(fixture["marshal.serverbody.shardid"]);
  body.machine_id = le32_at(fixture["marshal.serverbody.machineid"]);
  body.module_id = fixture["marshal.serverbody.moduleid"][0];
  body.module_type = fixture["marshal.serverbody.moduletype"][0];
  body.certifier_id = le16_at(fixture["marshal.serverbody.certifierid"]);
  body.bind_port = le16_at(fixture["marshal.serverbody.bindport"]);
  body.state = static_cast<models::ServerBodyState>(le32_at(fixture["marshal.serverbody.state"]));
  body.unknown = array_from<20>(fixture["marshal.serverbody.unk"]);
  CHECK_EQ(body.to_bytes(), fixture["marshal.serverbody.bytes"]);

  models::ServerCord cord;
  cord.id = le32_at(fixture["marshal.servercord.id"]);
  cord.child_id = le16_at(fixture["marshal.servercord.childid"]);
  cord.parent_id = le16_at(fixture["marshal.servercord.parentid"]);
  cord.bind_type = static_cast<models::ServerCordBindType>(fixture["marshal.servercord.bindtype"][0]);
  cord.state = static_cast<models::ServerCordState>(le32_at(fixture["marshal.servercord.state"]));
  cord.unknown_uint1 = le32_at(fixture["marshal.servercord.unkuint1"]);
  CHECK_EQ(cord.to_bytes(), fixture["marshal.servercord.bytes"]);
}

TEST_CASE("Fixed strings truncate to capacity minus one and zero pad") {
  std::vector<std::uint8_t> buffer(8, 0xAA);
  models::write_fixed_string(buffer.data(), buffer.size(), "ABCDEFGHIJ");
  CHECK_EQ(buffer, (std::vector<std::uint8_t>{'A', 'B', 'C', 'D', 'E', 'F', 'G', 0x00}));

  std::fill(buffer.begin(), buffer.end(), std::uint8_t{0xAA});
  models::write_fixed_string(buffer.data(), buffer.size(), "AB");
  CHECK_EQ(buffer, (std::vector<std::uint8_t>{'A', 'B', 0, 0, 0, 0, 0, 0}));

  std::fill(buffer.begin(), buffer.end(), std::uint8_t{0xAA});
  models::write_fixed_string(buffer.data(), 0, "AB");
  CHECK_EQ(buffer, (std::vector<std::uint8_t>{0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA}));
}

TEST_CASE("write_list emits the C# framing") {
  const Fixture fixture("marshal.txt");
  const std::vector<models::Module> modules{
      models::Module{1, "GlobalManager"},
      models::Module{9, "Certification"},
  };

  Packet packet(0x0000);
  models::write_list(packet, modules);
  CHECK_EQ(to_vector(packet.bytes()), fixture["marshal.writelist.module2"]);
}

TEST_CASE("TransferBuffer keeps the C# offset and size window") {
  TransferBuffer empty;
  CHECK_EQ(empty.length(), std::size_t{0});
  CHECK_EQ(empty.offset(), std::size_t{0});
  CHECK_EQ(empty.size(), std::size_t{0});

  TransferBuffer sized(16, 4, 8);
  CHECK_EQ(sized.length(), std::size_t{16});
  CHECK_EQ(sized.window().size(), std::size_t{8});
  CHECK(sized.window().data() == sized.buffer().data() + 4);

  // A window that runs past the end is clamped, not thrown.
  sized.set_offset(12);
  sized.set_size(100);
  CHECK_EQ(sized.window().size(), std::size_t{4});

  const std::vector<std::uint8_t> source{1, 2, 3, 4};
  TransferBuffer assigned(source, 1, 2, true);
  CHECK_EQ(assigned.length(), std::size_t{4});
  CHECK_EQ(to_vector(assigned.window()), (std::vector<std::uint8_t>{2, 3}));

  TransferBuffer copied(source, 0, 4, false);
  CHECK_EQ(copied.length(), std::size_t{4});
  CHECK_EQ(to_vector(copied.window()), source);

  // Copy construction is a deep copy of the bytes.
  TransferBuffer duplicate(copied);
  duplicate.buffer()[0] = 0xFF;
  CHECK_EQ(copied.buffer()[0], std::uint8_t{1});
}
