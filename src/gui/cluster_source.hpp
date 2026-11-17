#pragma once

#include "common/certification_manager.hpp"
#include "gui/cluster_layout.hpp"

#include <string>
#include <vector>

namespace replace::gui {

/// `_Module.Name` values that carry no `_ServerBody` row, so they never had a
/// place in the certification tree. Matching is case-insensitive.
using HiddenModules = std::vector<std::string>;

/// The default hidden list, identical to the old cluster console:
/// `SR_Client,ServiceManager,JmxMsgSvr,JmxMessenger,SMC`.
[[nodiscard]] HiddenModules default_hidden_modules();

/// Builds the map from the graph the server already holds, so the dashboard
/// never opens a second database connection and cannot disagree with what the
/// certification handlers serve. The graph is not thread-safe, so call this from
/// the thread that ticks the server.
///
/// The tree edge is `ServerBody.certifier_id`; `_ServerCord` is start order and
/// is deliberately not drawn. Bodies with no body or module id, an unknown
/// module, or a hidden module are skipped. The result is ordered by module name
/// then body id, and reports `from_database = true`.
[[nodiscard]] ClusterSnapshot snapshot_from_graph(
    const replace::common::CertificationManager& manager,
    const HiddenModules& hidden_modules);

}  // namespace replace::gui
