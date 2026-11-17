#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace replace::common::json {

/// Parse failure with a byte offset into the document. Messages never include a
/// configuration value, so a credential cannot leak through a startup error.
class JsonError final : public std::runtime_error {
 public:
  explicit JsonError(const std::string& message) : std::runtime_error(message) {}
};

enum class Type : std::uint8_t { null_value, boolean, number, string, array, object };

/// One JSON value. Numbers keep their source text, so the configuration loader
/// can require an integer literal instead of a rounded double.
struct Value final {
  Type type = Type::null_value;
  bool boolean = false;
  std::string text;
  std::vector<Value> elements;
  std::vector<std::pair<std::string, Value>> members;

  [[nodiscard]] bool is_object() const noexcept { return type == Type::object; }
  [[nodiscard]] bool is_string() const noexcept { return type == Type::string; }
  [[nodiscard]] bool is_number() const noexcept { return type == Type::number; }
  [[nodiscard]] bool is_array() const noexcept { return type == Type::array; }

  /// Member lookup by exact name, or `nullptr`. Duplicate names never reach a
  /// parsed tree: the parser rejects them.
  [[nodiscard]] const Value* member(std::string_view name) const noexcept;

  [[nodiscard]] static const char* type_name(Type value) noexcept;
};

/// Parses one JSON document and returns its root value.
///
/// Strict RFC 8259 subset: UTF-8 BOM, objects, arrays, strings with the standard
/// escapes plus `\uXXXX` surrogate pairs, numbers kept as text, `true`/`false`/
/// `null`. Rejected: comments, trailing commas, duplicate member names, raw
/// control characters in strings, lone surrogates, trailing content, nesting
/// deeper than 32 levels, and documents larger than 1 MiB.
[[nodiscard]] Value parse(std::string_view document);

}  // namespace replace::common::json
