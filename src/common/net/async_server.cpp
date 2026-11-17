#include "common/net/async_server.hpp"

#include "common/log.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace replace::common {
namespace {

/// Winsock needs one process-wide `WSAStartup`. The original got it from the CLR;
/// the port does it here and never calls `WSACleanup`, because other parts of the
/// process (the billing listener) hold sockets too.
void ensure_winsock() {
  static std::once_flag once;
  std::call_once(once, [] {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
      throw AsyncServer::ListenError("WSAStartup failed");
    }
  });
}

/// Blocking `recv`/`send` return at least this often with `WSAETIMEDOUT` so the
/// I/O threads can observe `stop_requested`. Relying on `shutdown()` waking a
/// blocked call in *another* thread is not guaranteed on Winsock, and closing the
/// handle under a blocked call is a race; a bounded timeout removes both hazards.
constexpr int kIoSocketTimeoutMs = 100;

/// Applies the bounded I/O timeout to an accepted socket. Failures are ignored:
/// a socket that refuses the option still works, only shutdown gets slower.
void set_io_timeouts(SOCKET socket) {
  ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&kIoSocketTimeoutMs), sizeof(kIoSocketTimeoutMs));
  ::setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<const char*>(&kIoSocketTimeoutMs), sizeof(kIoSocketTimeoutMs));
}

[[nodiscard]] std::string format_endpoint(const sockaddr_in& address) {
  char text[INET_ADDRSTRLEN] = {};
  if (::inet_ntop(AF_INET, &address.sin_addr, text, sizeof(text)) == nullptr) {
    text[0] = '\0';
  }
  // `IPEndPoint.ToString()` prints `address:port` for IPv4.
  return std::string(text) + ":" + std::to_string(ntohs(address.sin_port));
}

void close_socket(SOCKET socket) {
  if (socket != INVALID_SOCKET) {
    ::closesocket(socket);
  }
}

/// `shutdown` is the only safe way to break a blocking `recv`/`send` on another
/// thread; `closesocket` follows once both threads have joined.
void shutdown_socket(SOCKET socket) {
  if (socket != INVALID_SOCKET) {
    ::shutdown(socket, SD_BOTH);
  }
}

}  // namespace

/// One accepted connection: socket, application context, inbox/outbox, and the
/// two I/O threads. Exactly one object owns each resource, and its destructor
/// closes the socket after the threads it owns have joined.
struct AsyncServer::Connection final : IAsyncState {
  Connection(AsyncServer& server, SOCKET socket_value, std::string endpoint_value)
      : owner(server),
        socket(socket_value),
        endpoint(std::move(endpoint_value)),
        options(server.options_) {}

  ~Connection() override {
    request_stop();
    join_threads();
    close_socket(socket);
    socket = INVALID_SOCKET;
  }

  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  [[nodiscard]] std::string remote_endpoint() const override { return endpoint; }

  void write(std::span<const std::uint8_t> data) override {
    if (data.empty() || stop_requested.load(std::memory_order_acquire)) {
      return;
    }

    {
      std::lock_guard<std::mutex> guard(outbox_mutex);
      // PRD D-10: a peer that never reads must not grow the process.
      if (outbox_bytes + data.size() > options.send_backlog_limit) {
        backlog_exceeded = true;
      } else {
        outbox.emplace_back(data.begin(), data.end());
        outbox_bytes += data.size();
      }
    }

    if (backlog_exceeded.load(std::memory_order_acquire)) {
      request_stop();
      return;
    }

    outbox_ready.notify_one();
  }

  void disconnect() override { shutdown_socket(socket); }

  void request_stop() {
    stop_requested.store(true, std::memory_order_release);
    shutdown_socket(socket);
    outbox_ready.notify_all();
  }

  void start_threads() {
    reader = std::thread([this] { run_reader(); });
    writer = std::thread([this] { run_writer(); });
  }

  void join_threads() {
    if (reader.joinable()) {
      reader.join();
    }
    if (writer.joinable()) {
      writer.join();
    }
  }

  [[nodiscard]] bool threads_finished() const noexcept {
    return reader_finished.load(std::memory_order_acquire) &&
           writer_finished.load(std::memory_order_acquire);
  }

