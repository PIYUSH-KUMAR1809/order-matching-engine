#include "Exchange.hpp"

#include <algorithm>
#include <iostream>

#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#ifdef FASTLOB_HAVE_NUMA
#include <numa.h>
#endif
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <mach/thread_policy.h>
#include <pthread/qos.h>
#endif

Exchange::Exchange(int numWorkers, bool startWorkers)
    : workersStarted_(startWorkers) {
  if (numWorkers <= 0) {
    numWorkers = static_cast<int>(std::thread::hardware_concurrency());
  }
  if (numWorkers == 0) numWorkers = 1;

  shards_.resize(static_cast<size_t>(numWorkers));
  for (int i = 0; i < numWorkers; ++i) {
    shards_[static_cast<size_t>(i)] = std::make_unique<Shard>();
  }

  if (startWorkers) {
    workers_.reserve(static_cast<size_t>(numWorkers));
    for (int i = 0; i < numWorkers; ++i) {
      workers_.emplace_back(&Exchange::workerLoop, this, i);
    }
  }
}

Exchange::~Exchange() { stop(); }

void Exchange::stop() {
  if (stopped_.exchange(true, std::memory_order_acq_rel)) return;
  if (!workersStarted_) return;

  for (auto &shard : shards_) {
    shard->stopRequested_.store(true, std::memory_order_release);
  }
  workers_.clear();
}

int32_t Exchange::registerSymbol(const std::string &symbol, int shardId) {
  auto it = symbolNameToId_.find(symbol);
  if (it != symbolNameToId_.end()) {
    return it->second;
  }

  const int32_t symbolId = static_cast<int32_t>(symbolIdToName_.size());
  if (static_cast<size_t>(symbolId) >= MAX_FAST_SYMBOLS) {
    std::cerr << "Error: MAX_FAST_SYMBOLS exceeded\n";
    return -1;
  }

  symbolIdToName_.push_back(symbol);
  symbolNameToId_[symbol] = symbolId;

  if (shardId < 0 || shardId >= static_cast<int>(shards_.size())) {
    shardId = symbolId % static_cast<int>(shards_.size());
  }
  symbolIdToShardId_.push_back(shardId);

  auto &shard = *shards_[static_cast<size_t>(shardId)];
  auto book = std::make_unique<OrderBook>();
  OrderBook *raw = book.get();
  shard.ownedBooks.push_back(std::move(book));
  shard.bookPtrs[static_cast<size_t>(symbolId)].store(
      raw, std::memory_order_release);

  return symbolId;
}

std::string Exchange::getSymbolName(int32_t symbolId) const {
  if (symbolId >= 0 &&
      symbolId < static_cast<int32_t>(symbolIdToName_.size())) {
    return symbolIdToName_[static_cast<size_t>(symbolId)];
  }
  return "UNKNOWN";
}

void Exchange::flush() {

}

void Exchange::drain() {
  if (!workersStarted_) return;
  for (auto &shard : shards_) {
    const uint64_t target =
        shard->submittedCount_.load(std::memory_order_acquire);
    int spins = 0;
    while (shard->processedCount_.load(std::memory_order_acquire) < target) {
      if (++spins < 1024) {
        cpu_pause();
      } else {
        std::this_thread::yield();
        spins = 0;
      }
    }
  }
}

