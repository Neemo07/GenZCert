#include "common/billing/billing_manager.hpp"
#include "common/config/certification_config.hpp"
#include "common/log.hpp"
#include "test_framework.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using replace::common::billing::BillingManager;
using replace::common::billing::ISilkDataProvider;
using replace::common::billing::SilkData;
using replace::common::config::BillingConfig;
using replace::common::Logger;

struct Response final {
  int status = 0;
  std::string body;
};

[[nodiscard]] BillingConfig make_config(std::uint16_t port) {
  BillingConfig config;
  config.ip = "127.0.0.1";
  config.port = port;
  config.connection_string = "Data Source=unused;Initial Catalog=unused";
  return config;
}

/// Test order shim: logging stays on the console so a failing gate shows why,
/// but no log file is written next to the build tree.
void configure_test_logging() {
  replace::common::LogOptions options;
  options.console_enabled = true;
  options.file_enabled = false;
  replace::common::configure_logging(options);
}

/// Minimal HTTP/1.1 client: one request, read to close, split the head from the
/// body at the blank line.
[[nodiscard]] Response http_get(std::uint16_t port, std::string_view target) {
  const SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (socket == INVALID_SOCKET) {
    throw std::runtime_error("socket() failed");
  }

  constexpr int kTimeoutMs = 5000;
  ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&kTimeoutMs), sizeof(kTimeoutMs));

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  if (::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) != 1 ||
      ::connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
    ::closesocket(socket);
    throw std::runtime_error("connect() failed");
  }

  std::string request = "GET ";
  request += target;
  request += " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
  if (::send(socket, request.data(), static_cast<int>(request.size()), 0) <= 0) {
    ::closesocket(socket);
    throw std::runtime_error("send() failed");
  }

  std::string received;
  char chunk[2048];
  for (;;) {
    const int count = ::recv(socket, chunk, static_cast<int>(sizeof(chunk)), 0);
    if (count <= 0) {
      break;
    }
    received.append(chunk, static_cast<std::size_t>(count));
  }
  ::closesocket(socket);

  Response response;
  const std::size_t status_at = received.find("HTTP/1.1 ");
  if (status_at == std::string::npos || received.size() < status_at + 12) {
    throw std::runtime_error("no status line in: " + received);
  }
  response.status = std::stoi(received.substr(status_at + 9, 3));

  const std::size_t head_end = received.find("\r\n\r\n");
  if (head_end == std::string::npos) {
    throw std::runtime_error("no head terminator in: " + received);
  }
  response.body = received.substr(head_end + 4);
  return response;
}

class FakeSilkProvider final : public ISilkDataProvider {
 public:
  [[nodiscard]] SilkData get_silk_data(std::int32_t jid) override {
    ++calls;
    if (fail_next) {
      fail_next = false;
      throw std::runtime_error("account database unavailable");
    }
    return SilkData{jid, jid + 1, jid + 2};
  }

  int calls = 0;
  bool fail_next = false;
};

/// Slows every lookup so overlapping clients would overlap here too; the
/// listener must still call it from one thread at a time (PRD FR-9).
class BlockingSilkProvider final : public ISilkDataProvider {
 public:
  [[nodiscard]] SilkData get_silk_data(std::int32_t jid) override {
    const int active = active_calls.fetch_add(1) + 1;
    int observed = max_active.load();
    while (active > observed && !max_active.compare_exchange_weak(observed, active)) {
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    active_calls.fetch_sub(1);
    ++calls;
    return SilkData{jid, 0, 0};
  }

  std::atomic<int> active_calls{0};
  std::atomic<int> max_active{0};
  std::atomic<int> calls{0};
};

}  // namespace

TEST_CASE("billing: serverstate returns 1 over loopback HTTP") {
  configure_test_logging();
  FakeSilkProvider provider;
  BillingConfig config = make_config(0);
  config.whitelist_ips = {"127.0.0.1"};

  BillingManager manager(config, Logger::get("BillingTest"), provider);
  manager.load();
  const Response response = http_get(manager.bound_port(), "/billing_serverstate.asp");
  manager.stop();

  CHECK_EQ(200, response.status);
  CHECK_EQ(std::string("1"), response.body);
}

