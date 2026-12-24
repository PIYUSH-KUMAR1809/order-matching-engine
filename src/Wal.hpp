#pragma once

#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "MatchingStrategy.hpp"
#include "Order.hpp"
#include "OrderBook.hpp"

namespace wal {

inline uint32_t crc32Update(uint32_t crc, const void* data, size_t len) {
  static const auto table = []() {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) {
        c = (c & 1U) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
      }
      t[i] = c;
    }
    return t;
  }();

  const auto* bytes = static_cast<const uint8_t*>(data);
  uint32_t c = crc ^ 0xFFFFFFFFU;
  for (size_t i = 0; i < len; ++i) {
    c = table[(c ^ bytes[i]) & 0xFFU] ^ (c >> 8);
  }
  return c ^ 0xFFFFFFFFU;
}

inline uint32_t crc32(const void* data, size_t len) {
  return crc32Update(0, data, len);
}

struct WalRecord {
  enum Op : uint8_t { Add = 0, Cancel = 1, Reduce = 2, Modify = 3 };
  uint64_t seq = 0;
  uint64_t orderId = 0;
  int64_t price = 0;
  uint32_t quantity = 0;
  uint32_t accountId = 0;
  int32_t symbolId = 0;
  uint8_t op = Add;
  uint8_t side = 0;
  uint8_t orderType = 0;
  uint8_t tif = 0;
  uint8_t stp = 0;
  uint8_t pad[3]{};
  uint32_t crc32 = 0;
};
static_assert(sizeof(WalRecord) == 48, "WalRecord must be 48 bytes");

inline uint32_t computeRecordCrc(const WalRecord& rec) {
  return crc32(&rec, offsetof(WalRecord, crc32));
}

class WalWriter {
 public:
  static constexpr size_t BUF_SIZE = 65536;

  explicit WalWriter(const std::string& path, bool truncate = false) {
    int flags = O_WRONLY | O_CREAT | (truncate ? O_TRUNC : O_APPEND);
    fd_ = open(path.c_str(), flags, 0644);
    buf_.reserve(BUF_SIZE);
  }

  ~WalWriter() { close(); }

  WalWriter(const WalWriter&) = delete;
  WalWriter& operator=(const WalWriter&) = delete;

  bool isOpen() const { return fd_ >= 0; }

  bool append(WalRecord& rec) {
    if (fd_ < 0) return false;
    rec.crc32 = computeRecordCrc(rec);
    const auto* raw = reinterpret_cast<const uint8_t*>(&rec);
    if (buf_.size() + sizeof(WalRecord) > BUF_SIZE) {
      if (!flush(false)) return false;
    }
    buf_.insert(buf_.end(), raw, raw + sizeof(WalRecord));
    return true;
  }

  bool flush(bool doFsync = false) {
    if (fd_ < 0) return false;
    if (!buf_.empty()) {
      size_t written = 0;
      while (written < buf_.size()) {
        const ssize_t n =
            write(fd_, buf_.data() + written, buf_.size() - written);
        if (n <= 0) return false;
        written += static_cast<size_t>(n);
      }
      buf_.clear();
    }
    if (doFsync) {
      return fsync(fd_) == 0;
    }
    return true;
  }

  void close() {
    if (fd_ >= 0) {
      flush(false);
      ::close(fd_);
      fd_ = -1;
    }
  }

 private:
  int fd_ = -1;
  std::vector<uint8_t> buf_;
};

class WalReader {
 public:
  explicit WalReader(const std::string& path) : path_(path) {}

  template <typename Fn>
  size_t replay(Fn&& fn, uint64_t minSeqExclusive = 0,
                bool* outHadTornTail = nullptr) const {
    if (outHadTornTail) *outHadTornTail = false;
    const int fd = open(path_.c_str(), O_RDONLY);
    if (fd < 0) return 0;

    std::vector<uint8_t> buf(65536);
    size_t buffered = 0;
    size_t validCount = 0;
    bool done = false;

    while (!done) {
      const ssize_t n = read(fd, buf.data() + buffered, buf.size() - buffered);
      if (n < 0) break;
      if (n == 0) {
        if (buffered > 0 && outHadTornTail) *outHadTornTail = true;
        break;
      }
      buffered += static_cast<size_t>(n);

      size_t pos = 0;
      while (pos + sizeof(WalRecord) <= buffered) {
        WalRecord rec;
        std::memcpy(&rec, buf.data() + pos, sizeof(WalRecord));
        if (rec.crc32 != computeRecordCrc(rec)) {
          if (outHadTornTail) *outHadTornTail = true;
          done = true;
          break;
        }
        pos += sizeof(WalRecord);
        if (rec.seq > minSeqExclusive) {
          fn(rec);
          ++validCount;
        }
      }

      if (!done && pos > 0) {
        const size_t rem = buffered - pos;
        if (rem > 0) std::memmove(buf.data(), buf.data() + pos, rem);
        buffered = rem;
      }
    }

    ::close(fd);
    return validCount;
  }

 private:
  std::string path_;
};

class SnapshotIO {
 public:
  static constexpr uint32_t MAGIC = 0x4C4F4253U;
  static constexpr uint32_t VERSION = 1;

