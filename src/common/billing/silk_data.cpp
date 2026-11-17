#include "common/billing/silk_data.hpp"

#include "common/billing/md5.hpp"

#include <string>

namespace replace::common::billing {

std::string silk_checksum(std::int32_t jid, const SilkData& data) {
  std::string plain = std::to_string(jid);
  plain.push_back('.');
  plain += std::to_string(data.silk_own);
  plain.push_back('.');
  plain += std::to_string(data.silk_gift);
  plain.push_back('.');
  plain += std::to_string(data.mileage);
  plain.push_back('.');
  plain += kSilkChecksumKey;
  return md5_hex_lower(plain);
}

}  // namespace replace::common::billing
