#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "GpuMatcher.hpp"

#include <chrono>
#include <cstring>
#include <iostream>

namespace gpu {

namespace {
static const char* kMetalShaderSource = R"METAL(#include <metal_stdlib>
using namespace metal;

constant uint32_t PRICE_LEVELS = 64;
constant uint32_t MAX_SLOTS = 128;
constant uint32_t TG_SIZE = 32;
constant uint32_t FAST_TG = 256;
constant uint32_t FAST_LEVELS = 16;
constant uint8_t  GPU_NULL = 0xFF;

struct GpuOrderOp {
    ushort priceTick;
    ushort quantity;
    uchar slot;
    uchar side;
    uchar kind;
    uchar flags;
};

struct GpuBookResult {
    ulong trades;
    ulong volume;
    ulong checksum;
    int bestBid;
    int bestAsk;
};

struct GpuStrategyParam {
    uchar halfSpreadTicks;
    uchar skewTicks;
    ushort quoteQty;
};

struct GpuSweepResult {
    ulong trades;
    ulong volume;
    long pnlTicks;
    int netPosition;
    uint checksum;
};

struct Params {
    uint numBooks;
    uint numSteps;
    uint passes;
    uint pad;
};

static inline void unlink_slot(
    uchar s,
    uint tid,
    threadgroup uchar* head,
    threadgroup uchar* tail,
    threadgroup ushort* slotQty,
    threadgroup uchar* slotPrev,
    threadgroup uchar* slotNext,
    threadgroup uchar* slotPS,
    thread ulong& bidMask,
    thread ulong& askMask)
{
    uint sIdx = uint(s) * TG_SIZE + tid;
    uchar ps = slotPS[sIdx];
    if (ps == GPU_NULL) return;
    uint side = uint(ps >> 6);
    uint p = uint(ps & 63);
    uint lp = (side * PRICE_LEVELS + p) * TG_SIZE + tid;

    uchar prev = slotPrev[sIdx];
    uchar next = slotNext[sIdx];

    if (prev != GPU_NULL) {
        slotNext[uint(prev) * TG_SIZE + tid] = next;
    } else {
        head[lp] = next;
    }
    if (next != GPU_NULL) {
        slotPrev[uint(next) * TG_SIZE + tid] = prev;
    } else {
        tail[lp] = prev;
    }
    slotQty[sIdx] = 0;
    slotPrev[sIdx] = GPU_NULL;
    slotNext[sIdx] = GPU_NULL;
    slotPS[sIdx] = GPU_NULL;

    if (head[lp] == GPU_NULL) {
        if (side == 0) bidMask &= ~(1UL << p);
        else           askMask &= ~(1UL << p);
    }
}

kernel void match_l3_fifo(
    device const GpuOrderOp* ops [[buffer(0)]],
    device GpuBookResult* results [[buffer(1)]],
    constant Params& params [[buffer(2)]],
    uint gid [[thread_position_in_grid]],
    uint tid [[thread_position_in_threadgroup]])
{
    threadgroup uchar head[2 * PRICE_LEVELS * TG_SIZE];
    threadgroup uchar tail[2 * PRICE_LEVELS * TG_SIZE];
    threadgroup ushort slotQty[MAX_SLOTS * TG_SIZE];
    threadgroup uchar slotPrev[MAX_SLOTS * TG_SIZE];
    threadgroup uchar slotNext[MAX_SLOTS * TG_SIZE];
    threadgroup uchar slotPS[MAX_SLOTS * TG_SIZE];

    if (gid >= params.numBooks) return;

    for (uint i = 0; i < 2 * PRICE_LEVELS; ++i) {
        uint idx = i * TG_SIZE + tid;
        head[idx] = GPU_NULL;
        tail[idx] = GPU_NULL;
    }
    for (uint i = 0; i < MAX_SLOTS; ++i) {
        uint idx = i * TG_SIZE + tid;
        slotQty[idx] = 0;
        slotPrev[idx] = GPU_NULL;
        slotNext[idx] = GPU_NULL;
        slotPS[idx] = GPU_NULL;
    }

    ulong bidMask = 0;
    ulong askMask = 0;
    ulong trades = 0;
    ulong volume = 0;
    ulong checksum = 0;

    uint numBooks = params.numBooks;
    uint numSteps = params.numSteps;
    uint passes = params.passes;

    for (uint pass = 0; pass < passes; ++pass) {
        size_t offset = gid;
        for (uint step = 0; step < numSteps; ++step, offset += numBooks) {
            GpuOrderOp op = ops[offset];
            uchar slot = op.slot & 127;

            if (op.kind == 1) {
                unlink_slot(slot, tid, head, tail, slotQty, slotPrev, slotNext, slotPS, bidMask, askMask);
                continue;
            }

            uint side = uint(op.side & 1);
            uint p = uint(op.priceTick & 63);
            ushort rem = op.quantity;
            if (rem == 0) continue;

            uint sIdx = uint(slot) * TG_SIZE + tid;
            if (slotPS[sIdx] != GPU_NULL) {
                unlink_slot(slot, tid, head, tail, slotQty, slotPrev, slotNext, slotPS, bidMask, askMask);
            }

            uint opp = side ^ 1u;
            while (rem > 0) {
                uint mp = 0;
                if (side == 0) {
                    if (askMask == 0) break;
                    mp = uint(ctz(askMask));
                    if (mp > p) break;
                } else {
                    if (bidMask == 0) break;
                    mp = uint(63 - clz(bidMask));
                    if (mp < p) break;
                }

                uint lp = (opp * PRICE_LEVELS + mp) * TG_SIZE + tid;
                uchar maker = head[lp];
                if (maker == GPU_NULL) break;

                uint mIdx = uint(maker) * TG_SIZE + tid;
                ushort mQty = slotQty[mIdx];
                ushort fill = (rem < mQty) ? rem : mQty;

                trades += 1;
                volume += ulong(fill);
                checksum += ((ulong(maker) << 32) ^ (ulong(slot) << 16) ^ (ulong(mp) << 8) ^ ulong(fill));

                rem -= fill;
                ushort newMQty = mQty - fill;
                slotQty[mIdx] = newMQty;
                if (newMQty == 0) {
                    unlink_slot(maker, tid, head, tail, slotQty, slotPrev, slotNext, slotPS, bidMask, askMask);
                }
            }

            if (rem > 0 && op.flags == 0) {
                uint lp = (side * PRICE_LEVELS + p) * TG_SIZE + tid;
                uchar oldTail = tail[lp];
                slotQty[sIdx] = rem;
                slotPrev[sIdx] = oldTail;
                slotNext[sIdx] = GPU_NULL;
                slotPS[sIdx] = uchar((side << 6) | p);
                if (oldTail != GPU_NULL) {
                    slotNext[uint(oldTail) * TG_SIZE + tid] = slot;
                } else {
                    head[lp] = slot;
                }
                tail[lp] = slot;
                if (side == 0) bidMask |= (1UL << p);
                else           askMask |= (1UL << p);
            }
        }
    }

    GpuBookResult res;
    res.trades = trades;
    res.volume = volume;
    res.checksum = checksum;
    res.bestBid = (bidMask != 0) ? int(63 - clz(bidMask)) : -1;
    res.bestAsk = (askMask != 0) ? int(ctz(askMask)) : int(PRICE_LEVELS);
    results[gid] = res;
}

kernel void match_fast_streams(
    device const uint* ops [[buffer(0)]],
    device GpuBookResult* results [[buffer(1)]],
    constant Params& params [[buffer(2)]],
    uint gid [[thread_position_in_grid]],
    uint tid [[thread_position_in_threadgroup]])
{
    threadgroup ushort vol[2 * FAST_LEVELS * FAST_TG];

    if (gid >= params.numBooks) return;

    for (uint i = 0; i < 2 * FAST_LEVELS; ++i) {
        vol[i * FAST_TG + tid] = 0;
    }

    uint bidMask = 0;
    uint askMask = 0;
    ulong trades = 0;
    ulong volume = 0;
    ulong checksum = 0;

    uint numBooks = params.numBooks;
    uint numSteps = params.numSteps;
    uint passes = params.passes;

    for (uint pass = 0; pass < passes; ++pass) {
        size_t offset = gid;
        for (uint step = 0; step < numSteps; ++step, offset += numBooks) {
            uint raw = ops[offset];
            uint p = raw & 0xFu;
            uint side = (raw >> 4) & 1u;
            uint kind = (raw >> 5) & 1u;
            uint ioc = (raw >> 6) & 1u;
            uint tag = (raw >> 7) & 0x1FFu;
            uint rem = (raw >> 16) & 0xFFFFu;
            if (rem == 0) continue;

            if (kind == 1u) {
                uint idx = (side * FAST_LEVELS + p) * FAST_TG + tid;
                uint cur = vol[idx];
                uint sub = (rem < cur) ? rem : cur;
                uint nv = cur - sub;
                vol[idx] = ushort(nv);
                if (nv == 0) {
                    if (side == 0) bidMask &= ~(1u << p);
                    else           askMask &= ~(1u << p);
                }
                continue;
            }

            uint opp = side ^ 1u;
            while (rem > 0) {
                uint mp = 0;
                if (side == 0) {
                    if (askMask == 0) break;
                    mp = uint(ctz(askMask));
                    if (mp > p) break;
                } else {
                    if (bidMask == 0) break;
                    mp = uint(31 - clz(bidMask));
                    if (mp < p) break;
                }
                uint oidx = (opp * FAST_LEVELS + mp) * FAST_TG + tid;
                uint avail = vol[oidx];
                uint fill = (rem < avail) ? rem : avail;
                trades += 1;
                volume += ulong(fill);
                checksum += ((ulong(tag) << 24) ^ (ulong(mp) << 16) ^ ulong(fill));
                rem -= fill;
                uint nav = avail - fill;
                vol[oidx] = ushort(nav);
                if (nav == 0) {
                    if (opp == 0) bidMask &= ~(1u << mp);
                    else          askMask &= ~(1u << mp);
                }
            }

            if (rem > 0 && ioc == 0u) {
                uint sidx = (side * FAST_LEVELS + p) * FAST_TG + tid;
                uint nv = min(65535u, uint(vol[sidx]) + rem);
                vol[sidx] = ushort(nv);
                if (nv > 0) {
                    if (side == 0) bidMask |= (1u << p);
                    else           askMask |= (1u << p);
                }
            }
        }
    }

    GpuBookResult res;
    res.trades = trades;
    res.volume = volume;
    res.checksum = checksum;
    res.bestBid = (bidMask != 0) ? int(31 - clz(bidMask)) : -1;
    res.bestAsk = (askMask != 0) ? int(ctz(askMask)) : int(FAST_LEVELS);
    results[gid] = res;
}

kernel void quant_sweep_16l(
    device const uint* feed [[buffer(0)]],
    device const GpuStrategyParam* stratParams [[buffer(1)]],
    device GpuSweepResult* results [[buffer(2)]],
    constant Params& params [[buffer(3)]],
    uint gid [[thread_position_in_grid]],
    uint tid [[thread_position_in_threadgroup]])
{
    threadgroup ushort vol[2 * FAST_LEVELS * FAST_TG];

    if (gid >= params.numBooks) return;

    for (uint i = 0; i < 2 * FAST_LEVELS; ++i) {
        vol[i * FAST_TG + tid] = 0;
    }

    GpuStrategyParam pr = stratParams[gid];
    int halfSpread = int(pr.halfSpreadTicks);
    int skew = int(pr.skewTicks);
    uint quoteQty = uint(pr.quoteQty);

    uint bidMask = 0;
    uint askMask = 0;
    ulong trades = 0;
    ulong volume = 0;
    long cash = 0;
    int netPos = 0;
    uint checksum = 0;

    uint numSteps = params.numSteps;
    uint passes = params.passes;

    for (uint pass = 0; pass < passes; ++pass) {
        for (uint s = 0; s < numSteps; ++s) {
            uint raw = feed[s];
            uint p = raw & 0xFu;
            uint side = (raw >> 4) & 1u;
            uint kind = (raw >> 5) & 1u;
            uint ioc = (raw >> 6) & 1u;
            uint tag = (raw >> 7) & 0x1FFu;
            uint rem = (raw >> 16) & 0xFFFFu;

            if (rem > 0) {
                if (kind == 1u) {
                    uint idx = (side * FAST_LEVELS + p) * FAST_TG + tid;
                    uint cur = vol[idx];
                    uint sub = (rem < cur) ? rem : cur;
                    uint nv = cur - sub;
                    vol[idx] = ushort(nv);
                    if (nv == 0) {
                        if (side == 0) bidMask &= ~(1u << p);
                        else           askMask &= ~(1u << p);
                    }
                } else {
                    uint opp = side ^ 1u;
                    while (rem > 0) {
                        uint mp = 0;
                        if (side == 0) {
                            if (askMask == 0) break;
                            mp = uint(ctz(askMask));
                            if (mp > p) break;
                        } else {
                            if (bidMask == 0) break;
                            mp = uint(31 - clz(bidMask));
                            if (mp < p) break;
                        }
                        uint oidx = (opp * FAST_LEVELS + mp) * FAST_TG + tid;
                        uint avail = vol[oidx];
                        uint fill = (rem < avail) ? rem : avail;
                        trades += 1;
                        volume += ulong(fill);
                        checksum += ((tag << 16) ^ (mp << 8) ^ fill);
                        rem -= fill;
                        uint nav = avail - fill;
                        vol[oidx] = ushort(nav);
                        if (nav == 0) {
                            if (opp == 0) bidMask &= ~(1u << mp);
                            else          askMask &= ~(1u << mp);
                        }
                    }
                    if (rem > 0 && ioc == 0u) {
                        uint sidx = (side * FAST_LEVELS + p) * FAST_TG + tid;
                        uint nv = min(65535u, uint(vol[sidx]) + rem);
                        vol[sidx] = ushort(nv);
                        if (nv > 0) {
                            if (side == 0) bidMask |= (1u << p);
                            else           askMask |= (1u << p);
                        }
                    }
                }
            }

            if ((s & 3u) == 0u && quoteQty > 0u) {
                int invBucket = netPos / 256;
                invBucket = clamp(invBucket, -3, 3);
                int mid = clamp(8 - invBucket * skew, 0, 15);
                uint bidP = uint(clamp(mid - halfSpread, 0, 15));
                uint askP = uint(clamp(mid + halfSpread, 0, 15));

                {
                    uint qrem = quoteQty;
                    while (qrem > 0 && askMask != 0) {
                        uint mp = uint(ctz(askMask));
                        if (mp > bidP) break;
                        uint oidx = (FAST_LEVELS + mp) * FAST_TG + tid;
                        uint avail = vol[oidx];
                        uint fill = (qrem < avail) ? qrem : avail;
                        trades += 1;
                        volume += ulong(fill);
                        cash -= long(fill) * long(mp);
                        netPos += int(fill);
                        checksum += ((1u << 16) ^ (mp << 8) ^ fill);
                        qrem -= fill;
                        uint nav = avail - fill;
                        vol[oidx] = ushort(nav);
                        if (nav == 0) askMask &= ~(1u << mp);
                    }
                    if (qrem > 0) {
                        uint sidx = bidP * FAST_TG + tid;
                        uint nv = min(65535u, uint(vol[sidx]) + qrem);
                        vol[sidx] = ushort(nv);
                        if (nv > 0) bidMask |= (1u << bidP);
                    }
                }

                {
                    uint qrem = quoteQty;
                    while (qrem > 0 && bidMask != 0) {
                        uint mp = uint(31 - clz(bidMask));
                        if (mp < askP) break;
                        uint oidx = mp * FAST_TG + tid;
                        uint avail = vol[oidx];
                        uint fill = (qrem < avail) ? qrem : avail;
                        trades += 1;
                        volume += ulong(fill);
                        cash += long(fill) * long(mp);
                        netPos -= int(fill);
                        checksum += ((2u << 16) ^ (mp << 8) ^ fill);
                        qrem -= fill;
                        uint nav = avail - fill;
                        vol[oidx] = ushort(nav);
                        if (nav == 0) bidMask &= ~(1u << mp);
                    }
                    if (qrem > 0) {
                        uint sidx = (FAST_LEVELS + askP) * FAST_TG + tid;
                        uint nv = min(65535u, uint(vol[sidx]) + qrem);
                        vol[sidx] = ushort(nv);
                        if (nv > 0) askMask |= (1u << askP);
                    }
                }
            }
        }
    }

    GpuSweepResult res;
    res.trades = trades;
    res.volume = volume;
    res.pnlTicks = cash + long(netPos) * 8L;
    res.netPosition = netPos;
    res.checksum = checksum;
    results[gid] = res;
})METAL";

struct ShaderParams {
  uint32_t numBooks;
  uint32_t numSteps;
  uint32_t passes;
  uint32_t pad;
};
}

