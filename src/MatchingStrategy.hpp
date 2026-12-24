#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

#include "Order.hpp"
#include "OrderBook.hpp"

struct EngineOp {
  enum OpKind : uint8_t { Add = 0, Cancel = 1 };
  uint32_t id = 0;
  int32_t price = 0;
  uint32_t quantity = 0;
  uint8_t side = 0;
  uint8_t kind = Add;
  uint16_t pad = 0;
};
static_assert(sizeof(EngineOp) == 16, "EngineOp must be 16 bytes");

class MatchingStrategy {
 public:
  MatchingStrategy() = default;
  virtual ~MatchingStrategy() = default;

  MatchingStrategy(const MatchingStrategy&) = default;
  MatchingStrategy& operator=(const MatchingStrategy&) = default;
  MatchingStrategy(MatchingStrategy&&) = default;
  MatchingStrategy& operator=(MatchingStrategy&&) = default;

  virtual void match(OrderBook& book, Order& incoming,
                     std::vector<Trade>& trades) = 0;
};

class StandardMatchingStrategy : public MatchingStrategy {
 public:
  template <typename TradeSink>
  [[gnu::always_inline]] inline void matchFast(OrderBook& book,
                                               const Order& order,
                                               TradeSink&& sink) {
    Quantity remQty = order.quantity;
    if (__builtin_expect(remQty == 0, 0)) return;

    const uint32_t side = static_cast<uint32_t>(order.side);
    const uint32_t opp = side ^ 1U;
    const bool isMarket =
        __builtin_expect(order.type == OrderType::Market, 0);

    int32_t relPrice = 0;
    int32_t limitSigned;
    if (__builtin_expect(!isMarket, 1)) {
      relPrice = static_cast<int32_t>(order.price - book.basePrice_);
      if (__builtin_expect(
              static_cast<uint32_t>(relPrice) >=
                  static_cast<uint32_t>(OrderBook::MAX_PRICE),
              0)) {
        return;
      }
      limitSigned = side ? -relPrice : relPrice;
    } else {
      limitSigned = side ? 0 : (OrderBook::MAX_PRICE - 1);
    }

    int32_t oppBest = book.bestSigned_[opp];
    while (oppBest <= limitSigned) {
      const int32_t matchPrice = opp ? oppBest : -oppBest;
      PriceLevel& level = book.levels_[opp][matchPrice];
      RestingOrder* __restrict__ ring = level.ring;
      const uint32_t mask = level.mask;
      uint32_t head = level.head;
      uint32_t active = level.activeCount;
      const Price absPrice = matchPrice + book.basePrice_;

      while (active > 0) {
        RestingOrder& resting = ring[head & mask];
        const Quantity rQty = resting.quantity;
        if (__builtin_expect(rQty == 0, 0)) {
          ++head;
          continue;
        }

        const Quantity fill = (remQty < rQty) ? remQty : rQty;
        sink(resting.id, order.id, order.symbolId, absPrice, fill);

        const Quantity newRQty = rQty - fill;
        resting.quantity = newRQty;
        remQty -= fill;

        const uint32_t consumed = (newRQty == 0) ? 1U : 0U;
        head += consumed;
        active -= consumed;

        if (remQty == 0) {
          if (__builtin_expect(active == 0, 0)) {
            level.head = 0;
            level.tail = 0;
            level.activeCount = 0;
            book.clearLevelAndAdvanceBest(opp, matchPrice);
          } else {
            level.head = head;
            level.activeCount = active;
          }
          return;
        }
      }

      level.head = 0;
      level.tail = 0;
      level.activeCount = 0;
      oppBest = book.clearLevelAndAdvanceBest(opp, matchPrice);
    }

    if (__builtin_expect(!isMarket, 1)) {
      book.addResting(side, relPrice, -limitSigned, order.id, remQty);
    }
  }

