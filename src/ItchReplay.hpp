#pragma once

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Exchange.hpp"
#include "OrderBook.hpp"

namespace itch {

inline uint16_t readBE16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline uint32_t readBE32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline uint64_t readBE64(const uint8_t* p) {
  return (static_cast<uint64_t>(readBE32(p)) << 32) |
         static_cast<uint64_t>(readBE32(p + 4));
}

struct Event {
  enum Kind : uint8_t { Add = 0, Delete = 1, Cancel = 2, Execute = 3, Replace = 4 };
  uint64_t orderRef = 0;
  uint64_t newOrderRef = 0;
  int32_t price = 0;
  uint32_t shares = 0;
  uint16_t stockLocate = 0;
  OrderSide side = OrderSide::Buy;
  Kind kind = Add;
};

struct ReplayStats {
  uint64_t totalMessages = 0;
  uint64_t adds = 0;
  uint64_t cancels = 0;
  uint64_t deletes = 0;
  uint64_t executes = 0;
  uint64_t replaces = 0;
  uint64_t symbols = 0;
  double streamSeconds = 0.0;
  double shardSeconds = 0.0;
};

inline int runReplay(const std::string& filename, uint64_t maxMessages = 20000000,
                     ReplayStats* outStats = nullptr) {
  const int fd = open(filename.c_str(), O_RDONLY);
  if (fd < 0) {
    std::cerr << "Failed to open ITCH 5.0 file: " << filename << "\n";
    return 1;
  }

  struct stat st {};
  if (fstat(fd, &st) != 0 || st.st_size <= 0) {
    std::cerr << "Failed to stat ITCH 5.0 file: " << filename << "\n";
    close(fd);
    return 1;
  }

  const size_t fileSize = static_cast<size_t>(st.st_size);
  void* mapped = mmap(nullptr, fileSize, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (mapped == MAP_FAILED) {
    std::cerr << "mmap failed for ITCH 5.0 file: " << filename << "\n";
    return 1;
  }

  const uint8_t* data = static_cast<const uint8_t*>(mapped);
  std::cout << "\n=== NASDAQ ITCH 5.0 Binary Replay ===\n";
  std::cout << "File: " << filename << " (" << (fileSize / (1024 * 1024))
            << " MB)\n";

  constexpr size_t MAX_LOCATES = 16384;
  std::vector<uint8_t> seenLocate(MAX_LOCATES, 0);
  std::vector<int32_t> firstPrice(MAX_LOCATES, -1);

  std::vector<Event> events;
  events.reserve(std::min<uint64_t>(maxMessages, 25000000));

  ReplayStats stats;
  OrderBook streamBook;
  uint64_t streamChecksum = 0;

  size_t pos = 0;
  auto tStreamStart = std::chrono::steady_clock::now();

  while (pos + 2 <= fileSize && stats.totalMessages < maxMessages) {
    const uint16_t msgLen = readBE16(data + pos);
    pos += 2;
    if (msgLen == 0 || pos + msgLen > fileSize) break;
    const uint8_t* msg = data + pos;
    pos += msgLen;

    const char type = static_cast<char>(msg[0]);
    ++stats.totalMessages;

    if (type == 'R' && msgLen >= 39) {
      const uint16_t locate = readBE16(msg + 1);
      if (locate < MAX_LOCATES && !seenLocate[locate]) {
        seenLocate[locate] = 1;
        ++stats.symbols;
      }
      continue;
    }

    if ((type == 'A' || type == 'F') && msgLen >= 36) {
      const uint16_t locate = readBE16(msg + 1);
      const uint64_t ref = readBE64(msg + 11);
      const OrderSide side =
          (msg[19] == 'B') ? OrderSide::Buy : OrderSide::Sell;
      const uint32_t shares = readBE32(msg + 20);
      const int32_t priceTicks = static_cast<int32_t>(readBE32(msg + 32) / 100);

      if (locate < MAX_LOCATES) {
        if (!seenLocate[locate]) {
          seenLocate[locate] = 1;
          ++stats.symbols;
        }
        if (firstPrice[locate] < 0) firstPrice[locate] = priceTicks;
      }

      int32_t centered =
          (locate < MAX_LOCATES && firstPrice[locate] >= 0)
              ? (priceTicks - firstPrice[locate] + OrderBook::MAX_PRICE / 2)
              : (OrderBook::MAX_PRICE / 2);
      centered = std::clamp(centered, 0, OrderBook::MAX_PRICE - 1);

      Event ev;
      ev.kind = Event::Add;
      ev.orderRef = ref;
      ev.price = centered;
      ev.shares = shares;
      ev.stockLocate = locate;
      ev.side = side;
      events.push_back(ev);
      ++stats.adds;

      const uint32_t s = static_cast<uint32_t>(side);
      streamBook.addResting(s, centered, s ? centered : -centered, ref, shares);
    } else if (type == 'D' && msgLen >= 19) {
      const uint16_t locate = readBE16(msg + 1);
      const uint64_t ref = readBE64(msg + 11);
      Event ev;
      ev.kind = Event::Delete;
      ev.orderRef = ref;
      ev.stockLocate = locate;
      events.push_back(ev);
      ++stats.deletes;

      streamBook.cancelOrder(ref);
    } else if (type == 'X' && msgLen >= 23) {
      const uint16_t locate = readBE16(msg + 1);
      const uint64_t ref = readBE64(msg + 11);
      const uint32_t cancelShares = readBE32(msg + 19);
      Event ev;
      ev.kind = Event::Cancel;
      ev.orderRef = ref;
      ev.shares = cancelShares;
      ev.stockLocate = locate;
      events.push_back(ev);
      ++stats.cancels;

      streamBook.reduceOrder(ref, cancelShares);
    } else if ((type == 'E' || type == 'C') && msgLen >= 31) {
      const uint16_t locate = readBE16(msg + 1);
      const uint64_t ref = readBE64(msg + 11);
      const uint32_t execShares = readBE32(msg + 19);
      Event ev;
      ev.kind = Event::Execute;
      ev.orderRef = ref;
      ev.shares = execShares;
      ev.stockLocate = locate;
      events.push_back(ev);
      ++stats.executes;
      streamChecksum += ref ^ (static_cast<uint64_t>(execShares) << 16);

      streamBook.reduceOrder(ref, execShares);
    } else if (type == 'U' && msgLen >= 35) {
      const uint16_t locate = readBE16(msg + 1);
      const uint64_t oldRef = readBE64(msg + 11);
      const uint64_t newRef = readBE64(msg + 19);
      const uint32_t shares = readBE32(msg + 27);
      const int32_t priceTicks = static_cast<int32_t>(readBE32(msg + 31) / 100);

      int32_t centered =
          (locate < MAX_LOCATES && firstPrice[locate] >= 0)
              ? (priceTicks - firstPrice[locate] + OrderBook::MAX_PRICE / 2)
              : (OrderBook::MAX_PRICE / 2);
      centered = std::clamp(centered, 0, OrderBook::MAX_PRICE - 1);

      const uint32_t oldSide = streamBook.cancelOrderReturnSide(oldRef);
      const uint32_t newSide = (oldSide <= 1) ? oldSide : 0U;

      Event ev;
      ev.kind = Event::Replace;
      ev.orderRef = oldRef;
      ev.newOrderRef = newRef;
      ev.price = centered;
      ev.shares = shares;
      ev.stockLocate = locate;
      ev.side = static_cast<OrderSide>(newSide);
      events.push_back(ev);
      ++stats.replaces;

      streamBook.addResting(newSide, centered, newSide ? centered : -centered,
                            newRef, shares);
    }
  }

  auto tStreamEnd = std::chrono::steady_clock::now();
  stats.streamSeconds =
      std::chrono::duration<double>(tStreamEnd - tStreamStart).count();

  munmap(mapped, fileSize);
  streamBook.reset();

  std::cout << "Parsed " << stats.totalMessages << " messages across "
            << stats.symbols << " symbols\n";
  std::cout << "  Adds(A/F): " << stats.adds << " | Cancels(X): " << stats.cancels
            << " | Deletes(D): " << stats.deletes
            << " | Executes(E/C): " << stats.executes
            << " | Replaces(U): " << stats.replaces << "\n";
  std::cout << "  OrderBook Ops: " << events.size()
            << " | Executed Checksum: 0x" << std::hex << streamChecksum
            << std::dec << "\n";
  if (stats.streamSeconds > 0.0) {
    const double streamOps =
        static_cast<double>(stats.totalMessages) / stats.streamSeconds;
    std::cout << "  [1-Thread Wire Parse + L3 Update] " << stats.streamSeconds
              << "s -> " << static_cast<uint64_t>(streamOps) << " msgs/sec\n";
  }

  const int numShards =
      std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
  std::vector<std::vector<Event>> shardEvents(static_cast<size_t>(numShards));
  std::vector<std::unordered_map<uint64_t, uint64_t>> refMaps(
      static_cast<size_t>(numShards));
  std::vector<uint64_t> nextShardId(static_cast<size_t>(numShards), 1);

  for (auto& ev : events) {
    const size_t s = ev.stockLocate % static_cast<uint16_t>(numShards);
    auto& rm = refMaps[s];
    if (ev.kind == Event::Add) {
      const uint64_t cid = nextShardId[s]++;
      rm[ev.orderRef] = cid;
      ev.orderRef = cid;
    } else if (ev.kind == Event::Replace) {
      auto it = rm.find(ev.orderRef);
      ev.orderRef = (it != rm.end()) ? it->second : 0;
      const uint64_t cid = nextShardId[s]++;
      rm[ev.newOrderRef] = cid;
      ev.newOrderRef = cid;
    } else {
      auto it = rm.find(ev.orderRef);
      ev.orderRef = (it != rm.end()) ? it->second : 0;
    }
    shardEvents[s].push_back(ev);
  }
  refMaps.clear();
  events.clear();
  events.shrink_to_fit();

  std::vector<std::unique_ptr<OrderBook>> shardBooks(
      static_cast<size_t>(numShards));
  for (int s = 0; s < numShards; ++s) {
    shardBooks[static_cast<size_t>(s)] = std::make_unique<OrderBook>();
  }

  std::barrier sync(numShards + 1);
  std::vector<uint64_t> shardDone(static_cast<size_t>(numShards), 0);
  std::vector<std::jthread> threads;
  threads.reserve(static_cast<size_t>(numShards));

  for (int s = 0; s < numShards; ++s) {
    threads.emplace_back([&, s]() {
      Exchange::setHighQoS();
      Exchange::pinThread(s);
      const auto& evs = shardEvents[static_cast<size_t>(s)];
      OrderBook& book = *shardBooks[static_cast<size_t>(s)];
      uint64_t processed = 0;

      sync.arrive_and_wait();
      for (size_t i = 0; i < evs.size(); ++i) {
        if (i + 8 < evs.size()) {
          __builtin_prefetch(&evs[i + 8], 0, 1);
        }
        const Event& ev = evs[i];
        switch (ev.kind) {
          case Event::Add: {
            const uint32_t side = static_cast<uint32_t>(ev.side);
            book.addResting(side, ev.price, side ? ev.price : -ev.price,
                            ev.orderRef, ev.shares);
            break;
          }
          case Event::Delete:
            book.cancelOrder(ev.orderRef);
            break;
          case Event::Cancel:
          case Event::Execute:
            book.reduceOrder(ev.orderRef, ev.shares);
            break;
          case Event::Replace: {
            const uint32_t side = static_cast<uint32_t>(ev.side);
            book.cancelOrder(ev.orderRef);
            book.addResting(side, ev.price, side ? ev.price : -ev.price,
                            ev.newOrderRef, ev.shares);
            break;
          }
        }
        ++processed;
      }
      shardDone[static_cast<size_t>(s)] = processed;
      sync.arrive_and_wait();
    });
  }

  sync.arrive_and_wait();
  auto tShardStart = std::chrono::steady_clock::now();
  sync.arrive_and_wait();
  auto tShardEnd = std::chrono::steady_clock::now();

  stats.shardSeconds =
      std::chrono::duration<double>(tShardEnd - tShardStart).count();
  uint64_t totalDone = 0;
  for (uint64_t d : shardDone) totalDone += d;

  if (stats.shardSeconds > 0.0) {
    const double tput = static_cast<double>(totalDone) / stats.shardSeconds;
    std::cout << "  [" << numShards << "-Shard Pre-Decoded Replay] "
              << stats.shardSeconds << "s -> " << static_cast<uint64_t>(tput)
              << " ops/sec (" << (tput / 1e6) << "M/s, " << totalDone
              << " ops)\n";
  }

  if (outStats) *outStats = stats;
  return 0;
}

}
