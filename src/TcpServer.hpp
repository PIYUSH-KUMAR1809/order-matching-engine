#pragma once

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Exchange.hpp"

class TcpServer {
 public:
  TcpServer(Exchange &engine, int port);
  ~TcpServer();

  bool start();
  void stop();
  int boundPort() const { return boundPort_; }

 private:
  void eventLoop();
  void handleReadable(int clientSocket);
  void closeClient(int clientSocket);
  std::string processRequest(int clientSocket, const std::string &request);
  void removeClient(int clientSocket);
  void broadcastTrade(const std::string &symbol, Price price,
                      Quantity quantity);

  Exchange &engine_;
  int port_;
  int boundPort_;
  int serverSocket_;
  std::atomic<bool> running_;
  std::jthread eventThread_;
  std::unordered_map<int, std::string> readBuffers_;
  std::atomic<OrderId> nextOrderId_{1};

  std::mutex subscribersMutex_;
  std::unordered_map<std::string, std::vector<int>> subscribers_;
};
