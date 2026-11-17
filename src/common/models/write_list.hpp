#pragma once

#include "common/net/packet.hpp"

#include <cstddef>
#include <vector>

namespace replace::common::models {

/// Port of `CertificationManager.WriteList`: `0x00`, then `0x01` + record per
/// entry, then `0x02`. The framing bytes are protocol, not decoration.
template <typename Record>
void write_list(Packet& packet, const std::vector<Record>& records) {
  packet.write_byte(0);
  for (const Record& record : records) {
    packet.write_byte(1);
    const std::vector<std::uint8_t> bytes = record.to_bytes();
    packet.write_bytes(bytes);
  }
  packet.write_byte(2);
}

}  // namespace replace::common::models
