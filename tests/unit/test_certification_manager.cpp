#include "common/certification_manager.hpp"
#include "common/models/write_list.hpp"
#include "common/net/packet.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using replace::common::CertificationData;
using replace::common::CertificationError;
using replace::common::CertificationManager;
using replace::common::IShardStore;
using replace::common::Packet;
using replace::testing::Fixture;

namespace models = replace::common::models;

/// Records calls and lets a test force a failure, so "memory only after store
/// success" is observable.
class FakeShardStore final : public IShardStore {
 public:
  [[nodiscard]] bool update_name(std::uint16_t shard_id, std::string_view name) override {
    ++name_calls;
    last_name_id = shard_id;
    last_name.assign(name);
    return name_ok;
  }

  [[nodiscard]] bool update_max_user(std::uint16_t shard_id, std::int16_t max_user) override {
    ++max_user_calls;
    last_max_user_id = shard_id;
    last_max_user = max_user;
    return max_user_ok;
  }

  bool name_ok = true;
  bool max_user_ok = true;
  int name_calls = 0;
  int max_user_calls = 0;
  std::uint16_t last_name_id = 0;
  std::uint16_t last_max_user_id = 0;
  std::int16_t last_max_user = 0;
  std::string last_name;
};

/// Minimal graph: one certification body (module 9) with one cord to a
/// GlobalManager child (module 1), which is also the body a shard update targets.
[[nodiscard]] CertificationData make_graph() {
  CertificationData data;

  models::Module global_manager;
  global_manager.id = 1;
  global_manager.name = "GlobalManager";
  data.modules.push_back(global_manager);

  models::Module machine_manager;
  machine_manager.id = 2;
  machine_manager.name = "MachineManager";
  data.modules.push_back(machine_manager);

  models::Module certification;
  certification.id = 9;
  certification.name = "Certification";
  data.modules.push_back(certification);

  models::Content content;
  content.id = 1;
  content.name = "Europe";
  data.contents.push_back(content);

  models::Division division;
  division.id = 1;
  division.name = "West";
  division.db_config = "db=west";
  data.divisions.push_back(division);

  models::Farm farm;
  farm.id = 1;
  farm.division_id = 1;
  farm.name = "FarmA";
  farm.db_config = "db=farma";
  data.farms.push_back(farm);

  models::FarmContent farm_content;
  farm_content.farm_id = 1;
  farm_content.content_id = 1;
  data.farm_contents.push_back(farm_content);

  models::Shard shard;
  shard.id = 1;
  shard.farm_id = 1;
  shard.content_id = 1;
  shard.name = "ShardA";
  shard.db_config = "db=sharda";
  shard.log_db_config = "log=sharda";
  shard.max_user = 3000;
  shard.shard_manager_id = 0x11;
  data.shards.push_back(shard);

  models::ServerMachine machine_a;
  machine_a.id = 0x10;
  machine_a.division_id = 1;
  machine_a.name = "MachineA";
  machine_a.public_ip = "203.0.113.10";
  machine_a.private_ip = "10.0.0.10";
  data.machines.push_back(machine_a);

  models::ServerMachine machine_b;
  machine_b.id = 0x20;
  machine_b.division_id = 1;
  machine_b.name = "MachineB";
  machine_b.public_ip = "203.0.113.20";
  machine_b.private_ip = "10.0.0.20";
  data.machines.push_back(machine_b);

  // Deliberately the certification body first: the hotfix must move it last.
  models::ServerBody certification_body;
  certification_body.id = 0x20;
  certification_body.division_id = 1;
  certification_body.farm_id = 1;
  certification_body.shard_id = 1;
  certification_body.machine_id = 0x20;
  certification_body.module_id = 9;
  certification_body.bind_port = 15000;
  data.bodies.push_back(certification_body);

  models::ServerBody global_manager_body;
  global_manager_body.id = 0x10;
  global_manager_body.division_id = 1;
  global_manager_body.farm_id = 1;
  global_manager_body.shard_id = 1;
  global_manager_body.machine_id = 0x10;
  global_manager_body.module_id = 1;
  data.bodies.push_back(global_manager_body);

  models::ServerBody machine_manager_body;
  machine_manager_body.id = 0x11;
  machine_manager_body.division_id = 1;
  machine_manager_body.farm_id = 1;
  machine_manager_body.shard_id = 1;
  machine_manager_body.machine_id = 0x10;
  machine_manager_body.module_id = 2;
  data.bodies.push_back(machine_manager_body);

  models::ServerCord child_cord;
  child_cord.id = 0x100;
  child_cord.child_id = 0x10;
  child_cord.parent_id = 0x20;
  child_cord.bind_type = models::ServerCordBindType::public_bind;
  data.cords.push_back(child_cord);

  models::ServerCord other_cord;
  other_cord.id = 0x101;
  other_cord.child_id = 0x11;
  other_cord.parent_id = 0x10;  // Not under the certification body.
  data.cords.push_back(other_cord);

  return data;
}

