#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gpu {

static constexpr uint32_t GPU_PRICE_LEVELS = 64;
static constexpr uint32_t GPU_MAX_SLOTS = 128;
static constexpr uint8_t GPU_NULL = 0xFF;
static constexpr uint32_t GPU_FAST_LEVELS = 16;

struct GpuOrderOp {
  uint16_t priceTick;
  uint16_t quantity;
  uint8_t slot;
  uint8_t side;
  uint8_t kind;
  uint8_t flags;
};
static_assert(sizeof(GpuOrderOp) == 8, "GpuOrderOp must be 8 bytes");

struct GpuFastOp {
  uint32_t raw = 0;
};
static_assert(sizeof(GpuFastOp) == 4, "GpuFastOp must be 4 bytes");

inline GpuFastOp makeFastOp(uint8_t priceTick, uint8_t side, uint8_t kind,
                            uint8_t ioc, uint16_t tag, uint16_t qty) {
  GpuFastOp op;
  op.raw = static_cast<uint32_t>(priceTick & 0xFU) |
           (static_cast<uint32_t>(side & 1U) << 4) |
           (static_cast<uint32_t>(kind & 1U) << 5) |
           (static_cast<uint32_t>(ioc & 1U) << 6) |
           (static_cast<uint32_t>(tag & 0x1FFU) << 7) |
           (static_cast<uint32_t>(qty) << 16);
  return op;
}

struct GpuBookResult {
  uint64_t trades = 0;
  uint64_t volume = 0;
  uint64_t checksum = 0;
  int32_t bestBid = -1;
  int32_t bestAsk = static_cast<int32_t>(GPU_PRICE_LEVELS);
};
static_assert(sizeof(GpuBookResult) == 32, "GpuBookResult must be 32 bytes");

struct GpuStrategyParam {
  uint8_t halfSpreadTicks = 1;
  uint8_t skewTicks = 0;
  uint16_t quoteQty = 10;
};
static_assert(sizeof(GpuStrategyParam) == 4,
              "GpuStrategyParam must be 4 bytes");

struct GpuSweepResult {
  uint64_t trades = 0;
  uint64_t volume = 0;
  int64_t pnlTicks = 0;
  int32_t netPosition = 0;
  uint32_t checksum = 0;
};
static_assert(sizeof(GpuSweepResult) == 32, "GpuSweepResult must be 32 bytes");

struct GpuBatchStats {
  uint64_t totalOps = 0;
  uint64_t totalTrades = 0;
  uint64_t totalVolume = 0;
  uint64_t combinedChecksum = 0;
  double elapsedSeconds = 0.0;
};

void executeCpuReference(const GpuOrderOp* ops, uint32_t numBooks,
                         uint32_t numSteps, GpuBookResult* results,
                         uint32_t passes = 1);

void executeFastStreamsCpuRef(const GpuFastOp* ops, uint32_t numBooks,
                              uint32_t numSteps, GpuBookResult* results,
                              uint32_t passes = 1);

void executeQuantSweepCpuRef(const GpuFastOp* feed, uint32_t numSteps,
                             const GpuStrategyParam* params, uint32_t numBooks,
                             GpuSweepResult* results);

class MetalMatcher {
 public:
  MetalMatcher();
  ~MetalMatcher();

  MetalMatcher(const MetalMatcher&) = delete;
  MetalMatcher& operator=(const MetalMatcher&) = delete;

  bool isAvailable() const;
  std::string deviceName() const;

  bool execute(const GpuOrderOp* ops, uint32_t numBooks, uint32_t numSteps,
               GpuBookResult* outResults, GpuBatchStats* outStats = nullptr,
               uint32_t passes = 1);
  GpuOrderOp* mapInputBuffer(size_t numOps);
  bool executeMapped(uint32_t numBooks, uint32_t numSteps,
                     GpuBookResult* outResults,
                     GpuBatchStats* outStats = nullptr, uint32_t passes = 1);

  GpuFastOp* mapFastInputBuffer(size_t numOps);
  bool executeFastStreamsMapped(uint32_t numBooks, uint32_t numSteps,
                                GpuBookResult* outResults,
                                GpuBatchStats* outStats = nullptr,
                                uint32_t passes = 1);
  bool executeFastStreams(const GpuFastOp* ops, uint32_t numBooks,
                          uint32_t numSteps, GpuBookResult* outResults,
                          GpuBatchStats* outStats = nullptr,
                          uint32_t passes = 1);

  bool executeQuantSweep(const GpuFastOp* feed, uint32_t numSteps,
                         const GpuStrategyParam* params, uint32_t numBooks,
                         GpuSweepResult* outResults,
                         GpuBatchStats* outStats = nullptr,
                         uint32_t passes = 1);

 private:
  struct Impl;
  Impl* impl_ = nullptr;
};

}