  template <typename TradeSink>
  void matchBatch(OrderBook& book, const Order* __restrict__ orders,
                  size_t count, TradeSink&& sink) {
    PriceLevel* __restrict__ L0 = book.levels_[0].data();
    PriceLevel* __restrict__ L1 = book.levels_[1].data();
    OrderBook::OrderLocation* __restrict__ locP = book.idToLocationPtr_;
    size_t idCap = book.idTableCap_;
    const Price basePrice = book.basePrice_;
    int32_t b0 = book.bestSigned_[0];
    int32_t b1 = book.bestSigned_[1];
    OrderId maxId = book.maxOrderIdSeen_;

    constexpr size_t PREFETCH_DIST = 8;
    for (size_t i = 0; i < count; ++i) {
      if (i + PREFETCH_DIST < count) {
        __builtin_prefetch(&orders[i + PREFETCH_DIST], 0, 1);
      }

      const Order& order = orders[i];
      Quantity remQty = order.quantity;
      if (__builtin_expect(remQty == 0, 0)) continue;

      const uint32_t side = static_cast<uint32_t>(order.side);
      const OrderId orderId = order.id;
      const int32_t symId = order.symbolId;
      const bool isMarket =
          __builtin_expect(order.type == OrderType::Market, 0);

      int32_t relPrice = 0;
      int32_t limitSigned;
      if (__builtin_expect(!isMarket, 1)) {
        relPrice = static_cast<int32_t>(order.price - basePrice);
        if (__builtin_expect(
                static_cast<uint32_t>(relPrice) >=
                    static_cast<uint32_t>(OrderBook::MAX_PRICE),
                0)) {
          continue;
        }
        limitSigned = side ? -relPrice : relPrice;
      } else {
        limitSigned = side ? 0 : (OrderBook::MAX_PRICE - 1);
      }

      int32_t oppBest = side ? b0 : b1;
      PriceLevel* __restrict__ oppLevels = side ? L0 : L1;
      const uint32_t oppSide = side ^ 1U;

      while (oppBest <= limitSigned) {
        const int32_t matchPrice = side ? -oppBest : oppBest;
        PriceLevel& level = oppLevels[matchPrice];
        RestingOrder* __restrict__ ring = level.ring;
        const uint32_t mask = level.mask;
        uint32_t head = level.head;
        uint32_t active = level.activeCount;
        const Price absPrice = matchPrice + basePrice;

        while (active > 0) {
          RestingOrder& resting = ring[head & mask];
          const Quantity rQty = resting.quantity;
          if (__builtin_expect(rQty == 0, 0)) {
            ++head;
            continue;
          }

          const Quantity fill = (remQty < rQty) ? remQty : rQty;
          sink(resting.id, orderId, symId, absPrice, fill);

          const Quantity newRQty = rQty - fill;
          resting.quantity = newRQty;
          remQty -= fill;

          const uint32_t consumed = (newRQty == 0) ? 1U : 0U;
          head += consumed;
          active -= consumed;

          if (remQty == 0) {
            if (__builtin_expect(active == 0, 0)) {
              level.head = 0;
              level.tail = 0;
              level.activeCount = 0;
              oppBest = book.clearLevelAndAdvanceBestCold(oppSide, matchPrice);
              if (side)
                b0 = oppBest;
              else
                b1 = oppBest;
            } else {
              level.head = head;
              level.activeCount = active;
            }
            goto next_order;
          }
        }

        level.head = 0;
        level.tail = 0;
        level.activeCount = 0;
        oppBest = book.clearLevelAndAdvanceBestCold(oppSide, matchPrice);
        if (side)
          b0 = oppBest;
        else
          b1 = oppBest;
      }

      if (__builtin_expect(!isMarket, 1)) {
        if (__builtin_expect(orderId >= idCap, 0)) {
          book.growIdTable(orderId);
          locP = book.idToLocationPtr_;
          idCap = book.idTableCap_;
        }
        if (orderId > maxId) maxId = orderId;

        PriceLevel* __restrict__ ownLevels = side ? L1 : L0;
        PriceLevel& level = ownLevels[relPrice];
        if (__builtin_expect(level.ring == nullptr, 0)) {
          book.initLevel(level, side, relPrice);
        }
        const uint32_t used = level.tail - level.head;
        if (__builtin_expect(used > level.mask, 0)) {
          book.growLevel(level, side, relPrice);
        }

        const uint32_t pos = level.tail;
        RestingOrder& ro = level.ring[pos & level.mask];
        ro.id = orderId;
        ro.quantity = remQty;
        ro.accountId = 0;
        level.tail = pos + 1;

        const uint32_t prevActive = level.activeCount;
        level.activeCount = prevActive + 1;

        OrderBook::OrderLocation& loc = locP[orderId];
        loc.priceAndSide = (side << 31) | static_cast<uint32_t>(relPrice);
        loc.slot = pos;

        if (prevActive == 0) {
          book.masks_[side].setUnchecked(static_cast<size_t>(relPrice));
          if (side) {
            if (relPrice < b1) b1 = relPrice;
          } else {
            if (-relPrice < b0) b0 = -relPrice;
          }
        }
      }
    next_order:;
    }

    book.bestSigned_[0] = b0;
    book.bestSigned_[1] = b1;
    book.maxOrderIdSeen_ = maxId;
  }