TEST_CASE("A body with Service = 0 is dropped with its cords before anything reads it") {
  // `SRO_CERTIFICATION` preallocates one row per agent slot and sets `Service` on
  // the enabled ones. A slot that is off is not a server: it must not appear in the
  // acknowledge a client reads, in a lookup, or on the map (PRD D-45).
  CertificationData data = make_graph();
  models::ServerBody spare;
  spare.id = 0x12;
  spare.division_id = 1;
  spare.farm_id = 1;
  spare.shard_id = 1;
  spare.machine_id = 0x10;
  spare.module_id = 2;
  spare.certifier_id = 0x20;
  spare.service = false;
  data.bodies.push_back(spare);

  models::ServerCord spare_cord;
  spare_cord.id = 0x102;
  spare_cord.child_id = 0x12;
  spare_cord.parent_id = 0x20;
  data.cords.push_back(spare_cord);

  const CertificationManager manager(std::move(data));

  CHECK_EQ(std::size_t{3}, manager.bodies().size());
  CHECK(std::none_of(manager.bodies().begin(), manager.bodies().end(),
                     [](const models::ServerBody& body) { return body.id == 0x12; }));
  // The cord went with the body: no edge may point at a body nobody was told about.
  CHECK_EQ(std::size_t{2}, manager.cords().size());
  CHECK(std::none_of(manager.cords().begin(), manager.cords().end(),
                     [](const models::ServerCord& cord) { return cord.id == 0x102; }));

  // A body the database keeps in service is untouched.
  CHECK(std::any_of(manager.bodies().begin(), manager.bodies().end(),
                    [](const models::ServerBody& body) { return body.id == 0x10; }));
}

TEST_CASE("Acknowledge lists skip the bodies the database has out of service") {
  CertificationData data = make_graph();
  models::ServerBody spare;
  spare.id = 0x12;
  spare.module_id = 2;
  spare.certifier_id = 0x20;
  spare.service = false;
  data.bodies.push_back(spare);

  const CertificationManager manager(std::move(data));

  // The acknowledge is the byte list a peer reads, so the dropped slot must not be
  // in the bytes either. The list is written from `data_.bodies`, and the count
  // byte before each record is written per entry, so one fewer body means the
  // spare's record is not present at all: compare the two answer sizes.
  Packet with_spare(0xA003, false, true);
  manager.write_acknowledge(with_spare);

  Packet without_spare(0xA003, false, true);
  CertificationManager plain(make_graph());
  plain.write_acknowledge(without_spare);

  CHECK_EQ(without_spare.bytes().size(), with_spare.bytes().size());
}

TEST_CASE("Graph resolves the certification module, body, machine and cords") {
  const CertificationManager manager(make_graph());

  CHECK_EQ(std::string("Certification"), manager.certification_module().name);
  CHECK_EQ(std::uint8_t{9}, manager.certification_module().id);
  CHECK_EQ(std::uint16_t{0x20}, manager.certification_body().id);
  CHECK_EQ(std::uint32_t{0x20}, manager.certification_machine().id);
  CHECK_EQ(std::string("MachineB"), manager.certification_machine().name);

  // Only cords whose parent is the certification body are exposed.
  CHECK_EQ(std::size_t{1}, manager.certification_cords().size());
  CHECK_EQ(std::uint32_t{0x100}, manager.certification_cords()[0].id);
}

