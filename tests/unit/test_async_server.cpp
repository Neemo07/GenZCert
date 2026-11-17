#include "common/net/async_context.hpp"
#include "common/net/async_server.hpp"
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
#include <cstring>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

using replace::common::AsyncContext;
using replace::common::AsyncServer;
using replace::common::AsyncServerOptions;
using replace::common::IAsyncInterface;

constexpr auto kWait = std::chrono::seconds(10);

[[nodiscard]] bool wait_for(const std::function<bool()>& predicate,
                            std::chrono::milliseconds timeout = kWait) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return predicate();
}

/// Drives `AsyncServer::tick` the way `Program.Main` does: tick, then sleep 1 ms.
class Pump final {
 public:
  explicit Pump(AsyncServer& server) : server_(server), thread_([this] { loop(); }) {}

  Pump(const Pump&) = delete;
  Pump& operator=(const Pump&) = delete;

  ~Pump() { stop(); }

  void stop() {
    running_.store(false, std::memory_order_release);
    if (thread_.joinable()) {
      thread_.join();
    }
  }

 private:
  void loop() {
    while (running_.load(std::memory_order_acquire)) {
      server_.tick();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  AsyncServer& server_;
  std::atomic<bool> running_{true};
  std::thread thread_;
};

struct ConnLog final {
  std::string received;
  int connects = 0;
  int disconnects = 0;
  int errors = 0;
  int ticks = 0;
  std::size_t queued = 0;
};

/// Loopback test interface. All callbacks arrive on the pumping thread, so the
/// hook may mutate `ConnLog` without further synchronization; the test thread
/// only ever reads a copy taken under `snapshot`.
class TestInterface final : public IAsyncInterface {
 public:
  bool echo = false;
  bool throw_in_receive = false;
  bool throw_in_tick = false;
  std::size_t flood_chunk = 0;
  std::size_t flood_limit = 0;
  std::function<void(AsyncContext&, ConnLog&)> tick_hook;

  bool on_connect(AsyncContext& context) override {
    std::lock_guard<std::mutex> guard(mutex_);
    ++logs_[context.guid().to_string()].connects;
    return true;
  }

  bool on_receive(AsyncContext& context, std::span<const std::uint8_t> buffer) override {
    if (throw_in_receive) {
      throw std::runtime_error("malformed application callback");
    }

    std::lock_guard<std::mutex> guard(mutex_);
    ConnLog& log = logs_[context.guid().to_string()];
    log.received.append(reinterpret_cast<const char*>(buffer.data()), buffer.size());
    if (echo) {
      context.send(buffer);
    }
    return true;
  }

  void on_disconnect(AsyncContext& context) override {
    std::lock_guard<std::mutex> guard(mutex_);
    ++logs_[context.guid().to_string()].disconnects;
  }

  void on_error(AsyncContext& context) override {
    std::lock_guard<std::mutex> guard(mutex_);
    ++logs_[context.guid().to_string()].errors;
  }

  void on_tick(AsyncContext& context) override {
    if (throw_in_tick) {
      throw std::runtime_error("malformed tick callback");
    }

    std::lock_guard<std::mutex> guard(mutex_);
    ConnLog& log = logs_[context.guid().to_string()];
    ++log.ticks;

    if (tick_hook) {
      tick_hook(context, log);
      return;
    }

    if (flood_chunk != 0 && flood_limit != 0 && log.queued < flood_limit) {
      const std::vector<std::uint8_t> chunk(flood_chunk, 0x5A);
      context.send(chunk);
      log.queued += chunk.size();
    }
  }

  [[nodiscard]] std::unordered_map<std::string, ConnLog> snapshot() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return logs_;
  }

  [[nodiscard]] std::size_t total_connects() const {
    std::lock_guard<std::mutex> guard(mutex_);
    std::size_t total = 0;
    for (const auto& entry : logs_) {
      total += static_cast<std::size_t>(entry.second.connects);
    }
    return total;
  }

  [[nodiscard]] std::size_t total_disconnects() const {
    std::lock_guard<std::mutex> guard(mutex_);
    std::size_t total = 0;
    for (const auto& entry : logs_) {
      total += static_cast<std::size_t>(entry.second.disconnects);
    }
    return total;
  }

  [[nodiscard]] bool any_received(std::string_view prefix) const {
    std::lock_guard<std::mutex> guard(mutex_);
    for (const auto& entry : logs_) {
      if (entry.second.received.rfind(prefix, 0) == 0) {
        return true;
      }
    }
    return false;
  }

  /// `received` accumulates every chunk of a connection, so a later chunk is
  /// found anywhere in the log.
  [[nodiscard]] bool any_received_containing(std::string_view needle) const {
    std::lock_guard<std::mutex> guard(mutex_);
    for (const auto& entry : logs_) {
      if (entry.second.received.find(needle) != std::string::npos) {
        return true;
      }
    }
    return false;
  }

 private:
  mutable std::mutex mutex_;
  std::unordered_map<std::string, ConnLog> logs_;
};

/// Loopback client. Winsock is already started by `AsyncServer::accept`.
class Client final {
 public:
  explicit Client(std::uint16_t port, int receive_buffer = 0) {
    socket_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_ == INVALID_SOCKET) {
      throw std::runtime_error("client socket() failed");
    }

