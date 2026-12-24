#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <thread>

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

inline void cpu_pause() {
#if defined(__x86_64__) || defined(_M_X64)
  _mm_pause();
#elif defined(__aarch64__)
  asm volatile("yield" ::: "memory");
#else
  std::this_thread::yield();
#endif
}

template <typename T>
class RingBuffer {
 public:
  explicit RingBuffer(size_t size)
      : capacity_(roundUpPow2(size < 2 ? 2 : size)),
        mask_(capacity_ - 1),
        buffer_(std::make_unique<T[]>(capacity_)) {}

  RingBuffer(const RingBuffer&) = delete;
  RingBuffer& operator=(const RingBuffer&) = delete;

  bool push(const T& item) {
    const size_t tail = tail_.load(std::memory_order_relaxed);
    if (tail - cachedHead_ >= capacity_) {
      cachedHead_ = head_.load(std::memory_order_acquire);
      if (tail - cachedHead_ >= capacity_) {
        return false;
      }
    }
    buffer_[tail & mask_] = item;
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

  bool pop(T& item) {
    const size_t head = head_.load(std::memory_order_relaxed);
    if (cachedTail_ == head) {
      cachedTail_ = tail_.load(std::memory_order_acquire);
      if (cachedTail_ == head) {
        return false;
      }
    }
    item = buffer_[head & mask_];
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

  bool push_block(const T& item) {
    while (!push(item)) {
      cpu_pause();
    }
    return true;
  }

  bool push_batch(const T* items, size_t count) {
    if (__builtin_expect(count == 0, 0)) return true;
    const size_t tail = tail_.load(std::memory_order_relaxed);
    if (capacity_ - (tail - cachedHead_) < count) {
      cachedHead_ = head_.load(std::memory_order_acquire);
      if (capacity_ - (tail - cachedHead_) < count) {
        return false;
      }
    }

    const size_t start = tail & mask_;
    const size_t firstChunk = std::min(count, capacity_ - start);
    std::memcpy(&buffer_[start], items, firstChunk * sizeof(T));
    if (firstChunk < count) {
      std::memcpy(&buffer_[0], items + firstChunk,
                  (count - firstChunk) * sizeof(T));
    }
    tail_.store(tail + count, std::memory_order_release);
    return true;
  }

  void push_batch_spin(const T* items, size_t count) {
    if (__builtin_expect(count == 0, 0)) return;
    int spins = 0;
    while (!push_batch(items, count)) {
      if (++spins < 256) {
        cpu_pause();
      } else {
        std::this_thread::yield();
        spins = 0;
      }
    }
  }

  size_t peek_batch(size_t maxCount, const T*& p1, size_t& n1, const T*& p2,
                    size_t& n2) {
    const size_t head = head_.load(std::memory_order_relaxed);
    size_t avail = cachedTail_ - head;
    if (avail == 0) {
      cachedTail_ = tail_.load(std::memory_order_acquire);
      avail = cachedTail_ - head;
      if (avail == 0) return 0;
    }
    const size_t count = std::min(maxCount, avail);
    const size_t start = head & mask_;
    n1 = std::min(count, capacity_ - start);
    p1 = &buffer_[start];
    n2 = count - n1;
    p2 = (n2 > 0) ? &buffer_[0] : nullptr;
    return count;
  }

  [[gnu::always_inline]] inline void commit_pop(size_t count) {
    const size_t head = head_.load(std::memory_order_relaxed);
    head_.store(head + count, std::memory_order_release);
  }

  size_t pop_batch(T* dest, size_t maxCount) {
    const T* p1 = nullptr;
    const T* p2 = nullptr;
    size_t n1 = 0;
    size_t n2 = 0;
    const size_t count = peek_batch(maxCount, p1, n1, p2, n2);
    if (count == 0) return 0;
    std::memcpy(dest, p1, n1 * sizeof(T));
    if (n2 > 0) {
      std::memcpy(dest + n1, p2, n2 * sizeof(T));
    }
    commit_pop(count);
    return count;
  }

  size_t reserve_write(size_t maxCount, T*& p1, size_t& n1, T*& p2,
                       size_t& n2) {
    const size_t tail = tail_.load(std::memory_order_relaxed);
    size_t avail = capacity_ - (tail - cachedHead_);
    if (avail == 0) {
      cachedHead_ = head_.load(std::memory_order_acquire);
      avail = capacity_ - (tail - cachedHead_);
      if (avail == 0) return 0;
    }
    const size_t count = std::min(maxCount, avail);
    const size_t start = tail & mask_;
    n1 = std::min(count, capacity_ - start);
    p1 = &buffer_[start];
    n2 = count - n1;
    p2 = (n2 > 0) ? &buffer_[0] : nullptr;
    return count;
  }

  [[gnu::always_inline]] inline void commit_write(size_t count) {
    const size_t tail = tail_.load(std::memory_order_relaxed);
    tail_.store(tail + count, std::memory_order_release);
  }

  size_t size() const {
    const size_t tail = tail_.load(std::memory_order_acquire);
    const size_t head = head_.load(std::memory_order_acquire);
    return tail - head;
  }

  size_t capacity() const { return capacity_; }

 private:
  static size_t roundUpPow2(size_t v) {
    size_t p = 1;
    while (p < v) p <<= 1;
    return p;
  }

  const size_t capacity_;
  const size_t mask_;
  std::unique_ptr<T[]> buffer_;

  alignas(128) std::atomic<size_t> tail_{0};
  alignas(128) size_t cachedHead_{0};
  alignas(128) std::atomic<size_t> head_{0};
  alignas(128) size_t cachedTail_{0};
};
