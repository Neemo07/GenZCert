#pragma once

#include "common/certification_manager.hpp"
#include "common/models/certification.hpp"

#include <cstdint>
#include <utility>

namespace replace::testing {

namespace models = replace::common::models;

/// The graph the protocol tests share: one certification body (0x20, module 9)
/// on machine 0x20, certifying GlobalManager (0x10, public cord to
/// 203.0.113.10) and MachineManager (0x11, private cord to 10.0.0.10).
[[nodiscard]] inline replace::common::CertificationData make_certification_graph(
    std::uint16_t global_manager_certifier = 0x20) {
  replace::common::CertificationData data;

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

  models::Shard shard;
  shard.id = 1;
  shard.farm_id = 1;
  shard.content_id = 1;
  shard.name = "ShardA";
  shard.max_user = 15000;
  data.shards.push_back(shard);

  models::Content content;
  content.id = 1;
  content.name = "Europe";
  data.contents.push_back(content);

  models::Division division;
  division.id = 1;
  division.name = "West";
  data.divisions.push_back(division);

  models::Farm farm;
  farm.id = 1;
  farm.division_id = 1;
  farm.name = "FarmA";
  data.farms.push_back(farm);

  models::FarmContent farm_content;
  farm_content.farm_id = 1;
  farm_content.content_id = 1;
  data.farm_contents.push_back(farm_content);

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
  global_manager_body.certifier_id = global_manager_certifier;
  data.bodies.push_back(global_manager_body);

  models::ServerBody machine_manager_body;
  machine_manager_body.id = 0x11;
  machine_manager_body.division_id = 1;
  machine_manager_body.farm_id = 1;
  machine_manager_body.shard_id = 1;
  machine_manager_body.machine_id = 0x10;
  machine_manager_body.module_id = 2;
  machine_manager_body.certifier_id = 0x20;
  data.bodies.push_back(machine_manager_body);

  models::ServerCord public_cord;
  public_cord.id = 0x100;
  public_cord.child_id = 0x10;
  public_cord.parent_id = 0x20;
  public_cord.bind_type = models::ServerCordBindType::public_bind;
  data.cords.push_back(public_cord);

  models::ServerCord private_cord;
  private_cord.id = 0x101;
  private_cord.child_id = 0x11;
  private_cord.parent_id = 0x20;
  private_cord.bind_type = models::ServerCordBindType::private_bind;
  data.cords.push_back(private_cord);

  return data;
}

}  // namespace replace::testing
