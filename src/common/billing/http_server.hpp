#pragma once

#include "common/billing/http_request.hpp"
#include "common/log.hpp"

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace replace::common::billing {

/// Raised by a handler when the client address is not whitelisted. The original
/// `FilteredHttpHandler` threw `AccessDeniedException`, which the worker turned
/// into a 403 with this body.
class AccessDenied final : public std::runtime_error {
 public:
  AccessDenied() : std::runtime_error("Access to the resource was denied") {}
};

/// One billing route. `handle` returns false when the request path belongs to
/// another handler; on success it fills `body` and returns true.
class IHttpHandler {
 public:
  IHttpHandler() = default;
  IHttpHandler(const IHttpHandler&) = delete;
  IHttpHandler& operator=(const IHttpHandler&) = delete;
  virtual ~IHttpHandler() = default;

  [[nodiscard]] virtual bool handle(const HttpRequest& request, std::string& body) = 0;
};

/// Port of `Replace.Common.Billing.Http.HttpServer`: a plain HTTP/1.1 listener
/// served by one worker thread, exactly as the original served it with a single
/// `HttpListener` loop. Handlers must be registered before `start()`.
class HttpServer final {
 public:
  HttpServer(std::string ip, std::uint16_t port, Logger& logger);
  HttpServer(const HttpServer&) = delete;
  HttpServer& operator=(const HttpServer&) = delete;
  HttpServer(HttpServer&&) = delete;
  HttpServer& operator=(HttpServer&&) = delete;
  ~HttpServer();

  /// The handler list is read in order; the first match wins.
  void add_handler(IHttpHandler& handler);

  /// Binds `ip:port` and starts the worker. Throws `std::runtime_error` with the
  /// Winsock error code when the bind fails.
  void start();

  /// Stops the worker. A request in flight finishes first.
  void stop() noexcept;

  [[nodiscard]] std::uint16_t bound_port() const noexcept;

 private:
  struct Listener;

  std::string ip_;
  std::uint16_t port_;
  Logger& logger_;
  std::vector<IHttpHandler*> handlers_;
  std::unique_ptr<Listener> listener_;
};

}  // namespace replace::common::billing
