#include "certification/server_interface.hpp"
#include "common/certification_manager.hpp"
#include "common/models/certification.hpp"
#include "common/net/async_context.hpp"
#include "common/net/packet.hpp"
#include "common/net/security_manager.hpp"
#include "fake_certification.hpp"
#include "test_framework.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using replace::certification::ServerData;
using replace::certification::ServerInterface;
using replace::common::AsyncContext;
using replace::common::CertificationData;
using replace::common::CertificationError;
using replace::common::CertificationManager;
using replace::common::IShardStore;
using replace::common::Packet;
using replace::common::SecurityFlags;
using replace::common::SecurityManager;
using replace::testing::make_certification_graph;

namespace models = replace::common::models;

class FakeShardStore final : public IShardStore {
 public:
  [[nodiscard]] bool update_name(std::uint16_t shard_id, std::string_view name) override {
    last_name_id = shard_id;
    last_name.assign(name);
    return name_ok;
  }

  [[nodiscard]] bool update_max_user(std::uint16_t shard_id, std::int16_t max_user) override {
    last_max_user_id = shard_id;
    last_max_user = max_user;
    return max_user_ok;
  }

  bool name_ok = true;
  bool max_user_ok = true;
  std::uint16_t last_name_id = 0;
  std::uint16_t last_max_user_id = 0;
  std::int16_t last_max_user = 0;
  std::string last_name;
};

/// Drives the handlers without a socket: requests are framed by a peer
/// `SecurityManager` with no encryption, replies are decoded the same way.
class Harness final {
 public:
  explicit Harness(CertificationData rows,
                   std::shared_ptr<IShardStore> store = std::make_shared<FakeShardStore>())
      : manager_(std::make_unique<CertificationManager>(std::move(rows), std::move(store))) {
    data_.certification_manager = manager_.get();
    // `ServerData` queued its 0x5000 greeting; the tests start after acceptance.
    static_cast<void>(data_.security.transfer_outgoing());
    data_.security.set_test_state(SecurityFlags{}, 0, 0, 0, false, true);
    peer_.set_test_state(SecurityFlags{}, 0, 0, 0, false, true);
  }

  [[nodiscard]] CertificationManager& manager() noexcept { return *manager_; }
  [[nodiscard]] ServerData& data() noexcept { return data_; }

  /// Sends `request` and returns every packet the server replied with.
  [[nodiscard]] std::vector<Packet> transact(const Packet& request) {
    const std::span<const std::uint8_t> payload = request.bytes();
    const std::vector<std::uint8_t> frame =
        peer_.format_packet(request.opcode(), payload, false);

    data_.security.recv(frame, 0, frame.size());
    for (Packet& packet : data_.security.transfer_incoming()) {
      static_cast<void>(interface_.dispatch(std::move(packet), data_));
    }

    for (const SecurityManager::Outgoing& outgoing : data_.security.transfer_outgoing()) {
      const std::span<const std::uint8_t> window = outgoing.buffer.window();
      peer_.recv(window, 0, window.size());
    }
    return peer_.transfer_incoming();
  }

 private:
  std::unique_ptr<CertificationManager> manager_;
  ServerData data_;
  SecurityManager peer_;
  ServerInterface interface_;
};

[[nodiscard]] std::vector<std::uint8_t> bytes_of(const Packet& packet) {
  const std::span<const std::uint8_t> view = packet.bytes();
  return std::vector<std::uint8_t>(view.begin(), view.end());
}

}  // namespace

TEST_CASE("0x2001 replies with the certification module name and the same flag") {
  Harness harness(make_certification_graph());
  Packet request(0x2001);
  request.write_ascii("GlobalManager");
  request.write_byte(1);

  const std::vector<Packet> replies = harness.transact(request);

  CHECK_EQ(std::size_t{1}, replies.size());
  CHECK_EQ(std::uint16_t{0x2001}, replies[0].opcode());
  Packet expected(0x2001);
  expected.write_ascii("Certification");
  expected.write_byte(1);
  CHECK_EQ(bytes_of(expected), bytes_of(replies[0]));
}

