#pragma once

#include "common/config/certification_config.hpp"

#include <string>
#include <string_view>

namespace replace::common::config {

/// Renders `config` as the JSON document the server reads. Member names and order
/// match `config/Certification.json`, so a hand-edited file and a saved one stay
/// interchangeable, and `parse_config` accepts the result.
[[nodiscard]] std::string to_json_document(const CertificationConfig& config);

/// Escapes `text` as a JSON string body (no surrounding quotes). Used by the
/// writer and by the configuration editor's field preview.
[[nodiscard]] std::string escape_json_string(std::string_view text);

}  // namespace replace::common::config
