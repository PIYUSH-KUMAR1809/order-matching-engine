#include "OrderBook.hpp"

#include <algorithm>
#include <iostream>

OrderBook::OrderBook() : masks_{PriceBitset(MAX_PRICE), PriceBitset(MAX_PRICE)} {
  levels_[0].resize(MAX_PRICE);
  levels_[1].resize(MAX_PRICE);

  idToLocation_.resize(INITIAL_ID_CAP);
  idToLocationPtr_ = idToLocation_.data();
  idTableCap_ = idToLocation_.size();
  allocatedLevels_.reserve(4096);
}

void OrderBook::initLevel(PriceLevel& level, uint32_t side, int32_t relPrice) {
  level.ring = arena_.alloc(INITIAL_LEVEL_CAP);
  level.head = 0;
  level.tail = 0;
  level.mask = INITIAL_LEVEL_CAP - 1;
  level.activeCount = 0;
  allocatedLevels_.push_back((side << 31) | static_cast<uint32_t>(relPrice));
}

void OrderBook::growLevel(PriceLevel& level, uint32_t side, int32_t relPrice) {
  const uint32_t oldCap = level.mask + 1;
  const uint32_t newCap =
      (level.activeCount * 2 >= oldCap) ? (oldCap * 2) : oldCap;
  RestingOrder* newRing = arena_.alloc(newCap);
  uint32_t newTail = 0;
  const uint32_t priceAndSide = (side << 31) | static_cast<uint32_t>(relPrice);

  for (uint32_t idx = level.head; idx != level.tail; ++idx) {
    const RestingOrder& ro = level.ring[idx & level.mask];
    if (ro.quantity > 0) {
      newRing[newTail] = ro;
      if (ro.id < idTableCap_) {
        idToLocationPtr_[ro.id].priceAndSide = priceAndSide;
        idToLocationPtr_[ro.id].slot = newTail;
      }
      ++newTail;
    }
  }

  level.ring = newRing;
  level.head = 0;
  level.tail = newTail;
  level.mask = newCap - 1;
}

void OrderBook::growIdTable(OrderId id) {
  size_t newCap = std::max(idTableCap_ * 2, static_cast<size_t>(id) + 1024);
  idToLocation_.resize(newCap);
  idToLocationPtr_ = idToLocation_.data();
  idTableCap_ = newCap;
}

void OrderBook::addOrder(const Order& order) {
  if (order.quantity == 0) return;
  const uint32_t side = static_cast<uint32_t>(order.side);
  const int32_t relPrice = static_cast<int32_t>(order.price - basePrice_);
  const int32_t negLimitSigned = side ? relPrice : -relPrice;
  addResting(side, relPrice, negLimitSigned, order.id, order.quantity,
             order.accountId);
}

void OrderBook::cancelOrder(OrderId orderId) {
  (void)cancelOrderReturnSide(orderId);
}

uint32_t OrderBook::cancelOrderReturnSide(OrderId orderId) {
  CancelledOrderInfo info = cancelOrderDetailed(orderId);
  return info.found ? info.side : 2U;
}

OrderBook::CancelledOrderInfo OrderBook::cancelOrderDetailed(OrderId orderId) {
  CancelledOrderInfo info;
  if (__builtin_expect(orderId >= idTableCap_, 0)) return info;

  OrderLocation& loc = idToLocationPtr_[orderId];
  const uint32_t pas = loc.priceAndSide;
  if (__builtin_expect(pas == OrderLocation::INVALID, 0)) return info;

  const uint32_t side = pas >> 31;
  const int32_t relPrice = static_cast<int32_t>(pas & 0x7FFFFFFFU);
  PriceLevel& level = levels_[side][relPrice];

  const uint32_t slot = loc.slot;
  loc.priceAndSide = OrderLocation::INVALID;

  if (__builtin_expect(
          level.ring == nullptr || static_cast<int32_t>(slot - level.head) < 0 ||
              static_cast<int32_t>(level.tail - slot) <= 0,
          0)) {
    return info;
  }

  RestingOrder& ro = level.ring[slot & level.mask];
  if (__builtin_expect(ro.id != orderId || ro.quantity == 0, 0)) {
    return info;
  }

  info.found = true;
  info.side = side;
  info.relPrice = relPrice;
  info.quantity = ro.quantity;
  info.accountId = ro.accountId;

  ro.quantity = 0;
  --level.activeCount;
  if (!icebergs_.empty()) icebergs_.erase(orderId);

  if (level.activeCount == 0) {
    level.head = 0;
    level.tail = 0;
    const int32_t curSigned = side ? relPrice : -relPrice;
    if (bestSigned_[side] == curSigned) {
      clearLevelAndAdvanceBest(side, relPrice);
    } else {
      masks_[side].clearUnchecked(static_cast<size_t>(relPrice));
    }
  } else if (slot == level.head) {
    uint32_t h = level.head + 1;
    while (h != level.tail && level.ring[h & level.mask].quantity == 0) {
      ++h;
    }
    level.head = h;
  }
  return info;
}

