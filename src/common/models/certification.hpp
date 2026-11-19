#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace replace::common::models {

/// Port of `Replace.Common.Certification.ServerBodyState` (`int` on the wire).
enum class ServerBodyState : std::uint32_t {
  none = 0,
  wait = 1,
  busy = 2,
  cert = 3,
  gray = 4,
  blue = 5,
  red = 6,
  exit = 7,
  hide = 8,
};

/// Port of `Replace.Common.Certification.ServerCordBindType` (`byte` on the wire).
enum class ServerCordBindType : std::uint8_t {
  public_bind = 0,
  private_bind = 1,
};

/// Port of `Replace.Common.Certification.ServerCordState` (`int` on the wire).
enum class ServerCordState : std::uint32_t {
  blind = 0,
  established = 2,
};

/// Port of the `[Flags]` enum `ServerUpdateType`.
enum class ServerUpdateType : std::uint32_t {
  body = 1,
  cord = 2,
};

/// Copies at most `capacity - 1` bytes of `value`, then zero-fills the rest.
/// Reproduces the .NET `ByValTStr` truncation used by every fixed string field.
void write_fixed_string(std::uint8_t* destination, std::size_t capacity,
                        std::string_view value) noexcept;

/// Port of `Replace.Common.Certification.Module`. Wire size 65.
struct Module final {
  static constexpr std::size_t wire_size = 65;

  std::uint8_t id = 0;
  std::string name;

  [[nodiscard]] std::vector<std::uint8_t> to_bytes() const;
};

/// Port of `Replace.Common.Certification.Content`. Wire size 65.
struct Content final {
  static constexpr std::size_t wire_size = 65;

  std::uint8_t id = 0;
  std::string name;

  [[nodiscard]] std::vector<std::uint8_t> to_bytes() const;
};

/// Port of `Replace.Common.Certification.Division`. Wire size 291.
struct Division final {
  static constexpr std::size_t wire_size = 291;

  std::uint8_t id = 0;
  std::string name;
  std::string db_config;
  std::uint16_t global_manager_id = 0;

  [[nodiscard]] std::vector<std::uint8_t> to_bytes() const;
};

/// Port of `Replace.Common.Certification.Farm`. Wire size 290.
struct Farm final {
  static constexpr std::size_t wire_size = 290;

  std::uint8_t id = 0;
  std::uint8_t division_id = 0;
  std::string name;
  std::string db_config;

  [[nodiscard]] std::vector<std::uint8_t> to_bytes() const;
};

/// Port of `Replace.Common.Certification.FarmContent`. Wire size 6.
struct FarmContent final {
  static constexpr std::size_t wire_size = 6;

  std::uint8_t farm_id = 0;
  std::uint8_t content_id = 0;
  std::array<std::uint8_t, 4> unknown{};

  [[nodiscard]] std::vector<std::uint8_t> to_bytes() const;
};

/// Port of `Replace.Common.Certification.Shard`. Wire size 559.
struct Shard final {
  static constexpr std::size_t wire_size = 559;

  std::uint16_t id = 0;
  std::uint8_t farm_id = 0;
  std::uint8_t content_id = 0;
  std::string name;
  std::string db_config;
  std::string log_db_config;
  std::uint16_t max_user = 0;
  std::uint16_t shard_manager_id = 0;
  std::array<std::uint8_t, 7> unknown{};

  [[nodiscard]] std::vector<std::uint8_t> to_bytes() const;
};

/// Port of `Replace.Common.Certification.ServerMachine`. Wire size 71.
struct ServerMachine final {
  static constexpr std::size_t wire_size = 71;

  std::uint32_t id = 0;
  std::uint8_t division_id = 0;
  std::string name;
  std::string public_ip;
  std::string private_ip;
  std::uint16_t machine_manager_id = 0;

  /// Port of `GetIP`: the public address for a public cord, else the private one.
  [[nodiscard]] const std::string& ip(ServerCordBindType bind_type) const noexcept;

  [[nodiscard]] std::vector<std::uint8_t> to_bytes() const;
};

/// Port of `Replace.Common.Certification.ServerBody`. Wire size 40.
struct ServerBody final {
  static constexpr std::size_t wire_size = 40;

  std::uint16_t id = 0;
  std::uint8_t division_id = 0;
  std::uint8_t farm_id = 0;
  std::uint16_t shard_id = 0;
  std::uint32_t machine_id = 0;
  std::uint8_t module_id = 0;
  std::uint8_t module_type = 0;
  std::uint16_t certifier_id = 0;
  std::uint16_t bind_port = 0;
  ServerBodyState state = ServerBodyState::none;
  std::array<std::uint8_t, 20> unknown{};

  /// `ServerBody.Service`: whether this body is in service. Not part of the wire
  /// struct, so it does not change `to_bytes`. The loader only loads rows the
  /// database marks as serving, so a spare slot the schema preallocates is never
  /// in the graph, in the acknowledge, or on the map (PRD D-45).
  bool service = true;

  [[nodiscard]] std::vector<std::uint8_t> to_bytes() const;
};

/// Port of `Replace.Common.Certification.ServerCord`. Wire size 17.
struct ServerCord final {
  static constexpr std::size_t wire_size = 17;

  std::uint32_t id = 0;
  std::uint16_t child_id = 0;
  std::uint16_t parent_id = 0;
  ServerCordBindType bind_type = ServerCordBindType::public_bind;
  ServerCordState state = ServerCordState::blind;
  std::uint32_t unknown_uint1 = 0;

  [[nodiscard]] std::vector<std::uint8_t> to_bytes() const;
};

}  // namespace replace::common::models
