#include "common/billing/http_server.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace replace::common::billing {
namespace {

/// Winsock startup. `AsyncServer` also does this with its own `call_once`; the
/// two are independent flags, and `WSAStartup` reference-counts, so calling it
/// twice is safe and keeps the billing listener usable on its own.
void ensure_winsock() {
  static std::once_flag once;
  std::call_once(once, [] {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
      throw std::runtime_error("WSAStartup failed");
    }
  });
}

/// Bounded `recv`/`send` so the worker observes `stop()` (PRD D-15).
constexpr int kIoSocketTimeoutMs = 100;

/// A billing request head is a few hundred bytes; this cap only stops a peer
/// from streaming forever (PRD, "malformed input is bounded").
constexpr std::size_t kMaxHeadBytes = 16 * 1024;

constexpr char kAccessDeniedBody[] = "<HTML><BODY>Access denied</BODY></HTML>";
constexpr char kUnhandledBody[] = "<HTML><BODY>Unhandled Request</BODY></HTML>";

void set_io_timeouts(SOCKET socket) {
  ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&kIoSocketTimeoutMs), sizeof(kIoSocketTimeoutMs));
  ::setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<const char*>(&kIoSocketTimeoutMs), sizeof(kIoSocketTimeoutMs));
}

/// Reason phrase from the original `StatusDescription` values; 200 keeps the
/// `HttpListener` default.
[[nodiscard]] std::string_view reason_for(int status) noexcept {
  switch (status) {
    case 200:
      return "OK";
    case 400:
      return "Bad Request";
    case 403:
      return "Access denied";
    case 500:
      return "Internal Server error";
    default:
      return "";
  }
}

/// Sends the whole buffer. Returns false when the peer is gone or `stopping`
/// was raised, so a non-reading peer cannot pin the worker through `stop()`.
bool send_all(SOCKET socket, std::string_view data, const std::atomic<bool>& stopping) {
  std::size_t offset = 0;
  while (offset < data.size()) {
    if (stopping.load(std::memory_order_acquire)) {
      return false;
    }
    const int sent = ::send(socket, data.data() + offset,
                            static_cast<int>(data.size() - offset), 0);
    if (sent <= 0) {
      const int error = ::WSAGetLastError();
      if (sent < 0 && (error == WSAETIMEDOUT || error == WSAEWOULDBLOCK)) {
        continue;
      }
      return false;
    }
    offset += static_cast<std::size_t>(sent);
  }
  return true;
}

/// `HTTP/1.1 <status> <reason>` plus the minimal framing the original produced:
/// `Content-Length` and a closed connection.
void send_response(SOCKET socket, int status, std::string_view body,
                   const std::atomic<bool>& stopping) {
  std::string head = "HTTP/1.1 ";
  head += std::to_string(status);
  head.push_back(' ');
  head += reason_for(status);
  head += "\r\nContent-Length: ";
  head += std::to_string(body.size());
  head += "\r\nConnection: close\r\n\r\n";
  head += body;
  static_cast<void>(send_all(socket, head, stopping));
}

/// Reads until the blank line that ends the request head. Returns nothing when
/// the connection closed early or `stop()` was requested.
std::optional<std::string> read_head(SOCKET socket, const std::atomic<bool>& stopping) {
  std::string buffer;
  buffer.reserve(1024);
  while (buffer.find("\r\n\r\n") == std::string::npos) {
    if (stopping.load(std::memory_order_acquire)) {
      return std::nullopt;
    }
    char chunk[1024];
    const int received = ::recv(socket, chunk, static_cast<int>(sizeof(chunk)), 0);
    if (received <= 0) {
      const int error = ::WSAGetLastError();
      if (received < 0 && (error == WSAETIMEDOUT || error == WSAEWOULDBLOCK)) {
        continue;
      }
      return std::nullopt;
    }
    buffer.append(chunk, static_cast<std::size_t>(received));
    if (buffer.size() > kMaxHeadBytes) {
      return std::nullopt;
    }
  }
  return buffer;
}

[[nodiscard]] std::string peer_address(SOCKET socket) {
  sockaddr_in peer{};
  int size = sizeof(peer);
  if (::getpeername(socket, reinterpret_cast<sockaddr*>(&peer), &size) != 0) {
    return {};
  }
  char text[INET_ADDRSTRLEN] = {};
  if (::inet_ntop(AF_INET, &peer.sin_addr, text, sizeof(text)) == nullptr) {
    return {};
  }
  return std::string(text);
}

}  // namespace

/// Listener socket plus the single worker thread. The worker polls with a short
/// `select` timeout instead of blocking in `accept`, so `stop()` never depends on
/// waking a blocked call (PRD D-15).
struct HttpServer::Listener final {
  Listener(HttpServer& owner, const std::vector<IHttpHandler*>& handlers)
      : server(owner), routes(handlers) {}

  ~Listener() {
    stop();
    close_socket();
  }

  Listener(const Listener&) = delete;
  Listener& operator=(const Listener&) = delete;

