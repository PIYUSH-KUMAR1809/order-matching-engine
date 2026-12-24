#include "GpuMatcher.hpp"

#include <algorithm>
#include <array>
#include <thread>
#include <vector>

namespace gpu {
namespace {

inline int ctz64(uint64_t x) { return __builtin_ctzll(x); }
inline int clz64(uint64_t x) { return __builtin_clzll(x); }
inline int ctz32(uint32_t x) { return __builtin_ctz(x); }
inline int clz32(uint32_t x) { return __builtin_clz(x); }

void runSingleBook(uint32_t b, const GpuOrderOp* ops, uint32_t numBooks,
                   uint32_t numSteps, uint32_t passes, GpuBookResult& out) {
  std::array<std::array<uint8_t, GPU_PRICE_LEVELS>, 2> head{};
  std::array<std::array<uint8_t, GPU_PRICE_LEVELS>, 2> tail{};
  for (int s = 0; s < 2; ++s) {
    head[s].fill(GPU_NULL);
    tail[s].fill(GPU_NULL);
  }
  std::array<uint16_t, GPU_MAX_SLOTS> slotQty{};
  std::array<uint8_t, GPU_MAX_SLOTS> slotPrev{};
  std::array<uint8_t, GPU_MAX_SLOTS> slotNext{};
  std::array<uint8_t, GPU_MAX_SLOTS> slotPriceSide{};
  slotPrev.fill(GPU_NULL);
  slotNext.fill(GPU_NULL);
  slotPriceSide.fill(GPU_NULL);

  uint64_t bidMask = 0;
  uint64_t askMask = 0;
  uint64_t trades = 0;
  uint64_t volume = 0;
  uint64_t checksum = 0;

  auto unlinkSlot = [&](uint8_t s) {
    const uint8_t ps = slotPriceSide[s];
    if (ps == GPU_NULL) return;
    const uint32_t side = ps >> 6;
    const uint32_t p = ps & 63U;
    const uint8_t prev = slotPrev[s];
    const uint8_t next = slotNext[s];

    if (prev != GPU_NULL) {
      slotNext[prev] = next;
    } else {
      head[side][p] = next;
    }
    if (next != GPU_NULL) {
      slotPrev[next] = prev;
    } else {
      tail[side][p] = prev;
    }
    slotQty[s] = 0;
    slotPrev[s] = GPU_NULL;
    slotNext[s] = GPU_NULL;
    slotPriceSide[s] = GPU_NULL;

    if (head[side][p] == GPU_NULL) {
      if (side == 0) {
        bidMask &= ~(1ULL << p);
      } else {
        askMask &= ~(1ULL << p);
      }
    }
  };

  for (uint32_t pass = 0; pass < passes; ++pass) {
    for (uint32_t step = 0; step < numSteps; ++step) {
      const GpuOrderOp op = ops[static_cast<size_t>(step) * numBooks + b];
      const uint8_t slot = op.slot & 127U;

      if (op.kind == 1) {
        unlinkSlot(slot);
        continue;
      }

      const uint32_t side = op.side & 1U;
      const uint32_t p = op.priceTick & 63U;
      uint16_t rem = op.quantity;
      if (rem == 0) continue;

      if (slotPriceSide[slot] != GPU_NULL) {
        unlinkSlot(slot);
      }

      const uint32_t opp = side ^ 1U;
      while (rem > 0) {
        uint32_t mp = 0;
        if (side == 0) {
          if (askMask == 0) break;
          mp = static_cast<uint32_t>(ctz64(askMask));
          if (mp > p) break;
        } else {
          if (bidMask == 0) break;
          mp = static_cast<uint32_t>(63 - clz64(bidMask));
          if (mp < p) break;
        }

        const uint8_t maker = head[opp][mp];
        if (maker == GPU_NULL) break;
        const uint16_t mQty = slotQty[maker];
        const uint16_t fill = (rem < mQty) ? rem : mQty;

        ++trades;
        volume += fill;
        checksum += ((static_cast<uint64_t>(maker) << 32) ^
                     (static_cast<uint64_t>(slot) << 16) ^
                     (static_cast<uint64_t>(mp) << 8) ^
                     static_cast<uint64_t>(fill));

        rem = static_cast<uint16_t>(rem - fill);
        const uint16_t newMQty = static_cast<uint16_t>(mQty - fill);
        slotQty[maker] = newMQty;
        if (newMQty == 0) {
          unlinkSlot(maker);
        }
      }

      if (rem > 0 && op.flags == 0) {
        const uint8_t oldTail = tail[side][p];
        slotQty[slot] = rem;
        slotPrev[slot] = oldTail;
        slotNext[slot] = GPU_NULL;
        slotPriceSide[slot] = static_cast<uint8_t>((side << 6) | p);
        if (oldTail != GPU_NULL) {
          slotNext[oldTail] = slot;
        } else {
          head[side][p] = slot;
        }
        tail[side][p] = slot;
        if (side == 0) {
          bidMask |= (1ULL << p);
        } else {
          askMask |= (1ULL << p);
        }
      }
    }
  }

  out.trades = trades;
  out.volume = volume;
  out.checksum = checksum;
  out.bestBid = (bidMask != 0) ? (63 - clz64(bidMask)) : -1;
  out.bestAsk =
      (askMask != 0) ? ctz64(askMask) : static_cast<int32_t>(GPU_PRICE_LEVELS);
}

template <typename OnFillFn>
inline void applyFastOp(uint32_t raw, uint16_t vol[2][GPU_FAST_LEVELS],
                        uint32_t& bidMask, uint32_t& askMask,
                        uint64_t& trades, uint64_t& volume,
                        OnFillFn&& onFill) {
  const uint32_t p = raw & 0xFU;
  const uint32_t side = (raw >> 4) & 1U;
  const uint32_t kind = (raw >> 5) & 1U;
  const uint32_t ioc = (raw >> 6) & 1U;
  const uint32_t tag = (raw >> 7) & 0x1FFU;
  uint32_t rem = (raw >> 16) & 0xFFFFU;
  if (rem == 0) return;

  if (kind == 1) {
    const uint32_t cur = vol[side][p];
    const uint32_t sub = (rem < cur) ? rem : cur;
    const uint32_t nv = cur - sub;
    vol[side][p] = static_cast<uint16_t>(nv);
    if (nv == 0) {
      if (side == 0) {
        bidMask &= ~(1U << p);
      } else {
        askMask &= ~(1U << p);
      }
    }
    return;
  }

  const uint32_t opp = side ^ 1U;
  while (rem > 0) {
    uint32_t mp = 0;
    if (side == 0) {
      if (askMask == 0) break;
      mp = static_cast<uint32_t>(ctz32(askMask));
      if (mp > p) break;
    } else {
      if (bidMask == 0) break;
      mp = static_cast<uint32_t>(31 - clz32(bidMask));
      if (mp < p) break;
    }
    const uint32_t avail = vol[opp][mp];
    const uint32_t fill = (rem < avail) ? rem : avail;
    ++trades;
    volume += fill;
    onFill(tag, mp, fill, side);
    rem -= fill;
    const uint32_t nav = avail - fill;
    vol[opp][mp] = static_cast<uint16_t>(nav);
    if (nav == 0) {
      if (opp == 0) {
        bidMask &= ~(1U << mp);
      } else {
        askMask &= ~(1U << mp);
      }
    }
  }

  if (rem > 0 && ioc == 0) {
    const uint32_t nv = std::min<uint32_t>(65535U, vol[side][p] + rem);
    vol[side][p] = static_cast<uint16_t>(nv);
    if (nv > 0) {
      if (side == 0) {
        bidMask |= (1U << p);
      } else {
        askMask |= (1U << p);
      }
    }
  }
}

}

void executeCpuReference(const GpuOrderOp* ops, uint32_t numBooks,
                         uint32_t numSteps, GpuBookResult* results,
                         uint32_t passes) {
  if (!ops || !results || numBooks == 0) return;
  const uint32_t nThreads = std::min<uint32_t>(
      numBooks, std::max(1u, std::thread::hardware_concurrency()));
  if (nThreads <= 1 || numBooks < 16) {
    for (uint32_t b = 0; b < numBooks; ++b) {
      runSingleBook(b, ops, numBooks, numSteps, passes, results[b]);
    }
    return;
  }
  std::vector<std::jthread> threads;
  threads.reserve(nThreads);
  for (uint32_t t = 0; t < nThreads; ++t) {
    threads.emplace_back([&, t]() {
      for (uint32_t b = t; b < numBooks; b += nThreads) {
        runSingleBook(b, ops, numBooks, numSteps, passes, results[b]);
      }
    });
  }
}

void executeFastStreamsCpuRef(const GpuFastOp* ops, uint32_t numBooks,
                              uint32_t numSteps, GpuBookResult* results,
                              uint32_t passes) {
  if (!ops || !results || numBooks == 0) return;
  for (uint32_t b = 0; b < numBooks; ++b) {
    uint16_t vol[2][GPU_FAST_LEVELS]{};
    uint32_t bidMask = 0;
    uint32_t askMask = 0;
    uint64_t trades = 0;
    uint64_t volume = 0;
    uint64_t checksum = 0;
    for (uint32_t pass = 0; pass < passes; ++pass) {
      for (uint32_t s = 0; s < numSteps; ++s) {
        applyFastOp(
            ops[static_cast<size_t>(s) * numBooks + b].raw, vol, bidMask,
            askMask, trades, volume,
            [&](uint32_t tag, uint32_t mp, uint32_t fill, uint32_t ) {
              checksum += ((static_cast<uint64_t>(tag) << 24) ^
                           (static_cast<uint64_t>(mp) << 16) ^
                           static_cast<uint64_t>(fill));
            });
      }
    }
    results[b].trades = trades;
    results[b].volume = volume;
    results[b].checksum = checksum;
    results[b].bestBid = (bidMask != 0) ? (31 - clz32(bidMask)) : -1;
    results[b].bestAsk =
        (askMask != 0) ? ctz32(askMask) : static_cast<int32_t>(GPU_FAST_LEVELS);
  }
}

void executeQuantSweepCpuRef(const GpuFastOp* feed, uint32_t numSteps,
                             const GpuStrategyParam* params, uint32_t numBooks,
                             GpuSweepResult* results) {
  if (!feed || !params || !results || numBooks == 0) return;
  for (uint32_t b = 0; b < numBooks; ++b) {
    uint16_t vol[2][GPU_FAST_LEVELS]{};
    uint32_t bidMask = 0;
    uint32_t askMask = 0;
    uint64_t trades = 0;
    uint64_t volume = 0;
    int64_t cash = 0;
    int32_t netPos = 0;
    uint32_t checksum = 0;
    const GpuStrategyParam pr = params[b];

    for (uint32_t s = 0; s < numSteps; ++s) {
      applyFastOp(
          feed[s].raw, vol, bidMask, askMask, trades, volume,
          [&](uint32_t tag, uint32_t mp, uint32_t fill, uint32_t ) {
            checksum += ((tag << 16) ^ (mp << 8) ^ fill);
          });

      if ((s & 3U) == 0) {
        int32_t invBucket = netPos / 256;
        invBucket = std::clamp(invBucket, -3, 3);
        const int32_t mid =
            std::clamp(8 - invBucket * static_cast<int32_t>(pr.skewTicks), 0, 15);
        const int32_t bidP =
            std::clamp(mid - static_cast<int32_t>(pr.halfSpreadTicks), 0, 15);
        const int32_t askP =
            std::clamp(mid + static_cast<int32_t>(pr.halfSpreadTicks), 0, 15);

        const uint32_t bidRaw =
            makeFastOp(static_cast<uint8_t>(bidP), 0, 0, 0, 1, pr.quoteQty).raw;
        applyFastOp(
            bidRaw, vol, bidMask, askMask, trades, volume,
            [&](uint32_t tag, uint32_t mp, uint32_t fill, uint32_t ) {
              cash -= static_cast<int64_t>(fill) * static_cast<int64_t>(mp);
              netPos += static_cast<int32_t>(fill);
              checksum += ((tag << 16) ^ (mp << 8) ^ fill);
            });

        const uint32_t askRaw =
            makeFastOp(static_cast<uint8_t>(askP), 1, 0, 0, 2, pr.quoteQty).raw;
        applyFastOp(
            askRaw, vol, bidMask, askMask, trades, volume,
            [&](uint32_t tag, uint32_t mp, uint32_t fill, uint32_t ) {
              cash += static_cast<int64_t>(fill) * static_cast<int64_t>(mp);
              netPos -= static_cast<int32_t>(fill);
              checksum += ((tag << 16) ^ (mp << 8) ^ fill);
            });
      }
    }

    results[b].trades = trades;
    results[b].volume = volume;
    results[b].pnlTicks = cash + static_cast<int64_t>(netPos) * 8;
    results[b].netPosition = netPos;
    results[b].checksum = checksum;
  }
}

#ifndef __APPLE__
struct MetalMatcher::Impl {};
MetalMatcher::MetalMatcher() = default;
MetalMatcher::~MetalMatcher() = default;
bool MetalMatcher::isAvailable() const { return false; }
std::string MetalMatcher::deviceName() const { return "Unavailable (non-Apple)"; }
bool MetalMatcher::execute(const GpuOrderOp*, uint32_t, uint32_t, GpuBookResult*,
                           GpuBatchStats*, uint32_t) {
  return false;
}
GpuOrderOp* MetalMatcher::mapInputBuffer(size_t) { return nullptr; }
bool MetalMatcher::executeMapped(uint32_t, uint32_t, GpuBookResult*,
                                 GpuBatchStats*, uint32_t) {
  return false;
}
GpuFastOp* MetalMatcher::mapFastInputBuffer(size_t) { return nullptr; }
bool MetalMatcher::executeFastStreamsMapped(uint32_t, uint32_t, GpuBookResult*,
                                            GpuBatchStats*, uint32_t) {
  return false;
}
bool MetalMatcher::executeFastStreams(const GpuFastOp*, uint32_t, uint32_t,
                                      GpuBookResult*, GpuBatchStats*,
                                      uint32_t) {
  return false;
}
bool MetalMatcher::executeQuantSweep(const GpuFastOp*, uint32_t,
                                     const GpuStrategyParam*, uint32_t,
                                     GpuSweepResult*, GpuBatchStats*,
                                     uint32_t) {
  return false;
}
#endif

}
