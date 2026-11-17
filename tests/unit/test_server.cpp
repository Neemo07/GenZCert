#include "certification/server.hpp"
#include "common/certification_manager.hpp"
#include "common/net/packet.hpp"
#include "fake_certification.hpp"
#include "test_framework.hpp"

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
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using replace::certification::CertificationServer;
using replace::common::AsyncServer;
using replace::common::CertificationManager;
using replace::common::Packet;
using replace::testing::make_certification_graph;

constexpr auto kWait = std::chrono::seconds(10);

/// Ticks the server exactly like `Program.Main`: tick, then sleep 1 ms.
class Pump final {
 public:
  explicit Pump(CertificationServer& server) : server_(server), thread_([this] { loop(); }) {}

  Pump(const Pump&) = delete;
  Pump& operator=(const Pump&) = delete;

  ~Pump() { stop(); }

  void stop() {
    running_.store(false, std::memory_order_release);
    if (thread_.joinable()) {
      thread_.join();
    }
  }

 private:
  void loop() {
    while (running_.load(std::memory_order_acquire)) {
      server_.tick();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  CertificationServer& server_;
  std::atomic<bool> running_{true};
  std::thread thread_;
};

/// The plain frame the certification server expects for acceptance. Six bytes:
/// size 0, opcode 0x9000, the two always-present count/check bytes.
constexpr std::uint8_t kAcceptedFrame[] = {0x00, 0x00, 0x00, 0x90, 0x00, 0x00};

struct Frame final {
  std::uint16_t opcode = 0;
  std::vector<std::uint8_t> payload;
};

class Client final {
 public:
  explicit Client(std::uint16_t port) {
    socket_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_ == INVALID_SOCKET) {
      throw std::runtime_error("client socket() failed");
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    if (::connect(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
      ::closesocket(socket_);
      socket_ = INVALID_SOCKET;
      throw std::runtime_error("client connect() failed");
    }
  }

  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  ~Client() { close(); }

  void close() {
    if (socket_ != INVALID_SOCKET) {
      ::shutdown(socket_, SD_BOTH);
      ::closesocket(socket_);
      socket_ = INVALID_SOCKET;
    }
  }

  [[nodiscard]] bool send_all(std::span<const std::uint8_t> data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
      const int sent = ::send(socket_, reinterpret_cast<const char*>(data.data() + offset),
                              static_cast<int>(data.size() - offset), 0);
      if (sent <= 0) {
        return false;
      }
      offset += static_cast<std::size_t>(sent);
    }
    return true;
  }

  [[nodiscard]] bool send_frame(const Packet& packet) {
    const std::span<const std::uint8_t> payload = packet.bytes();
    std::vector<std::uint8_t> raw(6 + payload.size(), 0);
    raw[0] = static_cast<std::uint8_t>(payload.size() & 0xFF);
    raw[1] = static_cast<std::uint8_t>((payload.size() >> 8) & 0x7F);
    raw[2] = static_cast<std::uint8_t>(packet.opcode() & 0xFF);
    raw[3] = static_cast<std::uint8_t>(packet.opcode() >> 8);
    std::copy(payload.begin(), payload.end(), raw.begin() + 6);
    return send_all(raw);
  }

  /// Reads until `count` complete frames arrived or the timeout expired.
  [[nodiscard]] std::vector<Frame> read_frames(std::size_t count,
                                               std::chrono::milliseconds timeout = kWait) {
    std::vector<Frame> frames;
    const auto deadline = std::chrono::steady_clock::now() + timeout;

    while (frames.size() < count && std::chrono::steady_clock::now() < deadline) {
      while (buffer_.size() >= 6 && frames.size() < count) {
        const std::size_t length = static_cast<std::size_t>(buffer_[0]) |
                                   (static_cast<std::size_t>(buffer_[1] & 0x7F) << 8);
        if (buffer_.size() < length + 6) {
          break;
        }
        Frame frame;
        frame.opcode = static_cast<std::uint16_t>(static_cast<std::uint8_t>(buffer_[2]) |
                                                  (static_cast<std::uint8_t>(buffer_[3]) << 8));
        frame.payload.assign(buffer_.begin() + 6, buffer_.begin() + 6 +
                                                       static_cast<std::ptrdiff_t>(length));
        frames.push_back(std::move(frame));
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(length + 6));
      }

      if (frames.size() >= count) {
        break;
      }

      fd_set readable;
      FD_ZERO(&readable);
      FD_SET(socket_, &readable);
      timeval wait{};
      wait.tv_sec = 0;
      wait.tv_usec = 20 * 1000;
      if (::select(0, &readable, nullptr, nullptr, &wait) <= 0) {
        continue;
      }

      char chunk[4096];
      const int received = ::recv(socket_, chunk, static_cast<int>(sizeof(chunk)), 0);
      if (received <= 0) {
        break;
      }
      buffer_.append(chunk, static_cast<std::size_t>(received));
    }

    return frames;
  }

 private:
  SOCKET socket_ = INVALID_SOCKET;
  std::string buffer_;
};

}  // namespace