    if (receive_buffer > 0) {
      ::setsockopt(socket_, SOL_SOCKET, SO_RCVBUF,
                   reinterpret_cast<const char*>(&receive_buffer), sizeof(receive_buffer));
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    if (::connect(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
      ::closesocket(socket_);
      socket_ = INVALID_SOCKET;
      throw std::runtime_error("client connect() failed");
    }
  }

  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  ~Client() { close(); }

  void close() {
    if (socket_ != INVALID_SOCKET) {
      ::shutdown(socket_, SD_BOTH);
      ::closesocket(socket_);
      socket_ = INVALID_SOCKET;
    }
  }

  [[nodiscard]] bool send_all(std::span<const std::uint8_t> data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
      const int sent = ::send(socket_, reinterpret_cast<const char*>(data.data() + offset),
                              static_cast<int>(data.size() - offset), 0);
      if (sent <= 0) {
        return false;
      }
      offset += static_cast<std::size_t>(sent);
    }
    return true;
  }

  [[nodiscard]] bool send_text(std::string_view text) {
    return send_all(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
  }

  /// Reads until `expected` bytes arrived or the timeout expired.
  [[nodiscard]] std::string read_at_least(std::size_t expected,
                                          std::chrono::milliseconds timeout = kWait) {
    std::string result;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::vector<char> buffer(4096);

    while (result.size() < expected && std::chrono::steady_clock::now() < deadline) {
      fd_set readable;
      FD_ZERO(&readable);
      FD_SET(socket_, &readable);
      timeval wait{};
      wait.tv_sec = 0;
      wait.tv_usec = 20 * 1000;
      const int ready = ::select(0, &readable, nullptr, nullptr, &wait);
      if (ready <= 0) {
        continue;
      }

      const int received = ::recv(socket_, buffer.data(), static_cast<int>(buffer.size()), 0);
      if (received <= 0) {
        break;
      }
      result.append(buffer.data(), static_cast<std::size_t>(received));
    }
    return result;
  }

  /// Reads until the peer closes or the timeout expires.
  [[nodiscard]] bool wait_for_close(std::chrono::milliseconds timeout = kWait) {
    char buffer[1024];
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      fd_set readable;
      FD_ZERO(&readable);
      FD_SET(socket_, &readable);
      timeval wait{};
      wait.tv_sec = 0;
      wait.tv_usec = 20 * 1000;
      if (::select(0, &readable, nullptr, nullptr, &wait) <= 0) {
        continue;
      }
      const int received = ::recv(socket_, buffer, sizeof(buffer), 0);
      if (received <= 0) {
        return true;
      }
    }
    return false;
  }