TEST_CASE("billing: silk data call returns value and checksum") {
  configure_test_logging();
  FakeSilkProvider provider;
  BillingConfig config = make_config(0);
  config.whitelist_ips = {"127.0.0.1"};

  BillingManager manager(config, Logger::get("BillingTest"), provider);
  manager.load();
  const Response response = http_get(manager.bound_port(), "/billing_silkdatacall.asp?JID=5");
  manager.stop();

  CHECK_EQ(200, response.status);
  // Provider returns 5, 6, 7; checksum is the .NET-generated constant in
  // test_billing.cpp for the same plaintext.
  CHECK_EQ(std::string("1:5,6,7,e2b5c7c2dfcb544f0b1c0c7ee00a045b"), response.body);
  CHECK_EQ(1, provider.calls);
}

TEST_CASE("billing: path match ignores case") {
  configure_test_logging();
  FakeSilkProvider provider;
  BillingConfig config = make_config(0);
  config.whitelist_ips = {"127.0.0.1"};

  BillingManager manager(config, Logger::get("BillingTest"), provider);
  manager.load();
  const Response response = http_get(manager.bound_port(), "/BILLING_SERVERSTATE.ASP");
  manager.stop();

  CHECK_EQ(200, response.status);
  CHECK_EQ(std::string("1"), response.body);
}

TEST_CASE("billing: invalid or missing JID returns -2") {
  configure_test_logging();
  FakeSilkProvider provider;
  BillingConfig config = make_config(0);
  config.whitelist_ips = {"127.0.0.1"};

  BillingManager manager(config, Logger::get("BillingTest"), provider);
  manager.load();
  const Response invalid = http_get(manager.bound_port(), "/billing_silkdatacall.asp?JID=abc");
  const Response missing = http_get(manager.bound_port(), "/billing_silkdatacall.asp");
  const Response duplicate =
      http_get(manager.bound_port(), "/billing_silkdatacall.asp?JID=7&JID=9");
  manager.stop();

  CHECK_EQ(std::string("-2"), invalid.body);
  CHECK_EQ(std::string("-2"), missing.body);
  CHECK_EQ(std::string("-2"), duplicate.body);
  CHECK_EQ(0, provider.calls);
}

TEST_CASE("billing: unknown path returns 500 Unhandled Request") {
  configure_test_logging();
  FakeSilkProvider provider;
  BillingConfig config = make_config(0);
  config.whitelist_ips = {"127.0.0.1"};

  BillingManager manager(config, Logger::get("BillingTest"), provider);
  manager.load();
  const Response response = http_get(manager.bound_port(), "/not-a-route");
  manager.stop();

  CHECK_EQ(500, response.status);
  CHECK_EQ(std::string("<HTML><BODY>Unhandled Request</BODY></HTML>"), response.body);
}

TEST_CASE("billing: empty whitelist denies every client") {
  configure_test_logging();
  FakeSilkProvider provider;
  BillingConfig config = make_config(0);

  BillingManager manager(config, Logger::get("BillingTest"), provider);
  manager.load();
  const Response response = http_get(manager.bound_port(), "/billing_serverstate.asp");
  manager.stop();

  CHECK_EQ(403, response.status);
  CHECK_EQ(std::string("<HTML><BODY>Access denied</BODY></HTML>"), response.body);
}

TEST_CASE("billing: whitelist host names resolve to the loopback client") {
  configure_test_logging();
  FakeSilkProvider provider;
  BillingConfig config = make_config(0);
  config.whitelist_hosts = {"localhost"};

  BillingManager manager(config, Logger::get("BillingTest"), provider);
  manager.load();
  const Response response = http_get(manager.bound_port(), "/billing_serverstate.asp");
  manager.stop();

  CHECK_EQ(200, response.status);
  CHECK_EQ(std::string("1"), response.body);
}