  /// Moves every queued chunk out of the inbox, oldest first.
  [[nodiscard]] std::deque<std::vector<std::uint8_t>> take_inbox() {
    std::deque<std::vector<std::uint8_t>> pending;
    std::lock_guard<std::mutex> guard(inbox_mutex);
    pending.swap(inbox);
    inbox_bytes = 0;
    return pending;
  }

  AsyncServer& owner;
  SOCKET socket;
  const std::string endpoint;
  const AsyncServerOptions options;

  std::optional<AsyncContext> context;

  std::mutex inbox_mutex;
  std::deque<std::vector<std::uint8_t>> inbox;
  std::size_t inbox_bytes = 0;

  std::mutex outbox_mutex;
  std::condition_variable outbox_ready;
  std::deque<std::vector<std::uint8_t>> outbox;
  std::size_t outbox_bytes = 0;

  std::thread reader;
  std::thread writer;

  std::atomic<bool> stop_requested{false};
  std::atomic<bool> reader_finished{false};
  std::atomic<bool> writer_finished{false};
  std::atomic<bool> backlog_exceeded{false};

  bool connect_attempted = false;
  bool connected = false;
  bool disconnect_delivered = false;
  bool threads_joined = false;

 private:
  void run_reader() {
    std::vector<std::uint8_t> buffer(options.read_buffer_size);
    for (;;) {
      if (stop_requested.load(std::memory_order_acquire)) {
        break;
      }

      const int received = ::recv(socket, reinterpret_cast<char*>(buffer.data()),
                                  static_cast<int>(buffer.size()), 0);
      if (received <= 0) {
        const int error = ::WSAGetLastError();
        if (received < 0 && (error == WSAETIMEDOUT || error == WSAEWOULDBLOCK)) {
          // Bounded timeout from `set_io_timeouts`: no data, not an error.
          continue;
        }
        break;
      }

      {
        std::lock_guard<std::mutex> guard(inbox_mutex);
        if (inbox_bytes + static_cast<std::size_t>(received) > options.receive_backlog_limit) {
          backlog_exceeded.store(true, std::memory_order_release);
          stop_requested.store(true, std::memory_order_release);
          shutdown_socket(socket);
          outbox_ready.notify_all();
          break;
        }
        inbox.emplace_back(buffer.begin(), buffer.begin() + received);
        inbox_bytes += static_cast<std::size_t>(received);
      }
    }
    reader_finished.store(true, std::memory_order_release);
  }

  void run_writer() {
    for (;;) {
      std::vector<std::uint8_t> chunk;
      {
        std::unique_lock<std::mutex> lock(outbox_mutex);
        outbox_ready.wait(lock, [this] {
          return stop_requested.load(std::memory_order_acquire) || !outbox.empty();
        });
        if (stop_requested.load(std::memory_order_acquire)) {
          break;
        }
        chunk = std::move(outbox.front());
        outbox.pop_front();
        outbox_bytes -= chunk.size();
      }

      std::size_t offset = 0;
      while (offset < chunk.size()) {
        if (stop_requested.load(std::memory_order_acquire)) {
          writer_finished.store(true, std::memory_order_release);
          return;
        }

        const int sent = ::send(socket, reinterpret_cast<const char*>(chunk.data() + offset),
                                static_cast<int>(chunk.size() - offset), 0);
        if (sent <= 0) {
          const int error = ::WSAGetLastError();
          if (sent < 0 && (error == WSAETIMEDOUT || error == WSAEWOULDBLOCK)) {
            // Reader is starved by a non-reading peer; the PRD D-10 cap normally
            // catches this first, so just give the socket another window.
            continue;
          }
          // The peer is gone. Wake the reader and any producer waiting on the cap.
          stop_requested.store(true, std::memory_order_release);
          shutdown_socket(socket);
          writer_finished.store(true, std::memory_order_release);
          return;
        }
        offset += static_cast<std::size_t>(sent);
      }
    }
    writer_finished.store(true, std::memory_order_release);
  }
};

