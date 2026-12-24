#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "Exchange.hpp"
#include "MatchingStrategy.hpp"
#include "OrderBook.hpp"
#include "Replication.hpp"
#include "RingBuffer.hpp"
#include "RiskEngine.hpp"
#include "TcpServer.hpp"
#include "Wal.hpp"
#include "c_api.h"
#include "feeds/CmeMdp3.hpp"
#include "feeds/CryptoFeed.hpp"
#include "gpu/GpuMatcher.hpp"
#include "protocols/FixCodec.hpp"
#include "protocols/MarketDataPublisher.hpp"
#include "protocols/OuchCodec.hpp"

class ExchangeLogicTest : public ::testing::Test {
 protected:
  std::vector<Trade> capturedTrades;
  std::mutex tradeMutex;
  std::condition_variable tradeCv;
  Exchange engine;

  void SetUp() override {
    engine.setTradeCallback([this](const std::vector<Trade>& trades) {
      std::lock_guard<std::mutex> lock(tradeMutex);
      capturedTrades.insert(capturedTrades.end(), trades.begin(), trades.end());
      tradeCv.notify_all();
    });
  }

  void clearTrades() {
    std::lock_guard<std::mutex> lock(tradeMutex);
    capturedTrades.clear();
  }

  std::vector<Trade> waitForTrades(
      size_t count,
      std::chrono::milliseconds timeout = std::chrono::milliseconds(200)) {
    engine.flush();
    std::unique_lock<std::mutex> lock(tradeMutex);
    tradeCv.wait_for(lock, timeout,
                     [&] { return capturedTrades.size() >= count; });
    return capturedTrades;
  }

  void waitForProcessing() { engine.drain(); }
};

namespace {
int countActiveOrdersAt(OrderBook* book, Price price, OrderSide side) {
  const auto& level = book->getLevel(price, side);
  if (level.ring == nullptr) return 0;
  int count = 0;
  for (uint32_t idx = level.head; idx != level.tail; ++idx) {
    if (level.ring[idx & level.mask].quantity > 0) count++;
  }
  return count;
}

const RestingOrder* getFirstActive(const OrderBook* book, Price price,
                                   OrderSide side) {
  const auto& level = book->getLevel(price, side);
  if (level.ring == nullptr) return nullptr;
  for (uint32_t idx = level.head; idx != level.tail; ++idx) {
    const RestingOrder& ro = level.ring[idx & level.mask];
    if (ro.quantity > 0) return &ro;
  }
  return nullptr;
}
}

TEST_F(ExchangeLogicTest, AddOrder) {
  int32_t symId = engine.registerSymbol("TEST", -1);
  engine.submitOrder(
      Order(1, 0, symId, OrderSide::Sell, OrderType::Limit, 10000, 10));

  engine.stop();

  OrderBook* book = const_cast<OrderBook*>(engine.getOrderBook(symId));
  ASSERT_NE(book, nullptr);

  ASSERT_EQ(countActiveOrdersAt(book, 10000, OrderSide::Sell), 1);

  const RestingOrder* node = getFirstActive(book, 10000, OrderSide::Sell);
  ASSERT_NE(node, nullptr);
  ASSERT_EQ(node->quantity, 10);
}

TEST_F(ExchangeLogicTest, MatchFull) {
  int32_t symId = engine.registerSymbol("TEST", -1);
  engine.submitOrder(
      Order(1, 0, symId, OrderSide::Sell, OrderType::Limit, 10000, 10));
  engine.submitOrder(
      Order(2, 0, symId, OrderSide::Buy, OrderType::Limit, 10000, 10));

  auto trades = waitForTrades(1);
  ASSERT_EQ(trades.size(), 1);
  ASSERT_EQ(trades[0].quantity, 10);

  engine.stop();

  OrderBook* book = const_cast<OrderBook*>(engine.getOrderBook(symId));
  ASSERT_NE(book, nullptr);

  ASSERT_EQ(countActiveOrdersAt(book, 10000, OrderSide::Sell), 0);
  ASSERT_EQ(countActiveOrdersAt(book, 10000, OrderSide::Buy), 0);
}

TEST_F(ExchangeLogicTest, MatchPartial) {
  int32_t symId = engine.registerSymbol("TEST", -1);
  engine.submitOrder(
      Order(1, 0, symId, OrderSide::Sell, OrderType::Limit, 10000, 20));
  engine.submitOrder(
      Order(2, 0, symId, OrderSide::Buy, OrderType::Limit, 10000, 10));

  auto trades = waitForTrades(1);
  ASSERT_EQ(trades.size(), 1);
  ASSERT_EQ(trades[0].quantity, 10);

  engine.stop();

  OrderBook* book = const_cast<OrderBook*>(engine.getOrderBook(symId));
  ASSERT_NE(book, nullptr);

  ASSERT_EQ(countActiveOrdersAt(book, 10000, OrderSide::Sell), 1);
  const RestingOrder* node = getFirstActive(book, 10000, OrderSide::Sell);
  ASSERT_NE(node, nullptr);
  ASSERT_EQ(node->quantity, 10);
  ASSERT_EQ(node->id, 1);
}

TEST_F(ExchangeLogicTest, NoMatch) {
  int32_t symId = engine.registerSymbol("TEST", -1);
  engine.submitOrder(
      Order(1, 0, symId, OrderSide::Sell, OrderType::Limit, 10100, 10));
  engine.submitOrder(
      Order(2, 0, symId, OrderSide::Buy, OrderType::Limit, 10000, 10));

  auto loopTrades = waitForTrades(1, std::chrono::milliseconds(50));
  ASSERT_TRUE(loopTrades.empty());

  engine.stop();

  OrderBook* book = const_cast<OrderBook*>(engine.getOrderBook(symId));
  ASSERT_NE(book, nullptr);

  ASSERT_EQ(countActiveOrdersAt(book, 10100, OrderSide::Sell), 1);
  ASSERT_EQ(countActiveOrdersAt(book, 10000, OrderSide::Buy), 1);
}

TEST_F(ExchangeLogicTest, CancelOrder) {
  int32_t symId = engine.registerSymbol("TEST", -1);
  engine.submitOrder(
      Order(1, 0, symId, OrderSide::Sell, OrderType::Limit, 10000, 10));

  waitForProcessing();

  engine.cancelOrder(symId, 1);

  engine.stop();

  OrderBook* book = const_cast<OrderBook*>(engine.getOrderBook(symId));
  ASSERT_NE(book, nullptr);

  ASSERT_EQ(countActiveOrdersAt(book, 10000, OrderSide::Sell), 0);
}

TEST_F(ExchangeLogicTest, MarketOrderFullFill) {
  int32_t symId = engine.registerSymbol("TEST", -1);
  engine.submitOrder(
      Order(1, 0, symId, OrderSide::Sell, OrderType::Limit, 10000, 10));

  waitForProcessing();

  engine.submitOrder(
      Order(2, 0, symId, OrderSide::Buy, OrderType::Market, 0, 10));

  auto trades = waitForTrades(1);

  ASSERT_EQ(trades.size(), 1);
  ASSERT_EQ(trades[0].quantity, 10);
  ASSERT_EQ(trades[0].price, 10000);
}

TEST(ExchangeTest, MultiAssetIsolation) {
  std::vector<Trade> captured;
  std::mutex mtx;
  std::condition_variable cv;
  Exchange engine;

  engine.setTradeCallback([&](const auto& trades) {
    std::lock_guard<std::mutex> lock(mtx);
    captured.insert(captured.end(), trades.begin(), trades.end());
    cv.notify_one();
  });

  int32_t aapl = engine.registerSymbol("AAPL", -1);
  int32_t goog = engine.registerSymbol("GOOG", -1);

  engine.submitOrder(
      Order(1, 0, aapl, OrderSide::Sell, OrderType::Limit, 15000, 100));

  engine.submitOrder(
      Order(2, 0, goog, OrderSide::Buy, OrderType::Limit, 15000, 100));

  engine.submitOrder(
      Order(3, 0, aapl, OrderSide::Buy, OrderType::Limit, 15000, 50));

  engine.flush();
  std::unique_lock<std::mutex> lock(mtx);
  cv.wait_for(lock, std::chrono::milliseconds(500),
              [&] { return !captured.empty(); });

  ASSERT_EQ(captured.size(), 1);
  ASSERT_EQ(captured[0].quantity, 50);
  ASSERT_EQ(captured[0].makerOrderId, 1);
  ASSERT_EQ(captured[0].takerOrderId, 3);
  ASSERT_EQ(captured[0].symbolId, aapl);
}