TEST_CASE("0x2001 rejects every module other than GlobalManager") {
  Harness harness(make_certification_graph());
  Packet request(0x2001);
  request.write_ascii("MachineManager");
  request.write_byte(1);

  CHECK_THROWS_AS(harness.transact(request), CertificationError);
}

TEST_CASE("0x6003 certifies a matching module, IP and bind type") {
  Harness harness(make_certification_graph());
  Packet request(0x6003);
  request.write_ascii("GlobalManager");
  request.write_ascii("203.0.113.10");

  const std::vector<Packet> replies = harness.transact(request);

  CHECK_EQ(std::size_t{1}, replies.size());
  CHECK_EQ(std::uint16_t{0xA003}, replies[0].opcode());
  CHECK(replies[0].massive());

  Packet expected(0xA003, false, true);
  expected.write_byte(1);
  harness.manager().write_acknowledge(expected);
  CHECK_EQ(bytes_of(expected), bytes_of(replies[0]));
}

TEST_CASE("0x6003 uses the private address for a private cord") {
  Harness harness(make_certification_graph());
  Packet request(0x6003);
  request.write_ascii("MachineManager");
  request.write_ascii("10.0.0.10");

  const std::vector<Packet> replies = harness.transact(request);
  CHECK_EQ(std::size_t{1}, replies.size());
  CHECK_EQ(std::uint16_t{0xA003}, replies[0].opcode());
  const std::vector<std::uint8_t> payload = bytes_of(replies[0]);
  CHECK_EQ(std::uint8_t{1}, payload.empty() ? 0 : payload[0]);
}

TEST_CASE("0x6003 rejects a wrong IP, wrong bind type and wrong certifier") {
  const auto rejection = [](CertificationData rows, std::string_view module,
                            std::string_view ip) {
    Harness harness(std::move(rows));
    Packet request(0x6003);
    request.write_ascii(module);
    request.write_ascii(ip);
    const std::vector<Packet> replies = harness.transact(request);
    if (replies.size() != 1 || replies[0].opcode() != 0xA003) {
      return -1;
    }
    Packet expected(0xA003, false, true);
    expected.write_byte(2);
    return bytes_of(expected) == bytes_of(replies[0]) ? 1 : 0;
  };

  // Wrong address for the public cord.
  CHECK_EQ(1, rejection(make_certification_graph(), "GlobalManager", "203.0.113.99"));
  // Public address against a private cord.
  CHECK_EQ(1, rejection(make_certification_graph(), "MachineManager", "203.0.113.10"));
  // Body certified by someone else.
  CHECK_EQ(1, rejection(make_certification_graph(0x99), "GlobalManager", "203.0.113.10"));
}

TEST_CASE("0x6003 throws for a module that is not in the graph") {
  Harness harness(make_certification_graph());
  Packet request(0x6003);
  request.write_ascii("ContentManager");
  request.write_ascii("203.0.113.10");
  CHECK_THROWS_AS(harness.transact(request), CertificationError);
}

TEST_CASE("0x6005 echoes body and cord entries with the current states") {
  Harness harness(make_certification_graph());
  harness.manager().body_by_id(0x10).state = models::ServerBodyState::busy;

  Packet request(0x6005);
  request.write_byte(3);  // Body | Cord
  request.write_byte(0);
  request.write_byte(4);  // entry flag (anything but 2)
  request.write_ushort(0x10);
  request.write_byte(2);
  request.write_byte(0);
  request.write_byte(5);
  request.write_uint(0x101);
  request.write_byte(2);

  const std::vector<Packet> replies = harness.transact(request);
  CHECK_EQ(std::size_t{2}, replies.size());

  Packet body_reply(0x2005, false, true);
  body_reply.write_byte(1);
  body_reply.write_byte(0);
  body_reply.write_byte(4);
  body_reply.write_ushort(0x10);
  body_reply.write_uint(static_cast<std::uint32_t>(models::ServerBodyState::busy));
  body_reply.write_byte(2);

  Packet cord_reply(0x2005, false, true);
  cord_reply.write_byte(2);
  cord_reply.write_byte(0);
  cord_reply.write_byte(5);
  cord_reply.write_uint(0x101);
  cord_reply.write_uint(static_cast<std::uint32_t>(models::ServerCordState::blind));
  cord_reply.write_byte(2);

  CHECK_EQ(bytes_of(body_reply), bytes_of(replies[0]));
  CHECK_EQ(bytes_of(cord_reply), bytes_of(replies[1]));
}

