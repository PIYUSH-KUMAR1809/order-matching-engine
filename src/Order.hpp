#pragma once

#include <cstdint>
#include <cstring>

enum class OrderSide : uint8_t { Buy = 0, Sell = 1 };

enum class OrderType : uint8_t { Limit = 0, Market = 1 };

enum class TimeInForce : uint8_t { GTC = 0, IOC = 1, FOK = 2, PostOnly = 3 };

enum class StpMode : uint8_t {
  None = 0,
  CancelNewest = 1,
  CancelOldest = 2,
  CancelBoth = 3
};

using OrderId = uint64_t;
using Price = int64_t;
using Quantity = uint32_t;

struct RestingOrder {
  OrderId id;
  Quantity quantity;
  uint32_t accountId;
};
static_assert(sizeof(RestingOrder) == 16, "RestingOrder must be 16 bytes");

struct Order {
  OrderId id;
  Price price;
  uint64_t clientOrderId;
  int32_t symbolId;
  Quantity quantity;
  OrderSide side;
  OrderType type;
  bool active = true;
  uint8_t pad_ = 0;
  uint32_t accountId = 0;
  TimeInForce tif = TimeInForce::GTC;
  StpMode stp = StpMode::None;
  Quantity displayQty = 0;
  Price stopPrice = 0;

  Order() = default;

  Order(OrderId id, uint64_t clientOrderId, int32_t symbolId, OrderSide side,
        OrderType type, Price price, Quantity quantity, uint32_t accountId = 0,
        TimeInForce tif = TimeInForce::GTC, StpMode stp = StpMode::None,
        Quantity displayQty = 0, Price stopPrice = 0)
      : id(id),
        price(price),
        clientOrderId(clientOrderId),
        symbolId(symbolId),
        quantity(quantity),
        side(side),
        type(type),
        accountId(accountId),
        tif(tif),
        stp(stp),
        displayQty(displayQty),
        stopPrice(stopPrice) {}
};