  [[nodiscard]] bool open(const sockaddr_in& address) {
    ensure_winsock();
    socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket == INVALID_SOCKET) {
      return false;
    }
    if (::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
      // No SO_REUSEADDR, matching the TCP listener: a port clash must fail loudly.
      const int error = ::WSAGetLastError();
      ::closesocket(socket);
      socket = INVALID_SOCKET;
      server.logger_.error("Billing bind failed: " +
                           std::to_string(error));
      return false;
    }
    if (::listen(socket, SOMAXCONN) != 0) {
      const int error = ::WSAGetLastError();
      ::closesocket(socket);
      socket = INVALID_SOCKET;
      server.logger_.error("Billing listen failed: " + std::to_string(error));
      return false;
    }

    sockaddr_in bound{};
    int bound_size = sizeof(bound);
    if (::getsockname(socket, reinterpret_cast<sockaddr*>(&bound), &bound_size) == 0) {
      bound_port = ntohs(bound.sin_port);
    }
    return true;
  }

  void stop() noexcept {
    stopping.store(true, std::memory_order_release);
    if (thread.joinable()) {
      thread.join();
    }
  }

  void close_socket() noexcept {
    if (socket != INVALID_SOCKET) {
      ::closesocket(socket);
      socket = INVALID_SOCKET;
    }
  }

  void run() {
    while (!stopping.load(std::memory_order_acquire)) {
      fd_set readable;
      FD_ZERO(&readable);
      FD_SET(socket, &readable);

      timeval wait{};
      wait.tv_sec = 0;
      wait.tv_usec = static_cast<long>(kPollInterval.count() * 1000);

      const int ready = ::select(0, &readable, nullptr, nullptr, &wait);
      if (ready <= 0) {
        continue;
      }

      const SOCKET client = ::accept(socket, nullptr, nullptr);
      if (client == INVALID_SOCKET) {
        continue;
      }
      set_io_timeouts(client);
      try {
        serve(client);
      } catch (const std::exception& error) {
        // AGENTS.md: no exception may escape a thread entry point.
        server.logger_.error("Billing connection failed", error.what());
      } catch (...) {
        server.logger_.error("Billing connection failed");
      }
      ::shutdown(client, SD_SEND);
      ::closesocket(client);
    }
  }

  void serve(SOCKET client) {
    const std::optional<std::string> head = read_head(client, stopping);
    if (!head.has_value()) {
      return;
    }

    HttpRequest request;
    try {
      request = parse_http_request(*head);
    } catch (const HttpParseError& error) {
      server.logger_.warn(std::string("Malformed billing request: ") + error.what());
      send_response(client, 400, {}, stopping);
      return;
    }
    request.client_ip = peer_address(client);

    const std::string url =
        "http://" + server.ip_ + ":" + std::to_string(bound_port) + request.target;
    if (server.logger_.is_enabled(LogLevel::trace)) {
      server.logger_.trace("REQUEST: " + url);
    }

    for (IHttpHandler* handler : routes) {
      std::string body;
      try {
        if (!handler->handle(request, body)) {
          continue;
        }
      } catch (const AccessDenied&) {
        server.logger_.error("Access Denied: " + url + " from " + request.client_ip);
        send_response(client, 403, kAccessDeniedBody, stopping);
        return;
      } catch (const std::exception& error) {
        // PRD D-7: the original listener thread died here; keep serving instead.
        server.logger_.error("Billing handler failed", error.what());
        send_response(client, 500, kUnhandledBody, stopping);
        return;
      }
      send_response(client, 200, body, stopping);
      return;
    }

    server.logger_.error("Unhandled Request");
    send_response(client, 500, kUnhandledBody, stopping);
  }

  static constexpr std::chrono::milliseconds kPollInterval{10};

  HttpServer& server;
  const std::vector<IHttpHandler*>& routes;
  SOCKET socket = INVALID_SOCKET;
  std::uint16_t bound_port = 0;
  std::atomic<bool> stopping{false};
  std::thread thread;
};

HttpServer::HttpServer(std::string ip, std::uint16_t port, Logger& logger)
    : ip_(std::move(ip)), port_(port), logger_(logger) {}

HttpServer::~HttpServer() = default;

void HttpServer::add_handler(IHttpHandler& handler) {
  if (listener_ != nullptr) {
    throw std::logic_error("add_handler() after start()");
  }
  handlers_.push_back(&handler);
}

void HttpServer::start() {
  if (listener_ != nullptr) {
    throw std::logic_error("start() called twice");
  }

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port_);
  if (::inet_pton(AF_INET, ip_.c_str(), &address.sin_addr) != 1) {
    // `HttpListener` accepted `*`/`+` prefixes; the port keeps the literal
    // address the configuration names, so a wildcard has to be written as
    // 0.0.0.0.
    throw std::runtime_error("Billing.IP is not an IPv4 address: " + ip_);
  }

  auto listener = std::make_unique<Listener>(*this, handlers_);
  if (!listener->open(address)) {
    throw std::runtime_error("billing listener could not bind " + ip_ + ":" +
                             std::to_string(port_));
  }
  listener->thread = std::thread([raw = listener.get()] { raw->run(); });
  listener_ = std::move(listener);
}

void HttpServer::stop() noexcept {
  if (listener_ != nullptr) {
    listener_->stop();
    listener_->close_socket();
    listener_.reset();
  }
}

std::uint16_t HttpServer::bound_port() const noexcept {
  return listener_ != nullptr ? listener_->bound_port : port_;
}

}  // namespace replace::common::billing