TEST_CASE("Graph moves the certification body last and sets it Blue") {
  const CertificationManager manager(make_graph());

  CHECK_EQ(std::size_t{3}, manager.bodies().size());
  // Original load order was 0x20, 0x10, 0x11; the hotfix appends 0x20.
  CHECK_EQ(std::uint16_t{0x10}, manager.bodies()[0].id);
  CHECK_EQ(std::uint16_t{0x11}, manager.bodies()[1].id);
  CHECK_EQ(std::uint16_t{0x20}, manager.bodies()[2].id);

  CHECK(manager.certification_body().state == models::ServerBodyState::blue);
  // Every other body keeps its default state.
  CHECK(manager.bodies()[0].state == models::ServerBodyState::none);
}

TEST_CASE("Reload replaces the graph in place and resolves the same anchors") {
  // The protocol server holds a reference to this manager, so a reload must
  // mutate it rather than build a new one: the anchors have to point at the new
  // rows and the old ones must be gone (PRD D-28).
  CertificationManager manager(make_graph());
  CHECK_EQ(std::uint16_t{0x20}, manager.certification_body().id);
  CHECK_EQ(std::size_t{1}, manager.certification_cords().size());

  CertificationData next = make_graph();
  next.bodies.at(0).bind_port = 32000;   // certification body
  next.bodies.erase(next.bodies.begin() + 2);  // drop MachineManager
  next.machines.at(1).private_ip = "192.168.1.120";

  manager.reload(std::move(next));

  CHECK_EQ(std::size_t{2}, manager.bodies().size());
  CHECK_EQ(std::uint16_t{0x20}, manager.certification_body().id);
  CHECK_EQ(32000, manager.certification_body().bind_port);
  CHECK_EQ(std::string("192.168.1.120"), manager.certification_machine().private_ip);
  CHECK(manager.certification_body().state == models::ServerBodyState::blue);
  // Body-last still applies after the reload, and the anchors point into the new
  // storage rather than the freed one.
  CHECK_EQ(std::uint16_t{0x10}, manager.bodies()[0].id);
  CHECK_EQ(std::uint16_t{0x20}, manager.bodies()[1].id);
  CHECK(manager.certification_body().id == manager.bodies().back().id);
}

TEST_CASE("A failed reload leaves the serving graph untouched") {
  CertificationManager manager(make_graph());
  const std::uint16_t body_id = manager.certification_body().id;
  const std::size_t bodies = manager.bodies().size();

  CertificationData broken = make_graph();
  broken.modules.erase(broken.modules.begin() + 2);  // drop Certification
  CHECK_THROWS_AS(manager.reload(std::move(broken)), CertificationError);

  // Same rows, same anchors: the previous graph is still being served.
  CHECK_EQ(bodies, manager.bodies().size());
  CHECK_EQ(body_id, manager.certification_body().id);
  CHECK_EQ(std::string("MachineB"), manager.certification_machine().name);
  CHECK_EQ(std::size_t{1}, manager.certification_cords().size());
}

TEST_CASE("Graph applies GlobalManager and MachineManager relations") {
  const CertificationManager manager(make_graph());

  CHECK_EQ(std::uint16_t{0x10}, manager.divisions()[0].global_manager_id);
  CHECK_EQ(std::uint16_t{0x11}, manager.machines()[0].machine_manager_id);
  // The machine with no MachineManager body keeps its default.
  CHECK_EQ(std::uint16_t{0}, manager.machines()[1].machine_manager_id);
}

