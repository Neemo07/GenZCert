#pragma once

#include <exception>
#include <cstdint>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace replace::testing {

using TestFunction = void (*)();

struct TestCase {
  std::string_view name;
  TestFunction function;
  std::string_view file;
  int line;
};

/// Thrown by the CHECK macros; the runner prints the already formatted message.
class TestFailure final : public std::exception {
 public:
  explicit TestFailure(std::string message) : message_(std::move(message)) {}
  [[nodiscard]] const char* what() const noexcept override { return message_.c_str(); }

 private:
  std::string message_;
};

inline std::vector<TestCase>& registry() {
  static std::vector<TestCase> cases;
  return cases;
}

class Registrar final {
 public:
  Registrar(std::string_view name, TestFunction function, std::string_view file, int line) {
    registry().push_back(TestCase{name, function, file, line});
  }
};

template <typename T>
[[nodiscard]] std::string to_text(const T& value) {
  std::ostringstream stream;
  stream << value;
  return stream.str();
}

[[nodiscard]] inline std::string to_text(std::string_view value) { return std::string(value); }

/// Byte vectors print as hex so a mismatch is readable in the failure output.
[[nodiscard]] inline std::string to_text(const std::vector<std::uint8_t>& value) {
  static constexpr char kDigits[] = "0123456789ABCDEF";
  std::string text;
  text.reserve(value.size() * 3);
  for (const std::uint8_t byte : value) {
    text.push_back(kDigits[byte >> 4]);
    text.push_back(kDigits[byte & 0x0F]);
    text.push_back(' ');
  }
  return text;
}

[[noreturn]] inline void fail(std::string_view file, int line, std::string message) {
  std::ostringstream stream;
  stream << file << ':' << line << ": " << message;
  throw TestFailure(stream.str());
}

/// Runs every registered test whose name contains `filter` (argv[1] when given).
/// Returns 0 when all selected tests pass, 1 otherwise.
[[nodiscard]] int run_all(int argc, char** argv);

}  // namespace replace::testing

#define REPLACE_TEST_CAT_INNER(a, b) a##b
#define REPLACE_TEST_CAT(a, b) REPLACE_TEST_CAT_INNER(a, b)

#define TEST_CASE_NAMED(name, id)                                                          \
  static void REPLACE_TEST_CAT(replace_test_body_, id)();                                  \
  static const ::replace::testing::Registrar REPLACE_TEST_CAT(replace_test_registrar_, id)( \
      name, &REPLACE_TEST_CAT(replace_test_body_, id), __FILE__, __LINE__);                \
  static void REPLACE_TEST_CAT(replace_test_body_, id)()

#define TEST_CASE(name) TEST_CASE_NAMED(name, __LINE__)

#define CHECK(expression)                                              \
  do {                                                                 \
    if (!(expression)) {                                               \
      ::replace::testing::fail(__FILE__, __LINE__,                     \
                               "CHECK failed: " #expression);          \
    }                                                                  \
  } while (false)

#define CHECK_EQ(expected, actual)                                                        \
  do {                                                                                    \
    auto&& replace_test_expected = (expected);                                            \
    auto&& replace_test_actual = (actual);                                                \
    if (!(replace_test_expected == replace_test_actual)) {                                \
      ::replace::testing::fail(__FILE__, __LINE__,                                        \
                               std::string("CHECK_EQ failed: " #expected " == " #actual   \
                                           "\n  expected: ") +                            \
                                   ::replace::testing::to_text(replace_test_expected) +   \
                                   "\n  actual:   " +                                     \
                                   ::replace::testing::to_text(replace_test_actual));     \
    }                                                                                     \
  } while (false)

#define CHECK_THROWS_AS(expression, exception_type)                                  \
  do {                                                                               \
    bool replace_test_threw = false;                                                 \
    try {                                                                            \
      static_cast<void>(expression);                                                 \
    } catch (const exception_type&) {                                                \
      replace_test_threw = true;                                                     \
    }                                                                                \
    if (!replace_test_threw) {                                                       \
      ::replace::testing::fail(__FILE__, __LINE__,                                   \
                               "CHECK_THROWS_AS failed: " #expression                \
                               " did not throw " #exception_type);                   \
    }                                                                                \
  } while (false)