TEST_CASE("0x2005 stores the body state and only logs the cord state") {
  Harness harness(make_certification_graph());

  Packet body_update(0x2005);
  body_update.write_byte(1);
  body_update.write_byte(0);
  body_update.write_byte(0);
  body_update.write_ushort(0x10);
  body_update.write_uint(static_cast<std::uint32_t>(models::ServerBodyState::red));
  body_update.write_byte(2);
  CHECK_EQ(std::size_t{0}, harness.transact(body_update).size());
  CHECK(harness.manager().body_by_id(0x10).state == models::ServerBodyState::red);

  Packet cord_update(0x2005);
  cord_update.write_byte(2);
  cord_update.write_byte(0);
  cord_update.write_byte(0);
  cord_update.write_uint(0x100);
  cord_update.write_uint(static_cast<std::uint32_t>(models::ServerCordState::established));
  cord_update.write_byte(2);
  CHECK_EQ(std::size_t{0}, harness.transact(cord_update).size());
  CHECK(harness.manager().cord_by_id(0x100).state == models::ServerCordState::blind);
}

TEST_CASE("0x6008 reports a destination mismatch with result 2") {
  Harness harness(make_certification_graph());
  Packet request(0x6008);
  request.write_uint(0x11223344);
  request.write_ushort(0x9999);
  request.write_ushort(0x6310);

  const std::vector<Packet> replies = harness.transact(request);
  CHECK_EQ(std::size_t{1}, replies.size());

  Packet expected(0xA008);
  expected.write_byte(2);
  expected.write_uint(0x11223344);
  expected.write_ushort(0);
  CHECK_EQ(bytes_of(expected), bytes_of(replies[0]));
}

TEST_CASE("0x6310 updates a shard name and echoes the request") {
  Harness harness(make_certification_graph());
  Packet request(0x6008);
  request.write_uint(0x01020304);
  request.write_ushort(0x20);
  request.write_ushort(0x6310);
  request.write_short(1);
  request.write_byte(0);
  request.write_ascii("ShardB");

  const std::vector<Packet> replies = harness.transact(request);
  CHECK_EQ(std::size_t{1}, replies.size());

  Packet expected(0xA008);
  expected.write_byte(1);
  expected.write_uint(0x01020304);
  expected.write_ushort(0xA310);
  expected.write_byte(1);
  expected.write_short(1);
  expected.write_byte(0);
  expected.write_ascii("ShardB");
  CHECK_EQ(bytes_of(expected), bytes_of(replies[0]));
  CHECK_EQ(std::string("ShardB"), harness.manager().find_shard(1)->name);
}

