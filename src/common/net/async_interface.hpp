#pragma once

#include <cstdint>
#include <span>

namespace replace::common {

class AsyncContext;

/// Port of `Replace.Common.AsyncNetwork.IAsyncInterface`.
///
/// Threading differs from the original: C# ran `OnConnect` on the accept
/// completion thread, `OnReceive`/`OnDisconnect` on an I/O completion thread and
/// `OnTick` on the main thread. The port runs every callback on the thread that
/// calls `AsyncServer::tick`, so one connection has exactly one owner of its
/// application state (PRD D-13). Implementations therefore never need a lock of
/// their own.
class IAsyncInterface {
 public:
  IAsyncInterface() = default;
  IAsyncInterface(const IAsyncInterface&) = delete;
  IAsyncInterface& operator=(const IAsyncInterface&) = delete;
  virtual ~IAsyncInterface() = default;

  /// Return `false` to reject the connection; the socket is closed and
  /// `on_error` follows.
  [[nodiscard]] virtual bool on_connect(AsyncContext& context) = 0;

  /// One chunk of received bytes, in arrival order. Return `false` to close the
  /// connection. A thrown exception counts as `false` (the original swallowed
  /// it and kept the default `false`).
  [[nodiscard]] virtual bool on_receive(AsyncContext& context,
                                        std::span<const std::uint8_t> buffer) = 0;

  /// Called exactly once when the connection stops being usable.
  virtual void on_disconnect(AsyncContext& context) = 0;

  /// Called when a connection is rejected or fails before the application could
  /// use it. The original passed `(context, user)`; `user` was only ever used to
  /// read `context.User` back, so the port drops the redundant parameter.
  virtual void on_error(AsyncContext& context) = 0;

  /// Called once per tick for every live connection. A thrown exception is
  /// swallowed and the connection stays up, exactly like `AsyncBase.Tick`.
  virtual void on_tick(AsyncContext& context) = 0;
};

}  // namespace replace::common