TEST(MatchingStrategyTest, BestAskAdvancesWhenBuyClearsLevel) {
  OrderBook book;
  StandardMatchingStrategy strategy;

  Order askBest(1, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 10);
  Order askNext(2, 0, 0, OrderSide::Sell, OrderType::Limit, 200, 10);
  book.addOrder(askBest);
  book.addOrder(askNext);
  ASSERT_EQ(book.getBestAsk(), 100);

  std::vector<Trade> trades;
  Order buy(3, 0, 0, OrderSide::Buy, OrderType::Limit, 200, 10);
  strategy.match(book, buy, trades);

  ASSERT_EQ(trades.size(), 1);
  ASSERT_EQ(trades[0].quantity, 10);
  ASSERT_EQ(trades[0].price, 100);
  EXPECT_EQ(book.getBestAsk(), 200);
  EXPECT_EQ(book.getLevel(100, OrderSide::Sell).activeCount, 0);
  EXPECT_EQ(book.getLevel(200, OrderSide::Sell).activeCount, 1);
}

TEST(MatchingStrategyTest, BestAskClearsWhenLastAskExhausted) {
  OrderBook book;
  StandardMatchingStrategy strategy;

  Order ask(1, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 10);
  book.addOrder(ask);

  std::vector<Trade> trades;
  Order buy(2, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 10);
  strategy.match(book, buy, trades);

  ASSERT_EQ(trades.size(), 1);
  EXPECT_EQ(book.getBestAsk(), -1);
}

TEST(MatchingStrategyTest, BestBidAdvancesWhenSellClearsLevel) {
  OrderBook book;
  StandardMatchingStrategy strategy;

  Order bidBest(1, 0, 0, OrderSide::Buy, OrderType::Limit, 200, 10);
  Order bidNext(2, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 10);
  book.addOrder(bidBest);
  book.addOrder(bidNext);
  ASSERT_EQ(book.getBestBid(), 200);

  std::vector<Trade> trades;
  Order sell(3, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 10);
  strategy.match(book, sell, trades);

  ASSERT_EQ(trades.size(), 1);
  ASSERT_EQ(trades[0].price, 200);
  EXPECT_EQ(book.getBestBid(), 100);
  EXPECT_EQ(book.getLevel(200, OrderSide::Buy).activeCount, 0);
  EXPECT_EQ(book.getLevel(100, OrderSide::Buy).activeCount, 1);
}

TEST(ExchangeTest, SmartSharding) {
  Exchange engine(2);

  int32_t symA = engine.registerSymbol("SYM_A", 0);
  int32_t symB = engine.registerSymbol("SYM_B", 1);

  engine.submitOrder(
      Order(1, 0, symA, OrderSide::Buy, OrderType::Limit, 100, 10));
  engine.submitOrder(
      Order(2, 0, symB, OrderSide::Buy, OrderType::Limit, 100, 10));

  engine.stop();

  const OrderBook* bookA = engine.getOrderBook(symA);
  const OrderBook* bookB = engine.getOrderBook(symB);

  ASSERT_NE(bookA, nullptr);
  ASSERT_NE(bookB, nullptr);
}

TEST(MatchingStrategyTest, FIFOTimePriority) {
  OrderBook book;
  StandardMatchingStrategy strategy;

  for (OrderId id = 1; id <= 5; ++id) {
    book.addOrder(Order(id, 0, 0, OrderSide::Sell, OrderType::Limit, 500, 10));
  }

  std::vector<Trade> trades;
  Order buy(100, 0, 0, OrderSide::Buy, OrderType::Limit, 500, 50);
  strategy.match(book, buy, trades);

  ASSERT_EQ(trades.size(), 5);
  for (size_t i = 0; i < 5; ++i) {
    EXPECT_EQ(trades[i].makerOrderId, static_cast<OrderId>(i + 1));
    EXPECT_EQ(trades[i].quantity, 10u);
    EXPECT_EQ(trades[i].price, 500);
  }
  EXPECT_EQ(book.getBestAsk(), -1);
}

TEST(MatchingStrategyTest, MultiLevelSweepAndPartialFill) {
  OrderBook book;
  StandardMatchingStrategy strategy;

  book.addOrder(Order(1, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 10));
  book.addOrder(Order(2, 0, 0, OrderSide::Sell, OrderType::Limit, 102, 20));
  book.addOrder(Order(3, 0, 0, OrderSide::Sell, OrderType::Limit, 105, 30));

  std::vector<Trade> trades;
  Order buy(10, 0, 0, OrderSide::Buy, OrderType::Limit, 105, 45);
  strategy.match(book, buy, trades);

  ASSERT_EQ(trades.size(), 3);
  EXPECT_EQ(trades[0].price, 100);
  EXPECT_EQ(trades[0].quantity, 10u);
  EXPECT_EQ(trades[1].price, 102);
  EXPECT_EQ(trades[1].quantity, 20u);
  EXPECT_EQ(trades[2].price, 105);
  EXPECT_EQ(trades[2].quantity, 15u);
  EXPECT_EQ(book.getBestAsk(), 105);
  EXPECT_EQ(book.getLevel(105, OrderSide::Sell).activeCount, 1u);
}

TEST(OrderBookTest, CancelHeadMidTailAndBestUpdate) {
  OrderBook book;
  StandardMatchingStrategy strategy;

  book.addOrder(Order(1, 0, 0, OrderSide::Buy, OrderType::Limit, 300, 10));
  book.addOrder(Order(2, 0, 0, OrderSide::Buy, OrderType::Limit, 300, 20));
  book.addOrder(Order(3, 0, 0, OrderSide::Buy, OrderType::Limit, 300, 30));
  book.addOrder(Order(4, 0, 0, OrderSide::Buy, OrderType::Limit, 300, 40));
  book.addOrder(Order(5, 0, 0, OrderSide::Buy, OrderType::Limit, 250, 50));

  book.cancelOrder(1);
  book.cancelOrder(3);
  book.cancelOrder(4);
  EXPECT_EQ(book.getBestBid(), 300);
  EXPECT_EQ(book.getLevel(300, OrderSide::Buy).activeCount, 1u);

  std::vector<Trade> trades;
  Order sell(10, 0, 0, OrderSide::Sell, OrderType::Limit, 300, 25);
  strategy.match(book, sell, trades);

  ASSERT_EQ(trades.size(), 1);
  EXPECT_EQ(trades[0].makerOrderId, 2u);
  EXPECT_EQ(trades[0].quantity, 20u);
  EXPECT_EQ(book.getBestBid(), 250);
  EXPECT_EQ(book.getBestAsk(), 300);
}

TEST(OrderBookTest, RingBufferWraparoundWithoutEmptying) {
  OrderBook book;
  StandardMatchingStrategy strategy;

  book.addOrder(Order(1, 0, 0, OrderSide::Sell, OrderType::Limit, 500, 10));
  book.addOrder(Order(2, 0, 0, OrderSide::Sell, OrderType::Limit, 500, 10));

  OrderId nextId = 3;
  OrderId expectedMaker = 1;
  for (int i = 0; i < 5000; ++i) {
    book.addOrder(
        Order(nextId++, 0, 0, OrderSide::Sell, OrderType::Limit, 500, 10));
    std::vector<Trade> trades;
    Order buy(nextId++, 0, 0, OrderSide::Buy, OrderType::Limit, 500, 10);
    strategy.match(book, buy, trades);
    ASSERT_EQ(trades.size(), 1);
    EXPECT_EQ(trades[0].makerOrderId, expectedMaker);
    expectedMaker += (i == 0 || i == 1) ? 1 : 2;
  }

  EXPECT_EQ(book.getLevel(500, OrderSide::Sell).activeCount, 2u);
  EXPECT_EQ(book.getLevel(500, OrderSide::Sell).mask,
            OrderBook::INITIAL_LEVEL_CAP - 1);
}

