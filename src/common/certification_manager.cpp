#include "common/certification_manager.hpp"

#include "common/log.hpp"
#include "common/models/write_list.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace replace::common {
namespace {

Logger& certification_logger() { return Logger::get("CertificationManager"); }

/// `string.IsNullOrWhiteSpace` over CP1252 bytes; 0xA0 is the non-breaking space
/// .NET also treats as whitespace.
[[nodiscard]] bool is_blank(std::string_view text) {
  if (text.empty()) {
    return true;
  }
  for (const char character : text) {
    const auto byte = static_cast<unsigned char>(character);
    const bool space = byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r' ||
                       byte == '\f' || byte == '\v' || byte == 0xA0;
    if (!space) {
      return false;
    }
  }
  return true;
}

/// `Single` semantics: exactly one match, otherwise the original threw.
void require_single(std::size_t matches, std::string_view what) {
  if (matches == 1) {
    return;
  }
  throw CertificationError(
      matches == 0 ? "no " + std::string(what) + " in the certification graph"
                   : "more than one " + std::string(what) + " in the certification graph");
}

}  // namespace

CertificationManager::CertificationManager(CertificationData data,
                                           std::shared_ptr<IShardStore> shard_store,
                                           std::string_view module_name)
    : data_(std::move(data)),
      shard_store_(std::move(shard_store)),
      module_name_(module_name) {
  drop_bodies_out_of_service();
  validate_lists();
  apply_runtime_relations();
  resolve_certification(module_name);
}

void CertificationManager::reload(CertificationData data) {
  // Resolve the new rows in a separate manager first, so a graph that fails
  // validation or cannot be resolved throws here and leaves the serving graph
  // untouched.
  CertificationManager fresh(std::move(data), shard_store_, module_name_);
  // Adopt its state. Moving a vector transfers its element buffer, so the
  // pointers `fresh` derived into those buffers still address the same rows once
  // `data_` owns them; that is what makes the reload possible in place.
  data_ = std::move(fresh.data_);
  certification_module_ = fresh.certification_module_;
  certification_body_ = fresh.certification_body_;
  certification_machine_ = fresh.certification_machine_;
  certification_cords_ = std::move(fresh.certification_cords_);
}

void CertificationManager::resolve_certification(std::string_view module_name) {
  // `Single` by name, then the body whose module matches, then its machine, then
  // the cords that hang off it. Any ambiguity aborts startup (FR-4 item 6).
  const std::size_t module_matches = static_cast<std::size_t>(
      std::count_if(data_.modules.begin(), data_.modules.end(),
                    [module_name](const models::Module& module) {
                      return module.name == module_name;
                    }));
  require_single(module_matches, "module named '" + std::string(module_name) + "'");
  certification_module_ = &*std::find_if(data_.modules.begin(), data_.modules.end(),
                                         [module_name](const models::Module& module) {
                                           return module.name == module_name;
                                         });

  const std::uint8_t module_id = certification_module_->id;
  const std::size_t body_matches =
      static_cast<std::size_t>(std::count_if(data_.bodies.begin(), data_.bodies.end(),
                                            [module_id](const models::ServerBody& body) {
                                              return body.module_id == module_id;
                                            }));
  require_single(body_matches, "body for the certification module");
  certification_body_ = &*std::find_if(data_.bodies.begin(), data_.bodies.end(),
                                       [module_id](const models::ServerBody& body) {
                                         return body.module_id == module_id;
                                       });

  const std::uint32_t machine_id = certification_body_->machine_id;
  const std::size_t machine_matches = static_cast<std::size_t>(
      std::count_if(data_.machines.begin(), data_.machines.end(),
                    [machine_id](const models::ServerMachine& machine) {
                      return machine.id == machine_id;
                    }));
  require_single(machine_matches, "machine for the certification body");
  certification_machine_ = &*std::find_if(data_.machines.begin(), data_.machines.end(),
                                          [machine_id](const models::ServerMachine& machine) {
                                            return machine.id == machine_id;
                                          });

  // Cords are copied: the original enumerated a live `Where` result, and the
  // handlers walk the same short list for every certification request.
  const std::uint16_t body_id = certification_body_->id;
  certification_cords_.clear();
  for (const models::ServerCord& cord : data_.cords) {
    if (cord.parent_id == body_id) {
      certification_cords_.push_back(cord);
    }
  }

  // Must happen before the body-last move: erasing from the vector invalidates
  // every pointer into it, so the body pointer is rebuilt afterwards.
  move_certification_body_last();

  certification_body_ = &*std::find_if(data_.bodies.begin(), data_.bodies.end(),
                                       [body_id](const models::ServerBody& body) {
                                         return body.id == body_id;
                                       });
  certification_body_->state = models::ServerBodyState::blue;
}