  struct Header {
    uint32_t magic = MAGIC;
    uint32_t version = VERSION;
    uint64_t lastWalSeq = 0;
    int64_t basePrice = 0;
    uint64_t orderCount = 0;
  };
  static_assert(sizeof(Header) == 32, "Snapshot header must be 32 bytes");

  struct Entry {
    uint64_t id = 0;
    int64_t price = 0;
    uint32_t quantity = 0;
    uint32_t accountId = 0;
    uint32_t side = 0;
    uint32_t pad = 0;
  };
  static_assert(sizeof(Entry) == 32, "Snapshot entry must be 32 bytes");

  static bool saveSnapshot(const std::string& path, const OrderBook& book,
                           uint64_t lastWalSeq) {
    std::vector<Entry> entries;
    book.forEachActiveOrder([&](uint32_t side, Price price,
                                const RestingOrder& ro) {
      Entry e;
      e.id = ro.id;
      e.price = price;
      e.quantity = ro.quantity;
      e.accountId = ro.accountId;
      e.side = side;
      entries.push_back(e);
    });

    Header hdr;
    hdr.lastWalSeq = lastWalSeq;
    hdr.basePrice = book.getBasePrice();
    hdr.orderCount = entries.size();

    uint32_t checksum = crc32(&hdr, sizeof(hdr));
    if (!entries.empty()) {
      checksum =
          crc32Update(checksum, entries.data(), entries.size() * sizeof(Entry));
    }

    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;

    auto writeAll = [fd](const void* p, size_t bytes) -> bool {
      const auto* b = static_cast<const uint8_t*>(p);
      size_t off = 0;
      while (off < bytes) {
        const ssize_t n = write(fd, b + off, bytes - off);
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
      }
      return true;
    };

    const bool ok =
        writeAll(&hdr, sizeof(hdr)) &&
        (entries.empty() ||
         writeAll(entries.data(), entries.size() * sizeof(Entry))) &&
        writeAll(&checksum, sizeof(checksum)) && (fsync(fd) == 0);
    ::close(fd);
    return ok;
  }

  static bool loadSnapshot(const std::string& path, OrderBook& book,
                           uint64_t& outLastWalSeq) {
    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;

    auto readAll = [fd](void* p, size_t bytes) -> bool {
      auto* b = static_cast<uint8_t*>(p);
      size_t off = 0;
      while (off < bytes) {
        const ssize_t n = read(fd, b + off, bytes - off);
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
      }
      return true;
    };

    Header hdr;
    if (!readAll(&hdr, sizeof(hdr)) || hdr.magic != MAGIC ||
        hdr.version != VERSION) {
      ::close(fd);
      return false;
    }

    std::vector<Entry> entries(static_cast<size_t>(hdr.orderCount));
    if (!entries.empty() &&
        !readAll(entries.data(), entries.size() * sizeof(Entry))) {
      ::close(fd);
      return false;
    }

    uint32_t storedCrc = 0;
    if (!readAll(&storedCrc, sizeof(storedCrc))) {
      ::close(fd);
      return false;
    }
    ::close(fd);

    uint32_t computed = crc32(&hdr, sizeof(hdr));
    if (!entries.empty()) {
      computed =
          crc32Update(computed, entries.data(), entries.size() * sizeof(Entry));
    }
    if (computed != storedCrc) return false;

    book.reset();
    book.setBasePrice(hdr.basePrice);
    for (const auto& e : entries) {
      Order o(e.id, 0, 0, static_cast<OrderSide>(e.side), OrderType::Limit,
              e.price, e.quantity, e.accountId);
      book.addOrder(o);
    }
    outLastWalSeq = hdr.lastWalSeq;
    return true;
  }
};

template <typename TradeSink>
size_t recoverOrderBook(OrderBook& book, StandardMatchingStrategy& matcher,
                        const std::string& snapshotPath,
                        const std::string& walPath, TradeSink&& sink,
                        bool* outHadTornTail = nullptr) {
  uint64_t startSeq = 0;
  if (!snapshotPath.empty()) {
    SnapshotIO::loadSnapshot(snapshotPath, book, startSeq);
  }
  WalReader reader(walPath);
  return reader.replay(
      [&](const WalRecord& rec) {
        switch (rec.op) {
          case WalRecord::Add: {
            Order o(rec.orderId, 0, rec.symbolId,
                    static_cast<OrderSide>(rec.side),
                    static_cast<OrderType>(rec.orderType), rec.price,
                    rec.quantity, rec.accountId,
                    static_cast<TimeInForce>(rec.tif),
                    static_cast<StpMode>(rec.stp));
            matcher.matchEx(book, o, sink);
            break;
          }
          case WalRecord::Cancel:
            book.cancelOrder(rec.orderId);
            break;
          case WalRecord::Reduce:
            book.reduceOrder(rec.orderId, rec.quantity);
            break;
          case WalRecord::Modify:
            matcher.modifyOrder(book, rec.orderId, rec.price, rec.quantity,
                                rec.symbolId, sink);
            break;
        }
      },
      startSeq, outHadTornTail);
}

}
