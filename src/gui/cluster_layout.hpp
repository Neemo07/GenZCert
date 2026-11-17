#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace replace::gui {

/// One certification body (or a module without bodies). Mirrors the columns the
/// cluster map reads from the certification database.
struct ClusterNode final {
  int body_id = 0;
  int module_id = 0;
  std::string module;
  std::string machine;
  std::string shard;
  std::string division;
  int port = 0;
  bool service = false;
  int certifier_id = 0;
};

/// Certification-tree edge: `parent` certifies `child`.
struct ClusterEdge final {
  int parent = 0;
  int child = 0;
};

struct ClusterSnapshot final {
  std::vector<ClusterNode> nodes;
  std::vector<ClusterEdge> edges;
  /// False while the map shows the built-in demo topology.
  bool from_database = false;
  /// Short operator-facing state, e.g. `live`, `demo`, `offline: ...`.
  std::string status;
  std::uint64_t revision = 0;
};

struct LayoutNode final {
  int body_id = 0;
  int module_id = 0;
  float x = 0.0F;
  float y = 0.0F;
  int depth = 0;
};

struct ClusterLayout final {
  std::vector<LayoutNode> nodes;
  float width = 0.0F;
  float height = 0.0F;
};

/// Deduplicates nodes, drops children whose parent is missing (they become
/// roots) and stops cycles from recursing. Used by the database source and the
/// demo topology alike.
[[nodiscard]] ClusterSnapshot make_snapshot(std::vector<ClusterNode> nodes);

/// Tidy tree layout: depth picks the column, children sit below their parent,
/// and a parent is centred over its children. Deterministic for equal input.
[[nodiscard]] ClusterLayout compute_layout(const ClusterSnapshot& snapshot, float card_width,
                                           float card_height, float horizontal_gap,
                                           float vertical_gap);

/// The built-in demo topology shown until the certification database answers.
[[nodiscard]] ClusterSnapshot demo_snapshot();

/// Body ids in the order `Start all` launches them: ascending body id, which is the
/// number the map shows before the module name. That is the order the certificate
/// chain is laid out in (Certification, GlobalManager, MachineManager,
/// DownloadServer, ...), so the modules come up in their intended sequence rather
/// than in module-table order.
[[nodiscard]] std::vector<int> start_all_order(const ClusterSnapshot& snapshot);

}  // namespace replace::gui
