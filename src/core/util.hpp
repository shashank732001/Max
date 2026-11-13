// maxcore: small shared utilities (UTF-8 <-> UTF-16, secure zeroing, wiping vector, clocks).
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace max {

using Bytes = std::vector<uint8_t>;

/// Overwrite memory in a way the optimizer cannot remove (SecureZeroMemory).
void secure_zero(void* p, size_t n) noexcept;

/// Allocator that wipes memory before returning it to the heap (for key material).
template <class T>
struct ZeroAllocator {
  using value_type = T;
  ZeroAllocator() = default;
  template <class U>
  ZeroAllocator(const ZeroAllocator<U>&) noexcept {}
  T* allocate(size_t n) { return std::allocator<T>{}.allocate(n); }
  void deallocate(T* p, size_t n) noexcept {
    secure_zero(p, n * sizeof(T));
    std::allocator<T>{}.deallocate(p, n);
  }
  template <class U>
  bool operator==(const ZeroAllocator<U>&) const noexcept { return true; }
};
using SecureBytes = std::vector<uint8_t, ZeroAllocator<uint8_t>>;

std::wstring widen(std::string_view utf8);
std::string narrow(std::wstring_view wide);

/// Seconds since the Unix epoch (like Python's time.time()).
double unix_time();
/// Monotonic seconds.
double monotonic_seconds();

/// Process memory: working set and private bytes, in MiB.
struct MemoryInfo {
  double working_set_mb = 0;
  double peak_working_set_mb = 0;
  double private_mb = 0;
};
MemoryInfo process_memory();

std::string hex(const uint8_t* p, size_t n);
Bytes from_hex(std::string_view s);
std::string base64_encode(const uint8_t* p, size_t n);
Bytes base64_decode(std::string_view s);

}  // namespace max
