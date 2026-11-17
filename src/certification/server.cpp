#include "certification/server.hpp"

#include <memory>
#include <utility>

namespace replace::certification {

namespace {
/// Backlog used by the original `Program.Main`.
constexpr int kListenBacklog = 5;
}  // namespace

CertificationServer::CertificationServer(replace::common::CertificationManager& manager)
    : manager_(&manager) {}

CertificationServer::~CertificationServer() { stop(); }

void CertificationServer::start() {
  start(manager_->certification_machine().private_ip, manager_->certification_body().bind_port);
}

void CertificationServer::start(std::string_view host, std::uint16_t port) {
  // Non-owning alias: the graph outlives every connection, and the accept user
  // slot must not extend its lifetime.
  auto user = std::shared_ptr<replace::common::CertificationManager>(manager_,
                                                                    [](auto*) {});
  network_.accept(host, port, kListenBacklog, interface_, std::move(user));
}

void CertificationServer::tick() { network_.tick(); }

void CertificationServer::stop() { network_.stop(); }

}  // namespace replace::certification