struct MetalMatcher::Impl {
  id<MTLDevice> device = nil;
  id<MTLCommandQueue> queue = nil;
  id<MTLComputePipelineState> fifoPipeline = nil;
  id<MTLComputePipelineState> fastPipeline = nil;
  id<MTLComputePipelineState> sweepPipeline = nil;
  id<MTLBuffer> inputBuf = nil;
  size_t inputCapOps = 0;
  id<MTLBuffer> fastBuf = nil;
  size_t fastCapOps = 0;
  id<MTLBuffer> outputBuf = nil;
  size_t outputCapBytes = 0;
  std::string name;

  Impl() {
    @autoreleasepool {
      device = MTLCreateSystemDefaultDevice();
      if (!device) return;
      name = [[device name] UTF8String];
      queue = [device newCommandQueue];
      if (!queue) return;

      NSError* err = nil;
      NSString* src = [NSString stringWithUTF8String:kMetalShaderSource];
      MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
      id<MTLLibrary> lib = [device newLibraryWithSource:src
                                                options:opts
                                                  error:&err];
      if (!lib) {
        std::cerr << "Metal shader compile error: "
                  << (err ? [[err localizedDescription] UTF8String] : "unknown")
                  << "\n";
        return;
      }

      auto makePso = [&](NSString* fnName) -> id<MTLComputePipelineState> {
        id<MTLFunction> fn = [lib newFunctionWithName:fnName];
        if (!fn) return nil;
        NSError* pe = nil;
        id<MTLComputePipelineState> pso =
            [device newComputePipelineStateWithFunction:fn error:&pe];
        if (!pso) {
          std::cerr << "Metal pipeline error (" << [fnName UTF8String]
                    << "): " << (pe ? [[pe localizedDescription] UTF8String] : "unknown")
                    << "\n";
        }
        return pso;
      };

      fifoPipeline = makePso(@"match_l3_fifo");
      fastPipeline = makePso(@"match_fast_streams");
      sweepPipeline = makePso(@"quant_sweep_16l");
    }
  }