TEST_CASE("Graph rejects a missing or duplicated certification row") {
  {
    CertificationData data = make_graph();
    data.modules.erase(data.modules.begin() + 2);  // drop Certification
    CHECK_THROWS_AS(CertificationManager{data}, CertificationError);
  }

  {
    CertificationData data = make_graph();
    data.modules.push_back(data.modules[2]);  // duplicate Certification
    CHECK_THROWS_AS(CertificationManager{data}, CertificationError);
  }

  {
    CertificationData data = make_graph();
    data.bodies.erase(data.bodies.begin());  // drop the certification body
    CHECK_THROWS_AS(CertificationManager{data}, CertificationError);
  }

  {
    CertificationData data = make_graph();
    data.bodies.push_back(data.bodies[0]);  // two bodies for module 9
    CHECK_THROWS_AS(CertificationManager{data}, CertificationError);
  }

  {
    CertificationData data = make_graph();
    data.machines.erase(data.machines.begin() + 1);  // certification machine gone
    CHECK_THROWS_AS(CertificationManager{data}, CertificationError);
  }

  {
    CertificationData data = make_graph();
    data.modules[0].name = "NotGlobalManager";  // relations cannot be applied
    CHECK_THROWS_AS(CertificationManager{data}, CertificationError);
  }
}

TEST_CASE("Graph tolerates an empty optional table") {
  CertificationData data = make_graph();
  data.cords.clear();
  data.farm_contents.clear();

  // Empty tables only log Fatal; they do not abort (PRD FR-4 item 6).
  const CertificationManager manager(std::move(data));
  CHECK(manager.cords().empty());
  CHECK(manager.certification_cords().empty());
  CHECK_EQ(std::uint16_t{0x20}, manager.certification_body().id);
}

TEST_CASE("Graph looks up bodies and cords for the protocol handlers") {
  CertificationManager manager(make_graph());

  CHECK_EQ(std::uint16_t{0x10}, manager.body_by_id(0x10).id);
  CHECK_EQ(std::uint32_t{0x101}, manager.cord_by_id(0x101).id);
  CHECK_EQ(std::string("GlobalManager"), manager.module_by_name("GlobalManager").name);
  CHECK_THROWS_AS(manager.body_by_id(0x9999), CertificationError);
  CHECK_THROWS_AS(manager.cord_by_id(0x9999), CertificationError);
}

TEST_CASE("Shard name update validates before it writes") {
  auto store = std::make_shared<FakeShardStore>();
  CertificationManager manager(make_graph(), store);

  // Unknown shard: rejected without touching the store.
  CHECK(!manager.update_shard_name(999, "Name"));
  CHECK_EQ(0, store->name_calls);

  // Empty and whitespace-only names are rejected (IsNullOrWhiteSpace).
  CHECK(!manager.update_shard_name(1, ""));
  CHECK(!manager.update_shard_name(1, "   "));
  CHECK(!manager.update_shard_name(1, "\t\r\n"));
  CHECK(!manager.update_shard_name(1, std::string_view(" \xA0 ", 3)));
  CHECK_EQ(0, store->name_calls);

  // 32 bytes is accepted, 33 is not.
  const std::string exactly_32(32, 'x');
  CHECK(manager.update_shard_name(1, exactly_32));
  CHECK_EQ(1, store->name_calls);
  CHECK_EQ(std::string(exactly_32), manager.find_shard(1)->name);

  const std::string too_long(33, 'y');
  CHECK(!manager.update_shard_name(1, too_long));
  CHECK_EQ(1, store->name_calls);
  CHECK_EQ(std::string(exactly_32), manager.find_shard(1)->name);
}

TEST_CASE("Shard update changes memory only after the store accepts") {
  auto store = std::make_shared<FakeShardStore>();
  CertificationManager manager(make_graph(), store);

  store->name_ok = false;
  CHECK(!manager.update_shard_name(1, "Rejected"));
  CHECK_EQ(1, store->name_calls);
  CHECK_EQ(std::uint16_t{1}, store->last_name_id);
  CHECK_EQ(std::string("Rejected"), store->last_name);
  CHECK_EQ(std::string("ShardA"), manager.find_shard(1)->name);

  store->name_ok = true;
  CHECK(manager.update_shard_name(1, "ShardA2"));
  CHECK_EQ(std::string("ShardA2"), manager.find_shard(1)->name);
}

