#include "edge/audit.hpp"

#include "common/time.hpp"

#include <boost/json.hpp>

#include <iostream>

namespace confide::edge {

namespace json = boost::json;

namespace {

constexpr auto kWindow = std::chrono::minutes{1};

std::string iso(std::chrono::system_clock::time_point t) {
  return common::format_iso8601(std::chrono::time_point_cast<common::Timestamp::duration>(t));
}

void put(json::object& o, std::string_view key, const std::string& value) {
  if (!value.empty()) {
    o[key] = value;
  }
}

}  // namespace

std::mutex& StdoutSink::mutex() {
  static std::mutex mu;
  return mu;
}

void StdoutSink::write(logging::LogLevel /*level*/, std::string_view line) {
  const std::scoped_lock lock(mutex());
  std::cout << line << '\n' << std::flush;
}

AuditLog::AuditLog(std::unique_ptr<logging::ILogSink> sink, bool log_paths, Clock clock)
    : sink_(std::move(sink)), log_paths_(log_paths), clock_(std::move(clock)) {}

void AuditLog::write(const std::string& line) {
  sink_->write(logging::LogLevel::info, line);
}

void AuditLog::relayed(const RelayRecord& r) {
  json::object o;
  o["ts"] = iso(clock_());
  o["event"] = "relayed";
  put(o, "tx", r.tx);
  put(o, "from", r.from);
  put(o, "dest", r.dest);
  put(o, "next", r.next);
  json::array via;
  for (const auto& v : r.via) {
    via.emplace_back(v);
  }
  o["via"] = std::move(via);
  o["requests"] = r.requests;
  o["files"] = r.files;
  o["bytes"] = r.bytes;
  if (log_paths_ && !r.paths.empty()) {
    json::array paths;
    for (const auto& p : r.paths) {
      paths.emplace_back(p);
    }
    o["paths"] = std::move(paths);
  }
  o["ms"] = r.ms;
  o["result"] = r.result;
  write(json::serialize(o));
}

void AuditLog::denied(const DenyRecord& d) {
  const auto now = clock_();
  std::string pending_summary;
  {
    const std::scoped_lock lock(mu_);
    auto [it, fresh] = windows_.try_emplace(d.source, Window{.start = now, .suppressed = 0, .last_reason = {}});
    if (!fresh && now - it->second.start < kWindow) {
      ++it->second.suppressed;
      it->second.last_reason = d.reason;
      return;
    }
    if (!fresh && it->second.suppressed > 0) {
      pending_summary = summary(d.source, it->second);
    }
    it->second = Window{.start = now, .suppressed = 0, .last_reason = {}};
  }
  if (!pending_summary.empty()) {
    write(pending_summary);
  }
  json::object o;
  o["ts"] = iso(now);
  o["event"] = "denied";
  put(o, "from_ip", d.from_ip);
  put(o, "from", d.from);
  put(o, "cert", d.cert);
  put(o, "dest", d.dest);
  o["reason"] = d.reason;
  write(json::serialize(o));
}

std::string AuditLog::summary(const std::string& source, const Window& w) const {
  json::object o;
  o["ts"] = iso(clock_());
  o["event"] = "denied_summary";
  o["source"] = source;
  o["count"] = w.suppressed;
  o["since"] = iso(w.start);
  o["last_reason"] = w.last_reason;
  return json::serialize(o);
}

void AuditLog::flush() {
  const auto now = clock_();
  std::vector<std::string> lines;
  {
    const std::scoped_lock lock(mu_);
    for (auto it = windows_.begin(); it != windows_.end();) {
      if (now - it->second.start >= kWindow) {
        if (it->second.suppressed > 0) {
          lines.push_back(summary(it->first, it->second));
        }
        it = windows_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (const auto& l : lines) {
    write(l);
  }
}

}  // namespace confide::edge
