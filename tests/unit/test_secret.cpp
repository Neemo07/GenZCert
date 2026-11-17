#include "common/log.hpp"
#include "common/redact.hpp"
#include "common/secret.hpp"
#include "test_framework.hpp"

#include <string>
#include <string_view>

namespace {

using replace::common::redact;
using replace::common::redact_noexcept;
using replace::common::secret::is_protected;
using replace::common::secret::protect;
using replace::common::secret::protect_if_needed;
using replace::common::secret::reveal;
using replace::common::secret::SecretError;

constexpr bool kWindows = 
#if defined(_WIN32)
    true;
#else
    false;
#endif

}  // namespace

TEST_CASE("Redaction masks every credential keyword") {
  CHECK_EQ(redact("Data Source=db;Initial Catalog=c;User ID=sa;Password=hunter2"),
           std::string("Data Source=***;Initial Catalog=***;User ID=***;Password=***"));

  // The .NET and ODBC spellings both hit.
  CHECK_EQ(redact("PWD=secret;UID=root"),
           std::string("PWD=***;UID=***"));

  // A password containing a separator must not leak its tail.
  CHECK_EQ(redact("Password=pa;ss;Data Source=db"),
           std::string("Password=***;Data Source=***"));

  // A braced value is one value, so its `}` does not end it early.
  CHECK_EQ(redact("Password={pa;ss}"), std::string("Password=***"));
}

TEST_CASE("Redaction leaves ordinary log text alone") {
  CHECK_EQ(redact("certification graph loaded: 17 modules"), 
           std::string("certification graph loaded: 17 modules"));
  CHECK(redact("").empty());

  // A word that merely contains a keyword is not a keyword.
  CHECK_EQ(redact("the password policy is strict"),
           std::string("the password policy is strict"));
}

TEST_CASE("Redaction masks a protected blob wherever it appears") {
  const std::string blob = "dpapi:AQAAANCMnd8BFdERjHoAwE/Cl+sBAAAA";
  const std::string line = "loaded config with " + blob + " today";
  const std::string cleaned = redact(line);
  CHECK(cleaned.find("AQAAANCMnd8") == std::string::npos);
  CHECK(cleaned.find("today") != std::string::npos);
}

TEST_CASE("Redaction never throws on the logging path") {
  CHECK_EQ(redact_noexcept("Password=secret"), std::string("Password=***"));
}

TEST_CASE("Logger masks credentials before the sink sees them") {
  replace::common::LogOptions options;
  options.console_enabled = false;
  options.file_enabled = false;
  replace::common::configure_logging(options);

  std::string captured;
  replace::common::set_log_sink(
      [&captured](replace::common::LogLevel, std::string_view,
                  std::string_view message) { captured.assign(message); });

  replace::common::Logger::get("redaction-test")
      .warn("connect Data Source=db;User ID=sa;Password=hunter2");
  // The blob a saved configuration carries must not reach a sink either.
  replace::common::Logger::get("redaction-test")
      .warn("loaded dpapi:AQAAANCMnd8BFdERjHoAwE/Cl+sBAAAA today");
  replace::common::set_log_sink({});

  CHECK(captured.find("hunter2") == std::string::npos);
  CHECK(captured.find("AQAAANCMnd8") == std::string::npos);
  CHECK(captured.find("today") != std::string::npos);
}

TEST_CASE("Secret round-trips through DPAPI") {
  if constexpr (!kWindows) {
    // The portable preset has no DPAPI. The value must still round-trip through
    // `reveal` unchanged when it was never protected.
    CHECK_EQ(reveal("plain value"), std::string("plain value"));
    CHECK_EQ(is_protected("plain value"), false);
    return;
  } else {
    const std::string plaintext = "Data Source=db;Password=hunter2";
    const std::string protected_value = protect(plaintext);

    CHECK(is_protected(protected_value));
    // The ciphertext must not contain the plaintext in any form.
    CHECK(protected_value.find("hunter2") == std::string::npos);
    CHECK_EQ(reveal(protected_value), plaintext);

    // An unprotected value passes through, which is what keeps a hand-written
    // plaintext configuration working.
    CHECK_EQ(reveal("plain value"), std::string("plain value"));
    CHECK_EQ(is_protected("plain value"), false);

    // Re-protecting an already-protected value must not double-encrypt it.
    CHECK_EQ(protect_if_needed(protected_value), protected_value);
    CHECK_EQ(reveal(protect_if_needed(protected_value)), plaintext);
  }
}

TEST_CASE("Secret rejects a corrupted protected value") {
  if constexpr (!kWindows) {
    return;
  } else {
    CHECK_THROWS_AS(reveal("dpapi:not base64 at all !!"), SecretError);
    CHECK_THROWS_AS(reveal("dpapi:"), SecretError);
  }
}
