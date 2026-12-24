#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "MatchingStrategy.hpp"
#include "OrderBook.hpp"
#include "Wal.hpp"

namespace replication {

enum class Role : uint8_t { Follower = 0, Candidate = 1, Leader = 2 };

struct LogEntry {
  uint64_t term = 0;
  uint64_t index = 0;
  wal::WalRecord record{};
  uint32_t crc32 = 0;

  void seal() {
    record.crc32 = wal::computeRecordCrc(record);
    crc32 = computeCrc();
  }

  uint32_t computeCrc() const {
    return wal::crc32(this, offsetof(LogEntry, crc32));
  }

  bool isValid() const {
    return crc32 == computeCrc() && record.crc32 == wal::computeRecordCrc(record);
  }
};

struct VoteRequest {
  uint64_t term = 0;
  uint32_t candidateId = 0;
  uint64_t lastLogIndex = 0;
  uint64_t lastLogTerm = 0;
};

struct VoteResponse {
  uint64_t term = 0;
  uint32_t voterId = 0;
  bool granted = false;
};

struct AppendEntriesRequest {
  uint64_t term = 0;
  uint32_t leaderId = 0;
  uint64_t prevLogIndex = 0;
  uint64_t prevLogTerm = 0;
  uint64_t leaderCommit = 0;
  std::vector<LogEntry> entries;
};

struct AppendEntriesResponse {
  uint64_t term = 0;
  uint32_t followerId = 0;
  uint64_t matchIndex = 0;
  bool success = false;
};

class ReplicationNode {
 public:
  ReplicationNode(uint32_t nodeId, std::vector<uint32_t> peers,
                  Price basePrice = 0)
      : nodeId_(nodeId), peers_(std::move(peers)) {
    book_.setBasePrice(basePrice);
  }

  uint32_t nodeId() const { return nodeId_; }
  Role role() const { return role_; }
  uint64_t currentTerm() const { return currentTerm_; }
  uint64_t commitIndex() const { return commitIndex_; }
  uint64_t lastApplied() const { return lastApplied_; }
  uint64_t tradeCount() const { return tradeCount_; }
  uint64_t tradeChecksum() const { return tradeChecksum_; }
  const OrderBook& book() const { return book_; }
  OrderBook& bookMutable() { return book_; }

  uint64_t lastLogIndex() const {
    return log_.empty() ? snapshotLastIndex_ : log_.back().index;
  }

  uint64_t lastLogTerm() const {
    return log_.empty() ? snapshotLastTerm_ : log_.back().term;
  }

  uint64_t termAt(uint64_t index) const {
    if (index == 0) return 0;
    if (index == snapshotLastIndex_) return snapshotLastTerm_;
    if (index < snapshotLastIndex_) return 0;
    const size_t pos = static_cast<size_t>(index - snapshotLastIndex_ - 1);
    if (pos >= log_.size()) return 0;
    return log_[pos].term;
  }

  size_t clusterSize() const { return peers_.size() + 1; }
  size_t quorumSize() const { return (clusterSize() / 2) + 1; }

  VoteRequest startElection() {
    ++currentTerm_;
    role_ = Role::Candidate;
    votedFor_ = static_cast<int64_t>(nodeId_);
    votesGranted_ = 1;
    VoteRequest req;
    req.term = currentTerm_;
    req.candidateId = nodeId_;
    req.lastLogIndex = lastLogIndex();
    req.lastLogTerm = lastLogTerm();
    if (votesGranted_ >= quorumSize()) {
      becomeLeader();
    }
    return req;
  }

  VoteResponse handleVoteRequest(const VoteRequest& req) {
    VoteResponse resp;
    resp.voterId = nodeId_;

    if (req.term < currentTerm_) {
      resp.term = currentTerm_;
      resp.granted = false;
      return resp;
    }

    if (req.term > currentTerm_) {
      stepDown(req.term);
    }

    resp.term = currentTerm_;
    const bool canVote =
        (votedFor_ == -1 || votedFor_ == static_cast<int64_t>(req.candidateId));
    const uint64_t myLastTerm = lastLogTerm();
    const uint64_t myLastIndex = lastLogIndex();
    const bool upToDate =
        (req.lastLogTerm > myLastTerm) ||
        (req.lastLogTerm == myLastTerm && req.lastLogIndex >= myLastIndex);

    if (canVote && upToDate) {
      votedFor_ = static_cast<int64_t>(req.candidateId);
      resp.granted = true;
    } else {
      resp.granted = false;
    }
    return resp;
  }

  bool receiveVoteResponse(const VoteResponse& resp) {
    if (role_ != Role::Candidate) return role_ == Role::Leader;
    if (resp.term > currentTerm_) {
      stepDown(resp.term);
      return false;
    }
    if (resp.term < currentTerm_ || !resp.granted) return false;
    ++votesGranted_;
    if (votesGranted_ >= quorumSize()) {
      becomeLeader();
      return true;
    }
    return false;
  }

