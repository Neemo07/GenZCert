#include "gui/cluster_layout.hpp"
#include "test_framework.hpp"

#include <cmath>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace {

using replace::gui::ClusterLayout;
using replace::gui::ClusterNode;
using replace::gui::ClusterSnapshot;
using replace::gui::LayoutNode;

constexpr float kCardWidth = 200.0F;
constexpr float kCardHeight = 80.0F;
constexpr float kGapX = 40.0F;
constexpr float kGapY = 20.0F;

[[nodiscard]] ClusterNode node(int body_id, int module_id, std::string module, int certifier) {
  ClusterNode result;
  result.body_id = body_id;
  result.module_id = module_id;
  result.module = std::move(module);
  result.certifier_id = certifier;
  result.service = body_id != 0;
  return result;
}

[[nodiscard]] const LayoutNode* find(const ClusterLayout& layout, int body_id) {
  for (const LayoutNode& entry : layout.nodes) {
    if (entry.body_id == body_id) {
      return &entry;
    }
  }
  return nullptr;
}

[[nodiscard]] bool near(float left, float right) { return std::abs(left - right) < 0.01F; }

}  // namespace

TEST_CASE("Cluster layout centres a certifier over its children") {
  std::vector<ClusterNode> nodes;
  nodes.push_back(node(1, 1, "Certification", 0));
  nodes.push_back(node(2, 2, "GatewayServer", 1));
  nodes.push_back(node(3, 3, "MachineManager", 1));

  const ClusterSnapshot snapshot = replace::gui::make_snapshot(std::move(nodes));
  CHECK_EQ(std::size_t{3}, snapshot.nodes.size());
  CHECK_EQ(std::size_t{2}, snapshot.edges.size());

  const ClusterLayout layout = replace::gui::compute_layout(snapshot, kCardWidth, kCardHeight,
                                                            kGapX, kGapY);
  CHECK_EQ(std::size_t{3}, layout.nodes.size());

  const LayoutNode* root = find(layout, 1);
  const LayoutNode* first = find(layout, 2);
  const LayoutNode* second = find(layout, 3);
  CHECK(root != nullptr);
  CHECK(first != nullptr);
  CHECK(second != nullptr);
  if (root == nullptr || first == nullptr || second == nullptr) {
    return;
  }

  CHECK_EQ(0, root->depth);
  CHECK_EQ(1, first->depth);
  CHECK_EQ(1, second->depth);
  CHECK(root->x < first->x);
  CHECK(near(first->x, second->x));
  CHECK(near(root->y, (first->y + second->y) / 2.0F));
  CHECK(std::abs(first->y - second->y) >= kCardHeight);
  CHECK(layout.height >= kCardHeight * 2.0F + kGapY);
  CHECK(layout.width >= kCardWidth * 2.0F + kGapX);
}

TEST_CASE("Cluster layout promotes a body whose certifier is missing") {
  std::vector<ClusterNode> nodes;
  nodes.push_back(node(7, 7, "AgentServer", 99));

  const ClusterLayout layout = replace::gui::compute_layout(
      replace::gui::make_snapshot(std::move(nodes)), kCardWidth, kCardHeight, kGapX, kGapY);
  const LayoutNode* only = find(layout, 7);
  CHECK(only != nullptr);
  if (only != nullptr) {
    CHECK_EQ(0, only->depth);
    CHECK(near(0.0F, only->x));
  }
}

TEST_CASE("Cluster layout draws a cycle instead of dropping it") {
  std::vector<ClusterNode> nodes;
  nodes.push_back(node(1, 1, "First", 2));
  nodes.push_back(node(2, 2, "Second", 1));

  const ClusterSnapshot snapshot = replace::gui::make_snapshot(std::move(nodes));
  const ClusterLayout layout = replace::gui::compute_layout(snapshot, kCardWidth, kCardHeight,
                                                            kGapX, kGapY);
  CHECK_EQ(std::size_t{2}, layout.nodes.size());
  const LayoutNode* first = find(layout, 1);
  const LayoutNode* second = find(layout, 2);
  CHECK(first != nullptr);
  CHECK(second != nullptr);
  if (first == nullptr || second == nullptr) {
    return;
  }
  CHECK(std::abs(first->y - second->y) >= kCardHeight);
  CHECK_EQ(0, first->depth);
}