TEST_CASE("Shard max-user update rejects non-positive values and writes ordered") {
  auto store = std::make_shared<FakeShardStore>();
  CertificationManager manager(make_graph(), store);

  CHECK(!manager.update_shard_max_user(999, 100));
  CHECK_EQ(0, store->max_user_calls);

  CHECK(!manager.update_shard_max_user(1, 0));
  CHECK(!manager.update_shard_max_user(1, -1));
  CHECK_EQ(0, store->max_user_calls);

  store->max_user_ok = false;
  CHECK(!manager.update_shard_max_user(1, 2500));
  CHECK_EQ(1, store->max_user_calls);
  CHECK_EQ(std::int16_t{2500}, store->last_max_user);
  CHECK_EQ(std::uint16_t{3000}, manager.find_shard(1)->max_user);

  store->max_user_ok = true;
  CHECK(manager.update_shard_max_user(1, 2500));
  CHECK_EQ(std::uint16_t{2500}, manager.find_shard(1)->max_user);
}

TEST_CASE("Shard update fails cleanly without a store") {
  CertificationManager manager(make_graph());
  CHECK(!manager.update_shard_name(1, "NoStore"));
  CHECK(!manager.update_shard_max_user(1, 100));
  CHECK_EQ(std::string("ShardA"), manager.find_shard(1)->name);
}

