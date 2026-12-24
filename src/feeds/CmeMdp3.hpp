#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "NormalizedEvent.hpp"

namespace feeds {
namespace cme {

inline uint16_t readLE16(const uint8_t* p) {
  uint16_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

inline uint32_t readLE32(const uint8_t* p) {
  uint32_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

inline int32_t readLEI32(const uint8_t* p) {
  int32_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

inline uint64_t readLE64(const uint8_t* p) {
  uint64_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

inline int64_t readLEI64(const uint8_t* p) {
  int64_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

inline void writeLE16(std::vector<uint8_t>& buf, uint16_t v) {
  const auto* p = reinterpret_cast<const uint8_t*>(&v);
  buf.insert(buf.end(), p, p + sizeof(v));
}

inline void writeLE32(std::vector<uint8_t>& buf, uint32_t v) {
  const auto* p = reinterpret_cast<const uint8_t*>(&v);
  buf.insert(buf.end(), p, p + sizeof(v));
}

inline void writeLEI32(std::vector<uint8_t>& buf, int32_t v) {
  const auto* p = reinterpret_cast<const uint8_t*>(&v);
  buf.insert(buf.end(), p, p + sizeof(v));
}

inline void writeLE64(std::vector<uint8_t>& buf, uint64_t v) {
  const auto* p = reinterpret_cast<const uint8_t*>(&v);
  buf.insert(buf.end(), p, p + sizeof(v));
}

inline void writeLEI64(std::vector<uint8_t>& buf, int64_t v) {
  const auto* p = reinterpret_cast<const uint8_t*>(&v);
  buf.insert(buf.end(), p, p + sizeof(v));
}

constexpr uint16_t TEMPLATE_BOOK_REFRESH_46 = 46;
constexpr uint16_t TEMPLATE_TRADE_SUMMARY_48 = 48;
constexpr size_t PACKET_HEADER_SIZE = 12;
constexpr size_t SBE_HEADER_SIZE = 8;
constexpr size_t GROUP_SIZE_HEADER = 3;

inline size_t decodePacket(const uint8_t* data, size_t len,
                           std::vector<NormalizedEvent>& outEvents) {
  if (len < PACKET_HEADER_SIZE) return 0;
  const uint64_t sendingTimeNs = readLE64(data + 4);
  size_t pos = PACKET_HEADER_SIZE;
  size_t decoded = 0;

  while (pos + 2 <= len) {
    const uint16_t msgSize = readLE16(data + pos);
    pos += 2;
    if (msgSize < SBE_HEADER_SIZE || pos + msgSize > len) break;

    const uint8_t* msg = data + pos;
    const uint16_t blockLen = readLE16(msg);
    const uint16_t templateId = readLE16(msg + 2);
    pos += msgSize;

    size_t off = SBE_HEADER_SIZE;
    if (off + blockLen > msgSize) continue;
    const uint64_t transactTimeNs =
        (blockLen >= 8) ? readLE64(msg + off) : sendingTimeNs;
    off += blockLen;

    if (templateId == TEMPLATE_BOOK_REFRESH_46) {
      if (off + GROUP_SIZE_HEADER > msgSize) continue;
      const uint16_t entryBlockLen = readLE16(msg + off);
      const uint8_t numInGroup = msg[off + 2];
      off += GROUP_SIZE_HEADER;
      if (entryBlockLen < 22) continue;

      for (uint8_t i = 0; i < numInGroup; ++i) {
        if (off + entryBlockLen > msgSize) break;
        const uint8_t* entry = msg + off;
        off += entryBlockLen;

        const int64_t mdEntryPx = readLEI64(entry);
        const int32_t mdEntrySize = readLEI32(entry + 8);
        const int32_t securityId = readLEI32(entry + 12);
        const uint32_t rptSeq = readLE32(entry + 16);
        const uint8_t updateAction = entry[20];
        const char entryType = static_cast<char>(entry[21]);

        NormalizedEvent ev;
        ev.venue = ExchangeVenue::CmeMdp3;
        ev.timestampNs = transactTimeNs;
        ev.orderId = rptSeq;
        ev.price = mdEntryPx;
        ev.quantity = (mdEntrySize > 0) ? static_cast<uint32_t>(mdEntrySize) : 0U;
        ev.instrumentId = static_cast<uint32_t>(securityId);
        ev.side = (entryType == '1') ? OrderSide::Sell : OrderSide::Buy;
        if (updateAction == 0) {
          ev.kind = MarketEventKind::Add;
        } else if (updateAction == 1) {
          ev.kind = MarketEventKind::Modify;
        } else {
          ev.kind = MarketEventKind::Cancel;
        }
        outEvents.push_back(ev);
        ++decoded;
      }
    } else if (templateId == TEMPLATE_TRADE_SUMMARY_48) {
      if (off + GROUP_SIZE_HEADER > msgSize) continue;
      const uint16_t entryBlockLen = readLE16(msg + off);
      const uint8_t numInGroup = msg[off + 2];
      off += GROUP_SIZE_HEADER;
      if (entryBlockLen < 21) continue;

      for (uint8_t i = 0; i < numInGroup; ++i) {
        if (off + entryBlockLen > msgSize) break;
        const uint8_t* entry = msg + off;
        off += entryBlockLen;

        const int64_t mdEntryPx = readLEI64(entry);
        const int32_t mdEntrySize = readLEI32(entry + 8);
        const int32_t securityId = readLEI32(entry + 12);
        const uint32_t rptSeq = readLE32(entry + 16);
        const uint8_t aggressorSide = entry[20];

        NormalizedEvent ev;
        ev.venue = ExchangeVenue::CmeMdp3;
        ev.timestampNs = transactTimeNs;
        ev.orderId = rptSeq;
        ev.price = mdEntryPx;
        ev.quantity = (mdEntrySize > 0) ? static_cast<uint32_t>(mdEntrySize) : 0U;
        ev.instrumentId = static_cast<uint32_t>(securityId);
        ev.side = (aggressorSide == 2) ? OrderSide::Sell : OrderSide::Buy;
        ev.kind = MarketEventKind::Trade;
        outEvents.push_back(ev);
        ++decoded;
      }
    }
  }
  return decoded;
}

struct BookEntrySpec {
  int64_t price = 0;
  int32_t qty = 0;
  int32_t securityId = 0;
  uint32_t rptSeq = 0;
  uint8_t updateAction = 0;
  char entryType = '0';
};

inline std::vector<uint8_t> encodeBookRefreshPacket(
    uint32_t msgSeqNum, uint64_t sendingTimeNs,
    const std::vector<BookEntrySpec>& entries) {
  std::vector<uint8_t> pkt;
  writeLE32(pkt, msgSeqNum);
  writeLE64(pkt, sendingTimeNs);

  const uint16_t rootBlockLen = 11;
  const uint16_t entryBlockLen = 22;
  const uint16_t msgSize = static_cast<uint16_t>(
      SBE_HEADER_SIZE + rootBlockLen + GROUP_SIZE_HEADER +
      entries.size() * entryBlockLen);
  writeLE16(pkt, msgSize);
  writeLE16(pkt, rootBlockLen);
  writeLE16(pkt, TEMPLATE_BOOK_REFRESH_46);
  writeLE16(pkt, 1);
  writeLE16(pkt, 9);

  writeLE64(pkt, sendingTimeNs);
  pkt.push_back(0);
  pkt.push_back(0);
  pkt.push_back(0);

  writeLE16(pkt, entryBlockLen);
  pkt.push_back(static_cast<uint8_t>(entries.size()));

  for (const auto& e : entries) {
    writeLEI64(pkt, e.price);
    writeLEI32(pkt, e.qty);
    writeLEI32(pkt, e.securityId);
    writeLE32(pkt, e.rptSeq);
    pkt.push_back(e.updateAction);
    pkt.push_back(static_cast<uint8_t>(e.entryType));
  }
  return pkt;
}

struct TradeEntrySpec {
  int64_t price = 0;
  int32_t qty = 0;
  int32_t securityId = 0;
  uint32_t rptSeq = 0;
  uint8_t aggressorSide = 1;
};

inline std::vector<uint8_t> encodeTradeSummaryPacket(
    uint32_t msgSeqNum, uint64_t sendingTimeNs,
    const std::vector<TradeEntrySpec>& entries) {
  std::vector<uint8_t> pkt;
  writeLE32(pkt, msgSeqNum);
  writeLE64(pkt, sendingTimeNs);

  const uint16_t rootBlockLen = 11;
  const uint16_t entryBlockLen = 21;
  const uint16_t msgSize = static_cast<uint16_t>(
      SBE_HEADER_SIZE + rootBlockLen + GROUP_SIZE_HEADER +
      entries.size() * entryBlockLen);
  writeLE16(pkt, msgSize);
  writeLE16(pkt, rootBlockLen);
  writeLE16(pkt, TEMPLATE_TRADE_SUMMARY_48);
  writeLE16(pkt, 1);
  writeLE16(pkt, 9);

  writeLE64(pkt, sendingTimeNs);
  pkt.push_back(0);
  pkt.push_back(0);
  pkt.push_back(0);

  writeLE16(pkt, entryBlockLen);
  pkt.push_back(static_cast<uint8_t>(entries.size()));

  for (const auto& e : entries) {
    writeLEI64(pkt, e.price);
    writeLEI32(pkt, e.qty);
    writeLEI32(pkt, e.securityId);
    writeLE32(pkt, e.rptSeq);
    pkt.push_back(e.aggressorSide);
  }
  return pkt;
}

}
}