TEST(OrderBookTest, ReduceOrderPartialAndFull) {
  OrderBook book;
  book.addOrder(Order(1, 0, 0, OrderSide::Buy, OrderType::Limit, 400, 100));
  book.addOrder(Order(2, 0, 0, OrderSide::Buy, OrderType::Limit, 350, 50));

  book.reduceOrder(1, 40);
  EXPECT_EQ(getFirstActive(&book, 400, OrderSide::Buy)->quantity, 60u);
  EXPECT_EQ(book.getBestBid(), 400);

  book.reduceOrder(1, 60);
  EXPECT_EQ(book.getLevel(400, OrderSide::Buy).activeCount, 0u);
  EXPECT_EQ(book.getBestBid(), 350);
}

TEST(RingBufferTest, LockFreeStressFIFO) {
  constexpr size_t N = 500000;
  RingBuffer<uint64_t> rb(1024);
  std::atomic<bool> ok{true};

  std::jthread producer([&]() {
    for (uint64_t i = 0; i < N; ++i) {
      rb.push_block(i);
    }
  });

  std::jthread consumer([&]() {
    uint64_t got = 0;
    uint64_t v = 0;
    while (got < N) {
      if (rb.pop(v)) {
        if (v != got) ok.store(false, std::memory_order_relaxed);
        ++got;
      }
    }
  });

  producer.join();
  consumer.join();
  EXPECT_TRUE(ok.load());
  EXPECT_EQ(rb.size(), 0u);
}

TEST(OrderBookTest, ResetAndReuse) {
  OrderBook book;
  StandardMatchingStrategy strategy;

  book.addOrder(Order(1, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 10));
  book.addOrder(Order(2, 0, 0, OrderSide::Sell, OrderType::Limit, 200, 10));
  EXPECT_EQ(book.getBestBid(), 100);
  EXPECT_EQ(book.getBestAsk(), 200);

  book.reset();
  EXPECT_EQ(book.getBestBid(), 0);
  EXPECT_EQ(book.getBestAsk(), -1);

  book.addOrder(Order(1, 0, 0, OrderSide::Sell, OrderType::Limit, 150, 20));
  std::vector<Trade> trades;
  Order buy(2, 0, 0, OrderSide::Buy, OrderType::Limit, 150, 20);
  strategy.match(book, buy, trades);
  ASSERT_EQ(trades.size(), 1);
  EXPECT_EQ(trades[0].quantity, 20u);
  EXPECT_EQ(book.getBestAsk(), -1);
}

TEST(OrderSemanticsTest, IOCPartialFillNoRest) {
  OrderBook book;
  StandardMatchingStrategy strategy;
  book.addOrder(Order(1, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 30));

  std::vector<Trade> trades;
  Order iocBuy(2, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 50, 1,
               TimeInForce::IOC);
  strategy.match(book, iocBuy, trades);

  ASSERT_EQ(trades.size(), 1);
  EXPECT_EQ(trades[0].quantity, 30u);
  EXPECT_EQ(book.getBestAsk(), -1);
  EXPECT_EQ(book.getBestBid(), 0);
}

TEST(OrderSemanticsTest, FOKFullFillAndAllOrNothingReject) {
  OrderBook book;
  StandardMatchingStrategy strategy;
  book.addOrder(Order(1, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 20));
  book.addOrder(Order(2, 0, 0, OrderSide::Sell, OrderType::Limit, 101, 20));

  std::vector<Trade> trades;
  Order fokTooBig(3, 0, 0, OrderSide::Buy, OrderType::Limit, 101, 50, 1,
                  TimeInForce::FOK);
  strategy.match(book, fokTooBig, trades);
  EXPECT_TRUE(trades.empty());
  EXPECT_EQ(book.getLevel(100, OrderSide::Sell).activeCount, 1u);
  EXPECT_EQ(book.getLevel(101, OrderSide::Sell).activeCount, 1u);

  Order fokExact(4, 0, 0, OrderSide::Buy, OrderType::Limit, 101, 40, 1,
                 TimeInForce::FOK);
  strategy.match(book, fokExact, trades);
  ASSERT_EQ(trades.size(), 2);
  EXPECT_EQ(trades[0].quantity + trades[1].quantity, 40u);
  EXPECT_EQ(book.getBestAsk(), -1);
}

TEST(OrderSemanticsTest, PostOnlyAcceptAndCrossingReject) {
  OrderBook book;
  StandardMatchingStrategy strategy;
  book.addOrder(Order(1, 0, 0, OrderSide::Sell, OrderType::Limit, 105, 10));

  std::vector<Trade> trades;
  Order crossPost(2, 0, 0, OrderSide::Buy, OrderType::Limit, 105, 10, 1,
                  TimeInForce::PostOnly);
  strategy.match(book, crossPost, trades);
  EXPECT_TRUE(trades.empty());
  EXPECT_EQ(book.getBestBid(), 0);
  EXPECT_EQ(book.getBestAsk(), 105);

  Order passivePost(3, 0, 0, OrderSide::Buy, OrderType::Limit, 104, 10, 1,
                    TimeInForce::PostOnly);
  strategy.match(book, passivePost, trades);
  EXPECT_TRUE(trades.empty());
  EXPECT_EQ(book.getBestBid(), 104);
}

TEST(OrderSemanticsTest, ModifyQtyDownPreservesFIFO) {
  OrderBook book;
  StandardMatchingStrategy strategy;
  book.addOrder(Order(1, 0, 0, OrderSide::Sell, OrderType::Limit, 200, 50));
  book.addOrder(Order(2, 0, 0, OrderSide::Sell, OrderType::Limit, 200, 50));

  std::vector<Trade> trades;
  auto sink = [&](OrderId m, OrderId t, int32_t s, Price p, Quantity q) {
    trades.emplace_back(m, t, s, p, q);
  };
  ASSERT_TRUE(strategy.modifyOrder(book, 1, 200, 30, 0, sink));
  EXPECT_TRUE(trades.empty());

  Order buy(3, 0, 0, OrderSide::Buy, OrderType::Limit, 200, 40);
  strategy.match(book, buy, trades);
  ASSERT_EQ(trades.size(), 2);
  EXPECT_EQ(trades[0].makerOrderId, 1u);
  EXPECT_EQ(trades[0].quantity, 30u);
  EXPECT_EQ(trades[1].makerOrderId, 2u);
  EXPECT_EQ(trades[1].quantity, 10u);
}

TEST(OrderSemanticsTest, ModifyQtyUpAndPriceChangeLoseFIFO) {
  OrderBook book;
  StandardMatchingStrategy strategy;
  book.addOrder(Order(1, 0, 0, OrderSide::Sell, OrderType::Limit, 200, 10));
  book.addOrder(Order(2, 0, 0, OrderSide::Sell, OrderType::Limit, 200, 10));

  std::vector<Trade> trades;
  auto sink = [&](OrderId m, OrderId t, int32_t s, Price p, Quantity q) {
    trades.emplace_back(m, t, s, p, q);
  };
  ASSERT_TRUE(strategy.modifyOrder(book, 1, 200, 20, 0, sink));

  Order buy(3, 0, 0, OrderSide::Buy, OrderType::Limit, 200, 10);
  strategy.match(book, buy, trades);
  ASSERT_EQ(trades.size(), 1);
  EXPECT_EQ(trades[0].makerOrderId, 2u);

  ASSERT_TRUE(strategy.modifyOrder(book, 1, 199, 20, 0, sink));
  EXPECT_EQ(book.getBestAsk(), 199);
}

TEST(OrderSemanticsTest, STPCancelNewest) {
  OrderBook book;
  StandardMatchingStrategy strategy;
  book.addOrder(Order(1, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 10, 42));

  std::vector<Trade> trades;
  Order buy(2, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 10, 42,
            TimeInForce::GTC, StpMode::CancelNewest);
  strategy.match(book, buy, trades);

  EXPECT_TRUE(trades.empty());
  EXPECT_EQ(book.getBestAsk(), 100);
  EXPECT_EQ(book.getBestBid(), 0);
}

