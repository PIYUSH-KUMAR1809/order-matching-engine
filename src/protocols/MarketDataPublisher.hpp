#pragma once

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include "../OrderBook.hpp"

namespace protocols {
namespace md {

struct MoldHeader {
  char session[10];
  uint64_t sequenceNumber;
  uint16_t messageCount;
} __attribute__((packed));
static_assert(sizeof(MoldHeader) == 20, "MoldHeader must be 20 bytes");

struct WireTradeFrame {
  uint8_t msgType;
  uint8_t pad[3];
  int32_t symbolId;
  int64_t price;
  uint32_t quantity;
  uint32_t matchSeq;
} __attribute__((packed));
static_assert(sizeof(WireTradeFrame) == 24, "WireTradeFrame must be 24 bytes");

class UdpMarketDataPublisher {
 public:
  explicit UdpMarketDataPublisher(const std::string& ip = "127.0.0.1",
                                  uint16_t port = 0,
                                  const char* session = "FASTLOB001") {
    std::memcpy(session_, session, 10);
    fd_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd_ >= 0) {
      const int flags = fcntl(fd_, F_GETFL, 0);
      if (flags >= 0) fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
    }
    std::memset(&dest_, 0, sizeof(dest_));
    dest_.sin_family = AF_INET;
    dest_.sin_port = htons(port);
    inet_pton(AF_INET, ip.c_str(), &dest_.sin_addr);
  }

  ~UdpMarketDataPublisher() {
    if (fd_ >= 0) close(fd_);
  }

  UdpMarketDataPublisher(const UdpMarketDataPublisher&) = delete;
  UdpMarketDataPublisher& operator=(const UdpMarketDataPublisher&) = delete;

  bool isOpen() const { return fd_ >= 0; }
  void setDestinationPort(uint16_t port) { dest_.sin_port = htons(port); }

  bool publishTrade(const Trade& trade) {
    if (fd_ < 0) return false;
    uint8_t pkt[sizeof(MoldHeader) + sizeof(WireTradeFrame)]{};
    MoldHeader hdr{};
    std::memcpy(hdr.session, session_, 10);
    hdr.sequenceNumber = ++seq_;
    hdr.messageCount = 1;

    WireTradeFrame frame{};
    frame.msgType = 'P';
    frame.symbolId = trade.symbolId;
    frame.price = trade.price;
    frame.quantity = trade.quantity;
    frame.matchSeq = static_cast<uint32_t>(seq_);

    std::memcpy(pkt, &hdr, sizeof(hdr));
    std::memcpy(pkt + sizeof(hdr), &frame, sizeof(frame));
    const ssize_t sent =
        sendto(fd_, pkt, sizeof(pkt), 0,
               reinterpret_cast<const struct sockaddr*>(&dest_), sizeof(dest_));
    return sent == static_cast<ssize_t>(sizeof(pkt));
  }

  uint64_t sequence() const { return seq_; }

 private:
  int fd_ = -1;
  struct sockaddr_in dest_{};
  char session_[10]{};
  uint64_t seq_ = 0;
};

}
}
