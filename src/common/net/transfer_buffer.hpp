#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace replace::common {

/// Port of `Replace.Common.Security.TransferBuffer`: an owned buffer plus the
/// offset/size window used by the socket layer.
///
/// The C# type is a reference type guarded by a private lock. The port makes it
/// a value type with one owner per connection (see PRD D-12 note on threading),
/// so no lock is carried.
class TransferBuffer final {
 public:
  TransferBuffer() = default;

  /// C# `TransferBuffer(int length)`: `length` bytes, offset 0, size 0.
  explicit TransferBuffer(std::size_t length);

  /// C# `TransferBuffer(int length, int offset, int size)`.
  TransferBuffer(std::size_t length, std::size_t offset, std::size_t size);

  /// C# `TransferBuffer(byte[] buffer, int offset, int size, bool assign)`.
  /// `assign == true` takes the caller's bytes as they are; `false` copies them
  /// into a buffer of the same length, like `Buffer.BlockCopy`.
  TransferBuffer(std::span<const std::uint8_t> buffer, std::size_t offset, std::size_t size,
                 bool assign);

  TransferBuffer(const TransferBuffer& other) = default;
  TransferBuffer& operator=(const TransferBuffer& other) = default;
  TransferBuffer(TransferBuffer&& other) noexcept = default;
  TransferBuffer& operator=(TransferBuffer&& other) noexcept = default;
  ~TransferBuffer() = default;

  [[nodiscard]] std::span<std::uint8_t> buffer() noexcept { return buffer_; }
  [[nodiscard]] std::span<const std::uint8_t> buffer() const noexcept { return buffer_; }

  [[nodiscard]] std::size_t offset() const noexcept { return offset_; }
  void set_offset(std::size_t offset) noexcept { offset_ = offset; }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  void set_size(std::size_t size) noexcept { size_ = size; }

  [[nodiscard]] std::size_t length() const noexcept { return buffer_.size(); }

  /// Replaces the buffer completely, matching the `Buffer` setter.
  void set_buffer(std::vector<std::uint8_t> buffer) noexcept;

  /// Bytes of the buffer that `size` covers, clamped to the buffer length.
  [[nodiscard]] std::span<const std::uint8_t> window() const noexcept;
  [[nodiscard]] std::span<std::uint8_t> window() noexcept;

 private:
  std::vector<std::uint8_t> buffer_;
  std::size_t offset_ = 0;
  std::size_t size_ = 0;
};

}  // namespace replace::common
