#include "common/config/json.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

namespace replace::common::json {
namespace {

constexpr std::size_t kMaxDocumentBytes = 1024 * 1024;
constexpr std::size_t kMaxDepth = 32;

[[nodiscard]] bool is_space(char value) noexcept {
  return value == ' ' || value == '\t' || value == '\n' || value == '\r';
}

[[nodiscard]] bool is_digit(char value) noexcept { return value >= '0' && value <= '9'; }

[[nodiscard]] signed char hex_value(char value) noexcept {
  if (value >= '0' && value <= '9') {
    return static_cast<signed char>(value - '0');
  }
  if (value >= 'a' && value <= 'f') {
    return static_cast<signed char>(value - 'a' + 10);
  }
  if (value >= 'A' && value <= 'F') {
    return static_cast<signed char>(value - 'A' + 10);
  }
  return -1;
}

void append_utf8(std::string& target, std::uint32_t code_point) {
  if (code_point < 0x80U) {
    target.push_back(static_cast<char>(code_point));
    return;
  }
  if (code_point < 0x800U) {
    target.push_back(static_cast<char>(0xC0U | (code_point >> 6U)));
    target.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
    return;
  }
  if (code_point < 0x10000U) {
    target.push_back(static_cast<char>(0xE0U | (code_point >> 12U)));
    target.push_back(static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU)));
    target.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
    return;
  }
  target.push_back(static_cast<char>(0xF0U | (code_point >> 18U)));
  target.push_back(static_cast<char>(0x80U | ((code_point >> 12U) & 0x3FU)));
  target.push_back(static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU)));
  target.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
}

class Parser final {
 public:
  explicit Parser(std::string_view document) : document_(document) {}

  [[nodiscard]] Value parse_document() {
    if (document_.size() > kMaxDocumentBytes) {
      fail(0, "document is larger than 1 MiB");
    }
    if (document_.size() >= 3 && static_cast<unsigned char>(document_[0]) == 0xEFU &&
        static_cast<unsigned char>(document_[1]) == 0xBBU &&
        static_cast<unsigned char>(document_[2]) == 0xBFU) {
      position_ = 3;
    }
    skip_space();
    Value root = parse_value(0);
    skip_space();
    if (position_ != document_.size()) {
      fail(position_, "trailing content after the root value");
    }
    return root;
  }

 private:
  [[noreturn]] void fail(std::size_t position, const std::string& message) const {
    const std::size_t limit = position < document_.size() ? position : document_.size();
    std::size_t line = 1;
    std::size_t column = 1;
    for (std::size_t index = 0; index < limit; ++index) {
      if (document_[index] == '\n') {
        ++line;
        column = 1;
      } else {
        ++column;
      }
    }
    throw JsonError(message + " at line " + std::to_string(line) + ", column " +
                    std::to_string(column) + " (byte " + std::to_string(position) + ")");
  }

  void skip_space() noexcept {
    while (position_ < document_.size() && is_space(document_[position_])) {
      ++position_;
    }
  }

  [[nodiscard]] char peek() const noexcept {
    return position_ < document_.size() ? document_[position_] : '\0';
  }

  [[nodiscard]] bool at_end() const noexcept { return position_ >= document_.size(); }

  void expect(char value, const char* what) {
    if (at_end() || document_[position_] != value) {
      fail(position_, std::string("expected ") + what);
    }
    ++position_;
  }

  [[nodiscard]] Value parse_value(std::size_t depth) {
    if (depth > kMaxDepth) {
      fail(position_, "nesting is deeper than 32 levels");
    }
    if (at_end()) {
      fail(position_, "expected a value");
    }
    switch (peek()) {
      case '{':
        return parse_object(depth);
      case '[':
        return parse_array(depth);
      case '"': {
        Value result;
        result.type = Type::string;
        result.text = parse_string();
        return result;
      }
      case 't':
        expect_literal("true");
        return boolean_value(true);
      case 'f':
        expect_literal("false");
        return boolean_value(false);
      case 'n':
        expect_literal("null");
        return Value{};
      default:
        if (peek() == '-' || is_digit(peek())) {
          return parse_number();
        }
        fail(position_, "expected a value");
    }
  }

  [[nodiscard]] static Value boolean_value(bool value) {
    Value result;
    result.type = Type::boolean;
    result.boolean = value;
    return result;
  }

  void expect_literal(std::string_view literal) {
    if (document_.substr(position_, literal.size()) != literal) {
      fail(position_, "expected '" + std::string(literal) + "'");
    }
    position_ += literal.size();
  }

  [[nodiscard]] Value parse_object(std::size_t depth) {
    Value result;
    result.type = Type::object;
    ++position_;  // '{'
    skip_space();
    if (peek() == '}') {
      ++position_;
      return result;
    }
    while (true) {
      skip_space();
      if (peek() != '"') {
        fail(position_, "expected a member name");
      }
      const std::size_t name_position = position_;
      std::string name = parse_string();
      skip_space();
      expect(':', "':' after the member name");
      skip_space();
      Value value = parse_value(depth + 1);
      for (const auto& existing : result.members) {
        if (existing.first == name) {
          fail(name_position, "duplicate member name");
        }
      }
      result.members.emplace_back(std::move(name), std::move(value));
      skip_space();
      if (peek() == ',') {
        ++position_;
        continue;
      }
      expect('}', "',' or '}' after a member");
      return result;
    }
  }

