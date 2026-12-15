#pragma once
// Routing and policy of one edge (edge_arch.md §4.2, §5.4): which
// neighbour a destination goes to next, whether a neighbour may push to a
// destination, and the X-Confide-Via loop / hop-limit checks. Stateless per
// request except for which next hops are marked down. Thread-safe.

#include "edge/config.hpp"

#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace confide::edge {

class Router {
public:
  using Clock = std::function<std::chrono::steady_clock::time_point()>;

  explicit Router(const EdgeConfig& cfg, Clock clock = std::chrono::steady_clock::now);

  // `forbidden` if `from` may not push to `destination` through this edge.
  Result<void> check_policy(std::string_view from, std::string_view destination) const;

  // `unknown_destination` if the X-Confide-Via list already holds this edge
  // (a loop) or would grow beyond max_hops with this edge appended.
  Result<void> check_via(std::string_view via) const;

  // The next hops for `destination`, in order, without those marked down.
  // `unknown_destination` without a route (and no "*" route); `unavailable`
  // if every next hop is down.
  Result<std::vector<const NeighborCfg*>> next_hops(std::string_view destination) const;

  // A connect or TLS failure: skip `neighbor` for hop_down_s.
  void mark_down(const std::string& neighbor);
  // It answered: no longer down.
  void mark_up(const std::string& neighbor);
  bool is_down(const std::string& neighbor) const;

  // `via` with this edge's name appended, as sent downstream.
  std::string append_via(std::string_view via) const;

  // "a, b" -> {"a", "b"}; empty entries dropped.
  static std::vector<std::string> split_via(std::string_view via);

private:
  const EdgeConfig& cfg_;
  Clock clock_;
  mutable std::mutex mu_;
  std::map<std::string, std::chrono::steady_clock::time_point, std::less<>> down_until_;
};

}  // namespace confide::edge
