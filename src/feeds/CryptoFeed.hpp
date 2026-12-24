#pragma once

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

#include "NormalizedEvent.hpp"

namespace feeds {
namespace crypto {

inline uint64_t fnv1a64(std::string_view sv) {
  uint64_t h = 14695981039346656037ULL;
  for (char c : sv) {
    h ^= static_cast<uint64_t>(static_cast<unsigned char>(c));
    h *= 1099511628211ULL;
  }
  return h;
}

inline std::string_view extractJsonString(std::string_view json,
                                          std::string_view key) {
  const std::string needle = "\"" + std::string(key) + "\"";
  size_t pos = json.find(needle);
  if (pos == std::string_view::npos) return {};
  pos = json.find(':', pos + needle.size());
  if (pos == std::string_view::npos) return {};
  pos = json.find('"', pos + 1);
  if (pos == std::string_view::npos) return {};
  const size_t end = json.find('"', pos + 1);
  if (end == std::string_view::npos) return {};
  return json.substr(pos + 1, end - pos - 1);
}

inline int64_t parseFixedInt(std::string_view sv, double scale) {
  if (sv.empty()) return 0;
  std::string tmp(sv);
  return static_cast<int64_t>(std::llround(std::strtod(tmp.c_str(), nullptr) * scale));
}

inline bool parseCoinbaseL3Json(std::string_view json, NormalizedEvent& out,
                                double priceScale = 100.0,
                                double qtyScale = 10000.0) {
  const std::string_view type = extractJsonString(json, "type");
  if (type.empty()) return false;

  out = NormalizedEvent{};
  out.venue = ExchangeVenue::Coinbase;

  const std::string_view side = extractJsonString(json, "side");
  out.side = (side == "sell") ? OrderSide::Sell : OrderSide::Buy;

  const std::string_view orderId =
      (type == "match") ? extractJsonString(json, "maker_order_id")
                        : extractJsonString(json, "order_id");
  out.orderId = fnv1a64(orderId);
  out.price = parseFixedInt(extractJsonString(json, "price"), priceScale);

  const std::string_view product = extractJsonString(json, "product_id");
  out.instrumentId = static_cast<uint32_t>(fnv1a64(product));

  if (type == "open") {
    out.kind = MarketEventKind::Add;
    out.quantity = static_cast<uint32_t>(
        parseFixedInt(extractJsonString(json, "remaining_size"), qtyScale));
    return true;
  }
  if (type == "done") {
    out.kind = MarketEventKind::Cancel;
    out.quantity = static_cast<uint32_t>(
        parseFixedInt(extractJsonString(json, "remaining_size"), qtyScale));
    return true;
  }
  if (type == "match") {
    out.kind = MarketEventKind::Trade;
    out.quantity = static_cast<uint32_t>(
        parseFixedInt(extractJsonString(json, "size"), qtyScale));
    return true;
  }
  if (type == "change") {
    out.kind = MarketEventKind::Modify;
    out.quantity = static_cast<uint32_t>(
        parseFixedInt(extractJsonString(json, "new_size"), qtyScale));
    return true;
  }
  return false;
}

inline bool parseBinanceCsvLine(std::string_view line, NormalizedEvent& out,
                                double priceScale = 100.0,
                                double qtyScale = 10000.0) {
  if (line.empty()) return false;
  std::string_view fields[6];
  size_t count = 0;
  size_t start = 0;
  while (start < line.size() && count < 6) {
    const size_t comma = line.find(',', start);
    if (comma == std::string_view::npos) {
      fields[count++] = line.substr(start);
      break;
    }
    fields[count++] = line.substr(start, comma - start);
    start = comma + 1;
  }
  if (count < 5) return false;

  out = NormalizedEvent{};
  out.venue = ExchangeVenue::Binance;
  std::string tsStr(fields[0]);
  out.timestampNs = std::strtoull(tsStr.c_str(), nullptr, 10);

  if (fields[1] == "A") {
    out.kind = MarketEventKind::Add;
  } else if (fields[1] == "C") {
    out.kind = MarketEventKind::Cancel;
  } else if (fields[1] == "T") {
    out.kind = MarketEventKind::Trade;
  } else {
    return false;
  }

  out.side = (fields[2] == "S") ? OrderSide::Sell : OrderSide::Buy;
  out.price = parseFixedInt(fields[3], priceScale);
  const int64_t q = parseFixedInt(fields[4], qtyScale);
  out.quantity = (q > 0) ? static_cast<uint32_t>(q) : 1U;
  if (count == 6 && !fields[5].empty()) {
    std::string idStr(fields[5]);
    out.orderId = std::strtoull(idStr.c_str(), nullptr, 10);
  }
  return true;
}

}
}
