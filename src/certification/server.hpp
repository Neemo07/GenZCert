#pragma once

#include "certification/server_interface.hpp"
#include "common/certification_manager.hpp"
#include "common/net/async_server.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace replace::certification {

/// The certification TCP server: the transport plus the protocol interface,
/// bound to the graph's own address. Port of the `AsyncServer`, `ServerInterface`
/// and `certificationManager` triple that `Program.Main` created.
///
/// Startup is split from `main.cpp` so the loopback tests can run the real
/// listener and handlers against a fake graph without touching SQL Server.
class CertificationServer final {
 public:
  /// `manager` must outlive the server and every connection.
  explicit CertificationServer(replace::common::CertificationManager& manager);
  CertificationServer(const CertificationServer&) = delete;
  CertificationServer& operator=(const CertificationServer&) = delete;
  CertificationServer(CertificationServer&&) = delete;
  CertificationServer& operator=(CertificationServer&&) = delete;
  ~CertificationServer();

  /// Binds `CertificationMachine.PrivateIP:CertificationBody.BindPort` with the
  /// original backlog of 5. Throws `AsyncServer::ListenError`.
  void start();

  /// Binds an explicit address; the test seam for port 0 and host overrides.
  void start(std::string_view host, std::uint16_t port);

  void tick();
  void stop();

  [[nodiscard]] std::uint16_t bound_port() const noexcept { return network_.bound_port(); }
  [[nodiscard]] std::size_t connection_count() const { return network_.connection_count(); }

 private:
  replace::common::CertificationManager* manager_;
  ServerInterface interface_;
  replace::common::AsyncServer network_;
};

}  // namespace replace::certification