  ~Impl() {
    inputBuf = nil;
    fastBuf = nil;
    outputBuf = nil;
    fifoPipeline = nil;
    fastPipeline = nil;
    sweepPipeline = nil;
    queue = nil;
    device = nil;
  }

  bool ensureInput(size_t numOps) {
    if (inputBuf && inputCapOps >= numOps) return true;
    inputBuf = [device newBufferWithLength:numOps * sizeof(GpuOrderOp)
                                   options:MTLResourceStorageModeShared];
    inputCapOps = inputBuf ? numOps : 0;
    return inputBuf != nil;
  }

  bool ensureFastInput(size_t numOps) {
    if (fastBuf && fastCapOps >= numOps) return true;
    fastBuf = [device newBufferWithLength:numOps * sizeof(GpuFastOp)
                                  options:MTLResourceStorageModeShared];
    fastCapOps = fastBuf ? numOps : 0;
    return fastBuf != nil;
  }

  bool ensureOutputBytes(size_t bytes) {
    if (outputBuf && outputCapBytes >= bytes) return true;
    outputBuf = [device newBufferWithLength:bytes
                                    options:MTLResourceStorageModeShared];
    outputCapBytes = outputBuf ? bytes : 0;
    return outputBuf != nil;
  }
};

MetalMatcher::MetalMatcher() : impl_(new Impl()) {}
MetalMatcher::~MetalMatcher() { delete impl_; }