TEST_CASE("0x6310 rejects an over-long shard name and a non-positive max user") {
  Harness harness(make_certification_graph());

  Packet name_request(0x6008);
  name_request.write_uint(1);
  name_request.write_ushort(0x20);
  name_request.write_ushort(0x6310);
  name_request.write_short(1);
  name_request.write_byte(0);
  const std::string over_long(34, 'x');
  name_request.write_ascii(over_long);

  std::vector<Packet> replies = harness.transact(name_request);
  CHECK_EQ(std::size_t{1}, replies.size());
  Packet expected(0xA008);
  expected.write_byte(1);
  expected.write_uint(1);
  expected.write_ushort(0xA310);
  expected.write_byte(2);
  expected.write_short(1);
  expected.write_byte(0);
  expected.write_ascii(over_long);
  CHECK_EQ(bytes_of(expected), bytes_of(replies[0]));
  CHECK_EQ(std::string("ShardA"), harness.manager().find_shard(1)->name);

  Packet max_user_request(0x6008);
  max_user_request.write_uint(2);
  max_user_request.write_ushort(0x20);
  max_user_request.write_ushort(0x6310);
  max_user_request.write_short(1);
  max_user_request.write_byte(1);
  max_user_request.write_short(0);

  replies = harness.transact(max_user_request);
  CHECK_EQ(std::size_t{1}, replies.size());
  Packet expected_max(0xA008);
  expected_max.write_byte(1);
  expected_max.write_uint(2);
  expected_max.write_ushort(0xA310);
  expected_max.write_byte(2);
  expected_max.write_short(1);
  expected_max.write_byte(1);
  expected_max.write_short(0);
  CHECK_EQ(bytes_of(expected_max), bytes_of(replies[0]));
  CHECK_EQ(std::uint16_t{15000}, harness.manager().find_shard(1)->max_user);
}

TEST_CASE("0x6310 updates max user and echoes it") {
  Harness harness(make_certification_graph());
  Packet request(0x6008);
  request.write_uint(9);
  request.write_ushort(0x20);
  request.write_ushort(0x6310);
  request.write_short(1);
  request.write_byte(1);
  request.write_short(1000);

  const std::vector<Packet> replies = harness.transact(request);
  CHECK_EQ(std::size_t{1}, replies.size());

  Packet expected(0xA008);
  expected.write_byte(1);
  expected.write_uint(9);
  expected.write_ushort(0xA310);
  expected.write_byte(1);
  expected.write_short(1);
  expected.write_byte(1);
  expected.write_short(1000);
  CHECK_EQ(bytes_of(expected), bytes_of(replies[0]));
  CHECK_EQ(std::uint16_t{1000}, harness.manager().find_shard(1)->max_user);
}

TEST_CASE("0x631C produces no reply at all") {
  Harness harness(make_certification_graph());
  Packet request(0x6008);
  request.write_uint(1);
  request.write_ushort(0x20);
  request.write_ushort(0x631C);

  CHECK_EQ(std::size_t{0}, harness.transact(request).size());
}

TEST_CASE("An unknown embedded opcode still sends the outer acknowledge") {
  Harness harness(make_certification_graph());
  Packet request(0x6008);
  request.write_uint(7);
  request.write_ushort(0x20);
  request.write_ushort(0x9999);

  const std::vector<Packet> replies = harness.transact(request);
  CHECK_EQ(std::size_t{1}, replies.size());

  Packet expected(0xA008);
  expected.write_byte(1);
  expected.write_uint(7);
  CHECK_EQ(bytes_of(expected), bytes_of(replies[0]));
}

TEST_CASE("An unknown top-level opcode logs and sends nothing") {
  Harness harness(make_certification_graph());
  Packet request(0x4ABC);
  request.write_uint(0xDEADBEEF);

  CHECK_EQ(std::size_t{0}, harness.transact(request).size());
}

TEST_CASE("A business packet before the handshake closes the connection") {
  AsyncContext context;
  context.set_user(std::make_shared<ServerData>());

  SecurityManager scratch;
  scratch.set_test_state(SecurityFlags{}, 0, 0, 0, false, true);
  Packet business(0x2001);
  business.write_ascii("GlobalManager");
  business.write_byte(1);
  const std::span<const std::uint8_t> payload = business.bytes();
  const std::vector<std::uint8_t> frame = scratch.format_packet(0x2001, payload, false);

  ServerInterface interface;
  CHECK(!interface.on_receive(context, frame));
}
