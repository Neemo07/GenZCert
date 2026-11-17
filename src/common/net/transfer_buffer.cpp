#include "common/net/transfer_buffer.hpp"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace replace::common {

TransferBuffer::TransferBuffer(std::size_t length) : buffer_(length) {}

TransferBuffer::TransferBuffer(std::size_t length, std::size_t offset, std::size_t size)
    : buffer_(length), offset_(offset), size_(size) {}

TransferBuffer::TransferBuffer(std::span<const std::uint8_t> buffer, std::size_t offset,
                               std::size_t size, bool assign)
    : offset_(offset), size_(size) {
  if (assign) {
    buffer_.assign(buffer.begin(), buffer.end());
  } else {
    buffer_.resize(buffer.size());
    std::copy(buffer.begin(), buffer.end(), buffer_.begin());
  }
}

void TransferBuffer::set_buffer(std::vector<std::uint8_t> buffer) noexcept {
  buffer_ = std::move(buffer);
}

std::span<const std::uint8_t> TransferBuffer::window() const noexcept {
  const std::size_t start = std::min(offset_, buffer_.size());
  const std::size_t count = std::min(size_, buffer_.size() - start);
  return std::span<const std::uint8_t>(buffer_).subspan(start, count);
}

std::span<std::uint8_t> TransferBuffer::window() noexcept {
  const std::size_t start = std::min(offset_, buffer_.size());
  const std::size_t count = std::min(size_, buffer_.size() - start);
  return std::span<std::uint8_t>(buffer_).subspan(start, count);
}

}  // namespace replace::common
