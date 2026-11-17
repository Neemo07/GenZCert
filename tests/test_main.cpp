#include "test_framework.hpp"

#include <iostream>

namespace replace::testing {
namespace {

bool matches(const TestCase& test, std::string_view filter) {
  return filter.empty() || test.name.find(filter) != std::string_view::npos;
}

void report_result(const TestCase& test, bool passed) {
  if (passed) {
    std::cout << "[       OK ] " << test.name << '\n';
    return;
  }
  std::cout << "[  FAILED  ] " << test.name << " (" << test.file << ':' << test.line << ")\n";
}

}  // namespace

int run_all(int argc, char** argv) {
  const std::string_view filter = argc > 1 ? std::string_view(argv[1]) : std::string_view{};

  int selected = 0;
  int failed = 0;
  for (const TestCase& test : registry()) {
    if (!matches(test, filter)) {
      continue;
    }
    ++selected;
    std::cout << "[ RUN      ] " << test.name << '\n';
    bool passed = true;
    try {
      test.function();
    } catch (const TestFailure& failure) {
      std::cout << failure.what() << '\n';
      passed = false;
    } catch (const std::exception& error) {
      std::cout << test.file << ':' << test.line << ": unexpected exception: " << error.what()
                << '\n';
      passed = false;
    } catch (...) {
      std::cout << test.file << ':' << test.line << ": unexpected non-standard exception\n";
      passed = false;
    }
    if (!passed) {
      ++failed;
    }
    report_result(test, passed);
  }

  std::cout << selected << " test(s) selected, " << failed << " failed\n";
  if (selected == 0) {
    std::cout << "no test matched the filter\n";
    return 1;
  }
  return failed == 0 ? 0 : 1;
}

}  // namespace replace::testing

int main(int argc, char** argv) { return replace::testing::run_all(argc, argv); }
