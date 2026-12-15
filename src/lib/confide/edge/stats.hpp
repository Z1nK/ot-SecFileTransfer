#pragma once
// Counters and live streams for GET /status (edge_arch.md §10.1).
// Thread-safe.

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace confide::edge {

struct Counters {
  std::uint64_t requests = 0;   // relayed requests
  std::uint64_t bytes = 0;      // request body bytes relayed
  std::uint64_t errors = 0;     // requests that ended in an error answer
  std::uint64_t denied = 0;     // refused: policy, loop, bad request
};

// One relayed request body in flight.
struct StreamInfo {
  std::uint64_t id = 0;
  std::string from;
  std::string dest;
  std::string next;
  std::uint64_t queued_bytes = 0;  // in the edge's buffer
  std::uint64_t cap_bytes = 0;     // its current cap (§6.4)
  std::uint64_t relayed_bytes = 0;
  double drain_rate = 0;           // bytes/s, moving average
};

class EdgeStats {
public:
  // A stream's slot: updated by its relay, gone when destroyed.
  class Slot {
  public:
    ~Slot();
    Slot(const Slot&) = delete;
    Slot& operator=(const Slot&) = delete;
    Slot(Slot&&) = delete;
    Slot& operator=(Slot&&) = delete;
    void update(std::uint64_t queued, std::uint64_t cap, std::uint64_t relayed, double rate);

  private:
    friend class EdgeStats;
    Slot(EdgeStats& stats, std::uint64_t id) : stats_(stats), id_(id) {}
    EdgeStats& stats_;
    std::uint64_t id_;
  };

  std::unique_ptr<Slot> open_stream(std::string from, std::string dest, std::string next);

  // Adds to the counters of neighbour `from`, destination `dest` and
  // (when not empty) next hop `next`.
  void count(const std::string& from, const std::string& dest, const std::string& next,
             const Counters& delta);

  // A connection or handshake was refused before a neighbour was known.
  void count_refused_connection();

  struct Snapshot {
    std::map<std::string, Counters> by_neighbor;      // as upstream
    std::map<std::string, Counters> by_destination;
    std::map<std::string, Counters> by_next_hop;
    std::vector<StreamInfo> streams;
    std::uint64_t refused_connections = 0;
  };
  Snapshot snapshot() const;

private:
  mutable std::mutex mu_;
  std::uint64_t next_id_ = 1;
  std::map<std::uint64_t, StreamInfo> streams_;
  std::map<std::string, Counters> by_neighbor_;
  std::map<std::string, Counters> by_destination_;
  std::map<std::string, Counters> by_next_hop_;
  std::uint64_t refused_ = 0;
};

}  // namespace confide::edge