TEST(OrderSemanticsTest, STPCancelOldest) {
  OrderBook book;
  StandardMatchingStrategy strategy;
  book.addOrder(Order(1, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 10, 42));
  book.addOrder(Order(2, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 15, 99));

  std::vector<Trade> trades;
  Order buy(3, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 15, 42,
            TimeInForce::GTC, StpMode::CancelOldest);
  strategy.match(book, buy, trades);

  ASSERT_EQ(trades.size(), 1);
  EXPECT_EQ(trades[0].makerOrderId, 2u);
  EXPECT_EQ(trades[0].quantity, 15u);
  EXPECT_EQ(book.getBestAsk(), -1);
}

TEST(OrderSemanticsTest, STPCancelBoth) {
  OrderBook book;
  StandardMatchingStrategy strategy;
  book.addOrder(Order(1, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 10, 42));

  std::vector<Trade> trades;
  Order buy(2, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 20, 42,
            TimeInForce::GTC, StpMode::CancelBoth);
  strategy.match(book, buy, trades);

  EXPECT_TRUE(trades.empty());
  EXPECT_EQ(book.getBestAsk(), -1);
  EXPECT_EQ(book.getBestBid(), 0);
}

TEST(RiskEngineTest, LimitsCollarPositionAndKillSwitch) {
  RiskConfig cfg;
  cfg.maxOrderQty = 100;
  cfg.maxNotional = 50000;
  cfg.priceCollarBps = 500;
  cfg.maxAccountPosition = 120;

  RiskEngine risk(cfg);
  Order ok(1, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 50, 7);
  EXPECT_EQ(risk.checkOrder(ok, 100), RiskRejectReason::Ok);

  Order bigQty(2, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 150, 7);
  EXPECT_EQ(risk.checkOrder(bigQty, 100), RiskRejectReason::MaxOrderQtyExceeded);

  Order badCollar(3, 0, 0, OrderSide::Buy, OrderType::Limit, 110, 10, 7);
  EXPECT_EQ(risk.checkOrder(badCollar, 100), RiskRejectReason::PriceCollarBreached);

  Order bigNotional(4, 0, 0, OrderSide::Buy, OrderType::Limit, 1000, 60, 7);
  EXPECT_EQ(risk.checkOrder(bigNotional, 1000), RiskRejectReason::MaxNotionalExceeded);

  risk.onFill(7, 9, 100);
  EXPECT_EQ(risk.getPosition(7), 100);
  EXPECT_EQ(risk.getPosition(9), -100);
  Order overPos(5, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 30, 7);
  EXPECT_EQ(risk.checkOrder(overPos, 100), RiskRejectReason::AccountPositionLimitExceeded);

  risk.triggerKillSwitch();
  EXPECT_EQ(risk.checkOrder(ok, 100), RiskRejectReason::KillSwitchActive);
  risk.resetKillSwitch();
  Order okSmall(6, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 20, 7);
  EXPECT_EQ(risk.checkOrder(okSmall, 100), RiskRejectReason::Ok);
}

TEST(WalRecoveryTest, SnapshotPlusWalBitExactCrashRecovery) {
  const std::string snapPath = "/tmp/ome_test_snapshot.bin";
  const std::string walPath = "/tmp/ome_test_wal.bin";
  std::remove(snapPath.c_str());
  std::remove(walPath.c_str());

  OrderBook liveBook;
  StandardMatchingStrategy matcher;
  std::vector<Trade> liveTrades;
  auto liveSink = [&](OrderId m, OrderId t, int32_t s, Price p, Quantity q) {
    liveTrades.emplace_back(m, t, s, p, q);
  };

  wal::WalWriter writer(walPath, true);
  ASSERT_TRUE(writer.isOpen());

  auto applyAndLog = [&](wal::WalRecord rec) {
    ASSERT_TRUE(writer.append(rec));
    if (rec.op == wal::WalRecord::Add) {
      Order o(rec.orderId, 0, rec.symbolId, static_cast<OrderSide>(rec.side),
              static_cast<OrderType>(rec.orderType), rec.price, rec.quantity,
              rec.accountId, static_cast<TimeInForce>(rec.tif),
              static_cast<StpMode>(rec.stp));
      matcher.matchEx(liveBook, o, liveSink);
    } else if (rec.op == wal::WalRecord::Cancel) {
      liveBook.cancelOrder(rec.orderId);
    } else if (rec.op == wal::WalRecord::Modify) {
      matcher.modifyOrder(liveBook, rec.orderId, rec.price, rec.quantity,
                          rec.symbolId, liveSink);
    }
  };

  applyAndLog({1, 1, 1000, 50, 1, 0, wal::WalRecord::Add, 1, 0, 0, 0, {}, 0});
  applyAndLog({2, 2, 995, 40, 2, 0, wal::WalRecord::Add, 0, 0, 0, 0, {}, 0});
  ASSERT_TRUE(writer.flush(true));
  ASSERT_TRUE(wal::SnapshotIO::saveSnapshot(snapPath, liveBook, 2));

  applyAndLog({3, 3, 1000, 30, 3, 0, wal::WalRecord::Add, 0, 0, 0, 0, {}, 0});
  applyAndLog({4, 2, 996, 25, 2, 0, wal::WalRecord::Modify, 0, 0, 0, 0, {}, 0});
  applyAndLog({5, 4, 1001, 10, 4, 0, wal::WalRecord::Add, 1, 0, 0, 0, {}, 0});
  ASSERT_TRUE(writer.flush(true));
  writer.close();

  {
    int fd = open(walPath.c_str(), O_WRONLY | O_APPEND);
    ASSERT_GE(fd, 0);
    const char garbage[17] = "TORN_CRASH_BYTES";
    ASSERT_EQ(write(fd, garbage, sizeof(garbage)), static_cast<ssize_t>(sizeof(garbage)));
    close(fd);
  }

  OrderBook recoveredBook;
  std::vector<Trade> recoveredTrades;
  bool hadTornTail = false;
  const size_t replayed = wal::recoverOrderBook(
      recoveredBook, matcher, snapPath, walPath,
      [&](OrderId m, OrderId t, int32_t s, Price p, Quantity q) {
        recoveredTrades.emplace_back(m, t, s, p, q);
      },
      &hadTornTail);

  EXPECT_TRUE(hadTornTail);
  EXPECT_EQ(replayed, 3u);
  EXPECT_EQ(recoveredBook.getBestBid(), liveBook.getBestBid());
  EXPECT_EQ(recoveredBook.getBestAsk(), liveBook.getBestAsk());
  ASSERT_EQ(recoveredTrades.size(), 1u);
  EXPECT_EQ(recoveredTrades[0].makerOrderId, 1u);
  EXPECT_EQ(recoveredTrades[0].quantity, 30u);

  std::vector<std::tuple<uint32_t, Price, OrderId, Quantity, uint32_t>> liveState, recState;
  liveBook.forEachActiveOrder([&](uint32_t s, Price p, const RestingOrder& ro) {
    liveState.emplace_back(s, p, ro.id, ro.quantity, ro.accountId);
  });
  recoveredBook.forEachActiveOrder([&](uint32_t s, Price p, const RestingOrder& ro) {
    recState.emplace_back(s, p, ro.id, ro.quantity, ro.accountId);
  });
  EXPECT_EQ(recState, liveState);

  std::remove(snapPath.c_str());
  std::remove(walPath.c_str());
}

