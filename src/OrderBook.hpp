#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#ifdef __linux__
#include <sys/mman.h>
#ifdef FASTLOB_HAVE_NUMA
#include <numa.h>
#include <numaif.h>
#endif
#endif

#include "Bitset.hpp"
#include "Order.hpp"

struct Trade {
  OrderId makerOrderId;
  OrderId takerOrderId;
  Price price;
  Quantity quantity;
  int32_t symbolId;

  Trade() = default;

  Trade(OrderId maker, OrderId taker, int32_t sym, Price p, Quantity q)
      : makerOrderId(maker),
        takerOrderId(taker),
        price(p),
        quantity(q),
        symbolId(sym) {}
};
static_assert(sizeof(Trade) == 32, "Trade must be packed to 32 bytes");

struct alignas(32) PriceLevel {
  RestingOrder* ring = nullptr;
  uint32_t head = 0;
  uint32_t tail = 0;
  uint32_t mask = 0;
  uint32_t activeCount = 0;
  uint64_t pad = 0;
};
static_assert(sizeof(PriceLevel) == 32, "PriceLevel must be 32 bytes");

class SlabArena {
 public:
  explicit SlabArena(size_t initialBytes = 4 * 1024 * 1024, int numaNode = -1)
      : chunkSize_(initialBytes), numaNode_(numaNode) {
    chunks_.push_back(std::make_unique<std::byte[]>(chunkSize_));
    adviseChunk(chunks_.back().get(), chunkSize_);
  }

  void setNumaNode(int numaNode) {
    numaNode_ = numaNode;
    if (!chunks_.empty()) {
      bindChunk(chunks_[0].get(), chunkSize_);
      for (size_t i = 1; i < chunks_.size(); ++i) {
        bindChunk(chunks_[i].get(), chunkSizes_[i - 1]);
      }
    }
  }

  RestingOrder* alloc(size_t count) {
    const size_t bytes = count * sizeof(RestingOrder);
    const size_t aligned = (offset_ + 63U) & ~size_t{63};
    if (aligned + bytes <= currentCap_) {
      auto* ptr = reinterpret_cast<RestingOrder*>(
          chunks_[chunkIndex_].get() + aligned);
      offset_ = aligned + bytes;
      return ptr;
    }
    return allocSlow(bytes);
  }

  void reset() {
    chunkIndex_ = 0;
    offset_ = 0;
    currentCap_ = chunkSize_;
  }

 private:
  void adviseChunk(std::byte* ptr, size_t bytes) const {
#ifdef __linux__
    if (bytes >= 2 * 1024 * 1024) {
      madvise(ptr, bytes, MADV_HUGEPAGE);
    }
#else
    (void)ptr;
    (void)bytes;
#endif
    bindChunk(ptr, bytes);
  }

  void bindChunk(std::byte* ptr, size_t bytes) const {
#if defined(__linux__) && defined(FASTLOB_HAVE_NUMA)
    if (numaNode_ >= 0 && numaNode_ < 64 && numa_available() >= 0) {
      unsigned long nodemask = 1UL << numaNode_;
      mbind(ptr, bytes, MPOL_BIND, &nodemask, sizeof(nodemask) * 8, 0);
    }
#else
    (void)ptr;
    (void)bytes;
#endif
  }

  [[gnu::noinline]] RestingOrder* allocSlow(size_t bytes) {
    ++chunkIndex_;
    if (chunkIndex_ >= chunks_.size()) {
      const size_t newCap = std::max(chunkSize_, bytes + 64);
      chunks_.push_back(std::make_unique<std::byte[]>(newCap));
      adviseChunk(chunks_.back().get(), newCap);
      chunkSizes_.push_back(newCap);
    }
    currentCap_ = chunkSizes_[chunkIndex_ - 1];
    offset_ = bytes;
    return reinterpret_cast<RestingOrder*>(chunks_[chunkIndex_].get());
  }

  size_t chunkSize_;
  int numaNode_ = -1;
  size_t currentCap_ = chunkSize_;
  size_t chunkIndex_ = 0;
  size_t offset_ = 0;
  std::vector<std::unique_ptr<std::byte[]>> chunks_;
  std::vector<size_t> chunkSizes_;
};

class OrderBook {
 public:
  static constexpr int MAX_PRICE = 100000;
  static constexpr uint32_t INITIAL_LEVEL_CAP = 128;
  static constexpr size_t INITIAL_ID_CAP = 262144;