TEST_CASE("Snapshot keeps one node per body and prefers bodies over module rows") {
  std::vector<ClusterNode> nodes;
  nodes.push_back(node(1, 4, "FarmManager", 0));
  nodes.push_back(node(1, 4, "FarmManager", 0));  // duplicate body id
  ClusterNode module_only = node(0, 4, "FarmManager", 0);
  nodes.push_back(module_only);

  const ClusterSnapshot snapshot = replace::gui::make_snapshot(std::move(nodes));
  CHECK_EQ(std::size_t{1}, snapshot.nodes.size());
  CHECK_EQ(1, snapshot.nodes.front().body_id);

  std::vector<ClusterNode> modules;
  modules.push_back(node(0, 9, "SMC", 0));
  modules.push_back(node(0, 10, "JmxMsgSvr", 0));
  const ClusterSnapshot detached = replace::gui::make_snapshot(std::move(modules));
  CHECK_EQ(std::size_t{2}, detached.nodes.size());
  CHECK(detached.edges.empty());
}

TEST_CASE("Start all order follows the body id the map shows") {
  ClusterSnapshot snapshot;
  // Module ids are deliberately scrambled: body 400 is module 11 (MachineManager)
  // and must still launch before body 500 (module 3). The order is the label's
  // leading number, not the module table's id.
  snapshot.nodes.push_back(node(900, 1, "SR_GameServer", 0));
  snapshot.nodes.push_back(node(200, 9, "GlobalManager", 0));
  snapshot.nodes.push_back(node(500, 3, "GatewayServer", 0));
  snapshot.nodes.push_back(node(400, 11, "MachineManager", 0));
  snapshot.nodes.push_back(node(100, 7, "Certification", 0));

  const std::vector<int> order = replace::gui::start_all_order(snapshot);

  CHECK_EQ(std::size_t{5}, order.size());
  CHECK_EQ(100, order[0]);
  CHECK_EQ(200, order[1]);
  CHECK_EQ(400, order[2]);
  CHECK_EQ(500, order[3]);
  CHECK_EQ(900, order[4]);
}

TEST_CASE("Demo topology mirrors the certification tree") {
  const ClusterSnapshot snapshot = replace::gui::demo_snapshot();

  CHECK(!snapshot.from_database);
  CHECK_EQ(std::string("demo"), snapshot.status);
  CHECK_EQ(std::size_t{9}, snapshot.nodes.size());
  CHECK_EQ(std::size_t{8}, snapshot.edges.size());

  std::size_t roots = 0;
  for (const ClusterNode& entry : snapshot.nodes) {
    if (entry.certifier_id == 0) {
      ++roots;
    }
  }
  CHECK_EQ(std::size_t{1}, roots);

  const ClusterLayout layout = replace::gui::compute_layout(snapshot, kCardWidth, kCardHeight,
                                                            kGapX, kGapY);
  CHECK_EQ(snapshot.nodes.size(), layout.nodes.size());
  int deepest = 0;
  for (const LayoutNode& entry : layout.nodes) {
    deepest = entry.depth > deepest ? entry.depth : deepest;
  }
  // 1 -> 100 -> 110 -> 112 -> 113 -> 119, the chain the reference window draws.
  CHECK_EQ(5, deepest);
}

TEST_CASE("Cluster layout is deterministic for equal input") {
  const ClusterSnapshot snapshot = replace::gui::demo_snapshot();
  const ClusterLayout first = replace::gui::compute_layout(snapshot, kCardWidth, kCardHeight,
                                                           kGapX, kGapY);
  const ClusterLayout second = replace::gui::compute_layout(snapshot, kCardWidth, kCardHeight,
                                                            kGapX, kGapY);
  CHECK_EQ(first.nodes.size(), second.nodes.size());
  for (std::size_t index = 0; index < first.nodes.size(); ++index) {
    CHECK_EQ(first.nodes[index].body_id, second.nodes[index].body_id);
    CHECK(near(first.nodes[index].x, second.nodes[index].x));
    CHECK(near(first.nodes[index].y, second.nodes[index].y));
  }
}