void Exchange::submitOrder(const Order &order, int shardHint,
                           std::chrono::nanoseconds *wait_duration) {
  const int32_t symbolId = order.symbolId;
  size_t shardId = 0;

  if (shardHint >= 0 && shardHint < static_cast<int>(shards_.size())) {
    shardId = static_cast<size_t>(shardHint);
  } else if (symbolId >= 0 &&
             symbolId < static_cast<int32_t>(symbolIdToShardId_.size())) {
    shardId = static_cast<size_t>(symbolIdToShardId_[static_cast<size_t>(symbolId)]);
  } else {
    return;
  }

  auto &shard = *shards_[shardId];
  Command cmd;
  cmd.id = order.id;
  cmd.price = order.price;
  cmd.symbolId = symbolId;
  cmd.quantity = order.quantity;
  cmd.type = Command::Add;
  cmd.side = order.side;
  cmd.orderType = order.type;

  if (wait_duration) {
    auto start = std::chrono::steady_clock::now();
    shard.queue.push_block(cmd);
    auto end = std::chrono::steady_clock::now();
    *wait_duration = (end - start);
  } else {
    shard.queue.push_block(cmd);
  }

  const uint64_t s = shard.submittedCount_.load(std::memory_order_relaxed);
  shard.submittedCount_.store(s + 1, std::memory_order_release);
}

void Exchange::submitOrdersRaw(const Order *orders, size_t count, int shardId) {
  if (shardId < 0 || shardId >= static_cast<int>(shards_.size()) || count == 0) {
    return;
  }

  auto &shard = *shards_[static_cast<size_t>(shardId)];
  size_t idx = 0;
  int spins = 0;

  while (idx < count) {
    Command *p1 = nullptr;
    Command *p2 = nullptr;
    size_t n1 = 0;
    size_t n2 = 0;
    const size_t want = std::min<size_t>(count - idx, 512);
    const size_t got = shard.queue.reserve_write(want, p1, n1, p2, n2);
    if (got == 0) {
      if (++spins < 256) {
        cpu_pause();
      } else {
        std::this_thread::yield();
        spins = 0;
      }
      continue;
    }
    spins = 0;

    for (size_t k = 0; k < n1; ++k) {
      const Order &o = orders[idx + k];
      Command &c = p1[k];
      c.id = o.id;
      c.price = o.price;
      c.symbolId = o.symbolId;
      c.quantity = o.quantity;
      c.type = Command::Add;
      c.side = o.side;
      c.orderType = o.type;
    }
    for (size_t k = 0; k < n2; ++k) {
      const Order &o = orders[idx + n1 + k];
      Command &c = p2[k];
      c.id = o.id;
      c.price = o.price;
      c.symbolId = o.symbolId;
      c.quantity = o.quantity;
      c.type = Command::Add;
      c.side = o.side;
      c.orderType = o.type;
    }

    shard.queue.commit_write(got);
    idx += got;
  }

  const uint64_t s = shard.submittedCount_.load(std::memory_order_relaxed);
  shard.submittedCount_.store(s + count, std::memory_order_release);
}

void Exchange::submitOpsRaw(const EngineOp *ops, size_t count, int32_t symbolId,
                            int shardId) {
  if (shardId < 0 || shardId >= static_cast<int>(shards_.size()) || count == 0) {
    return;
  }

  auto &shard = *shards_[static_cast<size_t>(shardId)];
  size_t idx = 0;
  int spins = 0;

  while (idx < count) {
    Command *p1 = nullptr;
    Command *p2 = nullptr;
    size_t n1 = 0;
    size_t n2 = 0;
    const size_t want = std::min<size_t>(count - idx, 512);
    const size_t got = shard.queue.reserve_write(want, p1, n1, p2, n2);
    if (got == 0) {
      if (++spins < 256) {
        cpu_pause();
      } else {
        std::this_thread::yield();
        spins = 0;
      }
      continue;
    }
    spins = 0;

    for (size_t k = 0; k < n1; ++k) {
      const EngineOp &op = ops[idx + k];
      Command &c = p1[k];
      c.id = op.id;
      c.price = op.price;
      c.symbolId = symbolId;
      c.quantity = op.quantity;
      c.type = (op.kind == EngineOp::Cancel) ? Command::Cancel : Command::Add;
      c.side = static_cast<OrderSide>(op.side);
      c.orderType = OrderType::Limit;
    }
    for (size_t k = 0; k < n2; ++k) {
      const EngineOp &op = ops[idx + n1 + k];
      Command &c = p2[k];
      c.id = op.id;
      c.price = op.price;
      c.symbolId = symbolId;
      c.quantity = op.quantity;
      c.type = (op.kind == EngineOp::Cancel) ? Command::Cancel : Command::Add;
      c.side = static_cast<OrderSide>(op.side);
      c.orderType = OrderType::Limit;
    }

    shard.queue.commit_write(got);
    idx += got;
  }

  const uint64_t s = shard.submittedCount_.load(std::memory_order_relaxed);
  shard.submittedCount_.store(s + count, std::memory_order_release);
}

