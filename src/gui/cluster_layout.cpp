#include "gui/cluster_layout.hpp"

#include <algorithm>
#include <cstddef>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace replace::gui {
namespace {

constexpr float kMinParentOffset = 0.0F;

[[nodiscard]] ClusterNode demo_node(int body_id, std::string module, int module_id, int port,
                                    std::string machine, std::string shard, std::string division,
                                    int certifier_id) {
  ClusterNode node;
  node.body_id = body_id;
  node.module_id = module_id;
  node.module = std::move(module);
  node.port = port;
  node.machine = std::move(machine);
  node.shard = std::move(shard);
  node.division = std::move(division);
  node.certifier_id = certifier_id;
  node.service = true;
  return node;
}

}  // namespace

ClusterSnapshot make_snapshot(std::vector<ClusterNode> nodes) {
  ClusterSnapshot snapshot;
  std::unordered_map<int, std::size_t> index_by_body;
  std::unordered_set<int> seen_modules_with_body;

  // A module contributes one node per service body; a body without a matching
  // module id is still drawn, because the database says it exists.
  for (ClusterNode& node : nodes) {
    if (node.service && node.body_id != 0) {
      seen_modules_with_body.insert(node.module_id);
    }
  }

  std::vector<ClusterNode> kept;
  kept.reserve(nodes.size());
  std::unordered_set<int> seen_body_ids;
  for (ClusterNode& node : nodes) {
    if (node.body_id != 0) {
      if (seen_body_ids.count(node.body_id) != 0) {
        continue;
      }
      seen_body_ids.insert(node.body_id);
    } else if (seen_modules_with_body.count(node.module_id) != 0) {
      // A module that has service bodies is represented by them only.
      continue;
    }
    kept.push_back(std::move(node));
  }

  snapshot.nodes = std::move(kept);
  for (std::size_t index = 0; index < snapshot.nodes.size(); ++index) {
    index_by_body[snapshot.nodes[index].body_id] = index;
  }

  for (const ClusterNode& node : snapshot.nodes) {
    if (node.certifier_id == 0 || node.certifier_id == node.body_id) {
      continue;
    }
    const auto parent = index_by_body.find(node.certifier_id);
    if (parent == index_by_body.end()) {
      continue;
    }
    snapshot.edges.push_back(ClusterEdge{node.certifier_id, node.body_id});
  }

  return snapshot;
}

