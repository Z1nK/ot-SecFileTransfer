#include "edge/stats.hpp"

namespace confide::edge {

namespace {

void add(Counters& c, const Counters& d) {
  c.requests += d.requests;
  c.bytes += d.bytes;
  c.errors += d.errors;
  c.denied += d.denied;
}

}  // namespace

EdgeStats::Slot::~Slot() {
  const std::scoped_lock lock(stats_.mu_);
  stats_.streams_.erase(id_);
}

void EdgeStats::Slot::update(std::uint64_t queued, std::uint64_t cap, std::uint64_t relayed,
                             double rate) {
  const std::scoped_lock lock(stats_.mu_);
  auto& s = stats_.streams_[id_];
  s.queued_bytes = queued;
  s.cap_bytes = cap;
  s.relayed_bytes = relayed;
  s.drain_rate = rate;
}

std::unique_ptr<EdgeStats::Slot> EdgeStats::open_stream(std::string from, std::string dest,
                                                         std::string next) {
  const std::scoped_lock lock(mu_);
  const auto id = next_id_++;
  streams_[id] = StreamInfo{
      .id = id, .from = std::move(from), .dest = std::move(dest), .next = std::move(next)};
  return std::unique_ptr<Slot>(new Slot(*this, id));
}

void EdgeStats::count(const std::string& from, const std::string& dest, const std::string& next,
                      const Counters& delta) {
  const std::scoped_lock lock(mu_);
  if (!from.empty()) {
    add(by_neighbor_[from], delta);
  }
  if (!dest.empty()) {
    add(by_destination_[dest], delta);
  }
  if (!next.empty()) {
    add(by_next_hop_[next], delta);
  }
}

void EdgeStats::count_refused_connection() {
  const std::scoped_lock lock(mu_);
  ++refused_;
}

EdgeStats::Snapshot EdgeStats::snapshot() const {
  const std::scoped_lock lock(mu_);
  Snapshot s{.by_neighbor = by_neighbor_,
             .by_destination = by_destination_,
             .by_next_hop = by_next_hop_,
             .streams = {},
             .refused_connections = refused_};
  for (const auto& [id, info] : streams_) {
    s.streams.push_back(info);
  }
  return s;
}

}  // namespace confide::edge