  uint64_t propose(wal::WalRecord rec) {
    if (role_ != Role::Leader) return 0;
    const uint64_t idx = lastLogIndex() + 1;
    rec.seq = idx;
    LogEntry entry;
    entry.term = currentTerm_;
    entry.index = idx;
    entry.record = rec;
    entry.seal();
    log_.push_back(entry);
    matchIndex_[nodeId_] = idx;
    advanceCommitIndex();
    return idx;
  }

  AppendEntriesRequest buildAppendEntries(uint32_t followerId,
                                          size_t maxEntries = 1024) const {
    AppendEntriesRequest req;
    req.term = currentTerm_;
    req.leaderId = nodeId_;
    req.leaderCommit = commitIndex_;

    auto it = nextIndex_.find(followerId);
    const uint64_t nextIdx =
        (it != nextIndex_.end()) ? it->second : (snapshotLastIndex_ + 1);
    const uint64_t prevIdx = (nextIdx > 0) ? (nextIdx - 1) : 0;
    req.prevLogIndex = prevIdx;
    req.prevLogTerm = termAt(prevIdx);

    if (nextIdx > snapshotLastIndex_) {
      const size_t start = static_cast<size_t>(nextIdx - snapshotLastIndex_ - 1);
      const size_t end = std::min(log_.size(), start + maxEntries);
      if (start < end) {
        req.entries.assign(log_.begin() + static_cast<std::ptrdiff_t>(start),
                           log_.begin() + static_cast<std::ptrdiff_t>(end));
      }
    }
    return req;
  }

  bool needsSnapshot(uint32_t followerId) const {
    auto it = nextIndex_.find(followerId);
    if (it == nextIndex_.end()) return snapshotLastIndex_ > 0;
    return it->second <= snapshotLastIndex_;
  }

  AppendEntriesResponse handleAppendEntries(const AppendEntriesRequest& req) {
    AppendEntriesResponse resp;
    resp.followerId = nodeId_;

    if (req.term < currentTerm_) {
      resp.term = currentTerm_;
      resp.success = false;
      resp.matchIndex = lastLogIndex();
      return resp;
    }

    if (req.term > currentTerm_ || role_ != Role::Follower) {
      stepDown(req.term);
    }
    resp.term = currentTerm_;

    if (req.prevLogIndex > lastLogIndex()) {
      resp.success = false;
      resp.matchIndex = lastLogIndex();
      return resp;
    }
    if (req.prevLogIndex >= snapshotLastIndex_ &&
        termAt(req.prevLogIndex) != req.prevLogTerm) {
      resp.success = false;
      resp.matchIndex =
          (req.prevLogIndex > 0) ? (req.prevLogIndex - 1) : snapshotLastIndex_;
      return resp;
    }

    for (const auto& entry : req.entries) {
      if (!entry.isValid()) {
        resp.success = false;
        resp.matchIndex = lastLogIndex();
        return resp;
      }
      if (entry.index <= snapshotLastIndex_) continue;
      const size_t pos =
          static_cast<size_t>(entry.index - snapshotLastIndex_ - 1);
      if (pos < log_.size()) {
        if (log_[pos].term != entry.term) {
          log_.resize(pos);
          log_.push_back(entry);
        }
      } else if (pos == log_.size()) {
        log_.push_back(entry);
      } else {
        resp.success = false;
        resp.matchIndex = lastLogIndex();
        return resp;
      }
    }

    if (req.leaderCommit > commitIndex_) {
      commitIndex_ = std::min(req.leaderCommit, lastLogIndex());
      applyCommitted();
    }

    resp.success = true;
    resp.matchIndex = lastLogIndex();
    return resp;
  }

  void handleAppendResponse(const AppendEntriesResponse& resp) {
    if (role_ != Role::Leader) return;
    if (resp.term > currentTerm_) {
      stepDown(resp.term);
      return;
    }
    if (resp.success) {
      matchIndex_[resp.followerId] =
          std::max(matchIndex_[resp.followerId], resp.matchIndex);
      nextIndex_[resp.followerId] = matchIndex_[resp.followerId] + 1;
      advanceCommitIndex();
    } else {
      uint64_t& nextIdx = nextIndex_[resp.followerId];
      if (nextIdx > 1) {
        nextIdx = std::min(nextIdx - 1, resp.matchIndex + 1);
      } else {
        nextIdx = 1;
      }
    }
  }

  bool saveSnapshot(const std::string& path) const {
    return wal::SnapshotIO::saveSnapshot(path, book_, lastApplied_);
  }

