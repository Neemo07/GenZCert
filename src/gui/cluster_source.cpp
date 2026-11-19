#include "gui/cluster_source.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace replace::gui {
namespace {

[[nodiscard]] char lower(char value) noexcept {
  return static_cast<char>(std::tolower(static_cast<unsigned char>(value)));
}

[[nodiscard]] bool same_name(std::string_view left, std::string_view right) noexcept {
  if (left.size() != right.size()) {
    return false;
  }
  for (std::size_t index = 0; index < left.size(); ++index) {
    if (lower(left[index]) != lower(right[index])) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool is_hidden(std::string_view module, const HiddenModules& hidden_modules) {
  return std::any_of(hidden_modules.begin(), hidden_modules.end(),
                     [module](const std::string& name) { return same_name(module, name); });
}

}  // namespace

HiddenModules default_hidden_modules() {
  return {"SR_Client", "ServiceManager", "JmxMsgSvr", "JmxMessenger", "SMC"};
}

ClusterSnapshot snapshot_from_graph(const replace::common::CertificationManager& manager,
                                    const HiddenModules& hidden_modules) {
  // Index the names the rows refer to by id, so a body resolves its machine,
  // shard, and division without a second pass over those tables.
  std::unordered_map<std::uint32_t, std::string_view> machine_names;
  machine_names.reserve(manager.machines().size());
  for (const replace::common::models::ServerMachine& machine : manager.machines()) {
    machine_names.emplace(machine.id, machine.name);
  }

  std::unordered_map<std::uint16_t, std::string_view> shard_names;
  shard_names.reserve(manager.shards().size());
  for (const replace::common::models::Shard& shard : manager.shards()) {
    shard_names.emplace(shard.id, shard.name);
  }

  std::unordered_map<std::uint8_t, std::string_view> module_names;
  module_names.reserve(manager.modules().size());
  for (const replace::common::models::Module& module : manager.modules()) {
    module_names.emplace(module.id, module.name);
  }

  std::unordered_map<std::uint8_t, std::string_view> division_names;
  division_names.reserve(manager.divisions().size());
  for (const replace::common::models::Division& division : manager.divisions()) {
    division_names.emplace(division.id, division.name);
  }

  std::vector<ClusterNode> nodes;
  nodes.reserve(manager.bodies().size());
  for (const replace::common::models::ServerBody& body : manager.bodies()) {
    if (body.id == 0 || body.module_id == 0) {
      // A row without a body or module id cannot be named or keyed.
      continue;
    }

    const auto module = module_names.find(body.module_id);
    if (module == module_names.end() || module->second.empty() ||
        is_hidden(module->second, hidden_modules)) {
      // A row with no known or hidden module has no place in the tree.
      continue;
    }

    if (!body.service) {
      // The loader drops `Service = 0` rows, so this only catches a graph built by
      // a test or by hand. It stays because a spare row must never be drawn even
      // then: the schema preallocates one row per agent slot and switches `Service`
      // on the ones an operator enabled, which is what `_UpdateAgentCount` changes
      // (PRD D-25, D-45).
      continue;
    }

    ClusterNode node;
    node.body_id = static_cast<int>(body.id);
    node.module_id = static_cast<int>(body.module_id);
    node.port = static_cast<int>(body.bind_port);
    node.module = std::string(module->second);

    const auto machine = machine_names.find(body.machine_id);
    node.machine = machine == machine_names.end() ? std::string{} : std::string(machine->second);

    const auto shard = shard_names.find(body.shard_id);
    node.shard = shard == shard_names.end() ? std::string{} : std::string(shard->second);

    const auto division = division_names.find(body.division_id);
    node.division =
        division == division_names.end() ? std::string{} : std::string(division->second);

    node.certifier_id = static_cast<int>(body.certifier_id);
    node.service = body.service;
    nodes.push_back(std::move(node));
  }

  // The reference query orders by module name then body id; keep that so the
  // tree's sibling order does not depend on the load order.
  std::sort(nodes.begin(), nodes.end(), [](const ClusterNode& left, const ClusterNode& right) {
    if (left.module != right.module) {
      return left.module < right.module;
    }
    return left.body_id < right.body_id;
  });

  ClusterSnapshot snapshot = make_snapshot(std::move(nodes));
  snapshot.from_database = true;
  snapshot.status = "live";
  return snapshot;
}

}  // namespace replace::gui