void CertificationManager::drop_bodies_out_of_service() {
  // `SRO_CERTIFICATION` preallocates one `ServerBody` row per agent and game
  // server a shard can run and marks the enabled ones with `Service = 1`, which
  // is what `_UpdateAgentCount` switches. A row with `Service = 0` is an empty
  // slot, not a server: the graph drops it here, before any relation is derived,
  // so it cannot appear in the acknowledge a client reads, in a lookup, or on the
  // map. Dropping it in one place keeps those three views from disagreeing.
  const std::size_t before = data_.bodies.size();
  data_.bodies.erase(std::remove_if(data_.bodies.begin(), data_.bodies.end(),
                                    [](const models::ServerBody& body) {
                                      return !body.service;
                                    }),
                     data_.bodies.end());
  if (data_.bodies.size() == before) {
    return;
  }

  // A cord is an edge between two bodies, so one that names a dropped slot has no
  // meaning any more: keeping it would point the tree at a body the clients were
  // never told about.
  data_.cords.erase(
      std::remove_if(data_.cords.begin(), data_.cords.end(),
                     [this](const models::ServerCord& cord) {
                       const auto names_unknown_body = [this](std::uint16_t body_id) {
                         return std::none_of(data_.bodies.begin(), data_.bodies.end(),
                                             [body_id](const models::ServerBody& body) {
                                               return body.id == body_id;
                                             });
                       };
                       return names_unknown_body(cord.child_id) ||
                              names_unknown_body(cord.parent_id);
                     }),
      data_.cords.end());

  certification_logger().info("dropped " + std::to_string(before - data_.bodies.size()) +
                              " ServerBody row(s) with Service = 0");
}

void CertificationManager::validate_lists() const {
  const auto check = [](const auto& list, std::string_view name) {
    if (list.empty()) {
      certification_logger().fatal(std::string(name) + " is empty.");
    }
  };
  check(data_.modules, "modules");
  check(data_.contents, "contents");
  check(data_.divisions, "divisions");
  check(data_.farms, "farms");
  check(data_.farm_contents, "farm_contents");
  check(data_.shards, "shards");
  check(data_.machines, "machines");
  check(data_.bodies, "bodies");
  check(data_.cords, "cords");
}

models::Module& CertificationManager::single_module_by_name(std::string_view name) {
  const std::size_t matches = static_cast<std::size_t>(
      std::count_if(data_.modules.begin(), data_.modules.end(),
                    [name](const models::Module& module) { return module.name == name; }));
  require_single(matches, "module named '" + std::string(name) + "'");
  const auto found = std::find_if(data_.modules.begin(), data_.modules.end(),
                                  [name](const models::Module& module) {
                                    return module.name == name;
                                  });
  return *found;
}

void CertificationManager::apply_runtime_relations() {
  // GlobalManager bodies stamp their division with the manager's body ID.
  {
    const models::Module& global_manager = single_module_by_name("GlobalManager");
    const std::uint8_t module_id = global_manager.id;
    for (const models::ServerBody& body : data_.bodies) {
      if (body.module_id != module_id) {
        continue;
      }
      const std::size_t matches = static_cast<std::size_t>(
          std::count_if(data_.divisions.begin(), data_.divisions.end(),
                        [&body](const models::Division& division) {
                          return division.id == body.division_id;
                        }));
      require_single(matches, "division for a GlobalManager body");
      auto division = std::find_if(data_.divisions.begin(), data_.divisions.end(),
                                   [&body](const models::Division& entry) {
                                     return entry.id == body.division_id;
                                   });
      division->global_manager_id = body.id;
    }
  }

  // MachineManager bodies stamp their machine the same way.
  {
    const models::Module& machine_manager = single_module_by_name("MachineManager");
    const std::uint8_t module_id = machine_manager.id;
    for (const models::ServerBody& body : data_.bodies) {
      if (body.module_id != module_id) {
        continue;
      }
      const std::size_t matches = static_cast<std::size_t>(
          std::count_if(data_.machines.begin(), data_.machines.end(),
                        [&body](const models::ServerMachine& machine) {
                          return machine.id == body.machine_id;
                        }));
      require_single(matches, "machine for a MachineManager body");
      auto machine = std::find_if(data_.machines.begin(), data_.machines.end(),
                                  [&body](const models::ServerMachine& entry) {
                                    return entry.id == body.machine_id;
                                  });
      machine->machine_manager_id = body.id;
    }
  }
}

