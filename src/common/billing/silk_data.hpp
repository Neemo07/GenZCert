#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace replace::common::billing {

/// Port of `Replace.Common.Billing.Model.SilkData`.
struct SilkData final {
  std::int32_t silk_own = 0;
  std::int32_t silk_gift = 0;
  std::int32_t mileage = 0;
};

/// The account-database lookup behind `BillingManager.GetSilkData`. Split out so
/// the HTTP handlers can be tested without SQL Server.
class ISilkDataProvider {
 public:
  ISilkDataProvider() = default;
  ISilkDataProvider(const ISilkDataProvider&) = delete;
  ISilkDataProvider& operator=(const ISilkDataProvider&) = delete;
  virtual ~ISilkDataProvider() = default;

  /// Throws when the account database reports a failure for `jid`.
  [[nodiscard]] virtual SilkData get_silk_data(std::int32_t jid) = 0;
};

/// The original shared secret, unchanged; clients verify the checksum with it.
inline constexpr std::string_view kSilkChecksumKey = "SROG8Z_CDE1210598DK_AKD3HW1K04DL2-";

/// Lowercase MD5 of the ASCII string
/// `<jid>.<silkOwn>.<silkGift>.<mileage>.<kSilkChecksumKey>`.
[[nodiscard]] std::string silk_checksum(std::int32_t jid, const SilkData& data);

}  // namespace replace::common::billing