  struct OrderLocation {
    static constexpr uint32_t INVALID = 0xFFFFFFFFU;
    uint32_t priceAndSide = INVALID;
    uint32_t slot = 0;
  };
  static_assert(sizeof(OrderLocation) == 8, "OrderLocation must be 8 bytes");

  OrderBook();

  struct IcebergState {
    Quantity sliceQty = 0;
    Quantity hiddenQty = 0;
  };

  struct AuctionResult {
    Price clearingPrice = 0;
    uint64_t matchedVolume = 0;
    uint64_t tradeCount = 0;
  };

  struct CancelledOrderInfo {
    bool found = false;
    uint32_t side = 0;
    int32_t relPrice = 0;
    Quantity quantity = 0;
    uint32_t accountId = 0;
  };

  void addOrder(const Order& order);
  void cancelOrder(OrderId orderId);
  uint32_t cancelOrderReturnSide(OrderId orderId);
  CancelledOrderInfo cancelOrderDetailed(OrderId orderId);
  void reduceOrder(OrderId orderId, Quantity cancelQty);
  bool amendQuantityInPlace(OrderId orderId, Quantity newQty);
  bool hasSufficientLiquidity(uint32_t oppSide, int32_t limitSigned,
                              Quantity neededQty) const;
  bool getActiveOrderInfo(OrderId orderId, uint32_t& outSide,
                          Price& outPrice, Quantity& outQty,
                          uint32_t& outAccountId) const;
  uint64_t getQueueAhead(OrderId orderId) const;

  template <typename Fn>
  void forEachActiveOrder(Fn&& fn) const {
    for (uint32_t pas : allocatedLevels_) {
      const uint32_t side = pas >> 31;
      const int32_t relPrice = static_cast<int32_t>(pas & 0x7FFFFFFFU);
      const PriceLevel& level = levels_[side][relPrice];
      if (level.ring == nullptr || level.activeCount == 0) continue;
      const Price absPrice = basePrice_ + relPrice;
      for (uint32_t idx = level.head; idx != level.tail; ++idx) {
        const RestingOrder& ro = level.ring[idx & level.mask];
        if (ro.quantity > 0) {
          fn(side, absPrice, ro);
        }
      }
    }
  }

  [[gnu::always_inline]] inline void addResting(uint32_t side, int32_t relPrice,
                                                int32_t negLimitSigned,
                                                OrderId id, Quantity qty,
                                                uint32_t accountId = 0) {
    if (__builtin_expect(
            static_cast<uint32_t>(relPrice) >= static_cast<uint32_t>(MAX_PRICE),
            0)) {
      return;
    }
    if (__builtin_expect(id >= idTableCap_, 0)) {
      growIdTable(id);
    }
    if (id > maxOrderIdSeen_) maxOrderIdSeen_ = id;

    PriceLevel& level = levels_[side][relPrice];
    if (__builtin_expect(level.ring == nullptr, 0)) {
      initLevel(level, side, relPrice);
    }
    const uint32_t used = level.tail - level.head;
    if (__builtin_expect(used > level.mask, 0)) {
      growLevel(level, side, relPrice);
    }

    const uint32_t pos = level.tail;
    RestingOrder& ro = level.ring[pos & level.mask];
    ro.id = id;
    ro.quantity = qty;
    ro.accountId = accountId;
    level.tail = pos + 1;

    const uint32_t prevActive = level.activeCount;
    level.activeCount = prevActive + 1;

    OrderLocation& loc = idToLocationPtr_[id];
    loc.priceAndSide = (side << 31) | static_cast<uint32_t>(relPrice);
    loc.slot = pos;

    if (prevActive == 0) {
      masks_[side].setUnchecked(static_cast<size_t>(relPrice));
      if (negLimitSigned < bestSigned_[side]) {
        bestSigned_[side] = negLimitSigned;
      }
    }
  }

  [[gnu::always_inline]] inline int32_t clearLevelAndAdvanceBest(
      uint32_t bookSide, int32_t relPrice) {
    masks_[bookSide].clearUnchecked(static_cast<size_t>(relPrice));
    int32_t signedVal;
    if (bookSide != 0) {
      const size_t next =
          masks_[1].findFirstSetUnchecked(static_cast<size_t>(relPrice + 1));
      signedVal = (next >= static_cast<size_t>(MAX_PRICE))
                      ? MAX_PRICE
                      : static_cast<int32_t>(next);
    } else {
      if (relPrice == 0) {
        signedVal = 1;
      } else {
        const size_t next =
            masks_[0].findFirstSetDownUnchecked(static_cast<size_t>(relPrice - 1));
        signedVal = (next >= static_cast<size_t>(MAX_PRICE))
                        ? 1
                        : -static_cast<int32_t>(next);
      }
    }
    bestSigned_[bookSide] = signedVal;
    return signedVal;
  }

