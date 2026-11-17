#pragma once

#include "common/net/async_context.hpp"
#include "common/net/async_interface.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace replace::common {

/// Tunables for the socket layer. The two backlog limits are the safety cap
/// from PRD D-10; the original grew both queues without bound.
struct AsyncServerOptions final {
  /// `AsyncState`'s read buffer was 8192 bytes.
  std::size_t read_buffer_size = 8192;
  /// Cap on bytes queued for the writer thread before the connection is dropped.
  std::size_t send_backlog_limit = 8u * 1024u * 1024u;
  /// Cap on received-but-not-yet-delivered bytes. The port needs this queue
  /// because application callbacks run on the tick thread (PRD D-13).
  std::size_t receive_backlog_limit = 8u * 1024u * 1024u;
};

/// Port of `Replace.Common.AsyncNetwork.AsyncServer`, reworked onto blocking
/// sockets (PRD D-1) while keeping the original lifecycle.
///
/// Threads per connection: one reader (blocking `recv` into an inbox) and one
/// writer (blocking `send` from an outbox). Application callbacks never run on
/// either thread; `tick()` drains each inbox and runs `on_connect`, `on_receive`
/// and `on_tick` on the caller's thread, which is the sequence invariant behind
/// PRD D-13.
class AsyncServer final {
 public:
  /// Thrown when the listener cannot be created; the original let the
  /// `SocketException` escape `Program.Main` (PRD D-6).
  class ListenError final : public std::runtime_error {
   public:
    explicit ListenError(const std::string& message) : std::runtime_error(message) {}
  };

  explicit AsyncServer(AsyncServerOptions options = {});
  /// Uses `random` for the per-connection GUID, which must outlive the server.
  explicit AsyncServer(RandomSource& random, AsyncServerOptions options = {});

  AsyncServer(const AsyncServer&) = delete;
  AsyncServer& operator=(const AsyncServer&) = delete;
  AsyncServer(AsyncServer&&) = delete;
  AsyncServer& operator=(AsyncServer&&) = delete;
  ~AsyncServer();

  /// Port of `AsyncServer.Accept`: bind, listen with `backlog`, and start
  /// accepting. `backlog` is the listener backlog; the original also used it as
  /// the number of outstanding `AcceptAsync` posts, which blocking `accept` does
  /// not need. `interface_` must outlive every connection.
  void accept(std::string_view host, std::uint16_t port, int backlog, IAsyncInterface& interface_,
              std::shared_ptr<void> user = {});

  /// The port actually bound; useful when `accept` was asked for port 0.
  [[nodiscard]] std::uint16_t bound_port() const noexcept { return bound_port_; }

  /// One unit of work: deliver pending input, run `on_tick`, reap finished
  /// connections. Port of `AsyncBase.Tick`.
  void tick();

  /// Port of the shutdown the original left implicit: stop accepting, close
  /// every connection, join every thread. Safe to call twice.
  void stop();

  /// Live connections, including ones whose disconnect was already delivered and
  /// whose threads are still joining.
  [[nodiscard]] std::size_t connection_count() const;

 private:
  struct Connection;
  class Listener;

  /// Installs the application context and starts the connection's threads.
  /// Takes the raw handle as an integer so this header stays Winsock-free.
  void accept_socket(std::uintptr_t raw_socket);
  void service(Connection& connection);
  void retire_finished();

  AsyncServerOptions options_;
  RandomSource* random_;
  std::unique_ptr<Listener> listener_;

  IAsyncInterface* interface_for_connections_ = nullptr;
  std::shared_ptr<void> user_for_connections_;

  mutable std::mutex connections_mutex_;
  std::vector<std::shared_ptr<Connection>> connections_;

  std::atomic<bool> running_{false};
  std::uint16_t bound_port_ = 0;
};

}  // namespace replace::common