TEST_CASE("billing: an unresolvable whitelist host is skipped, not fatal") {
  configure_test_logging();
  FakeSilkProvider provider;
  BillingConfig config = make_config(0);
  config.whitelist_hosts = {"no-such-host.invalid"};
  config.whitelist_ips = {"127.0.0.1"};

  BillingManager manager(config, Logger::get("BillingTest"), provider);
  manager.load();
  const Response response = http_get(manager.bound_port(), "/billing_serverstate.asp");
  manager.stop();

  CHECK_EQ(200, response.status);
  CHECK_EQ(std::string("1"), response.body);
}

TEST_CASE("billing: requests are handled serially") {
  configure_test_logging();
  BlockingSilkProvider provider;
  BillingConfig config = make_config(0);
  config.whitelist_ips = {"127.0.0.1"};

  BillingManager manager(config, Logger::get("BillingTest"), provider);
  manager.load();
  const std::uint16_t port = manager.bound_port();

  std::vector<Response> responses(3);
  std::vector<std::thread> clients;
  clients.reserve(responses.size());
  for (std::size_t index = 0; index < responses.size(); ++index) {
    clients.emplace_back([port, &responses, index] {
      responses[index] = http_get(port, "/billing_silkdatacall.asp?JID=1");
    });
  }
  for (std::thread& client : clients) {
    client.join();
  }
  manager.stop();

  for (const Response& response : responses) {
    CHECK_EQ(200, response.status);
  }
  CHECK_EQ(3, provider.calls.load());
  CHECK_EQ(1, provider.max_active.load());
}

TEST_CASE("billing: percent-encoded path still matches the route") {
  configure_test_logging();
  FakeSilkProvider provider;
  BillingConfig config = make_config(0);
  config.whitelist_ips = {"127.0.0.1"};

  BillingManager manager(config, Logger::get("BillingTest"), provider);
  manager.load();
  const Response response = http_get(manager.bound_port(), "/billing%5Fserverstate.asp");
  manager.stop();

  CHECK_EQ(200, response.status);
  CHECK_EQ(std::string("1"), response.body);
}

TEST_CASE("billing: an oversized request head is closed without taking the listener down") {
  configure_test_logging();
  FakeSilkProvider provider;
  BillingConfig config = make_config(0);
  config.whitelist_ips = {"127.0.0.1"};

  BillingManager manager(config, Logger::get("BillingTest"), provider);
  manager.load();
  const std::uint16_t port = manager.bound_port();

  // 32 KiB with no blank line: more than the 16 KiB cap, so the server drops it.
  {
    const SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(socket != INVALID_SOCKET);
    constexpr int kTimeoutMs = 5000;
    ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO,
                 reinterpret_cast<const char*>(&kTimeoutMs), sizeof(kTimeoutMs));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    CHECK(::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) == 1);
    CHECK(::connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);

    const std::string flood(32 * 1024, 'A');
    static_cast<void>(::send(socket, flood.data(), static_cast<int>(flood.size()), 0));

    char chunk[256];
    while (::recv(socket, chunk, static_cast<int>(sizeof(chunk)), 0) > 0) {
    }
    ::closesocket(socket);
  }

  const Response response = http_get(port, "/billing_serverstate.asp");
  manager.stop();

  CHECK_EQ(200, response.status);
  CHECK_EQ(std::string("1"), response.body);
}

TEST_CASE("billing: provider failure returns 500 and the server keeps serving") {
  configure_test_logging();
  FakeSilkProvider provider;
  provider.fail_next = true;
  BillingConfig config = make_config(0);
  config.whitelist_ips = {"127.0.0.1"};

  BillingManager manager(config, Logger::get("BillingTest"), provider);
  manager.load();
  const Response failed = http_get(manager.bound_port(), "/billing_silkdatacall.asp?JID=1");
  const Response recovered = http_get(manager.bound_port(), "/billing_silkdatacall.asp?JID=1");
  manager.stop();

  CHECK_EQ(500, failed.status);
  CHECK_EQ(std::string("<HTML><BODY>Unhandled Request</BODY></HTML>"), failed.body);
  CHECK_EQ(200, recovered.status);
  CHECK_EQ(std::string("1:1,2,3,5e17048a7361a6b25f1d4fc7eec2b024"), recovered.body);
}
