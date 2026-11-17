#pragma once

#include "common/rng.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace replace::common {

class IAsyncInterface;

/// The random 128-bit value the original printed as `context.Guid` in the log
/// line for every unknown opcode. Only its text form is observable, so the port
/// draws 16 bytes from `RandomSource` and formats them like `Guid.ToString()`;
/// it sets no RFC 4122 version or variant bits.
struct Guid final {
  std::array<std::uint8_t, 16> bytes{};

  /// `xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx`, lowercase.
  [[nodiscard]] std::string to_string() const;

  [[nodiscard]] friend bool operator==(const Guid&, const Guid&) = default;
};

/// The transport half of a connection, as far as `AsyncContext` needs it.
/// Implemented by the socket layer, kept abstract here so `AsyncContext` stays
/// free of Winsock and can be tested without a socket (PRD FR-3 portability).
class IAsyncState {
 public:
  IAsyncState() = default;
  IAsyncState(const IAsyncState&) = delete;
  IAsyncState& operator=(const IAsyncState&) = delete;
  virtual ~IAsyncState() = default;

  /// `IPEndPoint.ToString()`, e.g. `127.0.0.1:54321`.
  [[nodiscard]] virtual std::string remote_endpoint() const = 0;

  /// Queues bytes for the connection's writer thread. Order across calls is
  /// preserved; the bytes are copied, because the C# version kept a reference to
  /// the caller's array and the caller's buffer dies immediately.
  virtual void write(std::span<const std::uint8_t> data) = 0;

  /// `AsyncState.Disconnect()`: shut the socket down without removing the state.
  virtual void disconnect() = 0;
};

/// Port of `Replace.Common.AsyncNetwork.AsyncContext`.
class AsyncContext final {
 public:
  /// Draws the GUID from `random`, which must outlive the context.
  explicit AsyncContext(RandomSource& random);
  /// Uses the process-wide OS source.
  AsyncContext();

  AsyncContext(const AsyncContext&) = delete;
  AsyncContext& operator=(const AsyncContext&) = delete;
  AsyncContext(AsyncContext&&) = delete;
  AsyncContext& operator=(AsyncContext&&) = delete;
  ~AsyncContext() = default;

  [[nodiscard]] const Guid& guid() const noexcept { return guid_; }

  /// The interface is owned by the caller of `AsyncServer::accept` and outlives
  /// every connection, so a reference is enough.
  [[nodiscard]] IAsyncInterface& queue_interface() const noexcept { return *interface_ptr_; }
  void set_interface(IAsyncInterface& interface_) noexcept { interface_ptr_ = &interface_; }

  /// Port of `AsyncContext.User`: shared, because `OnConnect` replaces the server
  /// object with per-connection data and the original's garbage collector took
  /// care of the old one.
  [[nodiscard]] const std::shared_ptr<void>& user() const noexcept { return user_; }
  void set_user(std::shared_ptr<void> user) noexcept { user_ = std::move(user); }

  /// Typed view of `user()`; `nullptr` when the slot is empty or holds another
  /// type. The original cast with `as`/`(ServerData)` and would throw on a bad
  /// cast, so callers still own the type contract.
  template <typename T>
  [[nodiscard]] T* user_as() const noexcept {
    return static_cast<T*>(user_.get());
  }

  /// Installed once by the socket layer before the connection is ticked.
  void set_state(IAsyncState* state) noexcept { state_ = state; }

  /// Port of `AsyncContext.Disconnect`.
  void disconnect();
  /// Port of `AsyncContext.Send(byte[] buffer)`.
  void send(std::span<const std::uint8_t> buffer);
  /// Port of `AsyncContext.Send(byte[] buffer, int offset, int count)`.
  void send(std::span<const std::uint8_t> buffer, std::size_t offset, std::size_t count);

 private:
  Guid guid_{};
  IAsyncInterface* interface_ptr_ = nullptr;
  IAsyncState* state_ = nullptr;
  std::shared_ptr<void> user_;
};

}  // namespace replace::common
