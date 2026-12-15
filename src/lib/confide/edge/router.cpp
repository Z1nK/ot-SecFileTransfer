#include "edge/router.hpp"

#include <algorithm>
#include <format>

namespace confide::edge {

using common::ErrCode;
using common::Error;

namespace {

std::unexpected<Error> fail(ErrCode code, std::string detail) {
  return std::unexpected(Error::make(code, std::move(detail)));
}

std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
    s.remove_suffix(1);
  }
  return s;
}

}  // namespace

Router::Router(const EdgeConfig& cfg, Clock clock) : cfg_(cfg), clock_(std::move(clock)) {}

Result<void> Router::check_policy(std::string_view from, std::string_view destination) const {
  const auto* n = cfg_.find_neighbor(from);
  if (n == nullptr) {
    return fail(ErrCode::forbidden, std::format("'{}' is not a neighbour", from));
  }
  if (n->send_any || std::ranges::find(n->send_to, destination) != n->send_to.end()) {
    return {};
  }
  return fail(ErrCode::forbidden,
              std::format("{} may not send to {} through {}", from, destination, cfg_.name));
}

std::vector<std::string> Router::split_via(std::string_view via) {
  std::vector<std::string> out;
  while (!via.empty()) {
    const auto comma = via.find(',');
    const auto part = trim(via.substr(0, comma));
    if (!part.empty()) {
      out.emplace_back(part);
    }
    if (comma == std::string_view::npos) {
      break;
    }
    via.remove_prefix(comma + 1);
  }
  return out;
}

Result<void> Router::check_via(std::string_view via) const {
  const auto hops = split_via(via);
  // A loop and a too long path are config errors: not transient (§4.2).
  if (std::ranges::find(hops, cfg_.name) != hops.end() || hops.size() + 1 > cfg_.max_hops) {
    std::string path;
    for (const auto& h : hops) {
      path += path.empty() ? h : ", " + h;
    }
    return fail(ErrCode::unknown_destination,
                std::format("routing loop via {}, {} (max_hops {})", path, cfg_.name,
                            cfg_.max_hops));
  }
  return {};
}

std::string Router::append_via(std::string_view via) const {
  const auto t = trim(via);
  return t.empty() ? cfg_.name : std::format("{}, {}", t, cfg_.name);
}

Result<std::vector<const NeighborCfg*>> Router::next_hops(std::string_view destination) const {
  const RouteCfg* route = nullptr;
  for (const auto& r : cfg_.routes) {
    if (r.destination == destination) {
      route = &r;
      break;
    }
    if (r.destination == "*") {
      route = &r;  // unless an exact one follows
    }
  }
  if (route == nullptr) {
    return fail(ErrCode::unknown_destination,
                std::format("{} has no route to {}", cfg_.name, destination));
  }
  std::vector<const NeighborCfg*> out;
  for (const auto& name : route->next) {
    if (!is_down(name)) {
      out.push_back(cfg_.find_neighbor(name));  // checked by the config
    }
  }
  if (out.empty()) {
    return fail(ErrCode::unavailable,
                std::format("every next hop to {} is down", destination));
  }
  return out;
}

void Router::mark_down(const std::string& neighbor) {
  const std::scoped_lock lock(mu_);
  down_until_[neighbor] = clock_() + std::chrono::seconds{cfg_.hop_down_s};
}

void Router::mark_up(const std::string& neighbor) {
  const std::scoped_lock lock(mu_);
  down_until_.erase(neighbor);
}

bool Router::is_down(const std::string& neighbor) const {
  const std::scoped_lock lock(mu_);
  const auto it = down_until_.find(neighbor);
  return it != down_until_.end() && clock_() < it->second;
}

}  // namespace confide::edge