  [[gnu::noinline]] int32_t clearLevelAndAdvanceBestCold(uint32_t bookSide,
                                                         int32_t relPrice);

  std::vector<PriceLevel>& getBids() { return levels_[0]; }
  std::vector<PriceLevel>& getAsks() { return levels_[1]; }
  const std::vector<PriceLevel>& getBids() const { return levels_[0]; }
  const std::vector<PriceLevel>& getAsks() const { return levels_[1]; }

  PriceBitset& getBidMask() { return masks_[0]; }
  PriceBitset& getAskMask() { return masks_[1]; }
  const PriceBitset& getBidMask() const { return masks_[0]; }
  const PriceBitset& getAskMask() const { return masks_[1]; }

  const PriceLevel& getLevel(Price price, OrderSide side) const {
    const int32_t rel = static_cast<int32_t>(price - basePrice_);
    return levels_[static_cast<uint32_t>(side)][rel];
  }
  PriceLevel& getLevelMutable(Price price, OrderSide side) {
    const int32_t rel = static_cast<int32_t>(price - basePrice_);
    return levels_[static_cast<uint32_t>(side)][rel];
  }

  Price getBestBid() const {
    return (bestSigned_[0] > 0) ? 0 : (basePrice_ - bestSigned_[0]);
  }
  Price getBestAsk() const {
    return (bestSigned_[1] >= MAX_PRICE) ? -1 : (basePrice_ + bestSigned_[1]);
  }

  void setBasePrice(Price base) { basePrice_ = base; }
  Price getBasePrice() const { return basePrice_; }

