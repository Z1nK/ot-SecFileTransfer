#pragma once
// The edge's memory buffer (edge_arch.md §6.2, §6.4): one region of
// max_bytes, allocated and mlock()ed at startup, cut into chunks.
//
// Each relayed stream holds a Lease. admit() reserves min_stream_chunks for
// it, or refuses with `throttled` (429) when max_streams is reached or the
// reservation does not fit: running streams are never affected. A lease
// always gets its reserved chunks at once, so every stream makes progress
// and the pool cannot deadlock. Beyond that, chunks come from the shared
// rest; when it is empty, takers wait in one FIFO queue across all leases,
// and a freed chunk goes to the one that has waited longest. Chunks are
// zeroed when they come back. Thread-safe; completions are posted to the
// handler's executor.

#include "common/error.hpp"

#include <boost/asio/any_completion_handler.hpp>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/associated_executor.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/system/error_code.hpp>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace confide::edge {

using common::Result;

struct Chunk {
  std::byte* data = nullptr;
  std::size_t size = 0;      // capacity: the pool's chunk_bytes
  std::uint32_t index = 0;
  std::span<std::byte> span() const { return {data, size}; }
};

struct PoolOptions {
  std::uint64_t max_bytes = 0;
  std::uint64_t chunk_bytes = 1 << 20;
  std::uint32_t min_stream_chunks = 2;
  std::uint32_t max_streams = 64;
  bool lock = true;            // mlock() the region (E-1: never swapped)
  bool allow_unlocked = false;  // carry on if mlock() fails
};

struct PoolStats {
  std::uint64_t chunk_bytes = 0;
  std::uint32_t total_chunks = 0;
  std::uint32_t free_chunks = 0;
  std::uint32_t streams = 0;
  std::uint32_t waiting = 0;  // takers queued for a chunk
  bool locked = false;
};

class Lease;

class ChunkPool : public std::enable_shared_from_this<ChunkPool> {
public:
  // `validation` if max_bytes holds fewer than one stream's chunks, `io` if
  // the memory can't be mapped, or locked and allow_unlocked is false (the
  // detail names RLIMIT_MEMLOCK / LimitMEMLOCK).
  static Result<std::shared_ptr<ChunkPool>> create(PoolOptions options);
  ~ChunkPool();
  ChunkPool(const ChunkPool&) = delete;
  ChunkPool& operator=(const ChunkPool&) = delete;
  ChunkPool(ChunkPool&&) = delete;
  ChunkPool& operator=(ChunkPool&&) = delete;

  // A lease for one new stream; `throttled` if none can be admitted now.
  Result<std::unique_ptr<Lease>> admit();

  PoolStats stats() const;
  std::uint64_t chunk_bytes() const { return options_.chunk_bytes; }

private:
  friend class Lease;
  using Handler = boost::asio::any_completion_handler<void(boost::system::error_code, Chunk)>;
  struct Waiter {
    Lease* lease;
    boost::asio::any_io_executor ex;
    Handler handler;
  };
  struct Ready {
    boost::asio::any_io_executor ex;
    Handler handler;
    boost::system::error_code ec;
    Chunk chunk;
  };

  explicit ChunkPool(PoolOptions options);

  // Called with mu_ held.
  std::uint64_t shared_free() const;
  Chunk pop_chunk(Lease& lease);
  void serve_waiters(std::vector<Ready>& ready);
  static void complete(std::vector<Ready>& ready);

  void take(Lease& lease, boost::asio::any_io_executor ex, Handler handler);
  void give_back(Lease& lease, Chunk chunk);
  void cancel(Lease& lease);
  void release(Lease& lease);

  PoolOptions options_;
  std::byte* base_ = nullptr;
  std::size_t mapped_ = 0;
  bool locked_ = false;
  std::uint32_t total_ = 0;

  mutable std::mutex mu_;
  std::vector<std::uint32_t> free_;
  std::uint64_t reserved_outstanding_ = 0;  // reserved chunks leases have not taken yet
  std::uint32_t streams_ = 0;
  std::deque<Waiter> waiters_;
};

// One stream's share of the pool; from one strand at a time. Returns every
// chunk it still holds, and its reservation, when destroyed.
class Lease {
public:
  ~Lease();
  Lease(const Lease&) = delete;
  Lease& operator=(const Lease&) = delete;
  Lease(Lease&&) = delete;
  Lease& operator=(Lease&&) = delete;

  // Completes with a chunk; `operation_aborted` after cancel(). At most one
  // take pending per lease.
  template <class Token>
  auto async_take(Token&& token) {
    return boost::asio::async_initiate<Token, void(boost::system::error_code, Chunk)>(
        [this](auto handler) {
          // The taker's executor (its strand), where the handler must run.
          boost::asio::any_io_executor ex = boost::asio::get_associated_executor(handler);
          pool_->take(*this, std::move(ex), ChunkPool::Handler(std::move(handler)));
        },
        token);
  }

  // Zeroes the chunk and returns it to the pool.
  void give_back(Chunk chunk) { pool_->give_back(*this, chunk); }

  // Ends a pending async_take with operation_aborted.
  void cancel() { pool_->cancel(*this); }

  std::uint32_t held() const;

private:
  friend class ChunkPool;
  explicit Lease(std::shared_ptr<ChunkPool> pool) : pool_(std::move(pool)) {}

  std::shared_ptr<ChunkPool> pool_;
  std::vector<std::uint32_t> held_;  // guarded by the pool's mu_
};

}  // namespace confide::edge
