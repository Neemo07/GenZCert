#include "fake_certification.hpp"
#include "gui/cluster_source.hpp"
#include "test_framework.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace {

using replace::common::CertificationData;
using replace::common::CertificationManager;
using replace::gui::ClusterNode;
using replace::gui::ClusterSnapshot;
using replace::testing::make_certification_graph;

[[nodiscard]] const ClusterNode* find_body(const ClusterSnapshot& snapshot, int body_id) {
  for (const ClusterNode& node : snapshot.nodes) {
    if (node.body_id == body_id) {
      return &node;
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE("Graph snapshot resolves machine, shard and division names") {
  CertificationData data = make_certification_graph();
  const CertificationManager manager(std::move(data));
  const ClusterSnapshot snapshot = replace::gui::snapshot_from_graph(manager,
                                                                    replace::gui::default_hidden_modules());

  CHECK(snapshot.from_database);
  CHECK_EQ(std::string("live"), snapshot.status);
  CHECK_EQ(std::size_t{3}, snapshot.nodes.size());
  CHECK_EQ(std::size_t{2}, snapshot.edges.size());

  const ClusterNode* certification_body = find_body(snapshot, 0x20);
  CHECK(certification_body != nullptr);
  if (certification_body == nullptr) {
    return;
  }
  CHECK_EQ(std::string("Certification"), certification_body->module);
  CHECK_EQ(std::string("MachineB"), certification_body->machine);
  CHECK_EQ(std::string("ShardA"), certification_body->shard);
  CHECK_EQ(std::string("West"), certification_body->division);
  CHECK_EQ(15000, certification_body->port);
  CHECK_EQ(0, certification_body->certifier_id);
}

TEST_CASE("Graph snapshot skips hidden modules") {
  CertificationData data = make_certification_graph();

  replace::common::models::Module client;
  client.id = 3;
  client.name = "SR_Client";
  data.modules.push_back(client);

  replace::common::models::ServerBody client_body;
  client_body.id = 0x12;
  client_body.module_id = 3;
  client_body.certifier_id = 0x20;
  data.bodies.push_back(client_body);

  const CertificationManager manager(std::move(data));
  const ClusterSnapshot snapshot = replace::gui::snapshot_from_graph(manager,
                                                                    replace::gui::default_hidden_modules());
  CHECK_EQ(std::size_t{3}, snapshot.nodes.size());
  CHECK(find_body(snapshot, 0x12) == nullptr);
}

TEST_CASE("Graph snapshot skips a body with no module row") {
  CertificationData data = make_certification_graph();
  data.bodies.at(1).module_id = 200;  // no such module

  const CertificationManager manager(std::move(data));
  const ClusterSnapshot snapshot = replace::gui::snapshot_from_graph(manager,
                                                                    replace::gui::default_hidden_modules());
  CHECK_EQ(std::size_t{2}, snapshot.nodes.size());
  CHECK(find_body(snapshot, 0x10) == nullptr);
  CHECK(find_body(snapshot, 0x20) != nullptr);
}

TEST_CASE("Graph snapshot skips a body that is not in service") {
  // `SRO_CERTIFICATION` preallocates an agent row per slot and switches `Service`
  // on the ones that are up, so the spare rows must not be drawn (PRD D-25).
  CertificationData data = make_certification_graph();
  data.bodies.at(2).service = false;  // MachineManager, out of service

  const CertificationManager manager(std::move(data));
  const ClusterSnapshot snapshot = replace::gui::snapshot_from_graph(manager,
                                                                    replace::gui::default_hidden_modules());
  CHECK_EQ(std::size_t{2}, snapshot.nodes.size());
  CHECK(find_body(snapshot, 0x11) == nullptr);
  CHECK(find_body(snapshot, 0x20) != nullptr);
  // The edge to the removed body goes with it, so no line points at nothing.
  CHECK_EQ(std::size_t{1}, snapshot.edges.size());
}

TEST_CASE("Graph snapshot orders nodes by module name then body id") {
  CertificationData data = make_certification_graph();
  const CertificationManager manager(std::move(data));
  const ClusterSnapshot snapshot = replace::gui::snapshot_from_graph(manager,
                                                                    replace::gui::default_hidden_modules());

  std::vector<std::string> modules;
  modules.reserve(snapshot.nodes.size());
  for (const ClusterNode& node : snapshot.nodes) {
    modules.push_back(node.module);
  }
  // Certification < GlobalManager < MachineManager, the query's ORDER BY.
  CHECK_EQ(std::size_t{3}, modules.size());
  if (modules.size() == 3) {
    CHECK_EQ(std::string("Certification"), modules[0]);
    CHECK_EQ(std::string("GlobalManager"), modules[1]);
    CHECK_EQ(std::string("MachineManager"), modules[2]);
  }
}

TEST_CASE("Graph snapshot keeps a body whose certifier edge is missing") {
  CertificationData data = make_certification_graph();
  data.bodies.at(1).certifier_id = 0x999;  // GlobalManager points nowhere

  const CertificationManager manager(std::move(data));
  const ClusterSnapshot snapshot = replace::gui::snapshot_from_graph(manager,
                                                                    replace::gui::default_hidden_modules());
  CHECK_EQ(std::size_t{3}, snapshot.nodes.size());
  const ClusterNode* orphan = find_body(snapshot, 0x10);
  CHECK(orphan != nullptr);
  if (orphan != nullptr) {
    CHECK_EQ(0x999, orphan->certifier_id);
  }
}

TEST_CASE("Graph snapshot is empty when every module is hidden") {
  const CertificationManager manager(make_certification_graph());
  replace::gui::HiddenModules hidden;
  for (const replace::common::models::Module& module : manager.modules()) {
    hidden.push_back(module.name);
  }

  const ClusterSnapshot snapshot = replace::gui::snapshot_from_graph(manager, hidden);
  CHECK(snapshot.nodes.empty());
  CHECK(snapshot.edges.empty());
}
