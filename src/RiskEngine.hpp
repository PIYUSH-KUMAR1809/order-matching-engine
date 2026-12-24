#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <vector>

#include "Order.hpp"

struct RiskConfig {
  Quantity maxOrderQty = 1000000;
  int64_t maxNotional = 100000000000LL;
  uint32_t priceCollarBps = 0;
  int64_t maxAccountPosition = 10000000;
};

enum class RiskRejectReason : uint8_t {
  Ok = 0,
  KillSwitchActive = 1,
  InvalidQuantity = 2,
  MaxOrderQtyExceeded = 3,
  MaxNotionalExceeded = 4,
  PriceCollarBreached = 5,
  AccountPositionLimitExceeded = 6
};

class RiskEngine {
 public:
  explicit RiskEngine(RiskConfig config = {}, size_t initialAccounts = 65536)
      : config_(config), positions_(initialAccounts, 0) {}

  RiskRejectReason checkOrder(const Order& order,
                              Price referencePrice = 0) const {
    if (__builtin_expect(killSwitch_.load(std::memory_order_relaxed), 0)) {
      return RiskRejectReason::KillSwitchActive;
    }
    if (__builtin_expect(order.quantity == 0, 0)) {
      return RiskRejectReason::InvalidQuantity;
    }
    if (__builtin_expect(order.quantity > config_.maxOrderQty, 0)) {
      return RiskRejectReason::MaxOrderQtyExceeded;
    }

    if (order.type == OrderType::Limit) {
      if (referencePrice > 0 && config_.priceCollarBps > 0) {
        const __int128 diff =
            static_cast<__int128>(order.price) -
            static_cast<__int128>(referencePrice);
        const __int128 absDiff = (diff < 0) ? -diff : diff;
        const __int128 limit =
            static_cast<__int128>(referencePrice) *
            static_cast<__int128>(config_.priceCollarBps);
        if (absDiff * 10000 > limit) {
          return RiskRejectReason::PriceCollarBreached;
        }
      }
      if (order.price > 0) {
        const __int128 notional =
            static_cast<__int128>(order.price) *
            static_cast<__int128>(order.quantity);
        if (notional > static_cast<__int128>(config_.maxNotional)) {
          return RiskRejectReason::MaxNotionalExceeded;
        }
      }
    }

    const int64_t currentPos = getPosition(order.accountId);
    const int64_t signedQty = (order.side == OrderSide::Buy)
                                  ? static_cast<int64_t>(order.quantity)
                                  : -static_cast<int64_t>(order.quantity);
    const int64_t projected = currentPos + signedQty;
    const int64_t absProjected = (projected < 0) ? -projected : projected;
    if (absProjected > config_.maxAccountPosition) {
      return RiskRejectReason::AccountPositionLimitExceeded;
    }

    return RiskRejectReason::Ok;
  }

  void onFill(uint32_t buyAccount, uint32_t sellAccount, Quantity qty) {
    ensureAccount(buyAccount);
    ensureAccount(sellAccount);
    positions_[buyAccount] += static_cast<int64_t>(qty);
    positions_[sellAccount] -= static_cast<int64_t>(qty);
  }

  void triggerKillSwitch() {
    killSwitch_.store(true, std::memory_order_release);
  }

  void resetKillSwitch() {
    killSwitch_.store(false, std::memory_order_release);
  }

  bool isKillSwitchActive() const {
    return killSwitch_.load(std::memory_order_acquire);
  }

  int64_t getPosition(uint32_t accountId) const {
    return (accountId < positions_.size()) ? positions_[accountId] : 0;
  }

  void setConfig(RiskConfig config) { config_ = config; }
  const RiskConfig& getConfig() const { return config_; }

 private:
  void ensureAccount(uint32_t accountId) {
    if (__builtin_expect(accountId >= positions_.size(), 0)) {
      positions_.resize(static_cast<size_t>(accountId) * 2 + 1024, 0);
    }
  }

  RiskConfig config_;
  std::vector<int64_t> positions_;
  std::atomic<bool> killSwitch_{false};
};
