#include "fuzz_common.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace fuzz {

CrashSlot::~CrashSlot() {
  if (view_ != nullptr) {
    UnmapViewOfFile(view_);
  }
  if (mapping_ != nullptr) {
    CloseHandle(static_cast<HANDLE>(mapping_));
  }
  if (file_ != nullptr) {
    CloseHandle(static_cast<HANDLE>(file_));
  }
}

bool CrashSlot::open(const std::filesystem::path& path) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return false;
  }
  LARGE_INTEGER size{};
  size.QuadPart = static_cast<LONGLONG>(8 + kCapacity);
  if (SetFilePointerEx(file, size, nullptr, FILE_BEGIN) == FALSE || SetEndOfFile(file) == FALSE) {
    CloseHandle(file);
    return false;
  }
  HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, 0, nullptr);
  if (mapping == nullptr) {
    CloseHandle(file);
    return false;
  }
  auto* view = static_cast<std::uint8_t*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0));
  if (view == nullptr) {
    CloseHandle(mapping);
    CloseHandle(file);
    return false;
  }
  file_ = file;
  mapping_ = mapping;
  view_ = view;
  return true;
}

void CrashSlot::write(std::span<const std::uint8_t> input) noexcept {
  if (view_ == nullptr) {
    return;
  }
  const std::uint64_t length =
      std::min<std::uint64_t>(input.size(), static_cast<std::uint64_t>(kCapacity));
  std::memcpy(view_, &length, sizeof(length));
  if (length != 0) {
    std::memcpy(view_ + sizeof(length), input.data(), static_cast<std::size_t>(length));
  }
}

}  // namespace fuzz
