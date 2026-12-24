#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include "../Order.hpp"
#include "../OrderBook.hpp"

namespace protocols {
namespace fix {

inline uint8_t computeChecksum(std::string_view data) {
  uint32_t sum = 0;
  for (unsigned char c : data) sum += c;
  return static_cast<uint8_t>(sum & 0xFFU);
}

inline uint64_t hashSymbol(std::string_view sv) {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : sv) {
    h ^= c;
    h *= 1099511628211ULL;
  }
  return h;
}

inline bool parseNewOrderSingle(std::string_view msg, Order& out,
                                double priceScale = 100.0) {
  bool isNewOrder = false;
  out = Order{};
  out.type = OrderType::Limit;
  out.tif = TimeInForce::GTC;

  size_t pos = 0;
  while (pos < msg.size()) {
    size_t end = msg.find_first_of("\x01|", pos);
    if (end == std::string_view::npos) end = msg.size();
    const std::string_view field = msg.substr(pos, end - pos);
    pos = end + 1;

    const size_t eq = field.find('=');
    if (eq == std::string_view::npos || eq == 0) continue;
    const std::string_view tag = field.substr(0, eq);
    const std::string_view val = field.substr(eq + 1);
    if (val.empty()) continue;

    if (tag == "35") {
      if (val == "D") isNewOrder = true;
    } else if (tag == "11") {
      std::string tmp(val);
      out.clientOrderId = std::strtoull(tmp.c_str(), nullptr, 10);
      if (out.id == 0) out.id = out.clientOrderId;
    } else if (tag == "55") {
      out.symbolId = static_cast<int32_t>(hashSymbol(val) & 0x7FFFU);
    } else if (tag == "54") {
      out.side = (val[0] == '2') ? OrderSide::Sell : OrderSide::Buy;
    } else if (tag == "38") {
      std::string tmp(val);
      out.quantity = static_cast<Quantity>(std::strtoul(tmp.c_str(), nullptr, 10));
    } else if (tag == "40") {
      out.type = (val[0] == '1') ? OrderType::Market : OrderType::Limit;
    } else if (tag == "44") {
      std::string tmp(val);
      out.price =
          static_cast<Price>(std::llround(std::strtod(tmp.c_str(), nullptr) * priceScale));
    } else if (tag == "59") {
      if (val[0] == '3')
        out.tif = TimeInForce::IOC;
      else if (val[0] == '4')
        out.tif = TimeInForce::FOK;
      else
        out.tif = TimeInForce::GTC;
    } else if (tag == "1") {
      std::string tmp(val);
      out.accountId = static_cast<uint32_t>(std::strtoul(tmp.c_str(), nullptr, 10));
    }
  }
  return isNewOrder && out.quantity > 0;
}

inline size_t encodeExecutionReport(const Trade& trade, uint64_t execId,
                                    char* outBuf, size_t cap,
                                    char delim = '\x01') {
  if (!outBuf || cap < 160) return 0;
  char body[256];
  const int bodyLen = std::snprintf(
      body, sizeof(body),
      "35=8%c17=%llu%c11=%llu%c37=%llu%c150=F%c39=2%c32=%u%c31=%lld%c",
      delim, static_cast<unsigned long long>(execId), delim,
      static_cast<unsigned long long>(trade.takerOrderId), delim,
      static_cast<unsigned long long>(trade.makerOrderId), delim, delim, delim,
      trade.quantity, delim, static_cast<long long>(trade.price), delim);
  if (bodyLen <= 0 || static_cast<size_t>(bodyLen) >= sizeof(body)) return 0;

  char prefix[288];
  const int prefixLen = std::snprintf(
      prefix, sizeof(prefix), "8=FIX.4.4%c9=%d%c%s", delim, bodyLen, delim, body);
  if (prefixLen <= 0 || static_cast<size_t>(prefixLen) + 8 >= cap) return 0;

  const uint8_t csum =
      computeChecksum(std::string_view(prefix, static_cast<size_t>(prefixLen)));
  const int total = std::snprintf(outBuf, cap, "%s10=%03u%c", prefix,
                                  static_cast<unsigned>(csum), delim);
  return (total > 0) ? static_cast<size_t>(total) : 0;
}

}
}