TEST_CASE("Bind conflict fails loudly") {
  CertificationManager manager(make_certification_graph());
  CertificationServer first(manager);
  first.start("127.0.0.1", 0);
  const std::uint16_t port = first.bound_port();
  CHECK(port != 0);

  CertificationManager other(make_certification_graph());
  CertificationServer second(other);
  CHECK_THROWS_AS(second.start("127.0.0.1", port), AsyncServer::ListenError);

  first.stop();
}

TEST_CASE("A non-IPv4 host is a configuration error, not a DNS lookup") {
  CertificationManager manager(make_certification_graph());
  CertificationServer server(manager);
  CHECK_THROWS_AS(server.start("localhost", 0), AsyncServer::ListenError);
}

TEST_CASE("End-to-end loopback: handshake then 0x2001 and 0x6003") {
  CertificationManager manager(make_certification_graph());
  CertificationServer server(manager);
  server.start("127.0.0.1", 0);

  Pump pump(server);
  Client client(server.bound_port());

  // The connection's ServerData queues 0x5000 with flag 1, the server role.
  const std::vector<Frame> greeting = client.read_frames(1);
  CHECK_EQ(std::size_t{1}, greeting.size());
  if (!greeting.empty()) {
    CHECK_EQ(std::uint16_t{0x5000}, greeting[0].opcode);
    CHECK_EQ(std::size_t{1}, greeting[0].payload.size());
    CHECK_EQ(std::uint8_t{1}, greeting[0].payload[0]);
  }

  CHECK(client.send_all(std::span<const std::uint8_t>(kAcceptedFrame)));

  Packet identification(0x2001);
  identification.write_ascii("GlobalManager");
  identification.write_byte(1);
  CHECK(client.send_frame(identification));

  const std::vector<Frame> identification_reply = client.read_frames(1);
  CHECK_EQ(std::size_t{1}, identification_reply.size());
  if (!identification_reply.empty()) {
    CHECK_EQ(std::uint16_t{0x2001}, identification_reply[0].opcode);
    Packet expected(0x2001);
    expected.write_ascii("Certification");
    expected.write_byte(1);
    CHECK_EQ(std::vector<std::uint8_t>(expected.bytes().begin(), expected.bytes().end()),
             identification_reply[0].payload);
  }

  Packet certification(0x6003);
  certification.write_ascii("GlobalManager");
  certification.write_ascii("203.0.113.10");
  CHECK(client.send_frame(certification));

  const std::vector<Frame> certification_reply = client.read_frames(1);
  CHECK_EQ(std::size_t{1}, certification_reply.size());
  if (!certification_reply.empty()) {
    // A massive reply travels as a 0x600D header frame naming 0xA003 and its part
    // count, followed by the parts. The handler test pins the exact bytes.
    CHECK_EQ(std::uint16_t{0x600D}, certification_reply[0].opcode);
    const std::vector<std::uint8_t>& header = certification_reply[0].payload;
    CHECK_EQ(std::size_t{5}, header.size());
    if (header.size() == 5) {
      CHECK_EQ(std::uint8_t{1}, header[0]);
      const auto target = static_cast<std::uint16_t>(header[3] | (header[4] << 8));
      CHECK_EQ(std::uint16_t{0xA003}, target);
      CHECK(static_cast<std::uint16_t>(header[1] | (header[2] << 8)) >= 1);
    }
  }

  client.close();
  pump.stop();
  server.stop();
}
