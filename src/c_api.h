#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct FastLobTrade {
  uint64_t maker_id;
  uint64_t taker_id;
  int64_t price;
  uint32_t quantity;
  int32_t symbol_id;
} FastLobTrade;

void* fastlob_create(int64_t base_price);
void fastlob_destroy(void* handle);
void fastlob_reset(void* handle);

size_t fastlob_submit_limit(void* handle, uint64_t id, uint8_t side,
                            int64_t price, uint32_t qty, uint32_t account_id,
                            uint8_t tif, uint8_t stp,
                            FastLobTrade* out_trades, size_t max_trades);
void fastlob_cancel(void* handle, uint64_t id);
void fastlob_reduce(void* handle, uint64_t id, uint32_t cancel_qty);
size_t fastlob_modify(void* handle, uint64_t id, int64_t new_price,
                      uint32_t new_qty, FastLobTrade* out_trades,
                      size_t max_trades);

int64_t fastlob_best_bid(const void* handle);
int64_t fastlob_best_ask(const void* handle);
uint64_t fastlob_queue_ahead(const void* handle, uint64_t order_id);

void fastlob_submit_batch(void* handle, const void* ops, size_t count,
                          int32_t symbol_id, uint64_t* out_trades,
                          uint64_t* out_checksum);

int fastlob_replay_itch_summary(const char* path, uint64_t max_messages,
                                uint64_t* out_ops, double* out_seconds);

int fastlob_gpu_available(void);
int fastlob_gpu_execute_batch(const void* ops, uint32_t num_books,
                              uint32_t num_steps, uint32_t passes,
                              uint64_t* out_trades, uint64_t* out_volume,
                              uint64_t* out_checksum, double* out_seconds);

int fastlob_gpu_quant_sweep(const uint32_t* feed, uint32_t num_steps,
                            const void* params, uint32_t num_books,
                            uint32_t passes, void* out_results,
                            uint64_t* out_total_ops, uint64_t* out_trades,
                            uint64_t* out_checksum, double* out_seconds);

#ifdef __cplusplus
}
#endif