void Exchange::submitOrders(const std::vector<Order> &orders, int shardHint) {
  if (orders.empty()) return;
  if (shardHint >= 0 && shardHint < static_cast<int>(shards_.size())) {
    submitOrdersRaw(orders.data(), orders.size(), shardHint);
    return;
  }
  for (const auto &order : orders) {
    submitOrder(order, -1);
  }
}

void Exchange::cancelOrder(int32_t symbolId, OrderId orderId) {
  if (symbolId < 0 ||
      symbolId >= static_cast<int32_t>(symbolIdToShardId_.size())) {
    return;
  }
  const size_t shardId =
      static_cast<size_t>(symbolIdToShardId_[static_cast<size_t>(symbolId)]);
  auto &shard = *shards_[shardId];

  Command cmd;
  cmd.id = orderId;
  cmd.symbolId = symbolId;
  cmd.type = Command::Cancel;
  shard.queue.push_block(cmd);

  const uint64_t s = shard.submittedCount_.load(std::memory_order_relaxed);
  shard.submittedCount_.store(s + 1, std::memory_order_release);
}

void Exchange::reduceOrder(int32_t symbolId, OrderId orderId,
                           Quantity cancelQty) {
  if (symbolId < 0 ||
      symbolId >= static_cast<int32_t>(symbolIdToShardId_.size())) {
    return;
  }
  const size_t shardId =
      static_cast<size_t>(symbolIdToShardId_[static_cast<size_t>(symbolId)]);
  auto &shard = *shards_[shardId];

  Command cmd;
  cmd.id = orderId;
  cmd.symbolId = symbolId;
  cmd.quantity = cancelQty;
  cmd.type = Command::Reduce;
  shard.queue.push_block(cmd);

  const uint64_t s = shard.submittedCount_.load(std::memory_order_relaxed);
  shard.submittedCount_.store(s + 1, std::memory_order_release);
}

void Exchange::modifyOrder(int32_t symbolId, OrderId orderId, Price newPrice,
                           Quantity newQty) {
  if (symbolId < 0 ||
      symbolId >= static_cast<int32_t>(symbolIdToShardId_.size())) {
    return;
  }
  const size_t shardId =
      static_cast<size_t>(symbolIdToShardId_[static_cast<size_t>(symbolId)]);
  auto &shard = *shards_[shardId];

  Command cmd;
  cmd.id = orderId;
  cmd.symbolId = symbolId;
  cmd.price = newPrice;
  cmd.quantity = newQty;
  cmd.type = Command::Modify;
  shard.queue.push_block(cmd);

  const uint64_t s = shard.submittedCount_.load(std::memory_order_relaxed);
  shard.submittedCount_.store(s + 1, std::memory_order_release);
}

void Exchange::reset() {
  if (!workersStarted_) {
    for (auto &shard : shards_) {
      for (auto &b : shard->ownedBooks) b->reset();
      shard->tradeCount_.store(0, std::memory_order_relaxed);
      shard->tradeChecksum_.store(0, std::memory_order_relaxed);
    }
    return;
  }

  drain();
  for (auto &shard : shards_) {
    const uint64_t next =
        shard->resetEpoch_.load(std::memory_order_relaxed) + 1;
    shard->resetEpoch_.store(next, std::memory_order_release);
  }
  for (auto &shard : shards_) {
    const uint64_t target = shard->resetEpoch_.load(std::memory_order_relaxed);
    int spins = 0;
    while (shard->resetAckEpoch_.load(std::memory_order_acquire) < target) {
      if (++spins < 1024) {
        cpu_pause();
      } else {
        std::this_thread::yield();
        spins = 0;
      }
    }
  }
}