  template <typename TradeSink>
  void processOpBatch(OrderBook& book, const EngineOp* __restrict__ ops,
                      size_t count, int32_t symId, TradeSink&& sink) {
    PriceLevel* __restrict__ L0 = book.levels_[0].data();
    PriceLevel* __restrict__ L1 = book.levels_[1].data();
    OrderBook::OrderLocation* __restrict__ locP = book.idToLocationPtr_;
    size_t idCap = book.idTableCap_;
    const Price basePrice = book.basePrice_;
    int32_t b0 = book.bestSigned_[0];
    int32_t b1 = book.bestSigned_[1];
    OrderId maxId = book.maxOrderIdSeen_;

    constexpr size_t PREFETCH_DIST = 8;
    for (size_t i = 0; i < count; ++i) {
      if (i + PREFETCH_DIST < count) {
        __builtin_prefetch(&ops[i + PREFETCH_DIST], 0, 1);
      }

      const EngineOp op = ops[i];
      if (op.kind == EngineOp::Cancel) {
        const uint32_t orderId = op.id;
        if (__builtin_expect(orderId >= idCap, 0)) continue;
        OrderBook::OrderLocation& loc = locP[orderId];
        const uint32_t pas = loc.priceAndSide;
        if (__builtin_expect(pas == OrderBook::OrderLocation::INVALID, 0)) {
          continue;
        }
        const uint32_t side = pas >> 31;
        const int32_t relPrice = static_cast<int32_t>(pas & 0x7FFFFFFFU);
        PriceLevel& level = (side ? L1 : L0)[relPrice];
        const uint32_t slot = loc.slot;
        loc.priceAndSide = OrderBook::OrderLocation::INVALID;

        if (__builtin_expect(
                level.ring == nullptr ||
                    static_cast<int32_t>(slot - level.head) < 0 ||
                    static_cast<int32_t>(level.tail - slot) <= 0,
                0)) {
          continue;
        }
        RestingOrder& ro = level.ring[slot & level.mask];
        if (__builtin_expect(ro.id != orderId || ro.quantity == 0, 0)) {
          continue;
        }
        ro.quantity = 0;
        const uint32_t newAct = level.activeCount - 1;
        level.activeCount = newAct;

        if (newAct == 0) {
          level.head = 0;
          level.tail = 0;
          const int32_t curSigned = side ? relPrice : -relPrice;
          if ((side ? b1 : b0) == curSigned) {
            const int32_t nb = book.clearLevelAndAdvanceBestCold(side, relPrice);
            if (side)
              b1 = nb;
            else
              b0 = nb;
          } else {
            book.masks_[side].clearUnchecked(static_cast<size_t>(relPrice));
          }
        } else if (slot == level.head) {
          uint32_t h = level.head + 1;
          while (h != level.tail && level.ring[h & level.mask].quantity == 0) {
            ++h;
          }
          level.head = h;
        }
        continue;
      }

      Quantity remQty = op.quantity;
      if (__builtin_expect(remQty == 0, 0)) continue;

      const uint32_t side = op.side;
      const OrderId orderId = op.id;
      const int32_t relPrice = static_cast<int32_t>(op.price - basePrice);
      if (__builtin_expect(
              static_cast<uint32_t>(relPrice) >=
                  static_cast<uint32_t>(OrderBook::MAX_PRICE),
              0)) {
        continue;
      }
      const int32_t limitSigned = side ? -relPrice : relPrice;

      int32_t oppBest = side ? b0 : b1;
      PriceLevel* __restrict__ oppLevels = side ? L0 : L1;
      const uint32_t oppSide = side ^ 1U;

      while (oppBest <= limitSigned) {
        const int32_t matchPrice = side ? -oppBest : oppBest;
        PriceLevel& level = oppLevels[matchPrice];
        RestingOrder* __restrict__ ring = level.ring;
        const uint32_t mask = level.mask;
        uint32_t head = level.head;
        uint32_t active = level.activeCount;
        const Price absPrice = matchPrice + basePrice;

        while (active > 0) {
          RestingOrder& resting = ring[head & mask];
          const Quantity rQty = resting.quantity;
          if (__builtin_expect(rQty == 0, 0)) {
            ++head;
            continue;
          }

          const Quantity fill = (remQty < rQty) ? remQty : rQty;
          sink(resting.id, orderId, symId, absPrice, fill);

          const Quantity newRQty = rQty - fill;
          resting.quantity = newRQty;
          remQty -= fill;

          const uint32_t consumed = (newRQty == 0) ? 1U : 0U;
          head += consumed;
          active -= consumed;

          if (remQty == 0) {
            if (__builtin_expect(active == 0, 0)) {
              level.head = 0;
              level.tail = 0;
              level.activeCount = 0;
              oppBest = book.clearLevelAndAdvanceBestCold(oppSide, matchPrice);
              if (side)
                b0 = oppBest;
              else
                b1 = oppBest;
            } else {
              level.head = head;
              level.activeCount = active;
            }
            goto next_op;
          }
        }

        level.head = 0;
        level.tail = 0;
        level.activeCount = 0;
        oppBest = book.clearLevelAndAdvanceBestCold(oppSide, matchPrice);
        if (side)
          b0 = oppBest;
        else
          b1 = oppBest;
      }

      if (__builtin_expect(orderId >= idCap, 0)) {
        book.growIdTable(orderId);
        locP = book.idToLocationPtr_;
        idCap = book.idTableCap_;
      }
      if (orderId > maxId) maxId = orderId;

      {
        PriceLevel* __restrict__ ownLevels = side ? L1 : L0;
        PriceLevel& level = ownLevels[relPrice];
        if (__builtin_expect(level.ring == nullptr, 0)) {
          book.initLevel(level, side, relPrice);
        }
        const uint32_t used = level.tail - level.head;
        if (__builtin_expect(used > level.mask, 0)) {
          book.growLevel(level, side, relPrice);
        }

        const uint32_t pos = level.tail;
        RestingOrder& ro = level.ring[pos & level.mask];
        ro.id = orderId;
        ro.quantity = remQty;
        ro.accountId = 0;
        level.tail = pos + 1;

        const uint32_t prevActive = level.activeCount;
        level.activeCount = prevActive + 1;

        OrderBook::OrderLocation& loc = locP[orderId];
        loc.priceAndSide = (side << 31) | static_cast<uint32_t>(relPrice);
        loc.slot = pos;

        if (prevActive == 0) {
          book.masks_[side].setUnchecked(static_cast<size_t>(relPrice));
          if (side) {
            if (relPrice < b1) b1 = relPrice;
          } else {
            if (-relPrice < b0) b0 = -relPrice;
          }
        }
      }
    next_op:;
    }

    book.bestSigned_[0] = b0;
    book.bestSigned_[1] = b1;
    book.maxOrderIdSeen_ = maxId;
  }

