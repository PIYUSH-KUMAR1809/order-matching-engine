#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

class PriceBitset {
 public:
  static constexpr size_t MAX_BITS = 131072;
  static constexpr size_t L0_WORDS = MAX_BITS / 64;
  static constexpr size_t L1_WORDS = L0_WORDS / 64;

  explicit PriceBitset(size_t size = 100000)
      : size_(std::min(size, MAX_BITS)) {}

  void set(size_t index) {
    if (index < size_) setUnchecked(index);
  }

  void clear(size_t index) {
    if (index < size_) clearUnchecked(index);
  }

  [[gnu::always_inline]] inline void setUnchecked(size_t index) {
    const size_t w = index >> 6;
    l0_[w] |= (1ULL << (index & 63));
    l1_[w >> 6] |= (1ULL << (w & 63));
  }

  [[gnu::always_inline]] inline void clearUnchecked(size_t index) {
    const size_t w = index >> 6;
    const uint64_t val = l0_[w] & ~(1ULL << (index & 63));
    l0_[w] = val;
    if (val == 0) {
      l1_[w >> 6] &= ~(1ULL << (w & 63));
    }
  }

  void clearAll() {
    for (size_t i = 0; i < L1_WORDS; ++i) {
      uint64_t m = l1_[i];
      if (m != 0) {
        l1_[i] = 0;
        do {
          const int bit = __builtin_ctzll(m);
          l0_[(i << 6) + static_cast<size_t>(bit)] = 0;
          m &= m - 1;
        } while (m != 0);
      }
    }
  }

  [[nodiscard]] bool test(size_t index) const {
    if (index >= size_) return false;
    return (l0_[index >> 6] & (1ULL << (index & 63))) != 0;
  }

  [[nodiscard]] size_t findFirstSet(size_t start) const {
    if (start >= size_) return size_;
    return findFirstSetUnchecked(start);
  }

  [[nodiscard]] size_t findFirstSetUnchecked(size_t start) const {
    const size_t w = start >> 6;
    const size_t bit = start & 63;
    const uint64_t word = l0_[w] & (~0ULL << bit);
    if (word != 0) {
      const size_t res = (w << 6) + static_cast<size_t>(__builtin_ctzll(word));
      return (res < size_) ? res : size_;
    }

    const size_t l1w = w >> 6;
    const size_t l1bit = w & 63;
    if (l1bit < 63) {
      const uint64_t m = l1_[l1w] & (~0ULL << (l1bit + 1));
      if (m != 0) {
        const size_t nw =
            (l1w << 6) + static_cast<size_t>(__builtin_ctzll(m));
        const size_t res =
            (nw << 6) + static_cast<size_t>(__builtin_ctzll(l0_[nw]));
        return (res < size_) ? res : size_;
      }
    }

    for (size_t i = l1w + 1; i < L1_WORDS; ++i) {
      const uint64_t m = l1_[i];
      if (m != 0) {
        const size_t nw = (i << 6) + static_cast<size_t>(__builtin_ctzll(m));
        const size_t res =
            (nw << 6) + static_cast<size_t>(__builtin_ctzll(l0_[nw]));
        return (res < size_) ? res : size_;
      }
    }
    return size_;
  }

  [[nodiscard]] size_t findFirstSetDown(size_t start) const {
    if (size_ == 0) return size_;
    if (start >= size_) start = size_ - 1;
    return findFirstSetDownUnchecked(start);
  }

  [[nodiscard]] size_t findFirstSetDownUnchecked(size_t start) const {
    const size_t w = start >> 6;
    const size_t bit = start & 63;
    const uint64_t mask = (~0ULL) >> (63 - bit);
    const uint64_t word = l0_[w] & mask;
    if (word != 0) {
      return (w << 6) + static_cast<size_t>(63 - __builtin_clzll(word));
    }

    const size_t l1w = w >> 6;
    const size_t l1bit = w & 63;
    if (l1bit > 0) {
      const uint64_t m = l1_[l1w] & ((1ULL << l1bit) - 1);
      if (m != 0) {
        const size_t nw =
            (l1w << 6) + static_cast<size_t>(63 - __builtin_clzll(m));
        return (nw << 6) + static_cast<size_t>(63 - __builtin_clzll(l0_[nw]));
      }
    }

    for (size_t i = l1w; i-- > 0;) {
      const uint64_t m = l1_[i];
      if (m != 0) {
        const size_t nw = (i << 6) + static_cast<size_t>(63 - __builtin_clzll(m));
        return (nw << 6) + static_cast<size_t>(63 - __builtin_clzll(l0_[nw]));
      }
    }
    return size_;
  }

 private:
  uint64_t l0_[L0_WORDS]{};
  uint64_t l1_[L1_WORDS]{};
  size_t size_;
};