  [[nodiscard]] Value parse_array(std::size_t depth) {
    Value result;
    result.type = Type::array;
    ++position_;  // '['
    skip_space();
    if (peek() == ']') {
      ++position_;
      return result;
    }
    while (true) {
      skip_space();
      result.elements.push_back(parse_value(depth + 1));
      skip_space();
      if (peek() == ',') {
        ++position_;
        continue;
      }
      expect(']', "',' or ']' after an element");
      return result;
    }
  }

  [[nodiscard]] Value parse_number() {
    const std::size_t start = position_;
    if (peek() == '-') {
      ++position_;
    }
    if (at_end() || !is_digit(peek())) {
      fail(position_, "expected a digit");
    }
    if (peek() == '0') {
      ++position_;
      if (!at_end() && is_digit(peek())) {
        fail(position_, "numbers may not have a leading zero");
      }
    } else {
      while (!at_end() && is_digit(peek())) {
        ++position_;
      }
    }
    if (!at_end() && peek() == '.') {
      ++position_;
      if (at_end() || !is_digit(peek())) {
        fail(position_, "expected a digit after the decimal point");
      }
      while (!at_end() && is_digit(peek())) {
        ++position_;
      }
    }
    if (!at_end() && (peek() == 'e' || peek() == 'E')) {
      ++position_;
      if (!at_end() && (peek() == '+' || peek() == '-')) {
        ++position_;
      }
      if (at_end() || !is_digit(peek())) {
        fail(position_, "expected a digit in the exponent");
      }
      while (!at_end() && is_digit(peek())) {
        ++position_;
      }
    }
    Value result;
    result.type = Type::number;
    result.text = std::string(document_.substr(start, position_ - start));
    return result;
  }

  [[nodiscard]] std::uint32_t parse_hex4() {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
      if (at_end()) {
        fail(position_, "truncated '\\u' escape");
      }
      const signed char digit = hex_value(document_[position_]);
      if (digit < 0) {
        fail(position_, "invalid hex digit in '\\u' escape");
      }
      value = (value << 4U) | static_cast<std::uint32_t>(digit);
      ++position_;
    }
    return value;
  }

  [[nodiscard]] std::string parse_string() {
    expect('"', "'\"'");
    std::string result;
    while (true) {
      if (at_end()) {
        fail(position_, "unterminated string");
      }
      const char value = document_[position_];
      if (value == '"') {
        ++position_;
        return result;
      }
      if (static_cast<unsigned char>(value) < 0x20U) {
        fail(position_, "raw control character in a string");
      }
      if (value != '\\') {
        result.push_back(value);
        ++position_;
        continue;
      }
      ++position_;
      if (at_end()) {
        fail(position_, "unterminated escape sequence");
      }
      const char escape = document_[position_];
      ++position_;
      switch (escape) {
        case '"':
          result.push_back('"');
          break;
        case '\\':
          result.push_back('\\');
          break;
        case '/':
          result.push_back('/');
          break;
        case 'b':
          result.push_back('\b');
          break;
        case 'f':
          result.push_back('\f');
          break;
        case 'n':
          result.push_back('\n');
          break;
        case 'r':
          result.push_back('\r');
          break;
        case 't':
          result.push_back('\t');
          break;
        case 'u': {
          std::uint32_t code_point = parse_hex4();
          if (code_point >= 0xD800U && code_point <= 0xDBFFU) {
            if (at_end() || document_[position_] != '\\') {
              fail(position_, "high surrogate without a low surrogate");
            }
            ++position_;
            if (at_end() || document_[position_] != 'u') {
              fail(position_, "high surrogate without a low surrogate");
            }
            ++position_;
            const std::uint32_t low = parse_hex4();
            if (low < 0xDC00U || low > 0xDFFFU) {
              fail(position_, "invalid low surrogate");
            }
            code_point = 0x10000U + ((code_point - 0xD800U) << 10U) + (low - 0xDC00U);
          } else if (code_point >= 0xDC00U && code_point <= 0xDFFFU) {
            fail(position_, "lone low surrogate");
          }
          append_utf8(result, code_point);
          break;
        }
        default:
          fail(position_ - 1,
               "unknown escape sequence; a literal backslash must be written as \\\\");
      }
    }
  }

  std::string_view document_;
  std::size_t position_ = 0;
};

}  // namespace

const Value* Value::member(std::string_view name) const noexcept {
  for (const auto& entry : members) {
    if (entry.first == name) {
      return &entry.second;
    }
  }
  return nullptr;
}

const char* Value::type_name(Type value) noexcept {
  switch (value) {
    case Type::null_value:
      return "null";
    case Type::boolean:
      return "boolean";
    case Type::number:
      return "number";
    case Type::string:
      return "string";
    case Type::array:
      return "array";
    case Type::object:
      return "object";
  }
  return "unknown";
}

Value parse(std::string_view document) {
  Parser parser(document);
  return parser.parse_document();
}

}  // namespace replace::common::json