  bool installSnapshot(uint64_t term, uint64_t lastIncludedIndex,
                       uint64_t lastIncludedTerm, const std::string& path) {
    if (term < currentTerm_) return false;
    if (term > currentTerm_) stepDown(term);
    if (lastIncludedIndex <= snapshotLastIndex_) return true;

    uint64_t loadedSeq = 0;
    if (!wal::SnapshotIO::loadSnapshot(path, book_, loadedSeq)) return false;

    if (lastIncludedIndex < lastLogIndex() &&
        termAt(lastIncludedIndex) == lastIncludedTerm) {
      const size_t drop =
          static_cast<size_t>(lastIncludedIndex - snapshotLastIndex_);
      if (drop <= log_.size()) {
        log_.erase(log_.begin(), log_.begin() + static_cast<std::ptrdiff_t>(drop));
      } else {
        log_.clear();
      }
    } else {
      log_.clear();
    }

    snapshotLastIndex_ = lastIncludedIndex;
    snapshotLastTerm_ = lastIncludedTerm;
    if (commitIndex_ < lastIncludedIndex) commitIndex_ = lastIncludedIndex;
    if (lastApplied_ < lastIncludedIndex) lastApplied_ = lastIncludedIndex;
    return true;
  }

  void notifyFollowerSnapshotInstalled(uint32_t followerId,
                                       uint64_t lastIncludedIndex) {
    if (role_ != Role::Leader) return;
    matchIndex_[followerId] =
        std::max(matchIndex_[followerId], lastIncludedIndex);
    nextIndex_[followerId] = matchIndex_[followerId] + 1;
  }

 private:
  void stepDown(uint64_t newTerm) {
    currentTerm_ = newTerm;
    role_ = Role::Follower;
    votedFor_ = -1;
    votesGranted_ = 0;
  }

  void becomeLeader() {
    role_ = Role::Leader;
    const uint64_t lastIdx = lastLogIndex();
    matchIndex_.clear();
    nextIndex_.clear();
    matchIndex_[nodeId_] = lastIdx;
    for (uint32_t p : peers_) {
      nextIndex_[p] = lastIdx + 1;
      matchIndex_[p] = 0;
    }
  }

  void advanceCommitIndex() {
    const uint64_t lastIdx = lastLogIndex();
    for (uint64_t n = lastIdx; n > commitIndex_; --n) {
      if (termAt(n) != currentTerm_) continue;
      size_t count = 1;
      for (uint32_t p : peers_) {
        auto it = matchIndex_.find(p);
        if (it != matchIndex_.end() && it->second >= n) ++count;
      }
      if (count >= quorumSize()) {
        commitIndex_ = n;
        applyCommitted();
        break;
      }
    }
  }

  void applyCommitted() {
    auto sink = [&](OrderId maker, OrderId taker, int32_t, Price p, Quantity q) {
      ++tradeCount_;
      tradeChecksum_ +=
          (maker ^ (taker * 0x9E3779B97F4A7C15ULL) ^
           (static_cast<uint64_t>(q) << 32) ^ static_cast<uint64_t>(p));
    };

    while (lastApplied_ < commitIndex_) {
      const uint64_t next = lastApplied_ + 1;
      if (next <= snapshotLastIndex_) {
        lastApplied_ = snapshotLastIndex_;
        continue;
      }
      const size_t pos = static_cast<size_t>(next - snapshotLastIndex_ - 1);
      if (pos >= log_.size()) break;
      const wal::WalRecord& rec = log_[pos].record;

      switch (rec.op) {
        case wal::WalRecord::Add: {
          Order o(rec.orderId, 0, rec.symbolId,
                  static_cast<OrderSide>(rec.side),
                  static_cast<OrderType>(rec.orderType), rec.price,
                  rec.quantity, rec.accountId,
                  static_cast<TimeInForce>(rec.tif),
                  static_cast<StpMode>(rec.stp));
          matcher_.matchEx(book_, o, sink);
          break;
        }
        case wal::WalRecord::Cancel:
          book_.cancelOrder(rec.orderId);
          break;
        case wal::WalRecord::Reduce:
          book_.reduceOrder(rec.orderId, rec.quantity);
          break;
        case wal::WalRecord::Modify:
          matcher_.modifyOrder(book_, rec.orderId, rec.price, rec.quantity,
                               rec.symbolId, sink);
          break;
      }
      lastApplied_ = next;
    }
  }

  uint32_t nodeId_ = 0;
  std::vector<uint32_t> peers_;
  Role role_ = Role::Follower;
  uint64_t currentTerm_ = 0;
  int64_t votedFor_ = -1;
  size_t votesGranted_ = 0;

  uint64_t snapshotLastIndex_ = 0;
  uint64_t snapshotLastTerm_ = 0;
  uint64_t commitIndex_ = 0;
  uint64_t lastApplied_ = 0;

  std::vector<LogEntry> log_;
  std::unordered_map<uint32_t, uint64_t> nextIndex_;
  std::unordered_map<uint32_t, uint64_t> matchIndex_;

  OrderBook book_;
  StandardMatchingStrategy matcher_;
  uint64_t tradeCount_ = 0;
  uint64_t tradeChecksum_ = 0;
};

}