TEST(MultiExchangeTest, CmeMdp3SbeBookAndTradeDecode) {
  auto bookPkt = feeds::cme::encodeBookRefreshPacket(
      42, 1700000000000ULL,
      {
          {450025, 15, 12345, 1, 0, '0'},
          {450050, 20, 12345, 2, 0, '1'},
          {450025, 10, 12345, 3, 1, '0'},
          {450050, 0, 12345, 4, 2, '1'},
      });

  std::vector<NormalizedEvent> evs;
  EXPECT_EQ(feeds::cme::decodePacket(bookPkt.data(), bookPkt.size(), evs), 4u);
  ASSERT_EQ(evs.size(), 4u);
  EXPECT_EQ(evs[0].venue, ExchangeVenue::CmeMdp3);
  EXPECT_EQ(evs[0].kind, MarketEventKind::Add);
  EXPECT_EQ(evs[0].side, OrderSide::Buy);
  EXPECT_EQ(evs[0].price, 450025);
  EXPECT_EQ(evs[0].quantity, 15u);
  EXPECT_EQ(evs[0].instrumentId, 12345u);
  EXPECT_EQ(evs[1].kind, MarketEventKind::Add);
  EXPECT_EQ(evs[1].side, OrderSide::Sell);
  EXPECT_EQ(evs[2].kind, MarketEventKind::Modify);
  EXPECT_EQ(evs[3].kind, MarketEventKind::Cancel);

  auto tradePkt = feeds::cme::encodeTradeSummaryPacket(
      43, 1700000000100ULL, {{450050, 7, 12345, 5, 2}});
  evs.clear();
  EXPECT_EQ(feeds::cme::decodePacket(tradePkt.data(), tradePkt.size(), evs), 1u);
  ASSERT_EQ(evs.size(), 1u);
  EXPECT_EQ(evs[0].kind, MarketEventKind::Trade);
  EXPECT_EQ(evs[0].side, OrderSide::Sell);
  EXPECT_EQ(evs[0].quantity, 7u);
}

TEST(MultiExchangeTest, CoinbaseL3AndBinanceFeedDecode) {
  NormalizedEvent ev;
  const char* openJson =
      R"({"type":"open","product_id":"BTC-USD","order_id":"abc-123","side":"buy","price":"65123.50","remaining_size":"1.2500"})";
  ASSERT_TRUE(feeds::crypto::parseCoinbaseL3Json(openJson, ev));
  EXPECT_EQ(ev.venue, ExchangeVenue::Coinbase);
  EXPECT_EQ(ev.kind, MarketEventKind::Add);
  EXPECT_EQ(ev.side, OrderSide::Buy);
  EXPECT_EQ(ev.price, 6512350);
  EXPECT_EQ(ev.quantity, 12500u);
  EXPECT_NE(ev.orderId, 0u);

  const char* matchJson =
      R"({"type":"match","product_id":"BTC-USD","maker_order_id":"abc-123","side":"sell","price":"65123.50","size":"0.5000"})";
  ASSERT_TRUE(feeds::crypto::parseCoinbaseL3Json(matchJson, ev));
  EXPECT_EQ(ev.kind, MarketEventKind::Trade);
  EXPECT_EQ(ev.quantity, 5000u);

  ASSERT_TRUE(feeds::crypto::parseBinanceCsvLine(
      "1700000001,A,S,65200.00,0.7500,9999", ev));
  EXPECT_EQ(ev.venue, ExchangeVenue::Binance);
  EXPECT_EQ(ev.kind, MarketEventKind::Add);
  EXPECT_EQ(ev.side, OrderSide::Sell);
  EXPECT_EQ(ev.price, 6520000);
  EXPECT_EQ(ev.quantity, 7500u);
  EXPECT_EQ(ev.orderId, 9999u);
}

TEST(MultiExchangeTest, Ouch50BinaryRoundTrip) {
  uint8_t buf[64]{};

  protocols::ouch::EnterOrderMsg enterIn{1001, OrderSide::Buy, 250, 7, 15025,
                                         42, TimeInForce::PostOnly};
  ASSERT_EQ(protocols::ouch::encodeEnterOrder(enterIn, buf, sizeof(buf)),
            protocols::ouch::ENTER_SIZE);
  protocols::ouch::EnterOrderMsg enterOut;
  ASSERT_TRUE(protocols::ouch::decodeEnterOrder(buf, sizeof(buf), enterOut));
  EXPECT_EQ(enterOut.orderToken, 1001u);
  EXPECT_EQ(enterOut.side, OrderSide::Buy);
  EXPECT_EQ(enterOut.shares, 250u);
  EXPECT_EQ(enterOut.symbolId, 7);
  EXPECT_EQ(enterOut.price, 15025);
  EXPECT_EQ(enterOut.accountId, 42u);
  EXPECT_EQ(enterOut.tif, TimeInForce::PostOnly);

  protocols::ouch::ExecutedMsg execIn{1001, 100, 15025, 777777};
  ASSERT_EQ(protocols::ouch::encodeExecuted(execIn, buf, sizeof(buf)),
            protocols::ouch::EXECUTED_SIZE);
  protocols::ouch::ExecutedMsg execOut;
  ASSERT_TRUE(protocols::ouch::decodeExecuted(buf, sizeof(buf), execOut));
  EXPECT_EQ(execOut.matchNumber, 777777u);
  EXPECT_EQ(execOut.executedShares, 100u);

  protocols::ouch::CancelOrderMsg cancelIn{1001, 50};
  ASSERT_EQ(protocols::ouch::encodeCancelOrder(cancelIn, buf, sizeof(buf)),
            protocols::ouch::CANCEL_SIZE);
  protocols::ouch::CancelOrderMsg cancelOut;
  ASSERT_TRUE(protocols::ouch::decodeCancelOrder(buf, sizeof(buf), cancelOut));
  EXPECT_EQ(cancelOut.orderToken, 1001u);
  EXPECT_EQ(cancelOut.shares, 50u);
}

TEST(CApiTest, QueueAheadAndBatchParity) {
  void* h = fastlob_create(0);
  ASSERT_NE(h, nullptr);

  FastLobTrade trades[16];
  EXPECT_EQ(fastlob_submit_limit(h, 1, 1, 1000, 100, 1, 0, 0, trades, 16), 0u);
  EXPECT_EQ(fastlob_submit_limit(h, 2, 1, 1000, 200, 2, 0, 0, trades, 16), 0u);
  EXPECT_EQ(fastlob_submit_limit(h, 3, 1, 1000, 50, 3, 0, 0, trades, 16), 0u);
  EXPECT_EQ(fastlob_queue_ahead(h, 1), 0u);
  EXPECT_EQ(fastlob_queue_ahead(h, 3), 300u);

  fastlob_modify(h, 1, 1000, 40, trades, 16);
  EXPECT_EQ(fastlob_queue_ahead(h, 3), 240u);

  EXPECT_EQ(fastlob_submit_limit(h, 4, 0, 1000, 90, 9, 0, 0, trades, 16), 2u);
  EXPECT_EQ(trades[0].maker_id, 1u);
  EXPECT_EQ(trades[0].quantity, 40u);
  EXPECT_EQ(trades[1].maker_id, 2u);
  EXPECT_EQ(trades[1].quantity, 50u);
  EXPECT_EQ(fastlob_queue_ahead(h, 3), 150u);

  fastlob_reset(h);
  EngineOp ops[2];
  ops[0] = EngineOp{10, 500, 25, 1, EngineOp::Add, 0};
  ops[1] = EngineOp{11, 500, 15, 0, EngineOp::Add, 0};
  uint64_t tCount = 0;
  uint64_t csum = 0;
  fastlob_submit_batch(h, ops, 2, 0, &tCount, &csum);
  EXPECT_EQ(tCount, 1u);
  EXPECT_NE(csum, 0u);
  EXPECT_EQ(fastlob_best_ask(h), 500);

  fastlob_destroy(h);
}