  template <typename TradeSink>
  AuctionResult uncrossCallAuction(Price referencePrice, TradeSink&& sink) {
    AuctionResult res;
    if (bestSigned_[0] > 0 || bestSigned_[1] >= MAX_PRICE) return res;
    const int32_t bestBidRel = -bestSigned_[0];
    const int32_t bestAskRel = bestSigned_[1];
    if (bestBidRel < bestAskRel) return res;

    const int32_t span = bestBidRel - bestAskRel + 1;
    std::vector<uint64_t> bidAt(static_cast<size_t>(span), 0);
    std::vector<uint64_t> askAt(static_cast<size_t>(span), 0);

    for (int32_t p = bestAskRel; p <= bestBidRel; ++p) {
      const PriceLevel& bl = levels_[0][p];
      if (bl.ring && bl.activeCount > 0) {
        uint64_t sum = 0;
        for (uint32_t i = bl.head; i != bl.tail; ++i) {
          sum += bl.ring[i & bl.mask].quantity;
        }
        bidAt[static_cast<size_t>(p - bestAskRel)] = sum;
      }
      const PriceLevel& al = levels_[1][p];
      if (al.ring && al.activeCount > 0) {
        uint64_t sum = 0;
        for (uint32_t i = al.head; i != al.tail; ++i) {
          sum += al.ring[i & al.mask].quantity;
        }
        askAt[static_cast<size_t>(p - bestAskRel)] = sum;
      }
    }

    std::vector<uint64_t> cumAsk(static_cast<size_t>(span), 0);
    std::vector<uint64_t> cumBid(static_cast<size_t>(span), 0);
    uint64_t running = 0;
    for (int32_t i = 0; i < span; ++i) {
      running += askAt[static_cast<size_t>(i)];
      cumAsk[static_cast<size_t>(i)] = running;
    }
    running = 0;
    for (int32_t i = span; i-- > 0;) {
      running += bidAt[static_cast<size_t>(i)];
      cumBid[static_cast<size_t>(i)] = running;
    }

    int32_t clearRel = bestAskRel;
    uint64_t bestVol = 0;
    uint64_t bestImb = UINT64_MAX;
    uint64_t bestRefDist = UINT64_MAX;
    for (int32_t i = 0; i < span; ++i) {
      const uint64_t b = cumBid[static_cast<size_t>(i)];
      const uint64_t a = cumAsk[static_cast<size_t>(i)];
      const uint64_t v = std::min(b, a);
      const uint64_t imb = (b > a) ? (b - a) : (a - b);
      const Price absP = basePrice_ + bestAskRel + i;
      const uint64_t dist = static_cast<uint64_t>(
          absP >= referencePrice ? (absP - referencePrice)
                                 : (referencePrice - absP));
      if (v > bestVol || (v == bestVol && imb < bestImb) ||
          (v == bestVol && imb == bestImb && dist < bestRefDist)) {
        bestVol = v;
        bestImb = imb;
        bestRefDist = dist;
        clearRel = bestAskRel + i;
      }
    }

    if (bestVol == 0) return res;
    res.clearingPrice = basePrice_ + clearRel;

    int32_t bp = bestBidRel;
    int32_t ap = bestAskRel;
    while (bp >= clearRel && ap <= clearRel) {
      PriceLevel& bl = levels_[0][bp];
      if (bl.ring == nullptr || bl.activeCount == 0) {
        --bp;
        continue;
      }
      PriceLevel& al = levels_[1][ap];
      if (al.ring == nullptr || al.activeCount == 0) {
        ++ap;
        continue;
      }
      while (bl.head != bl.tail && bl.ring[bl.head & bl.mask].quantity == 0) {
        ++bl.head;
      }
      while (al.head != al.tail && al.ring[al.head & al.mask].quantity == 0) {
        ++al.head;
      }
      if (bl.head == bl.tail || bl.activeCount == 0) {
        bl.head = 0;
        bl.tail = 0;
        bl.activeCount = 0;
        masks_[0].clearUnchecked(static_cast<size_t>(bp));
        --bp;
        continue;
      }
      if (al.head == al.tail || al.activeCount == 0) {
        al.head = 0;
        al.tail = 0;
        al.activeCount = 0;
        masks_[1].clearUnchecked(static_cast<size_t>(ap));
        ++ap;
        continue;
      }

      RestingOrder& bo = bl.ring[bl.head & bl.mask];
      RestingOrder& ao = al.ring[al.head & al.mask];
      const Quantity fill = std::min(bo.quantity, ao.quantity);
      sink(ao.id, bo.id, 0, res.clearingPrice, fill);
      res.matchedVolume += fill;
      ++res.tradeCount;

      bo.quantity -= fill;
      ao.quantity -= fill;
      if (bo.quantity == 0) {
        ++bl.head;
        if (--bl.activeCount == 0) {
          bl.head = 0;
          bl.tail = 0;
          masks_[0].clearUnchecked(static_cast<size_t>(bp));
        }
      }
      if (ao.quantity == 0) {
        ++al.head;
        if (--al.activeCount == 0) {
          al.head = 0;
          al.tail = 0;
          masks_[1].clearUnchecked(static_cast<size_t>(ap));
        }
      }
    }

    const size_t nextBid =
        masks_[0].findFirstSetDownUnchecked(static_cast<size_t>(bestBidRel));
    bestSigned_[0] = (nextBid >= static_cast<size_t>(MAX_PRICE))
                         ? 1
                         : -static_cast<int32_t>(nextBid);
    const size_t nextAsk =
        masks_[1].findFirstSetUnchecked(static_cast<size_t>(bestAskRel));
    bestSigned_[1] = (nextAsk >= static_cast<size_t>(MAX_PRICE))
                         ? MAX_PRICE
                         : static_cast<int32_t>(nextAsk);
    return res;
  }

  void reset();
  void printBook() const;

 private:
  [[gnu::noinline]] void initLevel(PriceLevel& level, uint32_t side,
                                   int32_t relPrice);
  [[gnu::noinline]] void growLevel(PriceLevel& level, uint32_t side,
                                   int32_t relPrice);
  [[gnu::noinline]] void growIdTable(OrderId id);

  std::vector<PriceLevel> levels_[2];
  PriceBitset masks_[2];
  int32_t bestSigned_[2] = {1, MAX_PRICE};

  Price basePrice_ = 0;

  std::vector<OrderLocation> idToLocation_;
  OrderLocation* idToLocationPtr_ = nullptr;
  size_t idTableCap_ = 0;
  OrderId maxOrderIdSeen_ = 0;

  std::vector<uint32_t> allocatedLevels_;
  SlabArena arena_;
  std::unordered_map<OrderId, IcebergState> icebergs_;
  std::vector<Order> stopBuys_;
  std::vector<Order> stopSells_;

  friend class StandardMatchingStrategy;
};
