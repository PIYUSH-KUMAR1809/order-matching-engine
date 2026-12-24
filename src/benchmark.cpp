#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "Exchange.hpp"
#include "ItchReplay.hpp"
#include "MatchingStrategy.hpp"
#include "OrderBook.hpp"
#include "gpu/GpuMatcher.hpp"

namespace {

inline uint64_t readCounter() {
#if defined(__aarch64__)
  uint64_t val = 0;
  asm volatile("mrs %0, cntvct_el0" : "=r"(val));
  return val;
#elif defined(__x86_64__) || defined(_M_X64)
  unsigned int lo = 0, hi = 0;
  asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return (static_cast<uint64_t>(hi) << 32) | lo;
#else
  return static_cast<uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

double counterNsPerTick() {
#if defined(__aarch64__)
  uint64_t freq = 0;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(freq));
  return (freq > 0) ? (1e9 / static_cast<double>(freq)) : 1.0;
#else
  auto t0 = std::chrono::steady_clock::now();
  uint64_t c0 = readCounter();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  uint64_t c1 = readCounter();
  auto t1 = std::chrono::steady_clock::now();
  const double ns =
      std::chrono::duration<double, std::nano>(t1 - t0).count();
  return (c1 > c0) ? (ns / static_cast<double>(c1 - c0)) : 1.0;
#endif
}

inline uint64_t foldTradeRing(const Trade* ring, size_t n) {
  uint64_t acc = 0;
  for (size_t i = 0; i < n; ++i) {
    acc ^= (ring[i].makerOrderId +
            (ring[i].takerOrderId * 0x9E3779B97F4A7C15ULL) +
            (static_cast<uint64_t>(ring[i].quantity) << 32) +
            static_cast<uint64_t>(ring[i].price));
  }
  return acc;
}

std::vector<Order> generateAdversarialOrders(int seed, int32_t symbolId,
                                             size_t poolSize,
                                             OrderId baseId = 1) {
  std::vector<Order> orders;
  orders.reserve(poolSize);
  std::mt19937 gen(static_cast<uint32_t>(seed));
  std::uniform_int_distribution<Price> priceDist(10000, 10020);
  std::uniform_int_distribution<Quantity> qtyDist(1, 100);
  std::uniform_int_distribution<int> sideDist(0, 1);

  for (size_t j = 0; j < poolSize; ++j) {
    const OrderSide side =
        (sideDist(gen) == 0) ? OrderSide::Buy : OrderSide::Sell;
    const Price price = priceDist(gen);
    const Quantity qty = qtyDist(gen);
    const OrderId id = baseId + static_cast<OrderId>(j);
    orders.emplace_back(id, 0, symbolId, side, OrderType::Limit, price, qty);
  }
  return orders;
}

std::vector<EngineOp> generateRealisticOps(int seed, size_t poolSize) {
  std::vector<EngineOp> ops;
  ops.reserve(poolSize);
  std::mt19937 gen(static_cast<uint32_t>(seed));
  std::uniform_int_distribution<int> actionDist(0, 99);
  std::uniform_int_distribution<int> passiveOffset(1, 10);
  std::uniform_int_distribution<Quantity> qtyDist(10, 100);
  std::uniform_int_distribution<int> sideDist(0, 1);

  constexpr int32_t MID = 10000;
  const uint32_t maxId = static_cast<uint32_t>(poolSize);
  uint32_t nextId = 1;
  std::vector<uint32_t> liveIds;
  liveIds.reserve(poolSize);
  size_t cancelHead = 0;

  while (ops.size() < poolSize) {
    const int r = actionDist(gen);
    const bool hasLive = (cancelHead < liveIds.size());
    if (r < 50 || !hasLive) {

      const uint8_t side = static_cast<uint8_t>(sideDist(gen));
      const int32_t off = passiveOffset(gen);
      const int32_t price = side ? (MID + off) : (MID - off);
      const uint32_t id = nextId++;
      if (nextId >= maxId) nextId = 1;
      ops.push_back(EngineOp{id, price, qtyDist(gen), side, EngineOp::Add, 0});
      liveIds.push_back(id);
    } else if (r < 85) {

      const uint32_t cid = liveIds[cancelHead++];
      ops.push_back(EngineOp{cid, 0, 0, 0, EngineOp::Cancel, 0});
    } else {

      const uint8_t side = static_cast<uint8_t>(sideDist(gen));
      const int32_t price = side ? (MID - 10) : (MID + 10);
      const uint32_t id = nextId++;
      if (nextId >= maxId) nextId = 1;
      ops.push_back(EngineOp{id, price, qtyDist(gen), side, EngineOp::Add, 0});
    }
  }
  return ops;
}

void printStats(const std::string& label, const std::vector<long long>& tputs,
                uint64_t opsPerRunAvg, uint64_t tradesPerRun,
                uint64_t checksum) {
  long long minT = tputs[0];
  long long maxT = tputs[0];
  long long sumT = 0;
  for (long long t : tputs) {
    if (t < minT) minT = t;
    if (t > maxT) maxT = t;
    sumT += t;
  }
  const long long avgT = sumT / static_cast<long long>(tputs.size());
  std::cout << "\n--- " << label << " Summary (" << tputs.size()
            << " Runs) ---\n";
  std::cout << "Average Throughput: " << avgT << " orders/second ("
            << std::fixed << std::setprecision(2)
            << (static_cast<double>(avgT) / 1e6) << "M/s)\n";
  std::cout << "Minimum Throughput: " << minT << " orders/second\n";
  std::cout << "Maximum Throughput: " << maxT << " orders/second ("
            << std::fixed << std::setprecision(2)
            << (static_cast<double>(maxT) / 1e6) << "M/s)\n";
  std::cout << "Avg Ops/Run: " << opsPerRunAvg
            << " | Last Trades: " << tradesPerRun << " | Checksum: 0x"
            << std::hex << checksum << std::dec << "\n";
}

void runVerification() {
  std::cout << "\n=== Running Deterministic Verification Suite ===\n";

  {
    Exchange engine(2);
    std::atomic<long long> totalTrades{0};
    std::atomic<long long> totalVolume{0};
    std::atomic<bool> fifoOk{true};
    std::atomic<OrderId> expectedMaker{1};

    engine.setTradeCallback([&](const std::vector<Trade>& trades) {
      totalTrades.fetch_add(static_cast<long long>(trades.size()),
                            std::memory_order_relaxed);
      for (const auto& t : trades) {
        totalVolume.fetch_add(t.quantity, std::memory_order_relaxed);
        const OrderId exp =
            expectedMaker.fetch_add(1, std::memory_order_relaxed);
        if (t.makerOrderId != exp)
          fifoOk.store(false, std::memory_order_relaxed);
      }
    });

    constexpr int ORDER_COUNT = 100000;
    constexpr Price PRICE = 100;
    const int32_t symId = engine.registerSymbol("VERIFY", 0);

    std::vector<Order> buys, sells;
    buys.reserve(ORDER_COUNT);
    sells.reserve(ORDER_COUNT);
    for (int i = 0; i < ORDER_COUNT; ++i) {
      buys.emplace_back(static_cast<OrderId>(i + 1), 0, symId, OrderSide::Buy,
                        OrderType::Limit, PRICE, 1);
      sells.emplace_back(static_cast<OrderId>(i + 1 + ORDER_COUNT), 0, symId,
                         OrderSide::Sell, OrderType::Limit, PRICE, 1);
    }

    engine.submitOrdersRaw(buys.data(), buys.size(), 0);
    engine.drain();
    engine.submitOrdersRaw(sells.data(), sells.size(), 0);
    engine.drain();

    const long long trades = totalTrades.load();
    const long long vol = totalVolume.load();
    const bool ok =
        (trades == ORDER_COUNT && vol == ORDER_COUNT && fifoOk.load());
    std::cout << "[1] FIFO & Volume: trades=" << trades << "/" << ORDER_COUNT
              << " vol=" << vol << "/" << ORDER_COUNT
              << " fifo=" << (fifoOk.load() ? "OK" : "FAIL") << " -> "
              << (ok ? "[PASS]" : "[FAIL]") << "\n";
    if (!ok) std::exit(1);
  }

  {
    OrderBook book;
    StandardMatchingStrategy matcher;
    std::vector<Trade> trades;

    book.addOrder(Order(1, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 10));
    book.addOrder(Order(2, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 20));
    book.addOrder(Order(3, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 30));
    book.addOrder(Order(4, 0, 0, OrderSide::Sell, OrderType::Limit, 101, 25));
    book.addOrder(Order(5, 0, 0, OrderSide::Sell, OrderType::Limit, 105, 50));

    book.cancelOrder(2);
    Order buy(10, 0, 0, OrderSide::Buy, OrderType::Limit, 102, 55);
    matcher.match(book, buy, trades);

    const bool ok =
        (trades.size() == 3 && trades[0].makerOrderId == 1 &&
         trades[0].quantity == 10 && trades[1].makerOrderId == 3 &&
         trades[1].quantity == 30 && trades[2].makerOrderId == 4 &&
         trades[2].quantity == 15 && book.getBestAsk() == 101);
    std::cout << "[2] Sweep + Mid Cancel + BestAsk: trades=" << trades.size()
              << " bestAsk=" << book.getBestAsk() << " -> "
              << (ok ? "[PASS]" : "[FAIL]") << "\n";
    if (!ok) std::exit(1);
  }

  {
    constexpr size_t COUNT = 200000;
    const auto orders = generateAdversarialOrders(42, 0, COUNT, 1);

    OrderBook directBook;
    StandardMatchingStrategy matcher;
    uint64_t directTrades = 0;
    uint64_t directChecksum = 0;
    matcher.matchBatch(directBook, orders.data(), orders.size(),
                       [&](OrderId maker, OrderId taker, int32_t ,
                           Price p, Quantity q) {
                         ++directTrades;
                         directChecksum +=
                             (maker ^ (taker * 0x9E3779B97F4A7C15ULL) ^
                              (static_cast<uint64_t>(q) << 32) ^
                              static_cast<uint64_t>(p));
                       });

    Exchange engine(1);
    engine.registerSymbol("PARITY", 0);
    engine.submitOrdersRaw(orders.data(), orders.size(), 0);
    engine.drain();

    const uint64_t asyncTrades = engine.getTotalTrades();
    const uint64_t asyncChecksum = engine.getTradeChecksum();
    const bool ok =
        (directTrades == asyncTrades && directChecksum == asyncChecksum);
    std::cout << "[3] Direct vs Async Parity: trades=" << directTrades << "/"
              << asyncTrades << " checksum=0x" << std::hex << directChecksum
              << "/0x" << asyncChecksum << std::dec << " -> "
              << (ok ? "[PASS]" : "[FAIL]") << "\n";
    if (!ok) std::exit(1);
  }

  {
    const auto ops = generateRealisticOps(99, 100000);
    OrderBook refBook, fastBook;
    StandardMatchingStrategy matcher;

    uint64_t refTrades = 0, refSum = 0;
    std::vector<Trade> tv;
    for (const auto& op : ops) {
      if (op.kind == EngineOp::Cancel) {
        refBook.cancelOrder(op.id);
      } else {
        Order o(op.id, 0, 0, static_cast<OrderSide>(op.side), OrderType::Limit,
                op.price, op.quantity);
        tv.clear();
        matcher.match(refBook, o, tv);
        for (const auto& t : tv) {
          ++refTrades;
          refSum += (t.makerOrderId ^ (t.takerOrderId * 0x9E3779B97F4A7C15ULL) ^
                     (static_cast<uint64_t>(t.quantity) << 32) ^
                     static_cast<uint64_t>(t.price));
        }
      }
    }

    uint64_t fastTrades = 0, fastSum = 0;
    matcher.processOpBatch(
        fastBook, ops.data(), ops.size(), 0,
        [&](OrderId maker, OrderId taker, int32_t, Price p, Quantity q) {
          ++fastTrades;
          fastSum += (maker ^ (taker * 0x9E3779B97F4A7C15ULL) ^
                      (static_cast<uint64_t>(q) << 32) ^
                      static_cast<uint64_t>(p));
        });

    const bool ok =
        (refTrades == fastTrades && refSum == fastSum &&
         refBook.getBestBid() == fastBook.getBestBid() &&
         refBook.getBestAsk() == fastBook.getBestAsk());
    std::cout << "[4] processOpBatch Parity: trades=" << fastTrades << "/"
              << refTrades << " bestBid=" << fastBook.getBestBid() << "/"
              << refBook.getBestBid() << " bestAsk=" << fastBook.getBestAsk()
              << "/" << refBook.getBestAsk() << " -> "
              << (ok ? "[PASS]" : "[FAIL]") << "\n";
    if (!ok) std::exit(1);
  }

  {
    constexpr size_t N = 50000;
    std::vector<std::vector<EngineOp>> streams(4);
    std::vector<std::unique_ptr<OrderBook>> seqBooks(4), ilpBooks(4);
    StandardMatchingStrategy matcher;
    for (int k = 0; k < 4; ++k) {
      streams[k] = generateRealisticOps(200 + k, N);
      seqBooks[k] = std::make_unique<OrderBook>();
      ilpBooks[k] = std::make_unique<OrderBook>();
    }

    uint64_t seqTrades = 0, seqSum = 0;
    for (int k = 0; k < 4; ++k) {
      matcher.processOpBatch(
          *seqBooks[k], streams[k].data(), N, k,
          [&](OrderId m, OrderId t, int32_t s, Price p, Quantity q) {
            ++seqTrades;
            seqSum += (m ^ (t * 0x9E3779B97F4A7C15ULL) ^
                       (static_cast<uint64_t>(q) << 32) ^
                       static_cast<uint64_t>(p) ^ static_cast<uint64_t>(s));
          });
    }

    OrderBook* bPtrs[4] = {ilpBooks[0].get(), ilpBooks[1].get(),
                           ilpBooks[2].get(), ilpBooks[3].get()};
    const EngineOp* oPtrs[4] = {streams[0].data(), streams[1].data(),
                                streams[2].data(), streams[3].data()};
    const int32_t symIds[4] = {0, 1, 2, 3};
    uint64_t ilpTrades = 0, ilpSum = 0;
    matcher.processOpBatchILP4(
        bPtrs, oPtrs, N, symIds,
        [&](OrderId m, OrderId t, int32_t s, Price p, Quantity q) {
          ++ilpTrades;
          ilpSum += (m ^ (t * 0x9E3779B97F4A7C15ULL) ^
                     (static_cast<uint64_t>(q) << 32) ^
                     static_cast<uint64_t>(p) ^ static_cast<uint64_t>(s));
        });

    bool ok = (seqTrades == ilpTrades && seqSum == ilpSum);
    for (int k = 0; k < 4; ++k) {
      ok = ok && (seqBooks[k]->getBestBid() == ilpBooks[k]->getBestBid()) &&
           (seqBooks[k]->getBestAsk() == ilpBooks[k]->getBestAsk());
    }
    std::cout << "[5] ILP4 NEON Parity: trades=" << ilpTrades << "/"
              << seqTrades << " checksum=0x" << std::hex << ilpSum << "/0x"
              << seqSum << std::dec << " -> " << (ok ? "[PASS]" : "[FAIL]")
              << "\n";
    if (!ok) std::exit(1);
  }

  {
    gpu::MetalMatcher gpuEngine;
    if (gpuEngine.isAvailable()) {
      constexpr uint32_t BOOKS = 256;
      constexpr uint32_t STEPS = 1024;
      std::vector<gpu::GpuOrderOp> ops(static_cast<size_t>(BOOKS) * STEPS);
      std::mt19937 gen(1337);
      for (uint32_t s = 0; s < STEPS; ++s) {
        for (uint32_t b = 0; b < BOOKS; ++b) {
          const uint32_t r = gen() % 100;
          gpu::GpuOrderOp op{};
          op.slot = static_cast<uint8_t>(gen() % gpu::GPU_MAX_SLOTS);
          op.side = static_cast<uint8_t>(gen() & 1);
          op.kind = (r < 25) ? 1 : 0;
          op.flags = (r >= 90) ? 1 : 0;
          op.priceTick = static_cast<uint16_t>(20 + (gen() % 24));
          op.quantity = static_cast<uint16_t>(1 + (gen() % 50));
          ops[static_cast<size_t>(s) * BOOKS + b] = op;
        }
      }
      std::vector<gpu::GpuBookResult> cpuRes(BOOKS), gpuRes(BOOKS);
      gpu::executeCpuReference(ops.data(), BOOKS, STEPS, cpuRes.data(), 1);
      const bool ran =
          gpuEngine.execute(ops.data(), BOOKS, STEPS, gpuRes.data(), nullptr, 1);
      bool ok = ran;
      for (uint32_t b = 0; b < BOOKS && ok; ++b) {
        ok = (cpuRes[b].trades == gpuRes[b].trades &&
              cpuRes[b].volume == gpuRes[b].volume &&
              cpuRes[b].checksum == gpuRes[b].checksum &&
              cpuRes[b].bestBid == gpuRes[b].bestBid &&
              cpuRes[b].bestAsk == gpuRes[b].bestAsk);
      }
      std::cout << "[6] Metal GPU vs CPU Parity (" << BOOKS << " books x "
                << STEPS << " steps, " << gpuEngine.deviceName() << "): -> "
                << (ok ? "[PASS]" : "[FAIL]") << "\n";
      if (!ok) std::exit(1);
    } else {
      std::cout << "[6] Metal GPU Parity: [SKIP] (no Metal device)\n";
    }
  }

  {
    gpu::MetalMatcher gpuEngine;
    if (gpuEngine.isAvailable()) {
      constexpr uint32_t BOOKS = 512;
      constexpr uint32_t STEPS = 1024;
      std::vector<gpu::GpuFastOp> ops(static_cast<size_t>(BOOKS) * STEPS);
      std::mt19937 gen(4242);
      for (size_t i = 0; i < ops.size(); ++i) {
        const uint32_t r = gen() % 100;
        ops[i] = gpu::makeFastOp(
            static_cast<uint8_t>(2 + (gen() % 12)),
            static_cast<uint8_t>(gen() & 1), (r < 30) ? 1 : 0,
            (r >= 90) ? 1 : 0, static_cast<uint16_t>(gen() & 0x1FF),
            static_cast<uint16_t>(1 + (gen() % 60)));
      }
      std::vector<gpu::GpuBookResult> cpuRes(BOOKS), gpuRes(BOOKS);
      gpu::executeFastStreamsCpuRef(ops.data(), BOOKS, STEPS, cpuRes.data(), 1);
      bool ok = gpuEngine.executeFastStreams(ops.data(), BOOKS, STEPS,
                                             gpuRes.data(), nullptr, 1);
      for (uint32_t b = 0; b < BOOKS && ok; ++b) {
        ok = (cpuRes[b].trades == gpuRes[b].trades &&
              cpuRes[b].volume == gpuRes[b].volume &&
              cpuRes[b].checksum == gpuRes[b].checksum &&
              cpuRes[b].bestBid == gpuRes[b].bestBid &&
              cpuRes[b].bestAsk == gpuRes[b].bestAsk);
      }
      std::cout << "[7] Metal FastStreams Parity (" << BOOKS << "x" << STEPS
                << "): -> " << (ok ? "[PASS]" : "[FAIL]") << "\n";
      if (!ok) std::exit(1);
    }
  }

  {
    gpu::MetalMatcher gpuEngine;
    if (gpuEngine.isAvailable()) {
      constexpr uint32_t BOOKS = 512;
      constexpr uint32_t STEPS = 1024;
      std::vector<gpu::GpuFastOp> feed(STEPS);
      std::vector<gpu::GpuStrategyParam> params(BOOKS);
      std::mt19937 gen(777);
      for (uint32_t s = 0; s < STEPS; ++s) {
        feed[s] = gpu::makeFastOp(
            static_cast<uint8_t>(2 + (gen() % 12)),
            static_cast<uint8_t>(gen() & 1), (gen() % 100 < 25) ? 1 : 0, 0,
            static_cast<uint16_t>(s & 0x1FF),
            static_cast<uint16_t>(5 + (gen() % 50)));
      }
      for (uint32_t b = 0; b < BOOKS; ++b) {
        params[b] = gpu::GpuStrategyParam{
            static_cast<uint8_t>(1 + (b % 4)),
            static_cast<uint8_t>(b % 3),
            static_cast<uint16_t>(5 + (b % 40))};
      }
      std::vector<gpu::GpuSweepResult> cpuRes(BOOKS), gpuRes(BOOKS);
      gpu::executeQuantSweepCpuRef(feed.data(), STEPS, params.data(), BOOKS,
                                   cpuRes.data());
      bool ok = gpuEngine.executeQuantSweep(feed.data(), STEPS, params.data(),
                                            BOOKS, gpuRes.data(), nullptr, 1);
      for (uint32_t b = 0; b < BOOKS && ok; ++b) {
        ok = (cpuRes[b].trades == gpuRes[b].trades &&
              cpuRes[b].volume == gpuRes[b].volume &&
              cpuRes[b].pnlTicks == gpuRes[b].pnlTicks &&
              cpuRes[b].netPosition == gpuRes[b].netPosition &&
              cpuRes[b].checksum == gpuRes[b].checksum);
      }
      std::cout << "[8] Metal QuantSweep Parity (" << BOOKS << "x" << STEPS
                << "): -> " << (ok ? "[PASS]" : "[FAIL]") << "\n";
      if (!ok) std::exit(1);
    }
  }

  std::cout << "[PASS] All verification checks succeeded!\n";
}

void printPercentiles(const std::string& label,
                      std::vector<double>& samplesNs) {
  if (samplesNs.empty()) return;
  std::sort(samplesNs.begin(), samplesNs.end());
  auto pct = [&](double p) -> double {
    const size_t idx = std::min(
        samplesNs.size() - 1,
        static_cast<size_t>(p * static_cast<double>(samplesNs.size())));
    return samplesNs[idx];
  };
  const double avg =
      std::reduce(samplesNs.begin(), samplesNs.end(), 0.0) /
      static_cast<double>(samplesNs.size());
  std::cout << std::left << std::setw(28) << label << " Avg=" << std::fixed
            << std::setprecision(1) << std::setw(6) << avg
            << "ns | P50=" << std::setw(5) << pct(0.50)
            << "ns | P90=" << std::setw(5) << pct(0.90)
            << "ns | P99=" << std::setw(5) << pct(0.99)
            << "ns | P99.9=" << std::setw(6) << pct(0.999)
            << "ns | Max=" << pct(0.9999) << "ns\n";
}

void runLatencySuite() {
  std::cout << "\n=== Hardware-Counter Latency Benchmark (cntvct_el0 / rdtsc) ===\n";
  const double nsPerTick = counterNsPerTick();
  constexpr size_t BATCH_K = 64;
  constexpr size_t NUM_BATCHES = 4000;
  constexpr size_t TOTAL = BATCH_K * NUM_BATCHES;
  std::cout << "Timer tick: " << std::fixed << std::setprecision(2) << nsPerTick
            << " ns | Direct ops micro-batched K=" << BATCH_K << " ("
            << std::setprecision(2) << (nsPerTick / BATCH_K)
            << " ns effective resolution)\n";

  {
    OrderBook book;
    StandardMatchingStrategy matcher;
    volatile uint64_t sinkGuard = 0;

    std::vector<double> passiveNs, aggressiveNs, cancelNs;
    passiveNs.reserve(NUM_BATCHES);
    aggressiveNs.reserve(NUM_BATCHES);
    cancelNs.reserve(NUM_BATCHES);

    std::vector<Order> passiveOrders;
    passiveOrders.reserve(TOTAL);
    for (size_t i = 0; i < TOTAL; ++i) {
      passiveOrders.emplace_back(i + 1, 0, 0, OrderSide::Buy, OrderType::Limit,
                                 10000 + static_cast<Price>(i % 200), 10);
    }

    for (size_t b = 0; b < NUM_BATCHES; ++b) {
      const uint64_t t0 = readCounter();
      for (size_t k = 0; k < BATCH_K; ++k) {
        matcher.matchFast(
            book, passiveOrders[b * BATCH_K + k],
            [&](OrderId m, OrderId t, int32_t, Price p, Quantity q) {
              sinkGuard += m ^ t ^ p ^ q;
            });
      }
      const uint64_t t1 = readCounter();
      passiveNs.push_back(static_cast<double>(t1 - t0) * nsPerTick / BATCH_K);
    }

    for (size_t b = 0; b < NUM_BATCHES; ++b) {
      const uint64_t t0 = readCounter();
      for (size_t k = 0; k < BATCH_K; ++k) {
        book.cancelOrder(b * BATCH_K + k + 1);
      }
      const uint64_t t1 = readCounter();
      cancelNs.push_back(static_cast<double>(t1 - t0) * nsPerTick / BATCH_K);
    }

    book.reset();
    std::vector<Order> buyOrders;
    buyOrders.reserve(TOTAL);
    for (size_t i = 0; i < TOTAL; ++i) {
      book.addOrder(Order(i + 1, 0, 0, OrderSide::Sell, OrderType::Limit, 10000,
                          10));
      buyOrders.emplace_back(TOTAL + i + 1, 0, 0, OrderSide::Buy,
                             OrderType::Limit, 10000, 10);
    }

    for (size_t b = 0; b < NUM_BATCHES; ++b) {
      const uint64_t t0 = readCounter();
      for (size_t k = 0; k < BATCH_K; ++k) {
        matcher.matchFast(
            book, buyOrders[b * BATCH_K + k],
            [&](OrderId m, OrderId t, int32_t, Price p, Quantity q) {
              sinkGuard += m ^ t ^ p ^ q;
            });
      }
      const uint64_t t1 = readCounter();
      aggressiveNs.push_back(static_cast<double>(t1 - t0) * nsPerTick /
                             BATCH_K);
    }

    printPercentiles("Direct Passive Add:", passiveNs);
    printPercentiles("Direct Aggressive Match:", aggressiveNs);
    printPercentiles("Direct O(1) Cancel:", cancelNs);
    (void)sinkGuard;
  }

  {
    constexpr size_t ASYNC_SAMPLES = 50000;
    Exchange engine(1);
    const int32_t symId = engine.registerSymbol("LAT", 0);
    std::vector<uint64_t> submitTs(ASYNC_SAMPLES * 2 + 2, 0);
    std::vector<double> e2eNs;
    e2eNs.reserve(ASYNC_SAMPLES);
    std::atomic<size_t> seen{0};

    engine.setTradeCallback([&](const std::vector<Trade>& trades) {
      const uint64_t now = readCounter();
      for (const auto& t : trades) {
        const uint64_t t0 = submitTs[t.takerOrderId];
        if (t0 > 0) {
          e2eNs.push_back(static_cast<double>(now - t0) * nsPerTick);
          seen.fetch_add(1, std::memory_order_release);
        }
      }
    });

    for (size_t i = 0; i < ASYNC_SAMPLES; ++i) {
      engine.submitOrder(
          Order(i + 1, 0, symId, OrderSide::Sell, OrderType::Limit, 10000, 10),
          0);
    }
    engine.drain();

    for (size_t i = 0; i < ASYNC_SAMPLES; ++i) {
      const OrderId id = ASYNC_SAMPLES + i + 1;
      const size_t before = seen.load(std::memory_order_relaxed);
      submitTs[id] = readCounter();
      engine.submitOrder(
          Order(id, 0, symId, OrderSide::Buy, OrderType::Limit, 10000, 10), 0);
      while (seen.load(std::memory_order_acquire) == before) {
        cpu_pause();
      }
    }

    printPercentiles("Async SPSC E2E (paced):", e2eNs);
  }
}

void runDirectRealistic(int numShards, int runs = 5, double runSeconds = 0.5) {
  constexpr size_t POOL_SIZE = 65536;

  std::cout << "\n=== Direct Shard-per-Core: Realistic L3 Flow ("
            << numShards << " shards, time-boxed " << std::fixed
            << std::setprecision(2) << runSeconds << "s/run) ===\n";
  std::cout << "Mix: 50% Passive Add | 35% O(1) Cancel (FIFO-aged) | 15% Aggressive Match "
            << "(16B EngineOp, full FIFO + live 32B Trade ring + checksum)\n";

  std::vector<std::vector<EngineOp>> shardOps(static_cast<size_t>(numShards));
  std::vector<std::unique_ptr<OrderBook>> books(static_cast<size_t>(numShards));
  std::vector<std::unique_ptr<Trade[]>> tradeRings(
      static_cast<size_t>(numShards));
  for (int s = 0; s < numShards; ++s) {
    shardOps[static_cast<size_t>(s)] = generateRealisticOps(100 + s, POOL_SIZE);
    books[static_cast<size_t>(s)] = std::make_unique<OrderBook>();
    tradeRings[static_cast<size_t>(s)] =
        std::make_unique<Trade[]>(Exchange::TRADE_RING_SIZE);
  }

  std::barrier startBarrier(numShards + 1);
  std::barrier endBarrier(numShards + 1);
  std::atomic<bool> runActive{false};
  std::atomic<bool> stopFlag{false};
  std::vector<uint64_t> shardOpsDone(static_cast<size_t>(numShards), 0);
  std::vector<uint64_t> shardTrades(static_cast<size_t>(numShards), 0);
  std::vector<uint64_t> shardChecksum(static_cast<size_t>(numShards), 0);

  std::vector<std::jthread> threads;
  threads.reserve(static_cast<size_t>(numShards));
  for (int s = 0; s < numShards; ++s) {
    threads.emplace_back([&, s]() {
      Exchange::setHighQoS();
      Exchange::pinThread(s);

      OrderBook& book = *books[static_cast<size_t>(s)];
      const auto& ops = shardOps[static_cast<size_t>(s)];
      Trade* tradeRing = tradeRings[static_cast<size_t>(s)].get();
      StandardMatchingStrategy matcher;

      {
        uint32_t tIdx = 0;
        matcher.processOpBatch(
            book, ops.data(), ops.size(), s,
            [&](OrderId m, OrderId t, int32_t sym, Price p, Quantity q) {
              tradeRing[tIdx++ & (Exchange::TRADE_RING_SIZE - 1)] =
                  Trade{m, t, sym, p, q};
            });
        shardChecksum[static_cast<size_t>(s)] =
            foldTradeRing(tradeRing, Exchange::TRADE_RING_SIZE);
        book.reset();
      }

      while (true) {
        startBarrier.arrive_and_wait();
        if (stopFlag.load(std::memory_order_relaxed)) return;

        uint32_t tIdx = 0;
        uint64_t localOps = 0;
        uint64_t localTrades = 0;
        uint64_t localChecksum = 0;
        auto sink = [&](OrderId maker, OrderId taker, int32_t sym, Price p,
                        Quantity q) {
          tradeRing[tIdx++ & (Exchange::TRADE_RING_SIZE - 1)] =
              Trade{maker, taker, sym, p, q};
          ++localTrades;
          localChecksum += (maker ^ (taker * 0x9E3779B97F4A7C15ULL) ^
                            (static_cast<uint64_t>(q) << 32) ^
                            static_cast<uint64_t>(p));
        };

        while (runActive.load(std::memory_order_relaxed)) {
          matcher.processOpBatch(book, ops.data(), ops.size(), s, sink);
          localOps += ops.size();
        }

        localChecksum ^= foldTradeRing(tradeRing, Exchange::TRADE_RING_SIZE);
        shardOpsDone[static_cast<size_t>(s)] = localOps;
        shardTrades[static_cast<size_t>(s)] = localTrades;
        shardChecksum[static_cast<size_t>(s)] = localChecksum;
        endBarrier.arrive_and_wait();
        book.reset();
      }
    });
  }

  std::vector<long long> throughputs;
  throughputs.reserve(static_cast<size_t>(runs));
  uint64_t sumOps = 0, lastTrades = 0, lastChecksum = 0;
  const auto durationUs =
      std::chrono::microseconds(static_cast<long long>(runSeconds * 1e6));

  for (int run = 0; run < runs; ++run) {
    runActive.store(true, std::memory_order_release);
    startBarrier.arrive_and_wait();
    const auto t0 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(durationUs);
    runActive.store(false, std::memory_order_release);
    endBarrier.arrive_and_wait();
    const auto t1 = std::chrono::steady_clock::now();

    const double secs = std::chrono::duration<double>(t1 - t0).count();
    uint64_t opsDone = 0, trades = 0, checksum = 0;
    for (int s = 0; s < numShards; ++s) {
      opsDone += shardOpsDone[static_cast<size_t>(s)];
      trades += shardTrades[static_cast<size_t>(s)];
      checksum ^= shardChecksum[static_cast<size_t>(s)];
    }
    sumOps += opsDone;
    lastTrades = trades;
    lastChecksum = checksum;

    const long long tput =
        static_cast<long long>(static_cast<double>(opsDone) / secs);
    throughputs.push_back(tput);

    std::cout << "Run " << std::setw(2) << (run + 1) << ": " << std::fixed
              << std::setprecision(4) << secs << "s | " << tput
              << " ops/s (" << std::setprecision(2)
              << (static_cast<double>(tput) / 1e6) << "M/s) | Ops=" << opsDone
              << " | Trades=" << trades << "\n";
  }

  stopFlag.store(true, std::memory_order_relaxed);
  startBarrier.arrive_and_wait();
  threads.clear();

  printStats("Direct Realistic L3 (" + std::to_string(numShards) + " cores)",
             throughputs, sumOps / static_cast<uint64_t>(runs), lastTrades,
             lastChecksum);
}

void runDirectILP4(int numShards, int runs = 5, double runSeconds = 0.5) {
  constexpr size_t POOL_SIZE = 65536;
  const int totalBooks = numShards * 4;

  std::cout << "\n=== Direct 4-Way Multi-Symbol ILP (NEON): " << numShards
            << " cores, " << totalBooks << " independent L3 books ===\n";
  std::cout << "Mix: 50% Passive Add | 35% O(1) Cancel (FIFO-aged) | 15% "
               "Aggressive Match (16B EngineOp, live 32B Trade ring)\n";

  std::vector<std::vector<EngineOp>> allOps(static_cast<size_t>(totalBooks));
  std::vector<std::unique_ptr<OrderBook>> allBooks(
      static_cast<size_t>(totalBooks));
  std::vector<std::unique_ptr<Trade[]>> tradeRings(
      static_cast<size_t>(numShards));
  for (int b = 0; b < totalBooks; ++b) {
    allOps[static_cast<size_t>(b)] = generateRealisticOps(300 + b, POOL_SIZE);
    allBooks[static_cast<size_t>(b)] = std::make_unique<OrderBook>();
  }
  for (int s = 0; s < numShards; ++s) {
    tradeRings[static_cast<size_t>(s)] =
        std::make_unique<Trade[]>(Exchange::TRADE_RING_SIZE);
  }

  std::barrier startBarrier(numShards + 1);
  std::barrier endBarrier(numShards + 1);
  std::atomic<bool> runActive{false};
  std::atomic<bool> stopFlag{false};
  std::vector<uint64_t> shardOpsDone(static_cast<size_t>(numShards), 0);
  std::vector<uint64_t> shardTrades(static_cast<size_t>(numShards), 0);
  std::vector<uint64_t> shardChecksum(static_cast<size_t>(numShards), 0);

  std::vector<std::jthread> threads;
  threads.reserve(static_cast<size_t>(numShards));
  for (int s = 0; s < numShards; ++s) {
    threads.emplace_back([&, s]() {
      Exchange::setHighQoS();
      Exchange::pinThread(s);
      OrderBook* bPtrs[4];
      const EngineOp* oPtrs[4];
      int32_t syms[4];
      for (int k = 0; k < 4; ++k) {
        const int idx = s * 4 + k;
        bPtrs[k] = allBooks[static_cast<size_t>(idx)].get();
        oPtrs[k] = allOps[static_cast<size_t>(idx)].data();
        syms[k] = idx;
      }
      Trade* tradeRing = tradeRings[static_cast<size_t>(s)].get();
      StandardMatchingStrategy matcher;

      {
        uint32_t tIdx = 0;
        matcher.processOpBatchILP4(
            bPtrs, oPtrs, POOL_SIZE, syms,
            [&](OrderId m, OrderId t, int32_t sym, Price p, Quantity q) {
              tradeRing[tIdx++ & (Exchange::TRADE_RING_SIZE - 1)] =
                  Trade{m, t, sym, p, q};
            });
        shardChecksum[static_cast<size_t>(s)] =
            foldTradeRing(tradeRing, Exchange::TRADE_RING_SIZE);
        for (int k = 0; k < 4; ++k) bPtrs[k]->reset();
      }

      while (true) {
        startBarrier.arrive_and_wait();
        if (stopFlag.load(std::memory_order_relaxed)) return;

        uint32_t tIdx = 0;
        uint64_t localOps = 0, localTrades = 0, localChecksum = 0;
        auto sink = [&](OrderId m, OrderId t, int32_t sym, Price p,
                        Quantity q) {
          tradeRing[tIdx++ & (Exchange::TRADE_RING_SIZE - 1)] =
              Trade{m, t, sym, p, q};
          ++localTrades;
          localChecksum += (m ^ (t * 0x9E3779B97F4A7C15ULL) ^
                            (static_cast<uint64_t>(q) << 32) ^
                            static_cast<uint64_t>(p));
        };

        while (runActive.load(std::memory_order_relaxed)) {
          matcher.processOpBatchILP4(bPtrs, oPtrs, POOL_SIZE, syms, sink);
          localOps += POOL_SIZE * 4;
        }

        localChecksum ^= foldTradeRing(tradeRing, Exchange::TRADE_RING_SIZE);
        shardOpsDone[static_cast<size_t>(s)] = localOps;
        shardTrades[static_cast<size_t>(s)] = localTrades;
        shardChecksum[static_cast<size_t>(s)] = localChecksum;
        endBarrier.arrive_and_wait();
        for (int k = 0; k < 4; ++k) bPtrs[k]->reset();
      }
    });
  }

  std::vector<long long> throughputs;
  throughputs.reserve(static_cast<size_t>(runs));
  uint64_t sumOps = 0, lastTrades = 0, lastChecksum = 0;
  const auto durationUs =
      std::chrono::microseconds(static_cast<long long>(runSeconds * 1e6));

  for (int run = 0; run < runs; ++run) {
    runActive.store(true, std::memory_order_release);
    startBarrier.arrive_and_wait();
    const auto t0 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(durationUs);
    runActive.store(false, std::memory_order_release);
    endBarrier.arrive_and_wait();
    const auto t1 = std::chrono::steady_clock::now();

    const double secs = std::chrono::duration<double>(t1 - t0).count();
    uint64_t opsDone = 0, trades = 0, checksum = 0;
    for (int s = 0; s < numShards; ++s) {
      opsDone += shardOpsDone[static_cast<size_t>(s)];
      trades += shardTrades[static_cast<size_t>(s)];
      checksum ^= shardChecksum[static_cast<size_t>(s)];
    }
    sumOps += opsDone;
    lastTrades = trades;
    lastChecksum = checksum;
    const long long tput =
        static_cast<long long>(static_cast<double>(opsDone) / secs);
    throughputs.push_back(tput);

    std::cout << "Run " << std::setw(2) << (run + 1) << ": " << std::fixed
              << std::setprecision(4) << secs << "s | " << tput << " ops/s ("
              << std::setprecision(2) << (static_cast<double>(tput) / 1e6)
              << "M/s) | Ops=" << opsDone << " | Trades=" << trades << "\n";
  }

  stopFlag.store(true, std::memory_order_relaxed);
  startBarrier.arrive_and_wait();
  threads.clear();

  printStats("Direct 4-Way ILP (" + std::to_string(numShards) + " cores, " +
                 std::to_string(totalBooks) + " books)",
             throughputs, sumOps / static_cast<uint64_t>(runs), lastTrades,
             lastChecksum);
}

void runGpuBenchmark(int runs = 5) {
  gpu::MetalMatcher matcher;
  if (!matcher.isAvailable()) {
    std::cout << "\n=== GPU Parallel L3 FIFO Benchmark: [SKIP] (no Metal device) ===\n";
    return;
  }

  constexpr uint32_t NUM_BOOKS = 16384;
  constexpr uint32_t NUM_STEPS = 8192;
  constexpr uint32_t PASSES = 1;
  const size_t totalOps = static_cast<size_t>(NUM_BOOKS) * NUM_STEPS;

  std::cout << "\n=== Apple Metal Zero-Copy GPU L3 FIFO Benchmark ("
            << matcher.deviceName() << ") ===\n";
  std::cout << "Config: " << NUM_BOOKS << " parallel L3 FIFO books x "
            << NUM_STEPS << " steps = " << totalOps
            << " real coalesced ops/dispatch ("
            << (totalOps * sizeof(gpu::GpuOrderOp) / (1024 * 1024))
            << " MB shared buffer)\n";
  std::cout << "Fidelity: 64-level bitmask + 128-slot doubly-linked FIFO + O(1) "
               "cancel + IOC + live checksum\n";

  gpu::GpuOrderOp* mapped = matcher.mapInputBuffer(totalOps);
  if (!mapped) {
    std::cerr << "Failed to allocate Metal shared buffer\n";
    return;
  }

  std::cout << "Generating " << totalOps << " coalesced GPU L3 ops...\n";
  const uint32_t genThreads = std::max(1u, std::thread::hardware_concurrency());
  {
    std::vector<std::jthread> workers;
    workers.reserve(genThreads);
    for (uint32_t t = 0; t < genThreads; ++t) {
      workers.emplace_back([&, t]() {
        std::mt19937 g(9000 + t);
        for (uint32_t b = t; b < NUM_BOOKS; b += genThreads) {
          uint8_t nextSlot = 0;
          for (uint32_t s = 0; s < NUM_STEPS; ++s) {
            const uint32_t r = g() % 100;
            gpu::GpuOrderOp op{};
            if (r < 50) {
              const uint8_t side = static_cast<uint8_t>(g() & 1);
              op.priceTick =
                  static_cast<uint16_t>(side ? (33 + (g() % 12)) : (19 + (g() % 12)));
              op.quantity = static_cast<uint16_t>(10 + (g() % 90));
              op.slot = nextSlot++ & 127;
              op.side = side;
              op.kind = 0;
              op.flags = 0;
            } else if (r < 85) {
              op.slot = static_cast<uint8_t>((nextSlot - 1 - (g() % 64)) & 127);
              op.kind = 1;
            } else {
              const uint8_t side = static_cast<uint8_t>(g() & 1);
              op.priceTick = static_cast<uint16_t>(side ? 18 : 45);
              op.quantity = static_cast<uint16_t>(10 + (g() % 90));
              op.slot = nextSlot++ & 127;
              op.side = side;
              op.kind = 0;
              op.flags = 0;
            }
            mapped[static_cast<size_t>(s) * NUM_BOOKS + b] = op;
          }
        }
      });
    }
  }

  std::vector<gpu::GpuBookResult> results(NUM_BOOKS);
  gpu::GpuBatchStats stats;

  if (!matcher.executeMapped(NUM_BOOKS, NUM_STEPS, results.data(), &stats,
                             PASSES)) {
    std::cerr << "GPU warmup failed\n";
    return;
  }

  std::vector<long long> throughputs;
  throughputs.reserve(static_cast<size_t>(runs));
  for (int run = 0; run < runs; ++run) {
    if (!matcher.executeMapped(NUM_BOOKS, NUM_STEPS, results.data(), &stats,
                               PASSES)) {
      std::cerr << "GPU dispatch failed\n";
      return;
    }
    const long long tput = static_cast<long long>(
        static_cast<double>(stats.totalOps) / stats.elapsedSeconds);
    throughputs.push_back(tput);
    std::cout << "Run " << std::setw(2) << (run + 1) << ": " << std::fixed
              << std::setprecision(4) << stats.elapsedSeconds << "s | " << tput
              << " ops/s (" << std::setprecision(2)
              << (static_cast<double>(tput) / 1e9)
              << "B/s) | Trades=" << stats.totalTrades << "\n";
  }

  printStats("Apple Metal GPU L3 FIFO (" + std::to_string(NUM_BOOKS) +
                 " books)",
             throughputs, stats.totalOps, stats.totalTrades,
             stats.combinedChecksum);

  {
    constexpr uint32_t FAST_BOOKS = 32768;
    constexpr uint32_t FAST_STEPS = 8192;
    const size_t fastOps = static_cast<size_t>(FAST_BOOKS) * FAST_STEPS;
    std::cout << "\n=== Apple Metal High-Occupancy FastStreams ("
              << matcher.deviceName() << ", 256 threads/tg, 16 KB SRAM) ===\n";
    std::cout << "Config: " << FAST_BOOKS << " independent 16-level books x "
              << FAST_STEPS << " steps = " << fastOps << " unique 4B ops ("
              << (fastOps * sizeof(gpu::GpuFastOp) / (1024 * 1024))
              << " MB shared buffer)\n";

    gpu::GpuFastOp* fMapped = matcher.mapFastInputBuffer(fastOps);
    if (fMapped) {
      const uint32_t genThreads =
          std::max(1u, std::thread::hardware_concurrency());
      std::vector<std::jthread> workers;
      for (uint32_t t = 0; t < genThreads; ++t) {
        workers.emplace_back([&, t]() {
          std::mt19937 g(12000 + t);
          for (uint32_t b = t; b < FAST_BOOKS; b += genThreads) {
            for (uint32_t s = 0; s < FAST_STEPS; ++s) {
              const uint32_t r = g() % 100;
              fMapped[static_cast<size_t>(s) * FAST_BOOKS + b] = gpu::makeFastOp(
                  static_cast<uint8_t>(2 + (g() % 12)),
                  static_cast<uint8_t>(g() & 1), (r < 30) ? 1 : 0, 0,
                  static_cast<uint16_t>(s & 0x1FF),
                  static_cast<uint16_t>(5 + (g() % 55)));
            }
          }
        });
      }
      workers.clear();

      std::vector<gpu::GpuBookResult> fRes(FAST_BOOKS);
      gpu::GpuBatchStats fStats;
      matcher.executeFastStreamsMapped(FAST_BOOKS, FAST_STEPS, fRes.data(),
                                       &fStats, 1);

      std::vector<long long> fTputs;
      for (int run = 0; run < runs; ++run) {
        matcher.executeFastStreamsMapped(FAST_BOOKS, FAST_STEPS, fRes.data(),
                                         &fStats, 1);
        const long long tput = static_cast<long long>(
            static_cast<double>(fStats.totalOps) / fStats.elapsedSeconds);
        fTputs.push_back(tput);
        std::cout << "Run " << std::setw(2) << (run + 1) << ": " << std::fixed
                  << std::setprecision(4) << fStats.elapsedSeconds << "s | "
                  << tput << " ops/s (" << std::setprecision(2)
                  << (static_cast<double>(tput) / 1e9)
                  << "B/s) | Trades=" << fStats.totalTrades << "\n";
      }
      printStats("Metal GPU FastStreams (" + std::to_string(FAST_BOOKS) +
                     " books)",
                 fTputs, fStats.totalOps, fStats.totalTrades,
                 fStats.combinedChecksum);
    }
  }

  {
    constexpr uint32_t SWEEP_BOOKS = 32768;
    constexpr uint32_t SWEEP_STEPS = 65536;
    std::cout << "\n=== Apple Metal Quant Strategy Sweep ("
              << matcher.deviceName() << ", 256 threads/tg, 16 KB SRAM) ===\n";
    std::cout << "Config: " << SWEEP_BOOKS
              << " parallel strategies x " << SWEEP_STEPS
              << " shared market events (+ quotes every 4th step) = "
              << (static_cast<uint64_t>(SWEEP_BOOKS) *
                  (SWEEP_STEPS + (SWEEP_STEPS / 4) * 2))
              << " real book ops/dispatch\n";

    std::vector<gpu::GpuFastOp> feed(SWEEP_STEPS);
    std::vector<gpu::GpuStrategyParam> params(SWEEP_BOOKS);
    std::mt19937 gen(20240110);
    for (uint32_t s = 0; s < SWEEP_STEPS; ++s) {
      feed[s] = gpu::makeFastOp(
          static_cast<uint8_t>(2 + (gen() % 12)),
          static_cast<uint8_t>(gen() & 1), (gen() % 100 < 25) ? 1 : 0, 0,
          static_cast<uint16_t>(s & 0x1FF),
          static_cast<uint16_t>(5 + (gen() % 55)));
    }
    for (uint32_t b = 0; b < SWEEP_BOOKS; ++b) {
      params[b] = gpu::GpuStrategyParam{
          static_cast<uint8_t>(1 + (gen() % 4)),
          static_cast<uint8_t>(gen() % 3),
          static_cast<uint16_t>(5 + (gen() % 40))};
    }

    std::vector<gpu::GpuSweepResult> sRes(SWEEP_BOOKS);
    gpu::GpuBatchStats sStats;
    matcher.executeQuantSweep(feed.data(), SWEEP_STEPS, params.data(),
                              SWEEP_BOOKS, sRes.data(), &sStats, 1);

    std::vector<long long> sTputs;
    for (int run = 0; run < runs; ++run) {
      matcher.executeQuantSweep(feed.data(), SWEEP_STEPS, params.data(),
                                SWEEP_BOOKS, sRes.data(), &sStats, 1);
      const long long tput = static_cast<long long>(
          static_cast<double>(sStats.totalOps) / sStats.elapsedSeconds);
      sTputs.push_back(tput);
      std::cout << "Run " << std::setw(2) << (run + 1) << ": " << std::fixed
                << std::setprecision(4) << sStats.elapsedSeconds << "s | "
                << tput << " ops/s (" << std::setprecision(2)
                << (static_cast<double>(tput) / 1e9)
                << "B/s) | Trades=" << sStats.totalTrades << "\n";
    }
    printStats("Metal GPU Quant Sweep (" + std::to_string(SWEEP_BOOKS) +
                   " strategies)",
               sTputs, sStats.totalOps, sStats.totalTrades,
               sStats.combinedChecksum);
  }
}

void runBinanceReplay(const std::string& filename) {
  const int fd = open(filename.c_str(), O_RDONLY);
  if (fd < 0) {
    std::cerr << "Failed to open Binance aggTrades CSV: " << filename << "\n";
    return;
  }
  struct stat st {};
  if (fstat(fd, &st) != 0 || st.st_size <= 0) {
    close(fd);
    std::cerr << "Empty Binance CSV\n";
    return;
  }
  const size_t fileSize = static_cast<size_t>(st.st_size);
  void* mapped = mmap(nullptr, fileSize, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (mapped == MAP_FAILED) {
    std::cerr << "mmap failed\n";
    return;
  }

  std::cout << "\n=== Binance Spot aggTrades Replay (BTC ETF Approval Day) ===\n";
  std::cout << "File: " << filename << " (" << (fileSize / (1024 * 1024))
            << " MB)\n";

  const char* p = static_cast<const char*>(mapped);
  const char* end = p + fileSize;
  std::vector<Order> orders;
  orders.reserve(4000000);
  OrderId nextId = 1;
  Price firstPrice = -1;

  auto parseDec = [](const char*& cur, const char* lim, int fracDigits) -> int64_t {
    int64_t whole = 0;
    while (cur < lim && *cur >= '0' && *cur <= '9') {
      whole = whole * 10 + (*cur - '0');
      ++cur;
    }
    int64_t frac = 0;
    int seen = 0;
    if (cur < lim && *cur == '.') {
      ++cur;
      while (cur < lim && *cur >= '0' && *cur <= '9') {
        if (seen < fracDigits) {
          frac = frac * 10 + (*cur - '0');
          ++seen;
        }
        ++cur;
      }
    }
    int64_t scale = 1;
    for (int i = 0; i < fracDigits; ++i) scale *= 10;
    while (seen < fracDigits) {
      frac *= 10;
      ++seen;
    }
    return whole * scale + frac;
  };

  auto tParse0 = std::chrono::steady_clock::now();
  while (p < end) {

    if (*p < '0' || *p > '9') {
      while (p < end && *p != '\n') ++p;
      if (p < end) ++p;
      continue;
    }

    while (p < end && *p != ',' && *p != '\n') ++p;
    if (p >= end || *p != ',') {
      if (p < end) ++p;
      continue;
    }
    ++p;

    const Price absPrice = parseDec(p, end, 2);
    if (firstPrice < 0) firstPrice = absPrice;
    int32_t centered = static_cast<int32_t>(
        absPrice - firstPrice + OrderBook::MAX_PRICE / 2);
    centered = std::clamp(centered, 0, OrderBook::MAX_PRICE - 1);

    if (p >= end || *p != ',') {
      while (p < end && *p != '\n') ++p;
      if (p < end) ++p;
      continue;
    }
    ++p;

    int64_t q = parseDec(p, end, 4);
    if (q <= 0) q = 1;
    const Quantity qty = static_cast<Quantity>(std::min<int64_t>(q, 10000000));

    for (int skip = 0; skip < 3 && p < end; ++skip) {
      while (p < end && *p != ',' && *p != '\n') ++p;
      if (p < end && *p == ',') ++p;
    }

    const bool isBuyerMaker = (p < end && (*p == 't' || *p == 'T'));
    while (p < end && *p != '\n') ++p;
    if (p < end) ++p;

    const OrderSide side =
        isBuyerMaker ? OrderSide::Sell : OrderSide::Buy;
    const OrderId makerId = nextId++;
    const OrderId takerId = nextId++;
    if (nextId > 200000) nextId = 1;

    orders.emplace_back(makerId, 0, 0,
                        isBuyerMaker ? OrderSide::Buy : OrderSide::Sell,
                        OrderType::Limit, centered, qty);
    orders.emplace_back(takerId, 0, 0, side, OrderType::Limit, centered, qty);
  }
  auto tParse1 = std::chrono::steady_clock::now();
  munmap(mapped, fileSize);

  const double parseSecs =
      std::chrono::duration<double>(tParse1 - tParse0).count();
  std::cout << "Parsed " << (orders.size() / 2) << " real BTCUSDT trades -> "
            << orders.size() << " L3 orders in " << std::fixed
            << std::setprecision(4) << parseSecs << "s\n";

  if (orders.empty()) return;
  OrderBook book;
  StandardMatchingStrategy matcher;
  uint64_t trades = 0, checksum = 0;
  auto tMatch0 = std::chrono::steady_clock::now();
  matcher.matchBatch(
      book, orders.data(), orders.size(),
      [&](OrderId m, OrderId t, int32_t, Price pr, Quantity qt) {
        ++trades;
        checksum += (m ^ (t * 0x9E3779B97F4A7C15ULL) ^
                     (static_cast<uint64_t>(qt) << 32) ^
                     static_cast<uint64_t>(pr));
      });
  auto tMatch1 = std::chrono::steady_clock::now();
  const double matchSecs =
      std::chrono::duration<double>(tMatch1 - tMatch0).count();
  std::cout << "  [1-Thread L3 Match] " << matchSecs << "s -> "
            << static_cast<uint64_t>(orders.size() / matchSecs)
            << " ops/sec (" << std::setprecision(2)
            << (orders.size() / matchSecs / 1e6) << "M/s) | Trades=" << trades
            << " | Checksum=0x" << std::hex << checksum << std::dec << "\n";
}

void runDirectAdversarial(int numShards, int runs = 5,
                          double runSeconds = 0.5) {
  constexpr size_t POOL_SIZE = 200000;

  std::cout << "\n=== Direct Shard-per-Core: Adversarial 50/50 Random ("
            << numShards << " shards, time-boxed " << std::fixed
            << std::setprecision(2) << runSeconds << "s/run) ===\n";
  std::cout << "Config: price in [10000..10020], 50/50 Buy/Sell (~79% trade "
            << "rate), 40B Order, full FIFO + O(1) cancel + live 32B Trade ring\n";

  std::vector<std::vector<Order>> shardOrders(static_cast<size_t>(numShards));
  std::vector<std::unique_ptr<OrderBook>> books(static_cast<size_t>(numShards));
  std::vector<std::unique_ptr<Trade[]>> tradeRings(
      static_cast<size_t>(numShards));
  for (int s = 0; s < numShards; ++s) {
    shardOrders[static_cast<size_t>(s)] =
        generateAdversarialOrders(s, s, POOL_SIZE, 1);
    books[static_cast<size_t>(s)] = std::make_unique<OrderBook>();
    tradeRings[static_cast<size_t>(s)] =
        std::make_unique<Trade[]>(Exchange::TRADE_RING_SIZE);
  }

  std::barrier startBarrier(numShards + 1);
  std::barrier endBarrier(numShards + 1);
  std::atomic<bool> runActive{false};
  std::atomic<bool> stopFlag{false};
  std::vector<uint64_t> shardOpsDone(static_cast<size_t>(numShards), 0);
  std::vector<uint64_t> shardTrades(static_cast<size_t>(numShards), 0);
  std::vector<uint64_t> shardChecksum(static_cast<size_t>(numShards), 0);

  std::vector<std::jthread> threads;
  threads.reserve(static_cast<size_t>(numShards));
  for (int s = 0; s < numShards; ++s) {
    threads.emplace_back([&, s]() {
      Exchange::setHighQoS();
      Exchange::pinThread(s);

      OrderBook& book = *books[static_cast<size_t>(s)];
      const auto& orders = shardOrders[static_cast<size_t>(s)];
      Trade* tradeRing = tradeRings[static_cast<size_t>(s)].get();
      StandardMatchingStrategy matcher;

      {
        uint32_t tIdx = 0;
        matcher.matchBatch(
            book, orders.data(), orders.size(),
            [&](OrderId m, OrderId t, int32_t sym, Price p, Quantity q) {
              tradeRing[tIdx++ & (Exchange::TRADE_RING_SIZE - 1)] =
                  Trade{m, t, sym, p, q};
            });
        shardChecksum[static_cast<size_t>(s)] =
            foldTradeRing(tradeRing, Exchange::TRADE_RING_SIZE);
        book.reset();
      }

      while (true) {
        startBarrier.arrive_and_wait();
        if (stopFlag.load(std::memory_order_relaxed)) return;

        uint32_t tIdx = 0;
        uint64_t localOps = 0;
        uint64_t localTrades = 0;
        uint64_t localChecksum = 0;
        auto sink = [&](OrderId maker, OrderId taker, int32_t sym, Price p,
                        Quantity q) {
          tradeRing[tIdx++ & (Exchange::TRADE_RING_SIZE - 1)] =
              Trade{maker, taker, sym, p, q};
          ++localTrades;
          localChecksum += (maker ^ (taker * 0x9E3779B97F4A7C15ULL) ^
                            (static_cast<uint64_t>(q) << 32) ^
                            static_cast<uint64_t>(p));
        };

        while (runActive.load(std::memory_order_relaxed)) {
          matcher.matchBatch(book, orders.data(), orders.size(), sink);
          localOps += orders.size();
        }

        localChecksum ^= foldTradeRing(tradeRing, Exchange::TRADE_RING_SIZE);
        shardOpsDone[static_cast<size_t>(s)] = localOps;
        shardTrades[static_cast<size_t>(s)] = localTrades;
        shardChecksum[static_cast<size_t>(s)] = localChecksum;
        endBarrier.arrive_and_wait();
        book.reset();
      }
    });
  }

  std::vector<long long> throughputs;
  throughputs.reserve(static_cast<size_t>(runs));
  uint64_t sumOps = 0, lastTrades = 0, lastChecksum = 0;
  const auto durationUs =
      std::chrono::microseconds(static_cast<long long>(runSeconds * 1e6));

  for (int run = 0; run < runs; ++run) {
    runActive.store(true, std::memory_order_release);
    startBarrier.arrive_and_wait();
    const auto t0 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(durationUs);
    runActive.store(false, std::memory_order_release);
    endBarrier.arrive_and_wait();
    const auto t1 = std::chrono::steady_clock::now();

    const double secs = std::chrono::duration<double>(t1 - t0).count();
    uint64_t opsDone = 0, trades = 0, checksum = 0;
    for (int s = 0; s < numShards; ++s) {
      opsDone += shardOpsDone[static_cast<size_t>(s)];
      trades += shardTrades[static_cast<size_t>(s)];
      checksum ^= shardChecksum[static_cast<size_t>(s)];
    }
    sumOps += opsDone;
    lastTrades = trades;
    lastChecksum = checksum;

    const long long tput =
        static_cast<long long>(static_cast<double>(opsDone) / secs);
    throughputs.push_back(tput);

    std::cout << "Run " << std::setw(2) << (run + 1) << ": " << std::fixed
              << std::setprecision(4) << secs << "s | " << tput
              << " orders/s (" << std::setprecision(2)
              << (static_cast<double>(tput) / 1e6) << "M/s) | Ops=" << opsDone
              << " | Trades=" << trades << "\n";
  }

  stopFlag.store(true, std::memory_order_relaxed);
  startBarrier.arrive_and_wait();
  threads.clear();

  printStats(
      "Direct Adversarial 50/50 (" + std::to_string(numShards) + " cores)",
      throughputs, sumOps / static_cast<uint64_t>(runs), lastTrades,
      lastChecksum);
}

void runAsyncBenchmark(int numShards, int runs = 5) {
  constexpr size_t POOL_SIZE = 200000;
  constexpr size_t ORDERS_PER_SHARD = 10000000;
  constexpr size_t ITERS = ORDERS_PER_SHARD / POOL_SIZE;
  const uint64_t totalOrders =
      static_cast<uint64_t>(numShards) * ORDERS_PER_SHARD;

  {
    std::cout << "\n=== Async Lock-Free SPSC Pipeline: Adversarial 50/50 ("
              << numShards << " producers + " << numShards
              << " shard workers) ===\n";

    Exchange engine(numShards);
    std::vector<std::vector<Order>> threadOrders(static_cast<size_t>(numShards));
    for (int i = 0; i < numShards; ++i) {
      const int32_t symId =
          engine.registerSymbol("SYM-" + std::to_string(i), i);
      threadOrders[static_cast<size_t>(i)] =
          generateAdversarialOrders(i, symId, POOL_SIZE, 1);
    }

    for (int i = 0; i < numShards; ++i) {
      engine.submitOrdersRaw(threadOrders[static_cast<size_t>(i)].data(),
                             POOL_SIZE, i);
    }
    engine.drain();
    engine.reset();

    std::barrier startBarrier(numShards + 1);
    std::barrier endBarrier(numShards + 1);
    std::atomic<bool> stopFlag{false};

    std::vector<std::jthread> producers;
    producers.reserve(static_cast<size_t>(numShards));
    for (int i = 0; i < numShards; ++i) {
      producers.emplace_back([&, i]() {
        Exchange::setHighQoS();
        Exchange::pinThread(i + numShards);
        const auto& orders = threadOrders[static_cast<size_t>(i)];

        while (true) {
          startBarrier.arrive_and_wait();
          if (stopFlag.load(std::memory_order_relaxed)) return;

          for (size_t it = 0; it < ITERS; ++it) {
            engine.submitOrdersRaw(orders.data(), orders.size(), i);
          }
          engine.drain();
          endBarrier.arrive_and_wait();
        }
      });
    }

    std::vector<long long> throughputs;
    throughputs.reserve(static_cast<size_t>(runs));
    uint64_t lastTrades = 0, lastChecksum = 0;
    for (int run = 0; run < runs; ++run) {
      startBarrier.arrive_and_wait();
      const auto t0 = std::chrono::steady_clock::now();
      endBarrier.arrive_and_wait();
      const auto t1 = std::chrono::steady_clock::now();

      const double secs = std::chrono::duration<double>(t1 - t0).count();
      const long long tput =
          static_cast<long long>(static_cast<double>(totalOrders) / secs);
      throughputs.push_back(tput);
      lastTrades = engine.getTotalTrades();
      lastChecksum = engine.getTradeChecksum();

      std::cout << "Run " << std::setw(2) << (run + 1) << ": " << std::fixed
                << std::setprecision(4) << secs << "s | " << tput
                << " orders/s (" << std::setprecision(2)
                << (static_cast<double>(tput) / 1e6)
                << "M/s) | Trades=" << lastTrades << "\n";
      engine.reset();
    }

    stopFlag.store(true, std::memory_order_relaxed);
    startBarrier.arrive_and_wait();
    producers.clear();

    printStats("Async SPSC Adversarial (" + std::to_string(numShards) + "+" +
                   std::to_string(numShards) + " cores)",
               throughputs, totalOrders, lastTrades, lastChecksum);
  }

  {
    std::cout << "\n=== Async Lock-Free SPSC Pipeline: Realistic L3 Flow ("
              << numShards << " producers + " << numShards
              << " shard workers) ===\n";

    Exchange engine(numShards);
    std::vector<int32_t> symIds(static_cast<size_t>(numShards));
    std::vector<std::vector<EngineOp>> threadOps(static_cast<size_t>(numShards));
    for (int i = 0; i < numShards; ++i) {
      symIds[static_cast<size_t>(i)] =
          engine.registerSymbol("RSYM-" + std::to_string(i), i);
      threadOps[static_cast<size_t>(i)] =
          generateRealisticOps(100 + i, POOL_SIZE);
    }

    for (int i = 0; i < numShards; ++i) {
      engine.submitOpsRaw(threadOps[static_cast<size_t>(i)].data(), POOL_SIZE,
                          symIds[static_cast<size_t>(i)], i);
    }
    engine.drain();
    engine.reset();

    std::barrier startBarrier(numShards + 1);
    std::barrier endBarrier(numShards + 1);
    std::atomic<bool> stopFlag{false};

    std::vector<std::jthread> producers;
    producers.reserve(static_cast<size_t>(numShards));
    for (int i = 0; i < numShards; ++i) {
      producers.emplace_back([&, i]() {
        Exchange::setHighQoS();
        Exchange::pinThread(i + numShards);
        const auto& ops = threadOps[static_cast<size_t>(i)];
        const int32_t sid = symIds[static_cast<size_t>(i)];

        while (true) {
          startBarrier.arrive_and_wait();
          if (stopFlag.load(std::memory_order_relaxed)) return;

          for (size_t it = 0; it < ITERS; ++it) {
            engine.submitOpsRaw(ops.data(), ops.size(), sid, i);
          }
          engine.drain();
          endBarrier.arrive_and_wait();
        }
      });
    }

    std::vector<long long> throughputs;
    throughputs.reserve(static_cast<size_t>(runs));
    uint64_t lastTrades = 0, lastChecksum = 0;
    for (int run = 0; run < runs; ++run) {
      startBarrier.arrive_and_wait();
      const auto t0 = std::chrono::steady_clock::now();
      endBarrier.arrive_and_wait();
      const auto t1 = std::chrono::steady_clock::now();

      const double secs = std::chrono::duration<double>(t1 - t0).count();
      const long long tput =
          static_cast<long long>(static_cast<double>(totalOrders) / secs);
      throughputs.push_back(tput);
      lastTrades = engine.getTotalTrades();
      lastChecksum = engine.getTradeChecksum();

      std::cout << "Run " << std::setw(2) << (run + 1) << ": " << std::fixed
                << std::setprecision(4) << secs << "s | " << tput
                << " ops/s (" << std::setprecision(2)
                << (static_cast<double>(tput) / 1e6)
                << "M/s) | Trades=" << lastTrades << "\n";
      engine.reset();
    }

    stopFlag.store(true, std::memory_order_relaxed);
    startBarrier.arrive_and_wait();
    producers.clear();

    printStats("Async SPSC Realistic L3 (" + std::to_string(numShards) + "+" +
                   std::to_string(numShards) + " cores)",
               throughputs, totalOrders, lastTrades, lastChecksum);
  }
}

std::vector<std::string> splitString(const std::string& s, char delimiter) {
  std::vector<std::string> tokens;
  std::string token;
  std::istringstream tokenStream(s);
  while (std::getline(tokenStream, token, delimiter)) {
    tokens.push_back(token);
  }
  return tokens;
}

std::vector<Order> readCsv(const std::string& filename, int32_t symbolId,
                           Price& outBasePrice) {
  std::vector<Order> orders;
  std::ifstream file(filename);
  if (!file.is_open()) {
    std::cerr << "Failed to open file: " << filename << "\n";
    return orders;
  }

  std::string line;
  std::getline(file, line);

  bool hasBase = false;
  OrderId nextId = 1;
  while (std::getline(file, line)) {
    if (line.empty()) continue;
    auto tokens = splitString(line, ',');
    if (tokens.size() < 5) continue;

    const std::string& typeStr = tokens[1];
    if (typeStr == "C") continue;

    const std::string& sideStr = tokens[2];
    const double priceFloat = std::stod(tokens[3]);
    const double qtyFloat = std::stod(tokens[4]);

    const Price price = static_cast<Price>(priceFloat * 100.0);
    if (!hasBase) {
      outBasePrice = std::max<Price>(0, price - OrderBook::MAX_PRICE / 2);
      hasBase = true;
    }
    Quantity qty = static_cast<Quantity>(qtyFloat * 10000.0);
    if (qty == 0) qty = 1;

    const OrderSide side = (sideStr == "B") ? OrderSide::Buy : OrderSide::Sell;
    orders.emplace_back(nextId++, 0, symbolId, side, OrderType::Limit, price,
                        qty);
  }

  std::cout << "Loaded " << orders.size() << " orders from " << filename
            << " (basePrice=" << outBasePrice << ")\n";
  return orders;
}

void runCsvReplay(const std::string& filename) {
  std::cout << "\n=== Running CSV Replay Mode ===\n";
  Exchange engine(1);
  const int32_t symbolId = engine.registerSymbol("REPLAY", 0);
  Price basePrice = 0;
  auto orders = readCsv(filename, symbolId, basePrice);
  if (orders.empty()) {
    std::cerr << "No orders loaded. Exiting.\n";
    return;
  }
  if (auto* book = engine.getOrderBookMutable(symbolId)) {
    book->setBasePrice(basePrice);
  }

  const int iterations = std::max(
      1, static_cast<int>(10000000 / std::max<size_t>(1, orders.size())));
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < iterations; ++i) {
    engine.submitOrdersRaw(orders.data(), orders.size(), 0);
  }
  engine.drain();
  const auto t1 = std::chrono::steady_clock::now();

  const double secs = std::chrono::duration<double>(t1 - t0).count();
  const uint64_t totalOps =
      static_cast<uint64_t>(orders.size()) * static_cast<uint64_t>(iterations);
  const uint64_t tput =
      static_cast<uint64_t>(static_cast<double>(totalOps) / secs);
  std::cout << "Replay Complete: " << secs << "s | " << totalOps << " ops | "
            << tput << " orders/sec | Trades=" << engine.getTotalTrades()
            << "\n";
}

}