  template <typename TradeSink>
  void processOpBatchILP4(OrderBook* const books[4],
                          const EngineOp* const ops[4], size_t count,
                          const int32_t symIds[4], TradeSink&& sink) {
    PriceLevel* L0[4];
    PriceLevel* L1[4];
    OrderBook::OrderLocation* locP[4];
    size_t idCap[4];
    int32_t baseP[4];
    int32_t b0[4];
    int32_t b1[4];
    OrderId maxId[4];

    for (int k = 0; k < 4; ++k) {
      L0[k] = books[k]->levels_[0].data();
      L1[k] = books[k]->levels_[1].data();
      locP[k] = books[k]->idToLocationPtr_;
      idCap[k] = books[k]->idTableCap_;
      baseP[k] = static_cast<int32_t>(books[k]->basePrice_);
      b0[k] = books[k]->bestSigned_[0];
      b1[k] = books[k]->bestSigned_[1];
      maxId[k] = books[k]->maxOrderIdSeen_;
    }

    constexpr size_t PF = 8;
    for (size_t i = 0; i < count; ++i) {
      if (i + PF < count) {
        __builtin_prefetch(&ops[0][i + PF], 0, 1);
        __builtin_prefetch(&ops[1][i + PF], 0, 1);
        __builtin_prefetch(&ops[2][i + PF], 0, 1);
        __builtin_prefetch(&ops[3][i + PF], 0, 1);
      }

      const EngineOp op0 = ops[0][i];
      const EngineOp op1 = ops[1][i];
      const EngineOp op2 = ops[2][i];
      const EngineOp op3 = ops[3][i];
      const EngineOp curOps[4] = {op0, op1, op2, op3};

      alignas(16) int32_t relArr[4];
      alignas(16) int32_t limArr[4];
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
      const int32x4_t vPrices = {op0.price, op1.price, op2.price, op3.price};
      const int32x4_t vBase = vld1q_s32(baseP);
      const int32x4_t vRel = vsubq_s32(vPrices, vBase);
      const uint32x4_t vSide = {op0.side, op1.side, op2.side, op3.side};
      const uint32x4_t vIsSell = vtstq_u32(vSide, vdupq_n_u32(1));
      const int32x4_t vLim = vbslq_s32(vIsSell, vnegq_s32(vRel), vRel);
      vst1q_s32(relArr, vRel);
      vst1q_s32(limArr, vLim);
#else
      for (int k = 0; k < 4; ++k) {
        relArr[k] = curOps[k].price - baseP[k];
        limArr[k] = curOps[k].side ? -relArr[k] : relArr[k];
      }
#endif

      for (int k = 0; k < 4; ++k) {
        OrderBook& book = *books[k];
        const EngineOp& op = curOps[k];

        if (op.kind == EngineOp::Cancel) {
          const uint32_t orderId = op.id;
          if (__builtin_expect(orderId >= idCap[k], 0)) continue;
          OrderBook::OrderLocation& loc = locP[k][orderId];
          const uint32_t pas = loc.priceAndSide;
          if (__builtin_expect(pas == OrderBook::OrderLocation::INVALID, 0)) {
            continue;
          }
          const uint32_t side = pas >> 31;
          const int32_t relPrice = static_cast<int32_t>(pas & 0x7FFFFFFFU);
          PriceLevel& level = (side ? L1[k] : L0[k])[relPrice];
          const uint32_t slot = loc.slot;
          loc.priceAndSide = OrderBook::OrderLocation::INVALID;

          if (__builtin_expect(
                  level.ring == nullptr ||
                      static_cast<int32_t>(slot - level.head) < 0 ||
                      static_cast<int32_t>(level.tail - slot) <= 0,
                  0)) {
            continue;
          }
          RestingOrder& ro = level.ring[slot & level.mask];
          if (__builtin_expect(ro.id != orderId || ro.quantity == 0, 0)) {
            continue;
          }
          ro.quantity = 0;
          const uint32_t newAct = level.activeCount - 1;
          level.activeCount = newAct;

          if (newAct == 0) {
            level.head = 0;
            level.tail = 0;
            const int32_t curSigned = side ? relPrice : -relPrice;
            if ((side ? b1[k] : b0[k]) == curSigned) {
              const int32_t nb = book.clearLevelAndAdvanceBestCold(side, relPrice);
              if (side)
                b1[k] = nb;
              else
                b0[k] = nb;
            } else {
              book.masks_[side].clearUnchecked(static_cast<size_t>(relPrice));
            }
          } else if (slot == level.head) {
            uint32_t h = level.head + 1;
            while (h != level.tail &&
                   level.ring[h & level.mask].quantity == 0) {
              ++h;
            }
            level.head = h;
          }
          continue;
        }

        Quantity remQty = op.quantity;
        if (__builtin_expect(remQty == 0, 0)) continue;
        const int32_t relPrice = relArr[k];
        if (__builtin_expect(
                static_cast<uint32_t>(relPrice) >=
                    static_cast<uint32_t>(OrderBook::MAX_PRICE),
                0)) {
          continue;
        }
        const uint32_t side = op.side;
        const OrderId orderId = op.id;
        const int32_t limitSigned = limArr[k];
        int32_t oppBest = side ? b0[k] : b1[k];
        PriceLevel* oppLevels = side ? L0[k] : L1[k];
        const uint32_t oppSide = side ^ 1U;
        bool filledAll = false;

        while (oppBest <= limitSigned) {
          const int32_t matchPrice = side ? -oppBest : oppBest;
          PriceLevel& level = oppLevels[matchPrice];
          RestingOrder* __restrict__ ring = level.ring;
          const uint32_t mask = level.mask;
          uint32_t head = level.head;
          uint32_t active = level.activeCount;
          const Price absPrice = matchPrice + baseP[k];

          while (active > 0) {
            RestingOrder& resting = ring[head & mask];
            const Quantity rQty = resting.quantity;
            if (__builtin_expect(rQty == 0, 0)) {
              ++head;
              continue;
            }
            const Quantity fill = (remQty < rQty) ? remQty : rQty;
            sink(resting.id, orderId, symIds[k], absPrice, fill);
            const Quantity newRQty = rQty - fill;
            resting.quantity = newRQty;
            remQty -= fill;
            const uint32_t consumed = (newRQty == 0) ? 1U : 0U;
            head += consumed;
            active -= consumed;

            if (remQty == 0) {
              if (__builtin_expect(active == 0, 0)) {
                level.head = 0;
                level.tail = 0;
                level.activeCount = 0;
                oppBest = book.clearLevelAndAdvanceBestCold(oppSide, matchPrice);
                if (side)
                  b0[k] = oppBest;
                else
                  b1[k] = oppBest;
              } else {
                level.head = head;
                level.activeCount = active;
              }
              filledAll = true;
              break;
            }
          }
          if (filledAll) break;
          level.head = 0;
          level.tail = 0;
          level.activeCount = 0;
          oppBest = book.clearLevelAndAdvanceBestCold(oppSide, matchPrice);
          if (side)
            b0[k] = oppBest;
          else
            b1[k] = oppBest;
        }

        if (!filledAll) {
          if (__builtin_expect(orderId >= idCap[k], 0)) {
            book.growIdTable(orderId);
            locP[k] = book.idToLocationPtr_;
            idCap[k] = book.idTableCap_;
          }
          if (orderId > maxId[k]) maxId[k] = orderId;

          PriceLevel& level = (side ? L1[k] : L0[k])[relPrice];
          if (__builtin_expect(level.ring == nullptr, 0)) {
            book.initLevel(level, side, relPrice);
          }
          const uint32_t used = level.tail - level.head;
          if (__builtin_expect(used > level.mask, 0)) {
            book.growLevel(level, side, relPrice);
          }
          const uint32_t pos = level.tail;
          RestingOrder& ro = level.ring[pos & level.mask];
          ro.id = orderId;
          ro.quantity = remQty;
          ro.accountId = 0;
          level.tail = pos + 1;
          const uint32_t prevActive = level.activeCount;
          level.activeCount = prevActive + 1;

          OrderBook::OrderLocation& loc = locP[k][orderId];
          loc.priceAndSide = (side << 31) | static_cast<uint32_t>(relPrice);
          loc.slot = pos;

          if (prevActive == 0) {
            book.masks_[side].setUnchecked(static_cast<size_t>(relPrice));
            if (side) {
              if (relPrice < b1[k]) b1[k] = relPrice;
            } else {
              if (-relPrice < b0[k]) b0[k] = -relPrice;
            }
          }
        }
      }
    }

    for (int k = 0; k < 4; ++k) {
      books[k]->bestSigned_[0] = b0[k];
      books[k]->bestSigned_[1] = b1[k];
      books[k]->maxOrderIdSeen_ = maxId[k];
    }
  }

