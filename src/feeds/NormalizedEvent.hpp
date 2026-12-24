#pragma once

#include <cstdint>

#include "../Order.hpp"

enum class ExchangeVenue : uint8_t {
  NasdaqItch50 = 0,
  CmeMdp3 = 1,
  Binance = 2,
  Coinbase = 3
};

enum class MarketEventKind : uint8_t {
  Add = 0,
  Cancel = 1,
  Reduce = 2,
  Modify = 3,
  Trade = 4
};

struct NormalizedEvent {
  uint64_t timestampNs = 0;
  uint64_t orderId = 0;
  int64_t price = 0;
  uint32_t quantity = 0;
  uint32_t instrumentId = 0;
  ExchangeVenue venue = ExchangeVenue::NasdaqItch50;
  MarketEventKind kind = MarketEventKind::Add;
  OrderSide side = OrderSide::Buy;
  uint8_t pad = 0;
};
static_assert(sizeof(NormalizedEvent) == 40,
              "NormalizedEvent must be 40 bytes");
