#include "TcpServer.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __APPLE__
#include <sys/event.h>
#elif defined(__linux__)
#include <sys/epoll.h>
#endif

#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>
#include <sstream>

namespace {
bool setNonBlocking(int fd) {
  const int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0) return false;
  return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

void setNoDelay(int fd) {
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}
}

TcpServer::TcpServer(Exchange &engine, int port)
    : engine_(engine),
      port_(port),
      boundPort_(port),
      serverSocket_(-1),
      running_(false) {
  engine_.setTradeCallback([this](const std::vector<Trade> &trades) {
    for (const auto &trade : trades) {
      std::string symbol = engine_.getSymbolName(trade.symbolId);
      broadcastTrade(symbol, trade.price, trade.quantity);
    }
  });
}

TcpServer::~TcpServer() { stop(); }

bool TcpServer::start() {
  serverSocket_ = socket(AF_INET, SOCK_STREAM, 0);
  if (serverSocket_ < 0) {
    std::cerr << "Error creating socket\n";
    return false;
  }

  int reuse = 1;
  setsockopt(serverSocket_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  if (!setNonBlocking(serverSocket_)) {
    std::cerr << "Error setting non-blocking mode\n";
    close(serverSocket_);
    serverSocket_ = -1;
    return false;
  }

  sockaddr_in serverAddr{};
  serverAddr.sin_family = AF_INET;
  serverAddr.sin_addr.s_addr = INADDR_ANY;
  serverAddr.sin_port = htons(static_cast<uint16_t>(port_));

  if (bind(serverSocket_, reinterpret_cast<struct sockaddr *>(&serverAddr),
           sizeof(serverAddr)) < 0) {
    std::cerr << "Error binding socket\n";
    close(serverSocket_);
    serverSocket_ = -1;
    return false;
  }

  sockaddr_in boundAddr{};
  socklen_t boundLen = sizeof(boundAddr);
  if (getsockname(serverSocket_, reinterpret_cast<struct sockaddr *>(&boundAddr),
                  &boundLen) == 0) {
    boundPort_ = ntohs(boundAddr.sin_port);
  }

  if (listen(serverSocket_, 128) < 0) {
    std::cerr << "Error listening\n";
    close(serverSocket_);
    serverSocket_ = -1;
    return false;
  }

  running_.store(true, std::memory_order_release);
  std::cout << "Non-blocking event-loop server started on port " << boundPort_
            << "\n";
  eventThread_ = std::jthread(&TcpServer::eventLoop, this);
  return true;
}

void TcpServer::stop() {
  if (!running_.exchange(false, std::memory_order_acq_rel)) {
    if (serverSocket_ >= 0) {
      close(serverSocket_);
      serverSocket_ = -1;
    }
    return;
  }
  if (eventThread_.joinable()) {
    eventThread_.join();
  }
  for (auto &kv : readBuffers_) {
    close(kv.first);
  }
  readBuffers_.clear();
  if (serverSocket_ >= 0) {
    close(serverSocket_);
    serverSocket_ = -1;
  }
}

void TcpServer::eventLoop() {
  constexpr int MAX_EVENTS = 64;

#ifdef __APPLE__
  int kq = kqueue();
  if (kq < 0) {
    std::cerr << "Error creating kqueue\n";
    return;
  }
  struct kevent reg {};
  EV_SET(&reg, serverSocket_, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, nullptr);
  kevent(kq, &reg, 1, nullptr, 0, nullptr);

  std::array<struct kevent, MAX_EVENTS> events{};
  struct timespec timeout {
    0, 50000000
  };

  while (running_.load(std::memory_order_acquire)) {
    const int nev =
        kevent(kq, nullptr, 0, events.data(), MAX_EVENTS, &timeout);
    if (nev < 0) {
      if (errno == EINTR) continue;
      break;
    }
    for (int i = 0; i < nev; ++i) {
      const int fd = static_cast<int>(events[i].ident);
      if (fd == serverSocket_) {
        while (true) {
          sockaddr_in clientAddr{};
          socklen_t clientLen = sizeof(clientAddr);
          int clientFd =
              accept(serverSocket_,
                     reinterpret_cast<struct sockaddr *>(&clientAddr),
                     &clientLen);
          if (clientFd < 0) break;
          setNonBlocking(clientFd);
          setNoDelay(clientFd);
          readBuffers_[clientFd];
          struct kevent cev {};
          EV_SET(&cev, clientFd, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, nullptr);
          kevent(kq, &cev, 1, nullptr, 0, nullptr);
        }
      } else if ((events[i].flags & EV_EOF) && events[i].data == 0) {
        struct kevent dev {};
        EV_SET(&dev, fd, EVFILT_READ, EV_DELETE, 0, 0, nullptr);
        kevent(kq, &dev, 1, nullptr, 0, nullptr);
        closeClient(fd);
      } else {
        handleReadable(fd);
      }
    }
  }
  close(kq);

#elif defined(__linux__)
  int epfd = epoll_create1(0);
  if (epfd < 0) {
    std::cerr << "Error creating epoll\n";
    return;
  }
  struct epoll_event ev {};
  ev.events = EPOLLIN;
  ev.data.fd = serverSocket_;
  epoll_ctl(epfd, EPOLL_CTL_ADD, serverSocket_, &ev);

  std::array<struct epoll_event, MAX_EVENTS> events{};
  while (running_.load(std::memory_order_acquire)) {
    const int nev = epoll_wait(epfd, events.data(), MAX_EVENTS, 50);
    if (nev < 0) {
      if (errno == EINTR) continue;
      break;
    }
    for (int i = 0; i < nev; ++i) {
      const int fd = events[i].data.fd;
      if (fd == serverSocket_) {
        while (true) {
          sockaddr_in clientAddr{};
          socklen_t clientLen = sizeof(clientAddr);
          int clientFd =
              accept(serverSocket_,
                     reinterpret_cast<struct sockaddr *>(&clientAddr),
                     &clientLen);
          if (clientFd < 0) break;
          setNonBlocking(clientFd);
          setNoDelay(clientFd);
          readBuffers_[clientFd];
          struct epoll_event cev {};
          cev.events = EPOLLIN;
          cev.data.fd = clientFd;
          epoll_ctl(epfd, EPOLL_CTL_ADD, clientFd, &cev);
        }
      } else if (events[i].events & (EPOLLHUP | EPOLLERR)) {
        epoll_ctl(epfd, EPOLL_CTL_DEL, fd, nullptr);
        closeClient(fd);
      } else {
        handleReadable(fd);
      }
    }
  }
  close(epfd);
#endif
}

void TcpServer::handleReadable(int clientSocket) {
  std::array<char, 4096> buf{};
  auto it = readBuffers_.find(clientSocket);
  if (it == readBuffers_.end()) return;

  while (true) {
    const ssize_t bytesRead = read(clientSocket, buf.data(), buf.size());
    if (bytesRead > 0) {
      it->second.append(buf.data(), static_cast<size_t>(bytesRead));
      size_t nl = 0;
      while ((nl = it->second.find('\n')) != std::string::npos) {
        std::string line = it->second.substr(0, nl);
        it->second.erase(0, nl + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        std::string response = processRequest(clientSocket, line);
        const ssize_t wr =
            write(clientSocket, response.c_str(), response.length());
        (void)wr;
      }
    } else if (bytesRead == 0) {
      closeClient(clientSocket);
      return;
    } else {
      if (errno == EAGAIN || errno == EWOULDBLOCK) return;
      closeClient(clientSocket);
      return;
    }
  }
}

void TcpServer::closeClient(int clientSocket) {
  readBuffers_.erase(clientSocket);
  removeClient(clientSocket);
  close(clientSocket);
}

std::string TcpServer::processRequest(int clientSocket,
                                      const std::string &request) {
  std::stringstream ss(request);
  std::string command;
  ss >> command;

  if (command == "BUY" || command == "SELL") {
    std::string symbol;
    Quantity quantity = 0;
    Price price = 0;
    ss >> symbol >> quantity >> price;

    const OrderSide side = (command == "BUY") ? OrderSide::Buy : OrderSide::Sell;
    const OrderId id = nextOrderId_.fetch_add(1, std::memory_order_relaxed);
    uint64_t clientOrderId = 0;
    if (ss.rdbuf()->in_avail() > 0) {
      ss >> clientOrderId;
    }

    const int32_t symbolId = engine_.registerSymbol(symbol, -1);
    Order order(id, clientOrderId, symbolId, side, OrderType::Limit, price,
                quantity);
    engine_.submitOrder(order);

    std::stringstream response;
    response << "ORDER_ACCEPTED_ASYNC " << id << "\n";
    return response.str();

  } else if (command == "CANCEL") {
    std::string symbol;
    OrderId id = 0;
    ss >> symbol >> id;
    const int32_t symbolId = engine_.registerSymbol(symbol, -1);
    engine_.cancelOrder(symbolId, id);
    return "CANCEL_REQUEST_SENT\n";

  } else if (command == "MODIFY") {
    std::string symbol;
    OrderId id = 0;
    Quantity newQty = 0;
    Price newPrice = 0;
    ss >> symbol >> id >> newQty >> newPrice;
    const int32_t symbolId = engine_.registerSymbol(symbol, -1);
    engine_.modifyOrder(symbolId, id, newPrice, newQty);
    return "MODIFY_REQUEST_SENT\n";

  } else if (command == "PRINT") {
    return "PRINT_REQUESTED_CHECK_SERVER_LOGS\n";

  } else if (command == "SUBSCRIBE") {
    std::string symbol;
    ss >> symbol;
    {
      std::lock_guard<std::mutex> lock(subscribersMutex_);
      subscribers_[symbol].push_back(clientSocket);
    }
    return "SUBSCRIBED " + symbol + "\n";

  } else if (command == "GET_BOOK") {
    std::string symbol;
    ss >> symbol;
    const int32_t symbolId = engine_.registerSymbol(symbol, -1);
    const OrderBook *book = engine_.getOrderBook(symbolId);
    if (!book) {
      return "ERROR_NO_BOOK\n";
    }

    std::stringstream response;
    response << "BOOK " << symbol << " BIDS";

    Price p = book->getBestBid();
    int levels = 0;
    const auto &bidMask = book->getBidMask();

    while (p > 0 && levels < 20) {
      if (bidMask.test(p)) {
        const auto &level = book->getLevel(p, OrderSide::Buy);
        if (level.activeCount > 0 && level.ring != nullptr) {
          bool hasActive = false;
          for (uint32_t idx = level.head; idx != level.tail; ++idx) {
            const RestingOrder &order = level.ring[idx & level.mask];
            if (order.quantity > 0) {
              response << " " << p << " " << order.quantity;
              hasActive = true;
            }
          }
          if (hasActive) levels++;
        }
      }
      p--;
    }

    response << " ASKS";
    p = book->getBestAsk();
    levels = 0;
    const auto &askMask = book->getAskMask();
    if (p != -1) {
      while (p < OrderBook::MAX_PRICE && levels < 20) {
        if (askMask.test(p)) {
          const auto &level = book->getLevel(p, OrderSide::Sell);
          if (level.activeCount > 0 && level.ring != nullptr) {
            bool hasActive = false;
            for (uint32_t idx = level.head; idx != level.tail; ++idx) {
              const RestingOrder &order = level.ring[idx & level.mask];
              if (order.quantity > 0) {
                response << " " << p << " " << order.quantity;
                hasActive = true;
              }
            }
            if (hasActive) levels++;
          }
        }
        p++;
      }
    }

    response << "\n";
    return response.str();
  }

  return "UNKNOWN_COMMAND\n";
}

void TcpServer::removeClient(int clientSocket) {
  std::lock_guard<std::mutex> lock(subscribersMutex_);
  for (auto &pair : subscribers_) {
    auto &clients = pair.second;
    clients.erase(std::remove(clients.begin(), clients.end(), clientSocket),
                  clients.end());
  }
}

void TcpServer::broadcastTrade(const std::string &symbol, Price price,
                               Quantity quantity) {
  std::lock_guard<std::mutex> lock(subscribersMutex_);
  auto it = subscribers_.find(symbol);
  if (it == subscribers_.end()) return;

  std::stringstream ss;
  ss << "TRADE " << symbol << " " << price << " " << quantity << "\n";
  const std::string msg = ss.str();

  for (int clientSocket : it->second) {
    const ssize_t wr = write(clientSocket, msg.c_str(), msg.length());
    (void)wr;
  }
}