  template <typename CommandT, typename TradeSink>
  void matchCommandChunk(OrderBook& book, const CommandT* __restrict__ cmds,
                         size_t count, TradeSink&& sink) {
    PriceLevel* __restrict__ L0 = book.levels_[0].data();
    PriceLevel* __restrict__ L1 = book.levels_[1].data();
    OrderBook::OrderLocation* __restrict__ locP = book.idToLocationPtr_;
    size_t idCap = book.idTableCap_;
    const Price basePrice = book.basePrice_;
    int32_t b0 = book.bestSigned_[0];
    int32_t b1 = book.bestSigned_[1];
    OrderId maxId = book.maxOrderIdSeen_;

    constexpr size_t PREFETCH_DIST = 8;
    for (size_t i = 0; i < count; ++i) {
      if (i + PREFETCH_DIST < count) {
        __builtin_prefetch(&cmds[i + PREFETCH_DIST], 0, 1);
      }

      const CommandT& cmd = cmds[i];
      if (__builtin_expect(cmd.type != CommandT::Add, 0)) {
        book.bestSigned_[0] = b0;
        book.bestSigned_[1] = b1;
        book.maxOrderIdSeen_ = maxId;
        if (cmd.type == CommandT::Cancel) {
          book.cancelOrder(cmd.id);
        } else if (cmd.type == CommandT::Reduce) {
          book.reduceOrder(cmd.id, cmd.quantity);
        } else if (cmd.type == CommandT::Modify) {
          modifyOrder(book, cmd.id, cmd.price, cmd.quantity, cmd.symbolId, sink);
        }
        b0 = book.bestSigned_[0];
        b1 = book.bestSigned_[1];
        maxId = book.maxOrderIdSeen_;
        locP = book.idToLocationPtr_;
        idCap = book.idTableCap_;
        continue;
      }

      Quantity remQty = cmd.quantity;
      if (__builtin_expect(remQty == 0, 0)) continue;

      const uint32_t side = static_cast<uint32_t>(cmd.side);
      const OrderId orderId = cmd.id;
      const int32_t symId = cmd.symbolId;
      const bool isMarket =
          __builtin_expect(cmd.orderType == OrderType::Market, 0);

      int32_t relPrice = 0;
      int32_t limitSigned;
      if (__builtin_expect(!isMarket, 1)) {
        relPrice = static_cast<int32_t>(cmd.price - basePrice);
        if (__builtin_expect(
                static_cast<uint32_t>(relPrice) >=
                    static_cast<uint32_t>(OrderBook::MAX_PRICE),
                0)) {
          continue;
        }
        limitSigned = side ? -relPrice : relPrice;
      } else {
        limitSigned = side ? 0 : (OrderBook::MAX_PRICE - 1);
      }

      int32_t oppBest = side ? b0 : b1;
      PriceLevel* __restrict__ oppLevels = side ? L0 : L1;
      const uint32_t oppSide = side ^ 1U;

      while (oppBest <= limitSigned) {
        const int32_t matchPrice = side ? -oppBest : oppBest;
        PriceLevel& level = oppLevels[matchPrice];
        RestingOrder* __restrict__ ring = level.ring;
        const uint32_t mask = level.mask;
        uint32_t head = level.head;
        uint32_t active = level.activeCount;
        const Price absPrice = matchPrice + basePrice;

        while (active > 0) {
          RestingOrder& resting = ring[head & mask];
          const Quantity rQty = resting.quantity;
          if (__builtin_expect(rQty == 0, 0)) {
            ++head;
            continue;
          }

          const Quantity fill = (remQty < rQty) ? remQty : rQty;
          sink(resting.id, orderId, symId, absPrice, fill);

          const Quantity newRQty = rQty - fill;
          resting.quantity = newRQty;
          remQty -= fill;

          const uint32_t consumed = (newRQty == 0) ? 1U : 0U;
          head += consumed;
          active -= consumed;

          if (remQty == 0) {
            if (__builtin_expect(active == 0, 0)) {
              level.head = 0;
              level.tail = 0;
              level.activeCount = 0;
              oppBest = book.clearLevelAndAdvanceBest(oppSide, matchPrice);
              if (side)
                b0 = oppBest;
              else
                b1 = oppBest;
            } else {
              level.head = head;
              level.activeCount = active;
            }
            goto next_cmd;
          }
        }

        level.head = 0;
        level.tail = 0;
        level.activeCount = 0;
        oppBest = book.clearLevelAndAdvanceBest(oppSide, matchPrice);
        if (side)
          b0 = oppBest;
        else
          b1 = oppBest;
      }

      if (__builtin_expect(!isMarket, 1)) {
        if (__builtin_expect(orderId >= idCap, 0)) {
          book.growIdTable(orderId);
          locP = book.idToLocationPtr_;
          idCap = book.idTableCap_;
        }
        if (orderId > maxId) maxId = orderId;

        PriceLevel* __restrict__ ownLevels = side ? L1 : L0;
        PriceLevel& level = ownLevels[relPrice];
        if (__builtin_expect(level.ring == nullptr, 0)) {
          book.initLevel(level, side, relPrice);
        }
        const uint32_t used = level.tail - level.head;
        if (__builtin_expect(used > level.mask, 0)) {
          book.growLevel(level, side, relPrice);
        }

        const uint32_t pos = level.tail;
        RestingOrder& ro = level.ring[pos & level.mask];
        ro.id = orderId;
        ro.quantity = remQty;
        ro.accountId = 0;
        level.tail = pos + 1;

        const uint32_t prevActive = level.activeCount;
        level.activeCount = prevActive + 1;

        OrderBook::OrderLocation& loc = locP[orderId];
        loc.priceAndSide = (side << 31) | static_cast<uint32_t>(relPrice);
        loc.slot = pos;

        if (prevActive == 0) {
          book.masks_[side].setUnchecked(static_cast<size_t>(relPrice));
          if (side) {
            if (relPrice < b1) b1 = relPrice;
          } else {
            if (-relPrice < b0) b0 = -relPrice;
          }
        }
      }
    next_cmd:;
    }

    book.bestSigned_[0] = b0;
    book.bestSigned_[1] = b1;
    book.maxOrderIdSeen_ = maxId;
  }