 private:
  SOCKET socket_ = INVALID_SOCKET;
};

[[nodiscard]] AsyncServerOptions small_limits() {
  AsyncServerOptions options;
  options.send_backlog_limit = 256u * 1024u;
  options.receive_backlog_limit = 256u * 1024u;
  return options;
}

TEST_CASE("AsyncServer: binds an ephemeral IPv4 port") {
  AsyncServerOptions options;
  AsyncServer server(options);
  TestInterface interface_;

  server.accept("127.0.0.1", 0, 5, interface_);
  CHECK(server.bound_port() != 0);

  server.stop();
  CHECK_EQ(std::size_t{0}, server.connection_count());
}

TEST_CASE("AsyncServer: accepts two concurrent clients and delivers their bytes") {
  AsyncServer server(small_limits());
  TestInterface interface_;
  server.accept("127.0.0.1", 0, 5, interface_);
  Pump pump(server);

  Client first(server.bound_port());
  Client second(server.bound_port());

  CHECK(first.send_text("alpha"));
  CHECK(second.send_text("beta"));

  CHECK(wait_for([&] { return interface_.total_connects() == 2; }));
  CHECK(wait_for([&] { return interface_.any_received("alpha"); }));
  CHECK(wait_for([&] { return interface_.any_received("beta"); }));

  pump.stop();
  server.stop();
}

TEST_CASE("AsyncServer: send ordering is FIFO across calls") {
  AsyncServer server(small_limits());
  TestInterface interface_;
  server.accept("127.0.0.1", 0, 5, interface_);
  Pump pump(server);

  // Deterministic expected stream built on this thread; the hook sends the same
  // chunks in the same order from the tick thread.
  std::vector<std::string> chunks;
  std::string expected;
  for (int index = 0; index < 32; ++index) {
    chunks.push_back("chunk" + std::to_string(index) + ";");
    expected += chunks.back();
  }

  std::atomic<bool> armed{false};
  std::atomic<bool> fired{false};
  interface_.tick_hook = [&](AsyncContext& context, ConnLog&) {
    if (armed.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    for (const std::string& chunk : chunks) {
      context.send(std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(chunk.data()), chunk.size()));
    }
    fired.store(true, std::memory_order_release);
  };

  Client client(server.bound_port());
  CHECK(client.send_text("go"));
  CHECK(wait_for([&] { return fired.load(std::memory_order_acquire); }));

  const std::string actual = client.read_at_least(expected.size());
  CHECK_EQ(expected.size(), actual.size());
  CHECK_EQ(expected, actual);

  pump.stop();
  server.stop();
}

TEST_CASE("AsyncServer: a large write survives partial sends") {
  // Default options: 2 MiB is well under the 8 MiB cap (PRD D-10).
  AsyncServer server;
  TestInterface interface_;
  server.accept("127.0.0.1", 0, 5, interface_);
  Pump pump(server);

  std::vector<std::uint8_t> payload(2u * 1024u * 1024u);
  for (std::size_t index = 0; index < payload.size(); ++index) {
    payload[index] = static_cast<std::uint8_t>(index & 0xFF);
  }

  std::atomic<bool> armed{false};
  interface_.tick_hook = [&](AsyncContext& context, ConnLog&) {
    if (armed.exchange(true)) {
      return;
    }
    context.send(payload);
  };

  Client client(server.bound_port(), 16 * 1024);
  const std::string actual = client.read_at_least(payload.size(), std::chrono::seconds(30));

  CHECK_EQ(payload.size(), actual.size());
  bool matches = actual.size() == payload.size();
  for (std::size_t index = 0; matches && index < payload.size(); ++index) {
    matches = static_cast<std::uint8_t>(actual[index]) == payload[index];
  }
  CHECK(matches);

  pump.stop();
  server.stop();
}

TEST_CASE("AsyncServer: a non-reading peer trips the send backlog cap") {
  AsyncServer server(small_limits());
  TestInterface interface_;
  interface_.flood_chunk = 32u * 1024u;
  interface_.flood_limit = 64u * 1024u * 1024u;

  server.accept("127.0.0.1", 0, 5, interface_);
  Pump pump(server);

  Client client(server.bound_port(), 4096);
  CHECK(client.send_text("start"));

  CHECK(wait_for([&] { return interface_.total_disconnects() == 1; }));
  CHECK_EQ(std::size_t{1}, interface_.total_disconnects());
  CHECK(wait_for([&] { return server.connection_count() == 0; }));

  pump.stop();
  server.stop();
}

TEST_CASE("AsyncServer: OnDisconnect fires exactly once per connection") {
  AsyncServer server(small_limits());
  TestInterface interface_;
  server.accept("127.0.0.1", 0, 5, interface_);
  Pump pump(server);

  {
    Client client(server.bound_port());
    CHECK(client.send_text("hello"));
    CHECK(wait_for([&] { return interface_.any_received("hello"); }));
  }

  CHECK(wait_for([&] { return interface_.total_disconnects() == 1; }));

  // Keep ticking for a while; a second delivery would show up here.
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK_EQ(std::size_t{1}, interface_.total_disconnects());
  CHECK(wait_for([&] { return server.connection_count() == 0; }));

  pump.stop();
  server.stop();
}

TEST_CASE("AsyncServer: a throwing receive callback closes only that connection") {
  AsyncServer server(small_limits());
  TestInterface interface_;
  interface_.throw_in_receive = true;
  server.accept("127.0.0.1", 0, 5, interface_);
  Pump pump(server);

  Client client(server.bound_port());
  CHECK(client.send_text("boom"));
  CHECK(wait_for([&] { return interface_.total_disconnects() == 1; }));
  CHECK(client.wait_for_close());
  // Retirement happens on a later tick, so wait for it instead of assuming.
  CHECK(wait_for([&] { return server.connection_count() == 0; }));

  // The server still accepts new connections after a callback threw.
  interface_.throw_in_receive = false;
  Client second(server.bound_port());
  CHECK(second.send_text("again"));
  CHECK(wait_for([&] { return interface_.any_received("again"); }));

  pump.stop();
  server.stop();
}

TEST_CASE("AsyncServer: a throwing tick callback keeps the connection alive") {
  AsyncServer server(small_limits());
  TestInterface interface_;
  interface_.throw_in_tick = true;
  server.accept("127.0.0.1", 0, 5, interface_);
  Pump pump(server);

  Client client(server.bound_port());
  CHECK(client.send_text("tick"));
  CHECK(wait_for([&] { return interface_.any_received("tick"); }));

  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  CHECK_EQ(std::size_t{0}, interface_.total_disconnects());
  CHECK(wait_for([&] { return server.connection_count() == 1; }));

  interface_.throw_in_tick = false;
  CHECK(client.send_text("still"));
  CHECK(wait_for([&] { return interface_.any_received_containing("still"); }));

  pump.stop();
  server.stop();
}

TEST_CASE("AsyncServer: stop joins every thread within a bounded time") {
  AsyncServer server(small_limits());
  TestInterface interface_;
  interface_.echo = true;
  server.accept("127.0.0.1", 0, 5, interface_);
  Pump pump(server);

  std::vector<std::unique_ptr<Client>> clients;
  for (int index = 0; index < 4; ++index) {
    clients.push_back(std::make_unique<Client>(server.bound_port()));
    CHECK(clients.back()->send_text("ping"));
  }
  CHECK(wait_for([&] { return interface_.total_connects() == 4; }));

  pump.stop();

  const auto started = std::chrono::steady_clock::now();
  server.stop();
  const auto elapsed = std::chrono::steady_clock::now() - started;

  CHECK(elapsed < std::chrono::seconds(5));
  CHECK_EQ(std::size_t{0}, server.connection_count());

  // Repeated stop is a no-op.
  server.stop();
}

TEST_CASE("AsyncServer: 50 sequential and 10 concurrent loopback connections") {
  AsyncServer server(small_limits());
  TestInterface interface_;
  interface_.echo = true;
  server.accept("127.0.0.1", 0, 5, interface_);
  Pump pump(server);
  const std::uint16_t port = server.bound_port();

  for (int index = 0; index < 50; ++index) {
    Client client(port);
    const std::string text = "seq" + std::to_string(index);
    CHECK(client.send_text(text));
    const std::string echoed = client.read_at_least(text.size());
    CHECK_EQ(text, echoed);
  }

  std::vector<std::unique_ptr<Client>> clients;
  for (int index = 0; index < 10; ++index) {
    clients.push_back(std::make_unique<Client>(port));
    CHECK(clients.back()->send_text("par" + std::to_string(index)));
  }
  for (int index = 0; index < 10; ++index) {
    const std::string text = "par" + std::to_string(index);
    const std::string echoed = clients[static_cast<std::size_t>(index)]->read_at_least(text.size());
    CHECK_EQ(text, echoed);
  }

  clients.clear();
  CHECK(wait_for([&] { return interface_.total_connects() == 60; }));

  pump.stop();
  server.stop();
}

}  // namespace