TEST(TcpServerTest, NonBlockingEventLoopBuyMatchGetBook) {
  Exchange engine(2);
  TcpServer server(engine, 0);
  ASSERT_TRUE(server.start());
  const int port = server.boundPort();
  ASSERT_GT(port, 0);

  int fd = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(fd, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port));
  inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
  ASSERT_EQ(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);

  auto sendAndRecvLine = [fd](const std::string& msg) -> std::string {
    EXPECT_EQ(write(fd, msg.c_str(), msg.size()), static_cast<ssize_t>(msg.size()));
    std::string out;
    char ch = 0;
    while (read(fd, &ch, 1) == 1) {
      out.push_back(ch);
      if (ch == '\n') break;
    }
    return out;
  };

  auto waitReadable = [fd](const std::string& msg) -> std::string {
    EXPECT_EQ(write(fd, msg.c_str(), msg.size()), static_cast<ssize_t>(msg.size()));
    std::string out;
    char ch = 0;
    for (int tries = 0; tries < 200; ++tries) {
      ssize_t n = recv(fd, &ch, 1, MSG_DONTWAIT);
      if (n == 1) {
        out.push_back(ch);
        if (ch == '\n') break;
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
    return out;
  };
  (void)sendAndRecvLine;

  EXPECT_NE(waitReadable("SELL NVDA 100 12000\n").find("ORDER_ACCEPTED_ASYNC"),
            std::string::npos);
  EXPECT_NE(waitReadable("BUY NVDA 40 12000\n").find("ORDER_ACCEPTED_ASYNC"),
            std::string::npos);
  engine.drain();

  std::string bookResp = waitReadable("GET_BOOK NVDA\n");
  EXPECT_NE(bookResp.find("BOOK NVDA BIDS ASKS 12000 60"), std::string::npos)
      << "Got: " << bookResp;

  std::string sellResp = waitReadable("SELL NVDA 50 12050\n");
  ASSERT_NE(sellResp.find("ORDER_ACCEPTED_ASYNC "), std::string::npos);
  const OrderId sellId =
      std::stoull(sellResp.substr(sellResp.find(' ') + 1));

  EXPECT_NE(
      waitReadable("MODIFY NVDA " + std::to_string(sellId) + " 30 12050\n")
          .find("MODIFY_REQUEST_SENT"),
      std::string::npos);
  engine.drain();

  std::string modQtyResp = waitReadable("GET_BOOK NVDA\n");
  EXPECT_NE(modQtyResp.find("BOOK NVDA BIDS ASKS 12000 60 12050 30"),
            std::string::npos)
      << "Got: " << modQtyResp;

  EXPECT_NE(
      waitReadable("MODIFY NVDA " + std::to_string(sellId) + " 25 12080\n")
          .find("MODIFY_REQUEST_SENT"),
      std::string::npos);
  engine.drain();

  std::string modPriceResp = waitReadable("GET_BOOK NVDA\n");
  EXPECT_NE(modPriceResp.find("BOOK NVDA BIDS ASKS 12000 60 12080 25"),
            std::string::npos)
      << "Got: " << modPriceResp;

  close(fd);
  server.stop();
}

TEST(MultiSymbolILPTest, ILP4ExactParityWithSingleBook) {
  constexpr size_t N = 10000;
  std::vector<EngineOp> ops[4];
  OrderBook seqBooks[4], ilpBooks[4];
  StandardMatchingStrategy matcher;
  for (int k = 0; k < 4; ++k) {
    ops[k].reserve(N);
    for (size_t i = 0; i < N; ++i) {
      const uint8_t side = static_cast<uint8_t>((i + k) & 1);
      const int32_t price = 10000 + static_cast<int32_t>((i * 7 + k * 3) % 15);
      const uint32_t qty = static_cast<uint32_t>(10 + (i % 50));
      ops[k].push_back(EngineOp{static_cast<uint32_t>(i + 1), price, qty, side,
                                (i % 5 == 0 && i > 10) ? EngineOp::Cancel
                                                       : EngineOp::Add,
                                0});
    }
  }

  uint64_t seqTrades = 0, seqSum = 0;
  for (int k = 0; k < 4; ++k) {
    matcher.processOpBatch(
        seqBooks[k], ops[k].data(), N, k,
        [&](OrderId m, OrderId t, int32_t s, Price p, Quantity q) {
          ++seqTrades;
          seqSum += (m ^ (t * 0x9E3779B97F4A7C15ULL) ^
                     (static_cast<uint64_t>(q) << 32) ^
                     static_cast<uint64_t>(p) ^ static_cast<uint64_t>(s));
        });
  }

  OrderBook* bPtrs[4] = {&ilpBooks[0], &ilpBooks[1], &ilpBooks[2],
                         &ilpBooks[3]};
  const EngineOp* oPtrs[4] = {ops[0].data(), ops[1].data(), ops[2].data(),
                              ops[3].data()};
  const int32_t syms[4] = {0, 1, 2, 3};
  uint64_t ilpTrades = 0, ilpSum = 0;
  matcher.processOpBatchILP4(
      bPtrs, oPtrs, N, syms,
      [&](OrderId m, OrderId t, int32_t s, Price p, Quantity q) {
        ++ilpTrades;
        ilpSum += (m ^ (t * 0x9E3779B97F4A7C15ULL) ^
                   (static_cast<uint64_t>(q) << 32) ^
                   static_cast<uint64_t>(p) ^ static_cast<uint64_t>(s));
      });

  EXPECT_EQ(ilpTrades, seqTrades);
  EXPECT_EQ(ilpSum, seqSum);
  for (int k = 0; k < 4; ++k) {
    EXPECT_EQ(ilpBooks[k].getBestBid(), seqBooks[k].getBestBid());
    EXPECT_EQ(ilpBooks[k].getBestAsk(), seqBooks[k].getBestAsk());
  }
}

TEST(GpuMatcherTest, BitExactParityWithCpuAcross1024Books) {
  gpu::MetalMatcher matcher;
  if (!matcher.isAvailable()) {
    GTEST_SKIP() << "Metal GPU unavailable";
  }

  constexpr uint32_t BOOKS = 1024;
  constexpr uint32_t STEPS = 2000;
  std::vector<gpu::GpuOrderOp> ops(static_cast<size_t>(BOOKS) * STEPS);
  uint64_t rng = 0xCAFEBABE12345678ULL;
  auto nextRng = [&]() -> uint64_t {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
  };

  for (uint32_t s = 0; s < STEPS; ++s) {
    for (uint32_t b = 0; b < BOOKS; ++b) {
      const uint64_t r = nextRng();
      gpu::GpuOrderOp op{};
      op.slot = static_cast<uint8_t>(r & 127U);
      op.side = static_cast<uint8_t>((r >> 8) & 1U);
      const uint32_t action = static_cast<uint32_t>((r >> 16) % 100);
      op.kind = (action < 25) ? 1 : 0;
      op.flags = (action >= 90) ? 1 : 0;
      op.priceTick = static_cast<uint16_t>(20 + ((r >> 24) % 24));
      op.quantity = static_cast<uint16_t>(1 + ((r >> 32) % 50));
      ops[static_cast<size_t>(s) * BOOKS + b] = op;
    }
  }

  std::vector<gpu::GpuBookResult> cpuRes(BOOKS), gpuRes(BOOKS);
  gpu::executeCpuReference(ops.data(), BOOKS, STEPS, cpuRes.data(), 1);
  ASSERT_TRUE(
      matcher.execute(ops.data(), BOOKS, STEPS, gpuRes.data(), nullptr, 1));

  for (uint32_t b = 0; b < BOOKS; ++b) {
    ASSERT_EQ(gpuRes[b].trades, cpuRes[b].trades) << "book=" << b;
    ASSERT_EQ(gpuRes[b].volume, cpuRes[b].volume) << "book=" << b;
    ASSERT_EQ(gpuRes[b].checksum, cpuRes[b].checksum) << "book=" << b;
    ASSERT_EQ(gpuRes[b].bestBid, cpuRes[b].bestBid) << "book=" << b;
    ASSERT_EQ(gpuRes[b].bestAsk, cpuRes[b].bestAsk) << "book=" << b;
  }
}

TEST(GpuMatcherTest, FastStreamsBitExactParityWithCpu) {
  gpu::MetalMatcher matcher;
  if (!matcher.isAvailable()) {
    GTEST_SKIP() << "Metal GPU unavailable";
  }
  constexpr uint32_t BOOKS = 1024;
  constexpr uint32_t STEPS = 1024;
  std::vector<gpu::GpuFastOp> ops(static_cast<size_t>(BOOKS) * STEPS);
  uint64_t rng = 0x123456789ABCDEF0ULL;
  auto next = [&]() {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
  };
  for (size_t i = 0; i < ops.size(); ++i) {
    const uint64_t r = next();
    ops[i] = gpu::makeFastOp(
        static_cast<uint8_t>(2 + (r % 12)),
        static_cast<uint8_t>((r >> 8) & 1),
        static_cast<uint8_t>(((r >> 16) % 100) < 30 ? 1 : 0),
        static_cast<uint8_t>(((r >> 24) % 100) >= 90 ? 1 : 0),
        static_cast<uint16_t>((r >> 32) & 0x1FF),
        static_cast<uint16_t>(1 + ((r >> 44) % 60)));
  }
  std::vector<gpu::GpuBookResult> cpuRes(BOOKS), gpuRes(BOOKS);
  gpu::executeFastStreamsCpuRef(ops.data(), BOOKS, STEPS, cpuRes.data(), 1);
  ASSERT_TRUE(matcher.executeFastStreams(ops.data(), BOOKS, STEPS,
                                         gpuRes.data(), nullptr, 1));
  for (uint32_t b = 0; b < BOOKS; ++b) {
    ASSERT_EQ(gpuRes[b].trades, cpuRes[b].trades) << "book=" << b;
    ASSERT_EQ(gpuRes[b].volume, cpuRes[b].volume) << "book=" << b;
    ASSERT_EQ(gpuRes[b].checksum, cpuRes[b].checksum) << "book=" << b;
    ASSERT_EQ(gpuRes[b].bestBid, cpuRes[b].bestBid) << "book=" << b;
    ASSERT_EQ(gpuRes[b].bestAsk, cpuRes[b].bestAsk) << "book=" << b;
  }
}

TEST(GpuMatcherTest, QuantSweepBitExactParityWithCpu) {
  gpu::MetalMatcher matcher;
  if (!matcher.isAvailable()) {
    GTEST_SKIP() << "Metal GPU unavailable";
  }
  constexpr uint32_t BOOKS = 1024;
  constexpr uint32_t STEPS = 1024;
  std::vector<gpu::GpuFastOp> feed(STEPS);
  std::vector<gpu::GpuStrategyParam> params(BOOKS);
  uint64_t rng = 0xDEADBEEFCAFEULL;
  auto next = [&]() {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
  };
  for (uint32_t s = 0; s < STEPS; ++s) {
    const uint64_t r = next();
    feed[s] = gpu::makeFastOp(
        static_cast<uint8_t>(2 + (r % 12)),
        static_cast<uint8_t>((r >> 8) & 1),
        static_cast<uint8_t>(((r >> 16) % 100) < 25 ? 1 : 0), 0,
        static_cast<uint16_t>(s & 0x1FF),
        static_cast<uint16_t>(5 + ((r >> 24) % 55)));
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
  ASSERT_TRUE(matcher.executeQuantSweep(feed.data(), STEPS, params.data(),
                                        BOOKS, gpuRes.data(), nullptr, 1));
  for (uint32_t b = 0; b < BOOKS; ++b) {
    ASSERT_EQ(gpuRes[b].trades, cpuRes[b].trades) << "book=" << b;
    ASSERT_EQ(gpuRes[b].volume, cpuRes[b].volume) << "book=" << b;
    ASSERT_EQ(gpuRes[b].pnlTicks, cpuRes[b].pnlTicks) << "book=" << b;
    ASSERT_EQ(gpuRes[b].netPosition, cpuRes[b].netPosition) << "book=" << b;
    ASSERT_EQ(gpuRes[b].checksum, cpuRes[b].checksum) << "book=" << b;
  }
}

TEST(InstitutionalOrderTest, IcebergReplenishesAtTailLosingPriority) {
  OrderBook book;
  StandardMatchingStrategy matcher;
  std::vector<Trade> trades;
  auto sink = [&](OrderId m, OrderId t, int32_t s, Price p, Quantity q) {
    trades.emplace_back(m, t, s, p, q);
  };

  Order ice(1, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 30, 1,
            TimeInForce::GTC, StpMode::None, 10, 0);
  Order regular(2, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 10, 2);
  matcher.matchEx(book, ice, sink);
  matcher.matchEx(book, regular, sink);

  Order buy1(10, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 10);
  matcher.matchEx(book, buy1, sink);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0].makerOrderId, 1u);

  Order buy2(11, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 10);
  matcher.matchEx(book, buy2, sink);
  ASSERT_EQ(trades.size(), 2u);
  EXPECT_EQ(trades[1].makerOrderId, 2u);

  Order buy3(12, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 20);
  matcher.matchEx(book, buy3, sink);
  ASSERT_EQ(trades.size(), 4u);
  EXPECT_EQ(trades[2].makerOrderId, 1u);
  EXPECT_EQ(trades[3].makerOrderId, 1u);
  EXPECT_EQ(book.getBestAsk(), -1);
}