ClusterLayout compute_layout(const ClusterSnapshot& snapshot, float card_width, float card_height,
                             float horizontal_gap, float vertical_gap) {
  ClusterLayout layout;
  const std::size_t count = snapshot.nodes.size();
  if (count == 0) {
    return layout;
  }

  std::unordered_map<int, std::size_t> index_by_body;
  index_by_body.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    index_by_body[snapshot.nodes[index].body_id] = index;
  }

  std::vector<std::vector<std::size_t>> children(count);
  std::vector<bool> has_parent(count, false);
  for (const ClusterEdge& edge : snapshot.edges) {
    const auto parent = index_by_body.find(edge.parent);
    const auto child = index_by_body.find(edge.child);
    if (parent == index_by_body.end() || child == index_by_body.end()) {
      continue;
    }
    if (parent->second == child->second) {
      continue;
    }
    children[parent->second].push_back(child->second);
    has_parent[child->second] = true;
  }
  for (std::vector<std::size_t>& list : children) {
    std::sort(list.begin(), list.end(), [&snapshot](std::size_t left, std::size_t right) {
      return snapshot.nodes[left].body_id < snapshot.nodes[right].body_id;
    });
  }

  std::vector<std::size_t> roots;
  roots.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    if (!has_parent[index]) {
      roots.push_back(index);
    }
  }
  std::sort(roots.begin(), roots.end(), [&snapshot](std::size_t left, std::size_t right) {
    return snapshot.nodes[left].body_id < snapshot.nodes[right].body_id;
  });

  layout.nodes.resize(count);
  for (std::size_t index = 0; index < count; ++index) {
    layout.nodes[index].body_id = snapshot.nodes[index].body_id;
    layout.nodes[index].module_id = snapshot.nodes[index].module_id;
  }

  std::vector<bool> visited(count, false);
  std::vector<std::size_t> order;  // post-order across all trees
  order.reserve(count);

  // Iterative post-order: the tree can be deeper than the demo's six levels, and
  // recursion on untrusted database content is a stack risk.
  struct Frame final {
    std::size_t index;
    std::size_t child_cursor;
    int depth;
  };

  for (const std::size_t root : roots) {
    if (visited[root]) {
      continue;
    }
    std::vector<Frame> stack;
    stack.push_back(Frame{root, 0, 0});
    visited[root] = true;
    while (!stack.empty()) {
      Frame& frame = stack.back();
      const std::size_t node_index = frame.index;
      layout.nodes[node_index].depth = std::max(layout.nodes[node_index].depth, frame.depth);
      if (frame.child_cursor < children[node_index].size()) {
        const std::size_t child = children[node_index][frame.child_cursor++];
        if (!visited[child]) {
          visited[child] = true;
          stack.push_back(Frame{child, 0, frame.depth + 1});
        }
        continue;
      }
      order.push_back(node_index);
      stack.pop_back();
    }
  }

  // Children left unvisited belong to a cycle; draw them at depth zero in input
  // order so the map still shows every row instead of hiding it. Their recorded
  // edges are not a tree, so they are removed before placement; otherwise each
  // member would be positioned from the other and the whole cycle would stack on
  // one row.
  std::vector<std::size_t> detached;
  for (std::size_t index = 0; index < count; ++index) {
    if (!visited[index]) {
      visited[index] = true;
      layout.nodes[index].depth = 0;
      order.push_back(index);
      detached.push_back(index);
    }
  }
  if (!detached.empty()) {
    const std::unordered_set<std::size_t> members(detached.begin(), detached.end());
    for (std::vector<std::size_t>& list : children) {
      list.erase(std::remove_if(list.begin(), list.end(),
                                [&members](std::size_t entry) {
                                  return members.count(entry) != 0;
                                }),
                 list.end());
    }
  }

  std::vector<float> cursor(count, 0.0F);
  std::vector<bool> placed(count, false);
  float next_slot = 0.0F;
  const float row = card_height + vertical_gap;

  for (const std::size_t index : order) {
    float sum = 0.0F;
    int used = 0;
    for (const std::size_t child : children[index]) {
      if (placed[child]) {
        sum += cursor[child];
        ++used;
      }
    }
    // A node with no placed child is a leaf in the drawn tree. That covers the
    // ordinary case and the cycle fallback, where the recorded edges point at
    // nodes that were never placed underneath this one.
    const float y = used == 0 ? next_slot * row : sum / static_cast<float>(used);
    if (used == 0) {
      ++next_slot;
    }
    cursor[index] = y;
    placed[index] = true;
  }

  int max_depth = 0;
  float min_y = cursor[0];
  float max_y = cursor[0];
  for (std::size_t index = 0; index < count; ++index) {
    const int depth = layout.nodes[index].depth;
    layout.nodes[index].x = static_cast<float>(depth) * (card_width + horizontal_gap);
    layout.nodes[index].y = cursor[index];
    max_depth = std::max(max_depth, depth);
    min_y = std::min(min_y, cursor[index]);
    max_y = std::max(max_y, cursor[index]);
  }
  for (LayoutNode& node : layout.nodes) {
    node.y -= min_y;
    node.y = std::max(node.y, kMinParentOffset);
  }

  layout.width = static_cast<float>(max_depth + 1) * card_width +
                 static_cast<float>(max_depth) * horizontal_gap;
  layout.height = (max_y - min_y) + card_height;
  return layout;
}

ClusterSnapshot demo_snapshot() {
  // Body ids and module names mirror the cluster the reference control window
  // shows, so a screenshot of the demo map is recognisable next to it.
  std::vector<ClusterNode> nodes;
  nodes.push_back(demo_node(1, "Certification", 1, 15880, "cert-01", "-", "global", 0));
  nodes.push_back(demo_node(100, "GlobalManager", 2, 15881, "cert-01", "-", "global", 1));
  nodes.push_back(demo_node(101, "GatewayServer", 3, 15882, "gw-01", "-", "global", 100));
  nodes.push_back(demo_node(102, "MachineManager", 4, 15883, "mm-01", "-", "global", 100));
  nodes.push_back(demo_node(110, "DownloadServer", 5, 15884, "dl-01", "-", "global", 100));
  nodes.push_back(demo_node(111, "FarmManager", 6, 15885, "farm-01", "-", "global", 110));
  nodes.push_back(demo_node(112, "SR_ShardManager", 7, 15886, "shard-01", "Aegean", "global",
                            110));
  nodes.push_back(demo_node(113, "AgentServer", 8, 15887, "agent-01", "Aegean", "global", 112));
  nodes.push_back(demo_node(119, "SR_GameServer", 9, 15888, "game-01", "Aegean", "global", 113));

  ClusterSnapshot snapshot = make_snapshot(std::move(nodes));
  snapshot.from_database = false;
  snapshot.status = "demo";
  return snapshot;
}

std::vector<int> start_all_order(const ClusterSnapshot& snapshot) {
  // Start order is the body id, not module id or tree order: the node label is
  // `<body id>-<module name>`, and the reference chain comes up 1, 2, 3, 4, ...
  // even when the module table numbers those modules differently.
  std::vector<int> order;
  order.reserve(snapshot.nodes.size());
  for (const ClusterNode& node : snapshot.nodes) {
    order.push_back(node.body_id);
  }
  std::sort(order.begin(), order.end());
  return order;
}

}  // namespace replace::gui
