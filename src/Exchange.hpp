#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "MatchingStrategy.hpp"
#include "OrderBook.hpp"
#include "RingBuffer.hpp"

class Exchange {
 public:
  using TradeCallback = std::function<void(const std::vector<Trade> &)>;
  static constexpr size_t MAX_FAST_SYMBOLS = 1024;
  static constexpr size_t TRADE_RING_SIZE = 4096;

  explicit Exchange(int numWorkers = 0, bool startWorkers = true);
  ~Exchange();

  Exchange(const Exchange &) = delete;
  Exchange &operator=(const Exchange &) = delete;
  Exchange(Exchange &&) = delete;
  Exchange &operator=(Exchange &&) = delete;

  struct Command {
    enum Type : uint8_t { Add = 0, Cancel = 1, Reduce = 2, Modify = 3 };
    OrderId id = 0;
    Price price = 0;
    int32_t symbolId = 0;
    Quantity quantity = 0;
    uint8_t type = Add;
    OrderSide side = OrderSide::Buy;
    OrderType orderType = OrderType::Limit;
    uint8_t pad[5]{};
  };
  static_assert(sizeof(Command) == 32, "Command must be 32 bytes");

  void submitOrder(const Order &order, int shardHint = -1,
                   std::chrono::nanoseconds *wait_duration = nullptr);
  void submitOrders(const std::vector<Order> &orders, int shardHint = -1);
  void submitOrdersRaw(const Order *orders, size_t count, int shardId);
  void submitOpsRaw(const EngineOp *ops, size_t count, int32_t symbolId,
                    int shardId);
  void cancelOrder(int32_t symbolId, OrderId orderId);
  void reduceOrder(int32_t symbolId, OrderId orderId, Quantity cancelQty);
  void modifyOrder(int32_t symbolId, OrderId orderId, Price newPrice,
                   Quantity newQty);
  void stop();
  void flush();
  void drain();
  void reset();

  int32_t registerSymbol(const std::string &symbol, int shardId);
  std::string getSymbolName(int32_t symbolId) const;

  void setTradeCallback(TradeCallback cb);

  void printOrderBook(int32_t symbolId) const;
  void printAllOrderBooks() const;
  const OrderBook *getOrderBook(int32_t symbolId) const;
  OrderBook *getOrderBookMutable(int32_t symbolId);

  uint64_t getTotalTrades() const;
  uint64_t getTradeChecksum() const;
  int getNumShards() const { return static_cast<int>(shards_.size()); }

  static void pinThread(int coreId);
  static void setHighQoS();

 private:
  struct alignas(128) Shard {
    RingBuffer<Command> queue{65536};

    std::vector<std::unique_ptr<OrderBook>> ownedBooks;
    std::array<std::atomic<OrderBook *>, MAX_FAST_SYMBOLS> bookPtrs{};
    StandardMatchingStrategy matchingStrategy;
    std::vector<Trade> tradeBuffer;
    std::array<Trade, TRADE_RING_SIZE> tradeRing{};

    alignas(128) std::atomic<uint64_t> submittedCount_{0};
    alignas(128) std::atomic<uint64_t> processedCount_{0};
    alignas(128) std::atomic<uint64_t> tradeCount_{0};
    alignas(128) std::atomic<uint64_t> tradeChecksum_{0};
    alignas(128) std::atomic<uint64_t> resetEpoch_{0};
    alignas(128) std::atomic<uint64_t> resetAckEpoch_{0};
    alignas(128) std::atomic<bool> stopRequested_{false};

    Shard() {
      tradeBuffer.reserve(65536);
      for (auto &p : bookPtrs) p.store(nullptr, std::memory_order_relaxed);
    }
  };

  void workerLoop(int shardId);

  std::vector<std::unique_ptr<Shard>> shards_;
  std::vector<std::jthread> workers_;
  bool workersStarted_ = false;
  std::atomic<bool> stopped_{false};
  TradeCallback onTrade_;

  std::unordered_map<std::string, int32_t> symbolNameToId_;
  std::vector<std::string> symbolIdToName_;
  std::vector<int> symbolIdToShardId_;
};
