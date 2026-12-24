#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "../Order.hpp"
#include "../OrderBook.hpp"

namespace protocols {
namespace ouch {

inline uint32_t readBE32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline uint64_t readBE64(const uint8_t* p) {
  return (static_cast<uint64_t>(readBE32(p)) << 32) |
         static_cast<uint64_t>(readBE32(p + 4));
}

inline void writeBE32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>((v >> 24) & 0xFFU);
  p[1] = static_cast<uint8_t>((v >> 16) & 0xFFU);
  p[2] = static_cast<uint8_t>((v >> 8) & 0xFFU);
  p[3] = static_cast<uint8_t>(v & 0xFFU);
}

inline void writeBE64(uint8_t* p, uint64_t v) {
  writeBE32(p, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
  writeBE32(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
}

constexpr char MSG_ENTER_ORDER = 'O';
constexpr char MSG_CANCEL_ORDER = 'X';
constexpr char MSG_REPLACE_ORDER = 'U';
constexpr char MSG_EXECUTED = 'E';

struct EnterOrderMsg {
  uint64_t orderToken = 0;
  OrderSide side = OrderSide::Buy;
  uint32_t shares = 0;
  int32_t symbolId = 0;
  int64_t price = 0;
  uint32_t accountId = 0;
  TimeInForce tif = TimeInForce::GTC;
};

struct CancelOrderMsg {
  uint64_t orderToken = 0;
  uint32_t shares = 0;
};

struct ReplaceOrderMsg {
  uint64_t existingToken = 0;
  uint64_t replacementToken = 0;
  uint32_t shares = 0;
  int64_t price = 0;
};

struct ExecutedMsg {
  uint64_t orderToken = 0;
  uint32_t executedShares = 0;
  int64_t executionPrice = 0;
  uint64_t matchNumber = 0;
};

constexpr size_t ENTER_SIZE = 32;
constexpr size_t CANCEL_SIZE = 13;
constexpr size_t REPLACE_SIZE = 29;
constexpr size_t EXECUTED_SIZE = 29;

inline size_t encodeEnterOrder(const EnterOrderMsg& msg, uint8_t* out,
                               size_t cap) {
  if (cap < ENTER_SIZE) return 0;
  out[0] = static_cast<uint8_t>(MSG_ENTER_ORDER);
  writeBE64(out + 1, msg.orderToken);
  out[9] = (msg.side == OrderSide::Buy) ? 'B' : 'S';
  writeBE32(out + 10, msg.shares);
  writeBE32(out + 14, static_cast<uint32_t>(msg.symbolId));
  writeBE64(out + 18, static_cast<uint64_t>(msg.price));
  writeBE32(out + 26, msg.accountId);
  out[30] = static_cast<uint8_t>(msg.tif);
  out[31] = 0;
  return ENTER_SIZE;
}

inline bool decodeEnterOrder(const uint8_t* data, size_t len,
                             EnterOrderMsg& out) {
  if (len < ENTER_SIZE || data[0] != MSG_ENTER_ORDER) return false;
  out.orderToken = readBE64(data + 1);
  out.side = (data[9] == 'S') ? OrderSide::Sell : OrderSide::Buy;
  out.shares = readBE32(data + 10);
  out.symbolId = static_cast<int32_t>(readBE32(data + 14));
  out.price = static_cast<int64_t>(readBE64(data + 18));
  out.accountId = readBE32(data + 26);
  out.tif = static_cast<TimeInForce>(data[30]);
  return true;
}

inline Order toOrder(const EnterOrderMsg& msg) {
  return Order(msg.orderToken, msg.orderToken, msg.symbolId, msg.side,
               OrderType::Limit, msg.price, msg.shares, msg.accountId, msg.tif);
}

inline size_t encodeCancelOrder(const CancelOrderMsg& msg, uint8_t* out,
                                size_t cap) {
  if (cap < CANCEL_SIZE) return 0;
  out[0] = static_cast<uint8_t>(MSG_CANCEL_ORDER);
  writeBE64(out + 1, msg.orderToken);
  writeBE32(out + 9, msg.shares);
  return CANCEL_SIZE;
}

inline bool decodeCancelOrder(const uint8_t* data, size_t len,
                              CancelOrderMsg& out) {
  if (len < CANCEL_SIZE || data[0] != MSG_CANCEL_ORDER) return false;
  out.orderToken = readBE64(data + 1);
  out.shares = readBE32(data + 9);
  return true;
}

inline size_t encodeReplaceOrder(const ReplaceOrderMsg& msg, uint8_t* out,
                                 size_t cap) {
  if (cap < REPLACE_SIZE) return 0;
  out[0] = static_cast<uint8_t>(MSG_REPLACE_ORDER);
  writeBE64(out + 1, msg.existingToken);
  writeBE64(out + 9, msg.replacementToken);
  writeBE32(out + 17, msg.shares);
  writeBE64(out + 21, static_cast<uint64_t>(msg.price));
  return REPLACE_SIZE;
}

inline bool decodeReplaceOrder(const uint8_t* data, size_t len,
                               ReplaceOrderMsg& out) {
  if (len < REPLACE_SIZE || data[0] != MSG_REPLACE_ORDER) return false;
  out.existingToken = readBE64(data + 1);
  out.replacementToken = readBE64(data + 9);
  out.shares = readBE32(data + 17);
  out.price = static_cast<int64_t>(readBE64(data + 21));
  return true;
}

inline size_t encodeExecuted(const ExecutedMsg& msg, uint8_t* out, size_t cap) {
  if (cap < EXECUTED_SIZE) return 0;
  out[0] = static_cast<uint8_t>(MSG_EXECUTED);
  writeBE64(out + 1, msg.orderToken);
  writeBE32(out + 9, msg.executedShares);
  writeBE64(out + 13, static_cast<uint64_t>(msg.executionPrice));
  writeBE64(out + 21, msg.matchNumber);
  return EXECUTED_SIZE;
}

inline bool decodeExecuted(const uint8_t* data, size_t len, ExecutedMsg& out) {
  if (len < EXECUTED_SIZE || data[0] != MSG_EXECUTED) return false;
  out.orderToken = readBE64(data + 1);
  out.executedShares = readBE32(data + 9);
  out.executionPrice = static_cast<int64_t>(readBE64(data + 13));
  out.matchNumber = readBE64(data + 21);
  return true;
}

}
}