bool OrderBook::getActiveOrderInfo(OrderId orderId, uint32_t& outSide,
                                   Price& outPrice, Quantity& outQty,
                                   uint32_t& outAccountId) const {
  if (__builtin_expect(orderId >= idTableCap_, 0)) return false;
  const OrderLocation& loc = idToLocationPtr_[orderId];
  const uint32_t pas = loc.priceAndSide;
  if (pas == OrderLocation::INVALID) return false;

  const uint32_t side = pas >> 31;
  const int32_t relPrice = static_cast<int32_t>(pas & 0x7FFFFFFFU);
  const PriceLevel& level = levels_[side][relPrice];
  if (level.ring == nullptr || static_cast<int32_t>(loc.slot - level.head) < 0 ||
      static_cast<int32_t>(level.tail - loc.slot) <= 0) {
    return false;
  }
  const RestingOrder& ro = level.ring[loc.slot & level.mask];
  if (ro.id != orderId || ro.quantity == 0) return false;

  outSide = side;
  outPrice = basePrice_ + relPrice;
  outQty = ro.quantity;
  outAccountId = ro.accountId;
  return true;
}

uint64_t OrderBook::getQueueAhead(OrderId orderId) const {
  if (__builtin_expect(orderId >= idTableCap_, 0)) return UINT64_MAX;
  const OrderLocation& loc = idToLocationPtr_[orderId];
  const uint32_t pas = loc.priceAndSide;
  if (pas == OrderLocation::INVALID) return UINT64_MAX;

  const uint32_t side = pas >> 31;
  const int32_t relPrice = static_cast<int32_t>(pas & 0x7FFFFFFFU);
  const PriceLevel& level = levels_[side][relPrice];
  if (level.ring == nullptr || static_cast<int32_t>(loc.slot - level.head) < 0 ||
      static_cast<int32_t>(level.tail - loc.slot) <= 0) {
    return UINT64_MAX;
  }
  const RestingOrder& target = level.ring[loc.slot & level.mask];
  if (target.id != orderId || target.quantity == 0) return UINT64_MAX;

  uint64_t ahead = 0;
  for (uint32_t idx = level.head; idx != loc.slot; ++idx) {
    ahead += level.ring[idx & level.mask].quantity;
  }
  return ahead;
}

bool OrderBook::amendQuantityInPlace(OrderId orderId, Quantity newQty) {
  if (newQty == 0) {
    cancelOrder(orderId);
    return true;
  }
  if (__builtin_expect(orderId >= idTableCap_, 0)) return false;
  const OrderLocation& loc = idToLocationPtr_[orderId];
  const uint32_t pas = loc.priceAndSide;
  if (pas == OrderLocation::INVALID) return false;

  const uint32_t side = pas >> 31;
  const int32_t relPrice = static_cast<int32_t>(pas & 0x7FFFFFFFU);
  PriceLevel& level = levels_[side][relPrice];
  if (level.ring == nullptr || static_cast<int32_t>(loc.slot - level.head) < 0 ||
      static_cast<int32_t>(level.tail - loc.slot) <= 0) {
    return false;
  }
  RestingOrder& ro = level.ring[loc.slot & level.mask];
  if (ro.id != orderId || ro.quantity == 0) return false;
  if (newQty <= ro.quantity) {
    ro.quantity = newQty;
    return true;
  }
  return false;
}