  template <typename TradeSink>
  void matchEx(OrderBook& book, const Order& order, TradeSink&& sink) {
    Quantity remQty = order.quantity;
    if (__builtin_expect(remQty == 0, 0)) return;

    const uint32_t side = static_cast<uint32_t>(order.side);
    const uint32_t opp = side ^ 1U;
    const bool isMarket = (order.type == OrderType::Market);

    int32_t relPrice = 0;
    int32_t limitSigned;
    if (!isMarket) {
      relPrice = static_cast<int32_t>(order.price - book.basePrice_);
      if (static_cast<uint32_t>(relPrice) >=
          static_cast<uint32_t>(OrderBook::MAX_PRICE)) {
        return;
      }
      limitSigned = side ? -relPrice : relPrice;
    } else {
      limitSigned = side ? 0 : (OrderBook::MAX_PRICE - 1);
    }

    int32_t oppBest = book.bestSigned_[opp];

    if (order.tif == TimeInForce::PostOnly) {
      if (isMarket || oppBest <= limitSigned) return;
      book.addResting(side, relPrice, -limitSigned, order.id, remQty,
                      order.accountId);
      return;
    }

    if (order.tif == TimeInForce::FOK) {
      if (!book.hasSufficientLiquidity(opp, limitSigned, remQty)) return;
    }

    const bool checkStp =
        (order.stp != StpMode::None && order.accountId != 0);

    while (oppBest <= limitSigned) {
      const int32_t matchPrice = opp ? oppBest : -oppBest;
      PriceLevel& level = book.levels_[opp][matchPrice];
      RestingOrder* __restrict__ ring = level.ring;
      const uint32_t mask = level.mask;
      uint32_t head = level.head;
      uint32_t active = level.activeCount;
      const Price absPrice = matchPrice + book.basePrice_;

      while (active > 0) {
        RestingOrder& resting = ring[head & mask];
        const Quantity rQty = resting.quantity;
        if (rQty == 0) {
          ++head;
          continue;
        }

        if (checkStp && resting.accountId == order.accountId) {
          if (order.stp == StpMode::CancelNewest) {
            level.head = head;
            level.activeCount = active;
            return;
          }
          resting.quantity = 0;
          ++head;
          --active;
          if (order.stp == StpMode::CancelBoth) {
            if (active == 0) {
              level.head = 0;
              level.tail = 0;
              level.activeCount = 0;
              book.clearLevelAndAdvanceBestCold(opp, matchPrice);
            } else {
              level.head = head;
              level.activeCount = active;
            }
            return;
          }
          continue;
        }

        const Quantity fill = (remQty < rQty) ? remQty : rQty;
        sink(resting.id, order.id, order.symbolId, absPrice, fill);

        const Quantity newRQty = rQty - fill;
        resting.quantity = newRQty;
        remQty -= fill;

        if (newRQty == 0) {
          ++head;
          --active;
          if (!book.icebergs_.empty()) {
            auto it = book.icebergs_.find(resting.id);
            if (it != book.icebergs_.end() && it->second.hiddenQty > 0) {
              const Quantity repl =
                  std::min(it->second.sliceQty, it->second.hiddenQty);
              it->second.hiddenQty -= repl;
              const OrderId iceId = resting.id;
              const uint32_t iceAcct = resting.accountId;
              if (it->second.hiddenQty == 0) book.icebergs_.erase(it);
              level.head = head;
              level.activeCount = active;
              book.addResting(opp, matchPrice, opp ? matchPrice : -matchPrice,
                              iceId, repl, iceAcct);
              ring = level.ring;
              head = level.head;
              active = level.activeCount;
            }
          }
        }

        if (remQty == 0) {
          if (active == 0) {
            level.head = 0;
            level.tail = 0;
            level.activeCount = 0;
            book.clearLevelAndAdvanceBestCold(opp, matchPrice);
          } else {
            level.head = head;
            level.activeCount = active;
          }
          return;
        }
      }

      level.head = 0;
      level.tail = 0;
      level.activeCount = 0;
      oppBest = book.clearLevelAndAdvanceBestCold(opp, matchPrice);
    }

    if (!isMarket && order.tif == TimeInForce::GTC && remQty > 0) {
      if (order.displayQty > 0 && order.displayQty < remQty) {
        book.addResting(side, relPrice, -limitSigned, order.id,
                        order.displayQty, order.accountId);
        book.icebergs_[order.id] = OrderBook::IcebergState{
            order.displayQty, remQty - order.displayQty};
      } else {
        book.addResting(side, relPrice, -limitSigned, order.id, remQty,
                        order.accountId);
      }
    }
  }