/// The listener socket plus its accept thread. The thread polls with a short
/// `select` timeout instead of blocking in `accept`: Winsock does not guarantee
/// that closing a socket wakes another thread blocked in `accept`, and shutdown
/// latency of one poll interval is harmless.
class AsyncServer::Listener final {
 public:
  Listener(AsyncServer& server, const sockaddr_in& address, int backlog)
      : server_(server), socket_(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) {
    if (socket_ == INVALID_SOCKET) {
      throw ListenError("socket() failed: " + std::to_string(::WSAGetLastError()));
    }

    if (::bind(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
      const int error = ::WSAGetLastError();
      close_socket(socket_);
      socket_ = INVALID_SOCKET;
      // No SO_REUSEADDR: a second server on the same port must fail loudly
      // (PRD FR-7, "Startup failure (bind) is fatal").
      throw ListenError("bind() failed: " + std::to_string(error));
    }

    if (::listen(socket_, backlog) != 0) {
      const int error = ::WSAGetLastError();
      close_socket(socket_);
      socket_ = INVALID_SOCKET;
      throw ListenError("listen() failed: " + std::to_string(error));
    }

    sockaddr_in bound{};
    int bound_size = sizeof(bound);
    if (::getsockname(socket_, reinterpret_cast<sockaddr*>(&bound), &bound_size) == 0) {
      server_.bound_port_ = ntohs(bound.sin_port);
    }

    thread_ = std::thread([this] { run(); });
  }

  ~Listener() {
    stop();
    // The socket is closed here, after the thread that reads it has joined, so
    // no two threads ever touch it.
    close_socket(socket_);
    socket_ = INVALID_SOCKET;
  }

  Listener(const Listener&) = delete;
  Listener& operator=(const Listener&) = delete;

  void stop() {
    stopping_.store(true, std::memory_order_release);
    if (thread_.joinable()) {
      thread_.join();
    }
  }

 private:
  static constexpr std::chrono::milliseconds kPollInterval{10};

  void run() {
    while (!stopping_.load(std::memory_order_acquire) &&
           server_.running_.load(std::memory_order_acquire)) {
      fd_set readable;
      FD_ZERO(&readable);
      FD_SET(socket_, &readable);

      timeval wait{};
      wait.tv_sec = 0;
      wait.tv_usec = static_cast<long>(kPollInterval.count() * 1000);

      const int ready = ::select(0, &readable, nullptr, nullptr, &wait);
      if (ready <= 0) {
        continue;
      }

      const SOCKET socket = ::accept(socket_, nullptr, nullptr);
      if (socket == INVALID_SOCKET) {
        // The original ignored accept errors and re-posted immediately. Keeping
        // the poll interval bound on retries stops a persistent error (for
        // example the listener socket going away) from spinning a core.
        continue;
      }
      server_.accept_socket(static_cast<std::uintptr_t>(socket));
    }
  }

  AsyncServer& server_;
  SOCKET socket_ = INVALID_SOCKET;
  std::atomic<bool> stopping_{false};
  std::thread thread_;
};

AsyncServer::AsyncServer(AsyncServerOptions options)
    : options_(options), random_(&shared_random_source()) {}

AsyncServer::AsyncServer(RandomSource& random, AsyncServerOptions options)
    : options_(options), random_(&random) {}

AsyncServer::~AsyncServer() { stop(); }

void AsyncServer::accept(std::string_view host, std::uint16_t port, int backlog,
                         IAsyncInterface& interface_, std::shared_ptr<void> user) {
  if (running_.load(std::memory_order_acquire)) {
    throw ListenError("accept() called twice");
  }

  ensure_winsock();

  in_addr address{};
  const std::string text(host);
  if (::inet_pton(AF_INET, text.c_str(), &address) != 1) {
    // The original resolved non-IP hosts with DNS. The certification config
    // carries a literal IPv4 address, so a name here is a configuration error
    // rather than something to guess at (PRD D-6).
    throw ListenError("not an IPv4 address: " + text);
  }

  sockaddr_in endpoint{};
  endpoint.sin_family = AF_INET;
  endpoint.sin_addr = address;
  endpoint.sin_port = htons(port);

  interface_for_connections_ = &interface_;
  user_for_connections_ = std::move(user);
  running_.store(true, std::memory_order_release);
  listener_ = std::make_unique<Listener>(*this, endpoint, backlog);
}

void AsyncServer::accept_socket(std::uintptr_t raw_socket) {
  const SOCKET socket = static_cast<SOCKET>(raw_socket);
  if (socket == INVALID_SOCKET) {
    return;
  }

  std::string endpoint_text;
  sockaddr_in peer{};
  int peer_size = sizeof(peer);
  if (::getpeername(socket, reinterpret_cast<sockaddr*>(&peer), &peer_size) == 0) {
    endpoint_text = format_endpoint(peer);
  }

  auto connection = std::make_shared<Connection>(*this, socket, std::move(endpoint_text));
  set_io_timeouts(socket);
  connection->context.emplace(*random_);
  connection->context->set_interface(*interface_for_connections_);
  connection->context->set_user(user_for_connections_);
  connection->context->set_state(connection.get());
  connection->start_threads();

  std::lock_guard<std::mutex> guard(connections_mutex_);
  connections_.push_back(std::move(connection));
}

void AsyncServer::tick() {
  std::vector<std::shared_ptr<Connection>> connections;
  {
    std::lock_guard<std::mutex> guard(connections_mutex_);
    connections = connections_;
  }

  for (const std::shared_ptr<Connection>& connection : connections) {
    service(*connection);
  }

  retire_finished();
}

void AsyncServer::service(Connection& connection) {
  AsyncContext& context = *connection.context;
  IAsyncInterface& interface_ = context.queue_interface();

  if (!connection.connect_attempted) {
    connection.connect_attempted = true;

    bool accepted = false;
    try {
      accepted = interface_.on_connect(context);
    } catch (...) {
      // The original swallowed the exception and kept the default `false`.
      accepted = false;
    }

    if (!accepted) {
      // Original order: OnConnect, then OnError, then Cleanup. No OnDisconnect,
      // because the connection never became live.
      try {
        interface_.on_error(context);
      } catch (...) {
      }
      connection.request_stop();
      connection.disconnect_delivered = true;
      return;
    }

    connection.connected = true;
  }

  if (connection.disconnect_delivered) {
    return;
  }

  bool alive = true;
  for (const std::vector<std::uint8_t>& chunk : connection.take_inbox()) {
    bool result = false;
    try {
      result = interface_.on_receive(context, chunk);
    } catch (...) {
      result = false;
    }
    if (!result) {
      alive = false;
      break;
    }
  }

  if (alive && !connection.stop_requested.load(std::memory_order_acquire)) {
    try {
      interface_.on_tick(context);
    } catch (...) {
      // `AsyncBase.Tick` swallowed exceptions and kept the connection.
    }
  } else {
    alive = false;
  }

  if (!alive || connection.reader_finished.load(std::memory_order_acquire)) {
    // Deliver the disconnect exactly once: either the application asked for it,
    // the peer closed, or an I/O thread gave up.
    connection.request_stop();
    connection.disconnect_delivered = true;
    try {
      interface_.on_disconnect(context);
    } catch (...) {
    }
  }
}

void AsyncServer::retire_finished() {
  std::vector<std::shared_ptr<Connection>> retired;
  {
    std::lock_guard<std::mutex> guard(connections_mutex_);
    for (auto it = connections_.begin(); it != connections_.end();) {
      Connection& connection = **it;
      if (!connection.disconnect_delivered || !connection.threads_finished()) {
        ++it;
        continue;
      }
      // Hand the connection out of the list and finish it after the lock is
      // released: joining a thread and closing a socket must not hold the list
      // that the accept loop needs.
      retired.push_back(std::move(*it));
      it = connections_.erase(it);
    }
  }

  for (const std::shared_ptr<Connection>& connection : retired) {
    if (!connection->threads_joined) {
      connection->join_threads();
      connection->threads_joined = true;
    }
  }
}

void AsyncServer::stop() {
  if (!running_.exchange(false, std::memory_order_acq_rel) && listener_ == nullptr) {
    return;
  }

  if (listener_ != nullptr) {
    listener_->stop();
    listener_.reset();
  }

  std::vector<std::shared_ptr<Connection>> connections;
  {
    std::lock_guard<std::mutex> guard(connections_mutex_);
    connections.swap(connections_);
  }

  // Shutdown first so every blocked recv/send returns promptly, then join.
  // Application callbacks are deliberately not run from here; the tick loop
  // owns them.
  for (const std::shared_ptr<Connection>& connection : connections) {
    connection->request_stop();
  }
  for (const std::shared_ptr<Connection>& connection : connections) {
    connection->join_threads();
  }
}

std::size_t AsyncServer::connection_count() const {
  std::lock_guard<std::mutex> guard(connections_mutex_);
  return connections_.size();
}

}  // namespace replace::common