void Exchange::setTradeCallback(TradeCallback cb) { onTrade_ = std::move(cb); }

uint64_t Exchange::getTotalTrades() const {
  uint64_t total = 0;
  for (const auto &shard : shards_) {
    total += shard->tradeCount_.load(std::memory_order_acquire);
  }
  return total;
}

uint64_t Exchange::getTradeChecksum() const {
  uint64_t total = 0;
  for (const auto &shard : shards_) {
    total ^= shard->tradeChecksum_.load(std::memory_order_acquire);
  }
  return total;
}

void Exchange::pinThread(int coreId) {
#ifdef __linux__
  cpu_set_t cpuset;
  CPU_ZERO(&cpuset);
  CPU_SET(coreId, &cpuset);
  pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
#ifdef FASTLOB_HAVE_NUMA
  if (numa_available() >= 0) {
    const int node = numa_node_of_cpu(coreId);
    if (node >= 0) {
      numa_set_preferred(node);
    }
  }
#endif
#elif defined(__APPLE__)
  thread_affinity_policy_data_t policy = {static_cast<integer_t>(coreId + 1)};
  thread_policy_set(mach_thread_self(), THREAD_AFFINITY_POLICY,
                    reinterpret_cast<thread_policy_t>(&policy),
                    THREAD_AFFINITY_POLICY_COUNT);
#endif
}

void Exchange::setHighQoS() {
#ifdef __APPLE__
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
}