  template <typename TradeSink>
  void matchWithTriggers(OrderBook& book, const Order& order,
                         TradeSink&& sink) {
    if (order.stopPrice > 0) {
      if (order.side == OrderSide::Buy) {
        book.stopBuys_.push_back(order);
      } else {
        book.stopSells_.push_back(order);
      }
      return;
    }

    std::vector<Order> pending;
    pending.push_back(order);

    for (size_t idx = 0; idx < pending.size(); ++idx) {
      bool traded = false;
      Price lastTradePrice = 0;
      matchEx(book, pending[idx],
              [&](OrderId m, OrderId t, int32_t sym, Price p, Quantity q) {
                traded = true;
                lastTradePrice = p;
                sink(m, t, sym, p, q);
              });

      if (!traded) continue;

      if (!book.stopBuys_.empty()) {
        std::vector<Order> keep;
        for (auto& so : book.stopBuys_) {
          if (lastTradePrice >= so.stopPrice) {
            so.stopPrice = 0;
            pending.push_back(so);
          } else {
            keep.push_back(so);
          }
        }
        book.stopBuys_.swap(keep);
      }
      if (!book.stopSells_.empty()) {
        std::vector<Order> keep;
        for (auto& so : book.stopSells_) {
          if (lastTradePrice <= so.stopPrice) {
            so.stopPrice = 0;
            pending.push_back(so);
          } else {
            keep.push_back(so);
          }
        }
        book.stopSells_.swap(keep);
      }
    }
  }

