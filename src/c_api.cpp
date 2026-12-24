#include "c_api.h"

#include <cstdint>

#include "ItchReplay.hpp"
#include "MatchingStrategy.hpp"
#include "OrderBook.hpp"
#include "gpu/GpuMatcher.hpp"

namespace {
struct FastLobHandle {
  OrderBook book;
  StandardMatchingStrategy matcher;
};
}

extern "C" {

void* fastlob_create(int64_t base_price) {
  auto* h = new FastLobHandle();
  h->book.setBasePrice(base_price);
  return h;
}

void fastlob_destroy(void* handle) {
  delete static_cast<FastLobHandle*>(handle);
}

void fastlob_reset(void* handle) {
  if (!handle) return;
  static_cast<FastLobHandle*>(handle)->book.reset();
}

size_t fastlob_submit_limit(void* handle, uint64_t id, uint8_t side,
                            int64_t price, uint32_t qty, uint32_t account_id,
                            uint8_t tif, uint8_t stp,
                            FastLobTrade* out_trades, size_t max_trades) {
  if (!handle) return 0;
  auto* h = static_cast<FastLobHandle*>(handle);
  Order o(id, 0, 0, static_cast<OrderSide>(side), OrderType::Limit, price, qty,
          account_id, static_cast<TimeInForce>(tif), static_cast<StpMode>(stp));
  size_t count = 0;
  h->matcher.matchEx(h->book, o,
                     [&](OrderId maker, OrderId taker, int32_t sym, Price p,
                         Quantity q) {
                       if (out_trades && count < max_trades) {
                         out_trades[count] =
                             FastLobTrade{maker, taker, p, q, sym};
                       }
                       ++count;
                     });
  return count;
}

void fastlob_cancel(void* handle, uint64_t id) {
  if (!handle) return;
  static_cast<FastLobHandle*>(handle)->book.cancelOrder(id);
}

void fastlob_reduce(void* handle, uint64_t id, uint32_t cancel_qty) {
  if (!handle) return;
  static_cast<FastLobHandle*>(handle)->book.reduceOrder(id, cancel_qty);
}

size_t fastlob_modify(void* handle, uint64_t id, int64_t new_price,
                      uint32_t new_qty, FastLobTrade* out_trades,
                      size_t max_trades) {
  if (!handle) return 0;
  auto* h = static_cast<FastLobHandle*>(handle);
  size_t count = 0;
  h->matcher.modifyOrder(
      h->book, id, new_price, new_qty, 0,
      [&](OrderId maker, OrderId taker, int32_t sym, Price p, Quantity q) {
        if (out_trades && count < max_trades) {
          out_trades[count] = FastLobTrade{maker, taker, p, q, sym};
        }
        ++count;
      });
  return count;
}

int64_t fastlob_best_bid(const void* handle) {
  if (!handle) return 0;
  return static_cast<const FastLobHandle*>(handle)->book.getBestBid();
}

int64_t fastlob_best_ask(const void* handle) {
  if (!handle) return -1;
  return static_cast<const FastLobHandle*>(handle)->book.getBestAsk();
}

uint64_t fastlob_queue_ahead(const void* handle, uint64_t order_id) {
  if (!handle) return UINT64_MAX;
  return static_cast<const FastLobHandle*>(handle)->book.getQueueAhead(
      order_id);
}

void fastlob_submit_batch(void* handle, const void* ops, size_t count,
                          int32_t symbol_id, uint64_t* out_trades,
                          uint64_t* out_checksum) {
  if (!handle || !ops || count == 0) return;
  auto* h = static_cast<FastLobHandle*>(handle);
  uint64_t trades = 0;
  uint64_t checksum = 0;
  h->matcher.processOpBatch(
      h->book, static_cast<const EngineOp*>(ops), count, symbol_id,
      [&](OrderId maker, OrderId taker, int32_t , Price p, Quantity q) {
        ++trades;
        checksum += (maker ^ (taker * 0x9E3779B97F4A7C15ULL) ^
                     (static_cast<uint64_t>(q) << 32) ^
                     static_cast<uint64_t>(p));
      });
  if (out_trades) *out_trades = trades;
  if (out_checksum) *out_checksum = checksum;
}

int fastlob_replay_itch_summary(const char* path, uint64_t max_messages,
                                uint64_t* out_ops, double* out_seconds) {
  if (!path) return 1;
  itch::ReplayStats stats;
  const int rc = itch::runReplay(path, max_messages, &stats);
  if (out_ops) {
    *out_ops = stats.adds + stats.cancels + stats.deletes + stats.executes +
               stats.replaces;
  }
  if (out_seconds) *out_seconds = stats.shardSeconds;
  return rc;
}

int fastlob_gpu_available(void) {
  static gpu::MetalMatcher matcher;
  return matcher.isAvailable() ? 1 : 0;
}

int fastlob_gpu_execute_batch(const void* ops, uint32_t num_books,
                              uint32_t num_steps, uint32_t passes,
                              uint64_t* out_trades, uint64_t* out_volume,
                              uint64_t* out_checksum, double* out_seconds) {
  if (!ops || num_books == 0 || num_steps == 0) return 1;
  static gpu::MetalMatcher matcher;
  if (!matcher.isAvailable()) return 2;
  gpu::GpuBatchStats stats;
  if (!matcher.execute(static_cast<const gpu::GpuOrderOp*>(ops), num_books,
                       num_steps, nullptr, &stats, passes)) {
    return 3;
  }
  if (out_trades) *out_trades = stats.totalTrades;
  if (out_volume) *out_volume = stats.totalVolume;
  if (out_checksum) *out_checksum = stats.combinedChecksum;
  if (out_seconds) *out_seconds = stats.elapsedSeconds;
  return 0;
}

int fastlob_gpu_quant_sweep(const uint32_t* feed, uint32_t num_steps,
                            const void* params, uint32_t num_books,
                            uint32_t passes, void* out_results,
                            uint64_t* out_total_ops, uint64_t* out_trades,
                            uint64_t* out_checksum, double* out_seconds) {
  if (!feed || !params || num_steps == 0 || num_books == 0) return 1;
  static gpu::MetalMatcher matcher;
  if (!matcher.isAvailable()) return 2;
  gpu::GpuBatchStats stats;
  if (!matcher.executeQuantSweep(
          reinterpret_cast<const gpu::GpuFastOp*>(feed), num_steps,
          static_cast<const gpu::GpuStrategyParam*>(params), num_books,
          static_cast<gpu::GpuSweepResult*>(out_results), &stats, passes)) {
    return 3;
  }
  if (out_total_ops) *out_total_ops = stats.totalOps;
  if (out_trades) *out_trades = stats.totalTrades;
  if (out_checksum) *out_checksum = stats.combinedChecksum;
  if (out_seconds) *out_seconds = stats.elapsedSeconds;
  return 0;
}

}
