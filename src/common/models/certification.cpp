#include "common/models/certification.hpp"

#include "common/util/endian.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

namespace replace::common::models {
namespace {

/// Small append-only writer so every record reads as its wire layout.
class WireWriter final {
 public:
  explicit WireWriter(std::size_t size) { bytes_.reserve(size); }

  void u8(std::uint8_t value) { bytes_.push_back(value); }

  void u16(std::uint16_t value) {
    const std::size_t offset = bytes_.size();
    bytes_.resize(offset + 2);
    store_le16(bytes_.data() + offset, value);
  }

  void u32(std::uint32_t value) {
    const std::size_t offset = bytes_.size();
    bytes_.resize(offset + 4);
    store_le32(bytes_.data() + offset, value);
  }

  void fixed_string(std::string_view value, std::size_t capacity) {
    const std::size_t offset = bytes_.size();
    bytes_.resize(offset + capacity);
    write_fixed_string(bytes_.data() + offset, capacity, value);
  }

  void raw(const std::uint8_t* data, std::size_t count) {
    bytes_.insert(bytes_.end(), data, data + static_cast<std::ptrdiff_t>(count));
  }

  template <std::size_t N>
  void raw(const std::array<std::uint8_t, N>& value) {
    raw(value.data(), value.size());
  }

  [[nodiscard]] std::vector<std::uint8_t> take() && { return std::move(bytes_); }

 private:
  std::vector<std::uint8_t> bytes_;
};

}  // namespace

void write_fixed_string(std::uint8_t* destination, std::size_t capacity,
                        std::string_view value) noexcept {
  if (capacity == 0) {
    return;
  }
  const std::size_t limit = capacity - 1;
  const std::size_t count = std::min(value.size(), limit);
  for (std::size_t index = 0; index < count; ++index) {
    destination[index] = static_cast<std::uint8_t>(value[index]);
  }
  std::fill(destination + static_cast<std::ptrdiff_t>(count),
            destination + static_cast<std::ptrdiff_t>(capacity), std::uint8_t{0});
}

std::vector<std::uint8_t> Module::to_bytes() const {
  WireWriter writer(wire_size);
  writer.u8(id);
  writer.fixed_string(name, 64);
  return std::move(writer).take();
}

std::vector<std::uint8_t> Content::to_bytes() const {
  WireWriter writer(wire_size);
  writer.u8(id);
  writer.fixed_string(name, 64);
  return std::move(writer).take();
}

std::vector<std::uint8_t> Division::to_bytes() const {
  WireWriter writer(wire_size);
  writer.u8(id);
  writer.fixed_string(name, 32);
  writer.fixed_string(db_config, 256);
  writer.u16(global_manager_id);
  return std::move(writer).take();
}

std::vector<std::uint8_t> Farm::to_bytes() const {
  WireWriter writer(wire_size);
  writer.u8(id);
  writer.u8(division_id);
  writer.fixed_string(name, 32);
  writer.fixed_string(db_config, 256);
  return std::move(writer).take();
}

std::vector<std::uint8_t> FarmContent::to_bytes() const {
  WireWriter writer(wire_size);
  writer.u8(farm_id);
  writer.u8(content_id);
  writer.raw(unknown);
  return std::move(writer).take();
}

std::vector<std::uint8_t> Shard::to_bytes() const {
  WireWriter writer(wire_size);
  writer.u16(id);
  writer.u8(farm_id);
  writer.u8(content_id);
  writer.fixed_string(name, 32);
  writer.fixed_string(db_config, 256);
  writer.fixed_string(log_db_config, 256);
  writer.u16(max_user);
  writer.u16(shard_manager_id);
  writer.raw(unknown);
  return std::move(writer).take();
}

const std::string& ServerMachine::ip(ServerCordBindType bind_type) const noexcept {
  return bind_type == ServerCordBindType::public_bind ? public_ip : private_ip;
}

std::vector<std::uint8_t> ServerMachine::to_bytes() const {
  WireWriter writer(wire_size);
  writer.u32(id);
  writer.u8(division_id);
  writer.fixed_string(name, 32);
  writer.fixed_string(public_ip, 16);
  writer.fixed_string(private_ip, 16);
  writer.u16(machine_manager_id);
  return std::move(writer).take();
}

std::vector<std::uint8_t> ServerBody::to_bytes() const {
  WireWriter writer(wire_size);
  writer.u16(id);
  writer.u8(division_id);
  writer.u8(farm_id);
  writer.u16(shard_id);
  writer.u32(machine_id);
  writer.u8(module_id);
  writer.u8(module_type);
  writer.u16(certifier_id);
  writer.u16(bind_port);
  writer.u32(static_cast<std::uint32_t>(state));
  writer.raw(unknown);
  return std::move(writer).take();
}

std::vector<std::uint8_t> ServerCord::to_bytes() const {
  WireWriter writer(wire_size);
  writer.u32(id);
  writer.u16(child_id);
  writer.u16(parent_id);
  writer.u8(static_cast<std::uint8_t>(bind_type));
  writer.u32(static_cast<std::uint32_t>(state));
  writer.u32(unknown_uint1);
  return std::move(writer).take();
}

}  // namespace replace::common::models
