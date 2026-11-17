#include "common/net/async_context.hpp"

namespace replace::common {

std::string Guid::to_string() const {
  // `Guid(byte[])` then `Guid.ToString()`: the array bytes appear in ascending
  // order, grouped 4-2-2-2-6.
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string text;
  text.reserve(36);
  for (std::size_t index = 0; index < bytes.size(); ++index) {
    if (index == 4 || index == 6 || index == 8 || index == 10) {
      text.push_back('-');
    }
    text.push_back(kDigits[bytes[index] >> 4]);
    text.push_back(kDigits[bytes[index] & 0x0F]);
  }
  return text;
}

AsyncContext::AsyncContext(RandomSource& random) {
  random.next_bytes(guid_.bytes);
}

AsyncContext::AsyncContext() : AsyncContext(shared_random_source()) {}

void AsyncContext::disconnect() {
  if (state_ != nullptr) {
    state_->disconnect();
  }
}

void AsyncContext::send(std::span<const std::uint8_t> buffer) {
  send(buffer, 0, buffer.size());
}

void AsyncContext::send(std::span<const std::uint8_t> buffer, std::size_t offset, std::size_t count) {
  if (state_ == nullptr || offset > buffer.size()) {
    return;
  }
  const std::size_t available = buffer.size() - offset;
  state_->write(buffer.subspan(offset, count < available ? count : available));
}

}  // namespace replace::common