void CertificationManager::move_certification_body_last() {
  if (certification_module_ == nullptr) {
    return;
  }
  const std::uint8_t module_id = certification_module_->id;
  const auto found = std::find_if(data_.bodies.begin(), data_.bodies.end(),
                                  [module_id](const models::ServerBody& body) {
                                    return body.module_id == module_id;
                                  });
  if (found == data_.bodies.end()) {
    return;
  }
  // Erase then append: the original called List.Remove + List.Add, which keeps
  // the relative order of every other body.
  models::ServerBody body = *found;
  data_.bodies.erase(found);
  data_.bodies.push_back(std::move(body));
}

models::ServerBody& CertificationManager::body_by_id(std::uint16_t body_id) {
  const std::size_t matches = static_cast<std::size_t>(
      std::count_if(data_.bodies.begin(), data_.bodies.end(),
                    [body_id](const models::ServerBody& body) { return body.id == body_id; }));
  require_single(matches, "server body " + std::to_string(body_id));
  const auto found = std::find_if(data_.bodies.begin(), data_.bodies.end(),
                                  [body_id](const models::ServerBody& body) {
                                    return body.id == body_id;
                                  });
  return *found;
}

models::ServerCord& CertificationManager::cord_by_id(std::uint32_t cord_id) {
  const std::size_t matches = static_cast<std::size_t>(
      std::count_if(data_.cords.begin(), data_.cords.end(),
                    [cord_id](const models::ServerCord& cord) { return cord.id == cord_id; }));
  require_single(matches, "server cord " + std::to_string(cord_id));
  const auto found = std::find_if(data_.cords.begin(), data_.cords.end(),
                                  [cord_id](const models::ServerCord& cord) {
                                    return cord.id == cord_id;
                                  });
  return *found;
}

const models::Module& CertificationManager::module_by_name(std::string_view name) const {
  const std::size_t matches = static_cast<std::size_t>(
      std::count_if(data_.modules.begin(), data_.modules.end(),
                    [name](const models::Module& module) { return module.name == name; }));
  require_single(matches, "module named '" + std::string(name) + "'");
  const auto found = std::find_if(data_.modules.begin(), data_.modules.end(),
                                  [name](const models::Module& module) {
                                    return module.name == name;
                                  });
  return *found;
}

models::Shard* CertificationManager::find_shard(std::uint16_t shard_id) noexcept {
  const auto found = std::find_if(data_.shards.begin(), data_.shards.end(),
                                  [shard_id](const models::Shard& shard) {
                                    return shard.id == shard_id;
                                  });
  return found == data_.shards.end() ? nullptr : &*found;
}

bool CertificationManager::update_shard_name(std::uint16_t shard_id, std::string_view shard_name) {
  models::Shard* shard = find_shard(shard_id);
  if (shard == nullptr) {
    return false;
  }

  // `IsNullOrWhiteSpace(name) || name.Length > 32`.
  if (is_blank(shard_name) || shard_name.size() > 32) {
    return false;
  }

  if (shard_store_ == nullptr) {
    certification_logger().error("shard name update rejected: no shard store configured");
    return false;
  }

  // Database first, memory second: a failed write must not desynchronise the
  // graph from the table.
  if (!shard_store_->update_name(shard_id, shard_name)) {
    return false;
  }
  shard->name = std::string(shard_name);
  return true;
}

bool CertificationManager::update_shard_max_user(std::uint16_t shard_id, std::int16_t max_user) {
  models::Shard* shard = find_shard(shard_id);
  if (shard == nullptr) {
    return false;
  }
  if (max_user <= 0) {
    return false;
  }

  if (shard_store_ == nullptr) {
    certification_logger().error("shard max-user update rejected: no shard store configured");
    return false;
  }

  if (!shard_store_->update_max_user(shard_id, max_user)) {
    return false;
  }
  shard->max_user = static_cast<std::uint16_t>(max_user);
  return true;
}

void CertificationManager::write_acknowledge(Packet& packet) const {
  write_acknowledge_lists(packet, data_);
}

void write_acknowledge_lists(Packet& packet, const CertificationData& data) {
  models::write_list(packet, data.modules);
  models::write_list(packet, data.contents);
  models::write_list(packet, data.divisions);
  models::write_list(packet, data.farms);
  models::write_list(packet, data.farm_contents);
  models::write_list(packet, data.shards);
  models::write_list(packet, data.machines);
  models::write_list(packet, data.bodies);
  models::write_list(packet, data.cords);

  // Stands in for the commented-out `writeSecurityDesc` bool.
  packet.write_bool(false);
}

}  // namespace replace::common