void Exchange::workerLoop(int shardId) {
  setHighQoS();
  pinThread(shardId);

  auto &shard = *shards_[static_cast<size_t>(shardId)];
  constexpr size_t BATCH_SIZE = 512;
  uint32_t tradeRingIdx = 0;
  uint64_t localProcessed = 0;
  uint64_t localResetAck = 0;
  int emptySpins = 0;

  while (true) {
    const Command *p1 = nullptr;
    const Command *p2 = nullptr;
    size_t n1 = 0;
    size_t n2 = 0;
    const size_t count = shard.queue.peek_batch(BATCH_SIZE, p1, n1, p2, n2);

    if (count == 0) {
      const uint64_t reqReset =
          shard.resetEpoch_.load(std::memory_order_acquire);
      if (__builtin_expect(reqReset != localResetAck, 0)) {
        for (auto &b : shard.ownedBooks) b->reset();
        shard.tradeBuffer.clear();
        shard.tradeCount_.store(0, std::memory_order_relaxed);
        shard.tradeChecksum_.store(0, std::memory_order_relaxed);
        tradeRingIdx = 0;
        localResetAck = reqReset;
        shard.resetAckEpoch_.store(localResetAck, std::memory_order_release);
        emptySpins = 0;
        continue;
      }

      if (__builtin_expect(
              shard.stopRequested_.load(std::memory_order_acquire), 0)) {
        return;
      }

      if (++emptySpins < 256) {
        cpu_pause();
      } else {
        std::this_thread::yield();
        emptySpins = 0;
      }
      continue;
    }

    emptySpins = 0;
    uint64_t batchTrades = 0;
    uint64_t batchChecksum = 0;
    const bool hasCallback = static_cast<bool>(onTrade_);

    auto processChunk = [&](const Command *cmds, size_t n) {
      size_t i = 0;
      while (i < n) {
        const int32_t symId = cmds[i].symbolId;
        if (__builtin_expect(
                static_cast<size_t>(symId) >= MAX_FAST_SYMBOLS, 0)) {
          ++i;
          continue;
        }
        OrderBook *book =
            shard.bookPtrs[static_cast<size_t>(symId)].load(
                std::memory_order_relaxed);
        if (__builtin_expect(book == nullptr, 0)) {
          ++i;
          continue;
        }

        size_t j = i + 1;
        while (j < n && cmds[j].symbolId == symId) ++j;
        const size_t runLen = j - i;

        if (__builtin_expect(!hasCallback, 1)) {
          shard.matchingStrategy.matchCommandChunk(
              *book, cmds + i, runLen,
              [&](OrderId maker, OrderId taker, int32_t sym, Price p,
                  Quantity q) {
                shard.tradeRing[tradeRingIdx++ & (TRADE_RING_SIZE - 1)] =
                    Trade{maker, taker, sym, p, q};
                ++batchTrades;
                batchChecksum +=
                    (maker ^ (taker * 0x9E3779B97F4A7C15ULL) ^
                     (static_cast<uint64_t>(q) << 32) ^
                     static_cast<uint64_t>(p));
              });
        } else {
          shard.matchingStrategy.matchCommandChunk(
              *book, cmds + i, runLen,
              [&](OrderId maker, OrderId taker, int32_t sym, Price p,
                  Quantity q) {
                shard.tradeBuffer.emplace_back(maker, taker, sym, p, q);
                ++batchTrades;
                batchChecksum +=
                    (maker ^ (taker * 0x9E3779B97F4A7C15ULL) ^
                     (static_cast<uint64_t>(q) << 32) ^
                     static_cast<uint64_t>(p));
              });
        }
        i = j;
      }
    };

    processChunk(p1, n1);
    if (n2 > 0) processChunk(p2, n2);
    shard.queue.commit_pop(count);

    if (batchTrades > 0) {
      shard.tradeCount_.store(
          shard.tradeCount_.load(std::memory_order_relaxed) + batchTrades,
          std::memory_order_release);
      shard.tradeChecksum_.store(
          shard.tradeChecksum_.load(std::memory_order_relaxed) + batchChecksum,
          std::memory_order_release);
      if (hasCallback && !shard.tradeBuffer.empty()) {
        onTrade_(shard.tradeBuffer);
        shard.tradeBuffer.clear();
      }
    }

    localProcessed += count;
    shard.processedCount_.store(localProcessed, std::memory_order_release);
  }
}

void Exchange::printOrderBook(int32_t symbolId) const {
  const OrderBook *book = getOrderBook(symbolId);
  if (book) {
    std::cout << "Symbol ID: " << symbolId << " (" << getSymbolName(symbolId)
              << ")\n";
    book->printBook();
  } else {
    std::cout << "OrderBook for Symbol ID " << symbolId << " not found.\n";
  }
}

void Exchange::printAllOrderBooks() const {
  for (size_t sid = 0; sid < symbolIdToName_.size(); ++sid) {
    printOrderBook(static_cast<int32_t>(sid));
  }
}

const OrderBook *Exchange::getOrderBook(int32_t symbolId) const {
  if (symbolId < 0 ||
      symbolId >= static_cast<int32_t>(symbolIdToShardId_.size()))
    return nullptr;

  const size_t shardId =
      static_cast<size_t>(symbolIdToShardId_[static_cast<size_t>(symbolId)]);
  return shards_[shardId]->bookPtrs[static_cast<size_t>(symbolId)].load(
      std::memory_order_acquire);
}

OrderBook *Exchange::getOrderBookMutable(int32_t symbolId) {
  if (symbolId < 0 ||
      symbolId >= static_cast<int32_t>(symbolIdToShardId_.size()))
    return nullptr;

  const size_t shardId =
      static_cast<size_t>(symbolIdToShardId_[static_cast<size_t>(symbolId)]);
  return shards_[shardId]->bookPtrs[static_cast<size_t>(symbolId)].load(
      std::memory_order_acquire);
}