TEST(InstitutionalOrderTest, StopOrderTriggersAndCascadesOnTrade) {
  OrderBook book;
  StandardMatchingStrategy matcher;
  std::vector<Trade> trades;
  auto sink = [&](OrderId m, OrderId t, int32_t s, Price p, Quantity q) {
    trades.emplace_back(m, t, s, p, q);
  };

  book.addOrder(Order(1, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 10));
  book.addOrder(Order(2, 0, 0, OrderSide::Sell, OrderType::Limit, 105, 10));

  Order stopBuy(3, 0, 0, OrderSide::Buy, OrderType::Limit, 106, 10, 5,
                TimeInForce::GTC, StpMode::None, 0, 100);
  matcher.matchWithTriggers(book, stopBuy, sink);
  EXPECT_TRUE(trades.empty());

  Order trigger(4, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 10);
  matcher.matchWithTriggers(book, trigger, sink);
  ASSERT_EQ(trades.size(), 2u);
  EXPECT_EQ(trades[0].makerOrderId, 1u);
  EXPECT_EQ(trades[0].price, 100);
  EXPECT_EQ(trades[1].makerOrderId, 2u);
  EXPECT_EQ(trades[1].price, 105);
}

TEST(InstitutionalOrderTest, CallAuctionMaximizesVolumeAndFillsUniformPrice) {
  OrderBook book;
  book.addOrder(Order(1, 0, 0, OrderSide::Buy, OrderType::Limit, 102, 20));
  book.addOrder(Order(2, 0, 0, OrderSide::Buy, OrderType::Limit, 100, 30));
  book.addOrder(Order(3, 0, 0, OrderSide::Sell, OrderType::Limit, 98, 25));
  book.addOrder(Order(4, 0, 0, OrderSide::Sell, OrderType::Limit, 100, 25));

  std::vector<Trade> trades;
  auto res = book.uncrossCallAuction(
      100, [&](OrderId m, OrderId t, int32_t s, Price p, Quantity q) {
        trades.emplace_back(m, t, s, p, q);
      });
  EXPECT_EQ(res.clearingPrice, 100);
  EXPECT_EQ(res.matchedVolume, 50u);
  EXPECT_FALSE(trades.empty());
  for (const auto& tr : trades) {
    EXPECT_EQ(tr.price, 100);
  }
  EXPECT_EQ(book.getBestBid(), 0);
  EXPECT_EQ(book.getBestAsk(), -1);
}

TEST(ProtocolsTest, Fix44ParseAndExecutionReportChecksum) {
  Order o;
  const char* fixMsg =
      "8=FIX.4.4|9=70|35=D|11=9001|55=AAPL|54=1|38=250|40=2|44=150.25|59=3|1=42|10=000|";
  ASSERT_TRUE(protocols::fix::parseNewOrderSingle(fixMsg, o));
  EXPECT_EQ(o.id, 9001u);
  EXPECT_EQ(o.side, OrderSide::Buy);
  EXPECT_EQ(o.quantity, 250u);
  EXPECT_EQ(o.price, 15025);
  EXPECT_EQ(o.tif, TimeInForce::IOC);
  EXPECT_EQ(o.accountId, 42u);

  Trade tr(1, 9001, 0, 15025, 100);
  char buf[256];
  const size_t n =
      protocols::fix::encodeExecutionReport(tr, 55, buf, sizeof(buf), '|');
  ASSERT_GT(n, 0u);
  std::string encoded(buf, n);
  EXPECT_NE(encoded.find("35=8|"), std::string::npos);
  const size_t csPos = encoded.rfind("10=");
  ASSERT_NE(csPos, std::string::npos);
  const uint8_t expectedCs =
      protocols::fix::computeChecksum(std::string_view(buf, csPos));
  char expectedTag[16];
  std::snprintf(expectedTag, sizeof(expectedTag), "10=%03u|",
                static_cast<unsigned>(expectedCs));
  EXPECT_EQ(encoded.substr(csPos), expectedTag);
}