bool MetalMatcher::isAvailable() const {
  return impl_ && impl_->device && impl_->queue && impl_->fifoPipeline &&
         impl_->fastPipeline && impl_->sweepPipeline;
}

std::string MetalMatcher::deviceName() const {
  return (impl_ && !impl_->name.empty()) ? impl_->name : "Unavailable";
}

GpuOrderOp* MetalMatcher::mapInputBuffer(size_t numOps) {
  if (!isAvailable() || numOps == 0) return nullptr;
  if (!impl_->ensureInput(numOps)) return nullptr;
  return static_cast<GpuOrderOp*>([impl_->inputBuf contents]);
}

bool MetalMatcher::executeMapped(uint32_t numBooks, uint32_t numSteps,
                                 GpuBookResult* outResults,
                                 GpuBatchStats* outStats, uint32_t passes) {
  if (!isAvailable() || numBooks == 0 || numSteps == 0 || !impl_->inputBuf) {
    return false;
  }
  const size_t numOps = static_cast<size_t>(numBooks) * numSteps;
  if (impl_->inputCapOps < numOps) return false;
  if (!impl_->ensureOutputBytes(numBooks * sizeof(GpuBookResult))) return false;

  @autoreleasepool {
    ShaderParams params{numBooks, numSteps, passes, 0};
    id<MTLCommandBuffer> cmd = [impl_->queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:impl_->fifoPipeline];
    [enc setBuffer:impl_->inputBuf offset:0 atIndex:0];
    [enc setBuffer:impl_->outputBuf offset:0 atIndex:1];
    [enc setBytes:&params length:sizeof(params) atIndex:2];

    const NSUInteger tgSize = 32;
    const NSUInteger gridWidth =
        ((static_cast<NSUInteger>(numBooks) + tgSize - 1) / tgSize) * tgSize;
    [enc dispatchThreads:MTLSizeMake(gridWidth, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(tgSize, 1, 1)];
    [enc endEncoding];

    const auto t0 = std::chrono::steady_clock::now();
    [cmd commit];
    [cmd waitUntilCompleted];
    const auto t1 = std::chrono::steady_clock::now();

    if ([cmd status] != MTLCommandBufferStatusCompleted) return false;
    const auto* gpuOut =
        static_cast<const GpuBookResult*>([impl_->outputBuf contents]);
    if (outResults) {
      std::memcpy(outResults, gpuOut, numBooks * sizeof(GpuBookResult));
    }
    if (outStats) {
      outStats->totalOps = static_cast<uint64_t>(numBooks) * numSteps * passes;
      outStats->totalTrades = 0;
      outStats->totalVolume = 0;
      outStats->combinedChecksum = 0;
      outStats->elapsedSeconds =
          std::chrono::duration<double>(t1 - t0).count();
      for (uint32_t b = 0; b < numBooks; ++b) {
        outStats->totalTrades += gpuOut[b].trades;
        outStats->totalVolume += gpuOut[b].volume;
        outStats->combinedChecksum ^=
            (gpuOut[b].checksum +
             static_cast<uint64_t>(b) * 0x9E3779B97F4A7C15ULL);
      }
    }
    return true;
  }
}

bool MetalMatcher::execute(const GpuOrderOp* ops, uint32_t numBooks,
                           uint32_t numSteps, GpuBookResult* outResults,
                           GpuBatchStats* outStats, uint32_t passes) {
  const size_t numOps = static_cast<size_t>(numBooks) * numSteps;
  GpuOrderOp* mapped = mapInputBuffer(numOps);
  if (!mapped) return false;
  std::memcpy(mapped, ops, numOps * sizeof(GpuOrderOp));
  return executeMapped(numBooks, numSteps, outResults, outStats, passes);
}

GpuFastOp* MetalMatcher::mapFastInputBuffer(size_t numOps) {
  if (!isAvailable() || numOps == 0) return nullptr;
  if (!impl_->ensureFastInput(numOps)) return nullptr;
  return static_cast<GpuFastOp*>([impl_->fastBuf contents]);
}

bool MetalMatcher::executeFastStreamsMapped(uint32_t numBooks,
                                            uint32_t numSteps,
                                            GpuBookResult* outResults,
                                            GpuBatchStats* outStats,
                                            uint32_t passes) {
  if (!isAvailable() || numBooks == 0 || numSteps == 0 || !impl_->fastBuf) {
    return false;
  }
  const size_t numOps = static_cast<size_t>(numBooks) * numSteps;
  if (impl_->fastCapOps < numOps) return false;
  if (!impl_->ensureOutputBytes(numBooks * sizeof(GpuBookResult))) return false;

  @autoreleasepool {
    ShaderParams params{numBooks, numSteps, passes, 0};
    id<MTLCommandBuffer> cmd = [impl_->queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:impl_->fastPipeline];
    [enc setBuffer:impl_->fastBuf offset:0 atIndex:0];
    [enc setBuffer:impl_->outputBuf offset:0 atIndex:1];
    [enc setBytes:&params length:sizeof(params) atIndex:2];

    const NSUInteger tgSize = 256;
    const NSUInteger gridWidth =
        ((static_cast<NSUInteger>(numBooks) + tgSize - 1) / tgSize) * tgSize;
    [enc dispatchThreads:MTLSizeMake(gridWidth, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(tgSize, 1, 1)];
    [enc endEncoding];

    const auto t0 = std::chrono::steady_clock::now();
    [cmd commit];
    [cmd waitUntilCompleted];
    const auto t1 = std::chrono::steady_clock::now();

    if ([cmd status] != MTLCommandBufferStatusCompleted) return false;
    const auto* gpuOut =
        static_cast<const GpuBookResult*>([impl_->outputBuf contents]);
    if (outResults) {
      std::memcpy(outResults, gpuOut, numBooks * sizeof(GpuBookResult));
    }
    if (outStats) {
      outStats->totalOps = static_cast<uint64_t>(numBooks) * numSteps * passes;
      outStats->totalTrades = 0;
      outStats->totalVolume = 0;
      outStats->combinedChecksum = 0;
      outStats->elapsedSeconds =
          std::chrono::duration<double>(t1 - t0).count();
      for (uint32_t b = 0; b < numBooks; ++b) {
        outStats->totalTrades += gpuOut[b].trades;
        outStats->totalVolume += gpuOut[b].volume;
        outStats->combinedChecksum ^=
            (gpuOut[b].checksum +
             static_cast<uint64_t>(b) * 0x9E3779B97F4A7C15ULL);
      }
    }
    return true;
  }
}

bool MetalMatcher::executeFastStreams(const GpuFastOp* ops, uint32_t numBooks,
                                      uint32_t numSteps,
                                      GpuBookResult* outResults,
                                      GpuBatchStats* outStats,
                                      uint32_t passes) {
  const size_t numOps = static_cast<size_t>(numBooks) * numSteps;
  GpuFastOp* mapped = mapFastInputBuffer(numOps);
  if (!mapped) return false;
  std::memcpy(mapped, ops, numOps * sizeof(GpuFastOp));
  return executeFastStreamsMapped(numBooks, numSteps, outResults, outStats,
                                  passes);
}

bool MetalMatcher::executeQuantSweep(const GpuFastOp* feed, uint32_t numSteps,
                                     const GpuStrategyParam* params,
                                     uint32_t numBooks,
                                     GpuSweepResult* outResults,
                                     GpuBatchStats* outStats, uint32_t passes) {
  if (!isAvailable() || !feed || !params || numBooks == 0 || numSteps == 0) {
    return false;
  }
  if (!impl_->ensureOutputBytes(numBooks * sizeof(GpuSweepResult))) {
    return false;
  }

  @autoreleasepool {
    id<MTLBuffer> feedBuf =
        [impl_->device newBufferWithBytes:feed
                                   length:numSteps * sizeof(GpuFastOp)
                                  options:MTLResourceStorageModeShared];
    id<MTLBuffer> paramBuf =
        [impl_->device newBufferWithBytes:params
                                   length:numBooks * sizeof(GpuStrategyParam)
                                  options:MTLResourceStorageModeShared];
    if (!feedBuf || !paramBuf) return false;

    ShaderParams sp{numBooks, numSteps, passes, 0};
    id<MTLCommandBuffer> cmd = [impl_->queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:impl_->sweepPipeline];
    [enc setBuffer:feedBuf offset:0 atIndex:0];
    [enc setBuffer:paramBuf offset:0 atIndex:1];
    [enc setBuffer:impl_->outputBuf offset:0 atIndex:2];
    [enc setBytes:&sp length:sizeof(sp) atIndex:3];

    const NSUInteger tgSize = 256;
    const NSUInteger gridWidth =
        ((static_cast<NSUInteger>(numBooks) + tgSize - 1) / tgSize) * tgSize;
    [enc dispatchThreads:MTLSizeMake(gridWidth, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(tgSize, 1, 1)];
    [enc endEncoding];

    const auto t0 = std::chrono::steady_clock::now();
    [cmd commit];
    [cmd waitUntilCompleted];
    const auto t1 = std::chrono::steady_clock::now();

    if ([cmd status] != MTLCommandBufferStatusCompleted) return false;
    const auto* gpuOut =
        static_cast<const GpuSweepResult*>([impl_->outputBuf contents]);
    if (outResults) {
      std::memcpy(outResults, gpuOut, numBooks * sizeof(GpuSweepResult));
    }
    if (outStats) {
      const uint64_t quoteOpsPerStep = (numSteps + 3) / 4 * 2;
      outStats->totalOps = static_cast<uint64_t>(numBooks) *
                           (static_cast<uint64_t>(numSteps) + quoteOpsPerStep) *
                           passes;
      outStats->totalTrades = 0;
      outStats->totalVolume = 0;
      outStats->combinedChecksum = 0;
      outStats->elapsedSeconds =
          std::chrono::duration<double>(t1 - t0).count();
      for (uint32_t b = 0; b < numBooks; ++b) {
        outStats->totalTrades += gpuOut[b].trades;
        outStats->totalVolume += gpuOut[b].volume;
        outStats->combinedChecksum ^=
            (static_cast<uint64_t>(gpuOut[b].checksum) +
             static_cast<uint64_t>(b) * 0x9E3779B97F4A7C15ULL);
      }
    }
    return true;
  }
}

}
