#pragma once

#include "common/certification_manager.hpp"
#include "common/net/security_manager.hpp"

namespace replace::certification {

/// Port of `Replace.Certification.ServerData`: the per-connection state
/// `ServerInterface` keeps in `AsyncContext::User`.
///
/// The certification graph belongs to the process, not the connection, so a raw
/// pointer is enough: `CertificationServer` owns it for the lifetime of every
/// connection (PRD D-13).
struct ServerData final {
  ServerData() { security.generate_security(false, false, false); }

  ServerData(const ServerData&) = delete;
  ServerData& operator=(const ServerData&) = delete;
  ServerData(ServerData&&) = delete;
  ServerData& operator=(ServerData&&) = delete;
  ~ServerData() = default;

  replace::common::SecurityManager security;
  bool connected = false;
  replace::common::CertificationManager* certification_manager = nullptr;
};

}  // namespace replace::certification