bool OrderBook::hasSufficientLiquidity(uint32_t oppSide, int32_t limitSigned,
                                       Quantity neededQty) const {
  int32_t oppBest = bestSigned_[oppSide];
  uint64_t accumulated = 0;

  while (oppBest <= limitSigned) {
    const int32_t matchPrice = oppSide ? oppBest : -oppBest;
    const PriceLevel& level = levels_[oppSide][matchPrice];
    if (level.ring != nullptr && level.activeCount > 0) {
      for (uint32_t idx = level.head; idx != level.tail; ++idx) {
        const Quantity q = level.ring[idx & level.mask].quantity;
        if (q > 0) {
          accumulated += q;
          if (accumulated >= neededQty) return true;
        }
      }
    }

    if (oppSide != 0) {
      const size_t next =
          masks_[1].findFirstSetUnchecked(static_cast<size_t>(matchPrice + 1));
      oppBest = (next >= static_cast<size_t>(MAX_PRICE))
                    ? MAX_PRICE
                    : static_cast<int32_t>(next);
    } else {
      if (matchPrice == 0) break;
      const size_t next = masks_[0].findFirstSetDownUnchecked(
          static_cast<size_t>(matchPrice - 1));
      oppBest = (next >= static_cast<size_t>(MAX_PRICE))
                    ? 1
                    : -static_cast<int32_t>(next);
    }
  }
  return false;
}

void OrderBook::reduceOrder(OrderId orderId, Quantity cancelQty) {
  if (__builtin_expect(orderId >= idTableCap_ || cancelQty == 0, 0)) return;

  OrderLocation& loc = idToLocationPtr_[orderId];
  const uint32_t pas = loc.priceAndSide;
  if (__builtin_expect(pas == OrderLocation::INVALID, 0)) return;

  const uint32_t side = pas >> 31;
  const int32_t relPrice = static_cast<int32_t>(pas & 0x7FFFFFFFU);
  PriceLevel& level = levels_[side][relPrice];

  const uint32_t slot = loc.slot;
  if (__builtin_expect(
          level.ring == nullptr || static_cast<int32_t>(slot - level.head) < 0 ||
              static_cast<int32_t>(level.tail - slot) <= 0,
          0)) {
    loc.priceAndSide = OrderLocation::INVALID;
    return;
  }

  RestingOrder& ro = level.ring[slot & level.mask];
  if (__builtin_expect(ro.id != orderId || ro.quantity == 0, 0)) {
    loc.priceAndSide = OrderLocation::INVALID;
    return;
  }

  if (cancelQty < ro.quantity) {
    ro.quantity -= cancelQty;
    return;
  }

  ro.quantity = 0;
  loc.priceAndSide = OrderLocation::INVALID;
  --level.activeCount;

  if (level.activeCount == 0) {
    level.head = 0;
    level.tail = 0;
    const int32_t curSigned = side ? relPrice : -relPrice;
    if (bestSigned_[side] == curSigned) {
      clearLevelAndAdvanceBest(side, relPrice);
    } else {
      masks_[side].clearUnchecked(static_cast<size_t>(relPrice));
    }
  } else if (slot == level.head) {
    uint32_t h = level.head + 1;
    while (h != level.tail && level.ring[h & level.mask].quantity == 0) {
      ++h;
    }
    level.head = h;
  }
}

int32_t OrderBook::clearLevelAndAdvanceBestCold(uint32_t bookSide,
                                                 int32_t relPrice) {
  return clearLevelAndAdvanceBest(bookSide, relPrice);
}

void OrderBook::reset() {
  for (uint32_t pas : allocatedLevels_) {
    const uint32_t side = pas >> 31;
    const uint32_t relPrice = pas & 0x7FFFFFFFU;
    levels_[side][relPrice] = PriceLevel{};
  }
  allocatedLevels_.clear();

  arena_.reset();
  masks_[0].clearAll();
  masks_[1].clearAll();
  bestSigned_[0] = 1;
  bestSigned_[1] = MAX_PRICE;

  if (maxOrderIdSeen_ > 0 || idToLocation_[0].priceAndSide != OrderLocation::INVALID) {
    const size_t end = std::min(static_cast<size_t>(maxOrderIdSeen_) + 1, idTableCap_);
    std::fill_n(idToLocation_.data(), end, OrderLocation{});
    maxOrderIdSeen_ = 0;
  }
  icebergs_.clear();
  stopBuys_.clear();
  stopSells_.clear();
}

void OrderBook::printBook() const {
  size_t count = 0;
  for (uint32_t pas : allocatedLevels_) {
    count += levels_[pas >> 31][pas & 0x7FFFFFFFU].activeCount;
  }
  std::cout << "OrderBook Active Orders: " << count << "\n";
}
