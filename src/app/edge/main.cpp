// confide-edge: relay of the server-to-server API between network zones
// (edge_arch.md). Stateless: reads its config and certificates, writes only
// to stdout (journald), keeps transfer data in one mlock()ed pool.

#include <edge/audit.hpp>
#include <edge/config.hpp>
#include <edge/management.hpp>
#include <edge/pool.hpp>
#include <edge/relay.hpp>
#include <edge/router.hpp>
#include <edge/stats.hpp>

#include <common/error.hpp>
#include <logging/tech_log.hpp>
#include <version_constants.hpp>

#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>

#include <sys/prctl.h>
#include <sys/resource.h>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <format>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace {

namespace asio = boost::asio;

using namespace confide;
using common::Error;
using common::Result;

constexpr std::string_view kTag = "main";

void usage(std::ostream& out, std::string_view prog) {
  out << "confide-edge " << version::kProjectVersionString << "\n"
      << "usage: " << prog << " <edge.toml>\n"
      << "       " << prog << " -h|--help\n"
      << "       " << prog << " -v|--version\n";
}

std::string describe(const Error& err) {
  return std::format("[{}] {}", common::to_string(err.code), err.detail);
}

// E-1: transfer data is in memory only. No core dump may carry it to disk,
// and no other process of the same user may read it (ptrace, /proc/pid/mem).
Result<void> harden_process() {
  const rlimit no_core{.rlim_cur = 0, .rlim_max = 0};
  if (setrlimit(RLIMIT_CORE, &no_core) != 0) {
    return std::unexpected(Error::make(
        common::ErrCode::internal, std::format("setrlimit(RLIMIT_CORE): {}", std::strerror(errno))));
  }
  if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) {
    return std::unexpected(Error::make(
        common::ErrCode::internal, std::format("prctl(PR_SET_DUMPABLE): {}", std::strerror(errno))));
  }
  return {};
}

std::string mib(std::uint64_t bytes) {
  return std::format("{} MiB", bytes >> 20);
}

// Builds the pool and both servers, then serves until SIGINT / SIGTERM.
Result<void> serve(const edge::EdgeConfig& cfg, logging::TechLog& tlog) {
  CFD_TRY(pool, edge::ChunkPool::create({.max_bytes = cfg.buffer.max_bytes,
                                         .chunk_bytes = cfg.buffer.chunk_bytes,
                                         .min_stream_chunks = cfg.buffer.min_stream_chunks,
                                         .max_streams = cfg.buffer.max_streams,
                                         .lock = true,
                                         .allow_unlocked = cfg.buffer.allow_unlocked}));
  if (!pool->stats().locked) {
    tlog.warn(kTag, "buffer pool is NOT locked in memory (allow_unlocked = true): transfer data "
                    "may be swapped to disk");
  }

  edge::Router router(cfg);
  edge::AuditLog audit(std::make_unique<edge::StdoutSink>(), cfg.log.log_paths);
  edge::EdgeStats stats;
  CFD_TRY(relay, edge::RelayServer::create(cfg, pool, router, audit, stats, tlog));
  CFD_TRY(management,
          edge::ManagementServer::create(cfg, pool, router, stats, audit, tlog,
                                         std::string{version::kProjectVersionString}));

  // Installed before start() so an early signal is not lost.
  asio::io_context signal_io;
  asio::signal_set signals(signal_io, SIGINT, SIGTERM);
  signals.async_wait([&](const std::error_code& ec, int signo) {
    if (!ec) {
      tlog.info(kTag, "signal {}, shutting down", signo);
      relay->stop();
      management->stop();
    }
  });

  CFD_TRYV(relay->start());
  if (auto started = management->start(); !started) {
    relay->stop();
    relay->wait();
    return started;
  }

  const auto ps = pool->stats();
  tlog.info(kTag, "{} relaying on {}:{} for {} neighbour(s), {} route(s); buffer {} in {} chunks{}",
            cfg.name, cfg.listener.bind, relay->port(), cfg.neighbors.size(), cfg.routes.size(),
            mib(std::uint64_t{ps.total_chunks} * ps.chunk_bytes), ps.total_chunks,
            ps.locked ? ", locked" : "");
  if (cfg.management.enabled) {
    tlog.info(kTag, "status page on http://{}:{}/status", cfg.management.bind,
              management->port());
  }

  signal_io.run();  // returns once the signal handler has run
  relay->wait();
  management->wait();
  audit.flush();
  tlog.info(kTag, "stopped");
  return {};
}

}  // namespace

int main(int argc, char** argv) {
  const std::span args(argv, static_cast<std::size_t>(argc));
  if (args.size() != 2) {
    usage(std::cerr, args[0]);
    return 2;
  }
  if (const std::string_view arg = args[1]; arg == "-h" || arg == "--help") {
    usage(std::cout, args[0]);
    return 0;
  } else if (arg == "-v" || arg == "--version") {
    std::cout << "confide-edge " << version::kProjectVersionString << '\n';
    return 0;
  }

  // Before anything is read: the key and later the pool must never reach a
  // core file.
  if (auto hardened = harden_process(); !hardened) {
    std::cerr << "startup failed: " << describe(hardened.error()) << '\n';
    return 1;
  }

  auto cfg = edge::load_config(args[1]);
  if (!cfg) {
    std::cerr << "config " << args[1] << ": " << describe(cfg.error()) << '\n';
    return 1;
  }

  // Everything goes to stdout as JSON lines: journald keeps it, nothing is
  // written to disk by the edge itself.
  logging::TechLog tlog(std::make_unique<edge::StdoutSink>());
  tlog.set_level(cfg->log.level);
  tlog.info(kTag, "confide-edge {} starting, config {}", version::kProjectVersionString, args[1]);
  for (const auto& w : cfg->warnings) {
    tlog.warn(kTag, "config: {}", w);
  }

  if (auto res = serve(*cfg, tlog); !res) {
    tlog.error(kTag, "startup failed: {}", describe(res.error()));
    std::cerr << "startup failed: " << describe(res.error()) << '\n';
    return 1;
  }
  return 0;
}