TEST_CASE("Acknowledge bytes match the C# WriteAcknowledge fixture") {
  const Fixture fixture("acknowledge.txt");

  // Same rows as `GoldenVectors.BuildAcknowledge`, built the same way: the
  // fixture was generated by injecting fields, so the runtime relations and the
  // Blue state must NOT be applied here. That keeps this a byte-for-byte test of
  // the write path alone.
  CertificationData data;

  data.modules = {models::Module{1, "GlobalManager"}, models::Module{9, "Certification"}};
  data.contents = {models::Content{1, "Europe"}, models::Content{2, "Asia"}};

  {
    models::Division west;
    west.id = 1;
    west.name = "West";
    west.db_config = "db=west";
    west.global_manager_id = 0x0101;
    models::Division east;
    east.id = 2;
    east.name = "East";
    east.db_config = "db=east";
    east.global_manager_id = 0x0102;
    data.divisions = {west, east};
  }

  {
    models::Farm farm_a{};
    farm_a.id = 1;
    farm_a.division_id = 1;
    farm_a.name = "FarmA";
    farm_a.db_config = "db=farma";
    models::Farm farm_b{};
    farm_b.id = 2;
    farm_b.division_id = 2;
    farm_b.name = "FarmB";
    farm_b.db_config = "db=farmb";
    data.farms = {farm_a, farm_b};
  }

  {
    models::FarmContent first;
    first.farm_id = 1;
    first.content_id = 1;
    first.unknown = {1, 2, 3, 4};
    models::FarmContent second;
    second.farm_id = 2;
    second.content_id = 2;
    second.unknown = {5, 6, 7, 8};
    data.farm_contents = {first, second};
  }

  {
    models::Shard shard_a;
    shard_a.id = 1;
    shard_a.farm_id = 1;
    shard_a.content_id = 1;
    shard_a.name = "ShardA";
    shard_a.db_config = "db=sharda";
    shard_a.log_db_config = "log=sharda";
    shard_a.max_user = 3000;
    shard_a.shard_manager_id = 0x11;
    shard_a.unknown = {1, 2, 3, 4, 5, 6, 7};

    models::Shard shard_b;
    shard_b.id = 2;
    shard_b.farm_id = 2;
    shard_b.content_id = 2;
    shard_b.name = "ShardB";
    shard_b.db_config = "db=shardb";
    shard_b.log_db_config = "log=shardb";
    shard_b.max_user = 2500;
    shard_b.shard_manager_id = 0x12;
    shard_b.unknown = {2, 3, 4, 5, 6, 7, 8};

    data.shards = {shard_a, shard_b};
  }

  {
    models::ServerMachine machine_a;
    machine_a.id = 0x10;
    machine_a.division_id = 1;
    machine_a.name = "MachineA";
    machine_a.public_ip = "203.0.113.10";
    machine_a.private_ip = "10.0.0.10";
    machine_a.machine_manager_id = 0x0101;

    models::ServerMachine machine_b;
    machine_b.id = 0x20;
    machine_b.division_id = 2;
    machine_b.name = "MachineB";
    machine_b.public_ip = "203.0.113.20";
    machine_b.private_ip = "10.0.0.20";
    machine_b.machine_manager_id = 0x0102;

    data.machines = {machine_a, machine_b};
  }

  {
    models::ServerBody global_manager_body;
    global_manager_body.id = 0x10;
    global_manager_body.division_id = 1;
    global_manager_body.farm_id = 1;
    global_manager_body.shard_id = 1;
    global_manager_body.machine_id = 0x10;
    global_manager_body.module_id = 1;
    global_manager_body.module_type = 0;
    global_manager_body.certifier_id = 0;
    global_manager_body.bind_port = 0;
    global_manager_body.state = models::ServerBodyState::wait;
    for (std::size_t index = 0; index < global_manager_body.unknown.size(); ++index) {
      global_manager_body.unknown[index] = static_cast<std::uint8_t>(0x10 + index);
    }

    models::ServerBody certification_body;
    certification_body.id = 0x20;
    certification_body.division_id = 2;
    certification_body.farm_id = 2;
    certification_body.shard_id = 2;
    certification_body.machine_id = 0x20;
    certification_body.module_id = 9;
    certification_body.bind_port = 15000;
    certification_body.state = models::ServerBodyState::blue;
    for (std::size_t index = 0; index < certification_body.unknown.size(); ++index) {
      certification_body.unknown[index] = static_cast<std::uint8_t>(0x20 + index);
    }

    // The fixture already had the certification body last (the load-time hotfix).
    data.bodies = {global_manager_body, certification_body};
  }

  {
    models::ServerCord public_cord;
    public_cord.id = 0x100;
    public_cord.child_id = 0x20;
    public_cord.parent_id = 0x20;
    public_cord.bind_type = models::ServerCordBindType::public_bind;
    public_cord.state = models::ServerCordState::established;
    public_cord.unknown_uint1 = 1;

    models::ServerCord private_cord;
    private_cord.id = 0x101;
    private_cord.child_id = 0x20;
    private_cord.parent_id = 0x10;
    private_cord.bind_type = models::ServerCordBindType::private_bind;
    private_cord.state = models::ServerCordState::blind;
    private_cord.unknown_uint1 = 2;

    data.cords = {public_cord, private_cord};
  }

  Packet packet(0x0000);
  replace::common::write_acknowledge_lists(packet, data);

  const std::vector<std::uint8_t> actual(packet.bytes().begin(), packet.bytes().end());
  CHECK_EQ(fixture["ack.stream"], actual);

  // The trailer is the commented-out security-description flag.
  const std::vector<std::uint8_t>& trailing = fixture["ack.trailing_flag"];
  CHECK_EQ(std::size_t{1}, trailing.size());
  CHECK_EQ(std::uint8_t{0x00}, actual.back());

  // Each section must also match on its own, so a mismatch names the table.
  const std::pair<std::string_view, std::function<void(Packet&)>> sections[] = {
      {"module", [&data](Packet& out) { models::write_list(out, data.modules); }},
      {"content", [&data](Packet& out) { models::write_list(out, data.contents); }},
      {"division", [&data](Packet& out) { models::write_list(out, data.divisions); }},
      {"farm", [&data](Packet& out) { models::write_list(out, data.farms); }},
      {"farmcontent", [&data](Packet& out) { models::write_list(out, data.farm_contents); }},
      {"shard", [&data](Packet& out) { models::write_list(out, data.shards); }},
      {"servermachine", [&data](Packet& out) { models::write_list(out, data.machines); }},
      {"serverbody", [&data](Packet& out) { models::write_list(out, data.bodies); }},
      {"servercord", [&data](Packet& out) { models::write_list(out, data.cords); }},
  };

  for (const auto& [name, write] : sections) {
    Packet section(0x0000);
    write(section);
    const std::vector<std::uint8_t> bytes(section.bytes().begin(), section.bytes().end());
    CHECK_EQ(fixture["ack.section." + std::string(name) + ".bytes"], bytes);
  }
}

}  // namespace