TEST(ProtocolsTest, UdpMarketDataPublisherLoopback) {
  int rfd = socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(rfd, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  ASSERT_EQ(bind(rfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
  socklen_t len = sizeof(addr);
  ASSERT_EQ(getsockname(rfd, reinterpret_cast<sockaddr*>(&addr), &len), 0);
  const uint16_t port = ntohs(addr.sin_port);

  protocols::md::UdpMarketDataPublisher pub("127.0.0.1", port);
  ASSERT_TRUE(pub.isOpen());
  Trade tr(11, 22, 3, 15050, 75);
  ASSERT_TRUE(pub.publishTrade(tr));

  uint8_t pkt[128]{};
  ssize_t got = -1;
  for (int i = 0; i < 100 && got < 0; ++i) {
    got = recv(rfd, pkt, sizeof(pkt), MSG_DONTWAIT);
    if (got < 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  close(rfd);

  ASSERT_EQ(got, static_cast<ssize_t>(sizeof(protocols::md::MoldHeader) +
                                      sizeof(protocols::md::WireTradeFrame)));
  protocols::md::MoldHeader hdr{};
  protocols::md::WireTradeFrame frame{};
  std::memcpy(&hdr, pkt, sizeof(hdr));
  std::memcpy(&frame, pkt + sizeof(hdr), sizeof(frame));
  EXPECT_EQ(hdr.sequenceNumber, 1u);
  EXPECT_EQ(hdr.messageCount, 1u);
  EXPECT_EQ(frame.msgType, 'P');
  EXPECT_EQ(frame.symbolId, 3);
  EXPECT_EQ(frame.price, 15050);
  EXPECT_EQ(frame.quantity, 75u);
}

TEST(ReplicationTest, ElectionQuorumCatchUpAndConflictTruncation) {
  replication::ReplicationNode n1(1, {2, 3}, 100);
  replication::ReplicationNode n2(2, {1, 3}, 100);
  replication::ReplicationNode n3(3, {1, 2}, 100);

  auto voteReq = n1.startElection();
  EXPECT_TRUE(n1.receiveVoteResponse(n2.handleVoteRequest(voteReq)));
  EXPECT_EQ(n1.role(), replication::Role::Leader);
  EXPECT_EQ(n1.currentTerm(), 1u);

  auto makeAdd = [](uint64_t id, uint8_t side, int64_t price, uint32_t qty) {
    wal::WalRecord r{};
    r.op = wal::WalRecord::Add;
    r.orderId = id;
    r.side = side;
    r.price = price;
    r.quantity = qty;
    return r;
  };

  auto syncPair = [](replication::ReplicationNode& leader,
                     replication::ReplicationNode& follower) {
    for (int i = 0; i < 8; ++i) {
      auto req = leader.buildAppendEntries(follower.nodeId());
      auto resp = follower.handleAppendEntries(req);
      leader.handleAppendResponse(resp);
      if (resp.success && resp.matchIndex == leader.lastLogIndex()) break;
    }
  };

  n1.propose(makeAdd(1, 1, 120, 100));
  n1.propose(makeAdd(2, 0, 120, 40));
  EXPECT_EQ(n1.commitIndex(), 0u);

  syncPair(n1, n2);
  EXPECT_EQ(n1.commitIndex(), 2u);
  EXPECT_EQ(n1.lastApplied(), 2u);
  EXPECT_EQ(n1.tradeCount(), 1u);

  syncPair(n1, n2);
  EXPECT_EQ(n2.commitIndex(), 2u);
  EXPECT_EQ(n2.tradeCount(), n1.tradeCount());
  EXPECT_EQ(n2.tradeChecksum(), n1.tradeChecksum());
  EXPECT_EQ(n2.book().getBestAsk(), n1.book().getBestAsk());

  n1.propose(makeAdd(3, 1, 125, 50));
  syncPair(n1, n2);
  EXPECT_EQ(n1.commitIndex(), 3u);

  syncPair(n1, n3);
  syncPair(n1, n3);
  EXPECT_EQ(n3.commitIndex(), 3u);
  EXPECT_EQ(n3.tradeCount(), n1.tradeCount());
  EXPECT_EQ(n3.tradeChecksum(), n1.tradeChecksum());
  EXPECT_EQ(n3.book().getBestAsk(), n1.book().getBestAsk());

  auto staleVote = n1.startElection();
  staleVote.term = 0;
  EXPECT_FALSE(n2.handleVoteRequest(staleVote).granted);

  auto voteReq2 = n2.startElection();
  EXPECT_TRUE(n2.receiveVoteResponse(n3.handleVoteRequest(voteReq2)));
  EXPECT_EQ(n2.role(), replication::Role::Leader);
  EXPECT_EQ(n2.currentTerm(), 2u);

  wal::WalRecord staleRec = makeAdd(99, 0, 110, 10);
  staleRec.seq = 4;
  replication::LogEntry staleEntry;
  staleEntry.term = 1;
  staleEntry.index = 4;
  staleEntry.record = staleRec;
  staleEntry.seal();
  replication::AppendEntriesRequest fakeOld;
  fakeOld.term = 1;
  fakeOld.leaderId = 1;
  fakeOld.prevLogIndex = 3;
  fakeOld.prevLogTerm = 1;
  fakeOld.entries.push_back(staleEntry);
  EXPECT_FALSE(n2.handleAppendEntries(fakeOld).success);

  n2.propose(makeAdd(4, 0, 120, 60));
  syncPair(n2, n3);
  syncPair(n2, n3);
  EXPECT_EQ(n2.commitIndex(), 4u);
  EXPECT_EQ(n2.tradeCount(), 2u);
  EXPECT_EQ(n2.book().getBestAsk(), 125);
  EXPECT_EQ(n3.book().getBestAsk(), 125);
  EXPECT_EQ(n3.tradeChecksum(), n2.tradeChecksum());
}

TEST(ReplicationTest, SnapshotInstallCatchUp) {
  const std::string snapPath = "/tmp/fastlob_repl_test_snap.bin";
  std::remove(snapPath.c_str());

  replication::ReplicationNode leader(1, {2, 3}, 100);
  replication::ReplicationNode follower(2, {1, 3}, 100);
  replication::ReplicationNode lagging(3, {1, 2}, 100);

  auto v = leader.startElection();
  ASSERT_TRUE(leader.receiveVoteResponse(follower.handleVoteRequest(v)));

  wal::WalRecord r{};
  r.op = wal::WalRecord::Add;
  r.orderId = 1;
  r.side = 1;
  r.price = 130;
  r.quantity = 80;
  leader.propose(r);
  r.orderId = 2;
  r.side = 0;
  r.price = 130;
  r.quantity = 30;
  leader.propose(r);

  for (int i = 0; i < 4; ++i) {
    leader.handleAppendResponse(
        follower.handleAppendEntries(leader.buildAppendEntries(2)));
  }
  ASSERT_EQ(leader.commitIndex(), 2u);
  ASSERT_TRUE(leader.saveSnapshot(snapPath));

  ASSERT_TRUE(lagging.installSnapshot(leader.currentTerm(), leader.lastApplied(),
                                      leader.termAt(leader.lastApplied()),
                                      snapPath));
  leader.notifyFollowerSnapshotInstalled(3, leader.lastApplied());

  EXPECT_EQ(lagging.lastApplied(), leader.lastApplied());
  EXPECT_EQ(lagging.book().getBestAsk(), 130);
  EXPECT_EQ(lagging.book().getQueueAhead(1), 0u);
  std::remove(snapPath.c_str());
}