  template <typename TradeSink>
  bool modifyOrder(OrderBook& book, OrderId orderId, Price newPrice,
                   Quantity newQty, int32_t symId, TradeSink&& sink,
                   StpMode stp = StpMode::None) {
    uint32_t side = 0;
    Price oldPrice = 0;
    Quantity oldQty = 0;
    uint32_t accountId = 0;
    if (!book.getActiveOrderInfo(orderId, side, oldPrice, oldQty, accountId)) {
      return false;
    }
    if (newQty == 0) {
      book.cancelOrder(orderId);
      return true;
    }
    if (newPrice == oldPrice && newQty <= oldQty) {
      return book.amendQuantityInPlace(orderId, newQty);
    }

    OrderBook::CancelledOrderInfo info = book.cancelOrderDetailed(orderId);
    if (!info.found) return false;
    Order replacement(orderId, 0, symId, static_cast<OrderSide>(info.side),
                      OrderType::Limit, newPrice, newQty, info.accountId,
                      TimeInForce::GTC, stp);
    matchEx(book, replacement, sink);
    return true;
  }

  void match(OrderBook& book, Order& incoming,
             std::vector<Trade>& trades) override {
    auto sink = [&trades](OrderId maker, OrderId taker, int32_t sym, Price p,
                          Quantity q) {
      trades.emplace_back(maker, taker, sym, p, q);
    };
    if (__builtin_expect(
            incoming.tif == TimeInForce::GTC && incoming.stp == StpMode::None,
            1)) {
      matchFast(book, incoming, sink);
    } else {
      matchEx(book, incoming, sink);
    }
  }
};