int main(int argc, char* argv[]) {
  bool verifyMode = false;
  bool latencyMode = false;
  bool directOnly = false;
  bool ilp4Only = false;
  bool gpuOnly = false;
  bool stressOnly = false;
  bool asyncOnly = false;
  int customShards = 0;
  uint64_t maxItchMsgs = 20000000;
  std::string itchFile;
  std::string csvFile;
  std::string binanceFile;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--verify" || arg == "-v") {
      verifyMode = true;
    } else if (arg == "--latency" || arg == "-l") {
      latencyMode = true;
    } else if (arg == "--direct") {
      directOnly = true;
    } else if (arg == "--ilp4") {
      ilp4Only = true;
    } else if (arg == "--gpu") {
      gpuOnly = true;
    } else if (arg == "--stress") {
      stressOnly = true;
    } else if (arg == "--async") {
      asyncOnly = true;
    } else if (arg == "--shards" && i + 1 < argc) {
      customShards = std::stoi(argv[++i]);
    } else if (arg == "--max-messages" && i + 1 < argc) {
      maxItchMsgs = std::stoull(argv[++i]);
    } else if (arg == "--itch" && i + 1 < argc) {
      itchFile = argv[++i];
    } else if (arg == "--binance" && i + 1 < argc) {
      binanceFile = argv[++i];
    } else if (arg == "--replay" && i + 1 < argc) {
      csvFile = argv[++i];
    }
  }

  if (verifyMode) {
    runVerification();
    return 0;
  }
  if (!itchFile.empty()) {
    return itch::runReplay(itchFile, maxItchMsgs);
  }
  if (!binanceFile.empty()) {
    runBinanceReplay(binanceFile);
    return 0;
  }
  if (!csvFile.empty()) {
    runCsvReplay(csvFile);
    return 0;
  }
  if (latencyMode) {
    runLatencySuite();
    return 0;
  }

  const int totalCores =
      std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
  const int directShards = (customShards > 0) ? customShards : totalCores;
  const int asyncShards =
      (customShards > 0) ? customShards : std::max(1, totalCores / 2);

  if (gpuOnly) {
    runGpuBenchmark();
  } else if (ilp4Only) {
    runDirectILP4(directShards);
  } else if (directOnly) {
    runDirectRealistic(directShards);
  } else if (stressOnly) {
    runDirectAdversarial(directShards);
  } else if (asyncOnly) {
    runAsyncBenchmark(asyncShards);
  } else {
    runDirectRealistic(directShards);
    runDirectILP4(directShards);
    runDirectAdversarial(directShards);
    runAsyncBenchmark(asyncShards);
    runGpuBenchmark();
  }

  return 0;
}
