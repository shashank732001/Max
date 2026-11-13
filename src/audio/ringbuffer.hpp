// maxaudio: single-producer / single-consumer lock-free ring buffer (capacity rounded up to a power of two).
// The producer (WASAPI capture thread) never blocks: when the ring is full it stores what fits and the caller
// counts the rest as dropped.
#pragma once
#include <atomic>
#include <bit>
#include <cstddef>
#include <vector>

namespace max::audio {

#pragma warning(push)
#pragma warning(disable : 4324)  // padding from alignas is intentional (avoid false sharing)

template <class T>
class SpscRing {
 public:
  explicit SpscRing(size_t min_capacity)
      : cap_(std::bit_ceil(min_capacity < 2 ? size_t{2} : min_capacity)), mask_(cap_ - 1), buf_(cap_) {}

  size_t capacity() const { return cap_; }
  size_t size() const { return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire); }
  size_t free_space() const { return cap_ - size(); }

  /// Producer side.  Returns how many items were stored.
  size_t push(const T* data, size_t n) {
    const size_t head = head_.load(std::memory_order_relaxed);
    const size_t tail = tail_.load(std::memory_order_acquire);
    const size_t room = cap_ - (head - tail);
    if (n > room) n = room;
    for (size_t i = 0; i < n; ++i) buf_[(head + i) & mask_] = data[i];
    head_.store(head + n, std::memory_order_release);
    return n;
  }

  /// Consumer side.  Returns how many items were read (at most n).
  size_t pop(T* out, size_t n) {
    const size_t tail = tail_.load(std::memory_order_relaxed);
    const size_t head = head_.load(std::memory_order_acquire);
    size_t avail = head - tail;
    if (n > avail) n = avail;
    for (size_t i = 0; i < n; ++i) out[i] = buf_[(tail + i) & mask_];
    tail_.store(tail + n, std::memory_order_release);
    return n;
  }

  /// Consumer side: discard everything currently stored.
  void clear() { tail_.store(head_.load(std::memory_order_acquire), std::memory_order_release); }

 private:
  const size_t cap_;
  const size_t mask_;
  std::vector<T> buf_;
  alignas(64) std::atomic<size_t> head_{0};
  alignas(64) std::atomic<size_t> tail_{0};
};

#pragma warning(pop)

}  // namespace max::audio
