#include "edge/pool.hpp"

#include <boost/asio/error.hpp>
#include <boost/asio/post.hpp>

#include <openssl/crypto.h>

#include <sys/mman.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <format>

namespace confide::edge {

namespace asio = boost::asio;
using common::ErrCode;
using common::Error;

ChunkPool::ChunkPool(PoolOptions options) : options_(options) {}

Result<std::shared_ptr<ChunkPool>> ChunkPool::create(PoolOptions options) {
  if (options.chunk_bytes == 0 || options.min_stream_chunks == 0 || options.max_streams == 0) {
    return std::unexpected(Error::make(ErrCode::validation, "pool: zero chunk size or counts"));
  }
  const auto chunks = options.max_bytes / options.chunk_bytes;
  if (chunks < options.min_stream_chunks || chunks > UINT32_MAX) {
    return std::unexpected(Error::make(
        ErrCode::validation,
        std::format("pool: max_bytes {} holds {} chunks of {} bytes; one stream needs {}",
                    options.max_bytes, chunks, options.chunk_bytes, options.min_stream_chunks)));
  }
  std::shared_ptr<ChunkPool> pool(new ChunkPool(options));
  pool->total_ = static_cast<std::uint32_t>(chunks);
  pool->mapped_ = static_cast<std::size_t>(chunks * options.chunk_bytes);
  void* mem = mmap(nullptr, pool->mapped_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
                   -1, 0);
  if (mem == MAP_FAILED) {
    return std::unexpected(Error::make(
        ErrCode::io, std::format("pool: cannot map {} bytes: {}", pool->mapped_,
                                 std::strerror(errno))));
  }
  pool->base_ = static_cast<std::byte*>(mem);
#ifdef MADV_DONTDUMP
  // Never in a core dump (E-1), even if dumps get turned on again.
  madvise(mem, pool->mapped_, MADV_DONTDUMP);
#endif
  if (options.lock) {
    if (mlock(mem, pool->mapped_) == 0) {
      pool->locked_ = true;
    } else if (!options.allow_unlocked) {
      const int err = errno;
      return std::unexpected(Error::make(
          ErrCode::io,
          std::format("pool: cannot lock {} bytes in RAM ({}); raise RLIMIT_MEMLOCK "
                      "(LimitMEMLOCK=infinity in the systemd unit) or set "
                      "buffer.allow_unlocked = true",
                      pool->mapped_, std::strerror(err))));
    }
  }
  pool->free_.reserve(pool->total_);
  for (std::uint32_t i = pool->total_; i > 0; --i) {
    pool->free_.push_back(i - 1);
  }
  return pool;
}

ChunkPool::~ChunkPool() {
  if (base_ != nullptr) {
    OPENSSL_cleanse(base_, mapped_);
    if (locked_) {
      munlock(base_, mapped_);
    }
    munmap(base_, mapped_);
  }
}

std::uint64_t ChunkPool::shared_free() const {
  return free_.size() > reserved_outstanding_ ? free_.size() - reserved_outstanding_ : 0;
}

Result<std::unique_ptr<Lease>> ChunkPool::admit() {
  const std::scoped_lock lock(mu_);
  if (streams_ >= options_.max_streams) {
    return std::unexpected(Error::make(
        ErrCode::throttled,
        std::format("edge busy: {} streams (buffer.max_streams)", streams_)));
  }
  if (shared_free() < options_.min_stream_chunks) {
    return std::unexpected(
        Error::make(ErrCode::throttled, "edge busy: memory buffer full, try again later"));
  }
  reserved_outstanding_ += options_.min_stream_chunks;
  ++streams_;
  return std::unique_ptr<Lease>(new Lease(shared_from_this()));
}

Chunk ChunkPool::pop_chunk(Lease& lease) {
  if (lease.held_.size() < options_.min_stream_chunks) {
    --reserved_outstanding_;  // one of its own
  }
  const auto index = free_.back();
  free_.pop_back();
  lease.held_.push_back(index);
  return Chunk{.data = base_ + std::size_t{index} * options_.chunk_bytes,
               .size = static_cast<std::size_t>(options_.chunk_bytes),
               .index = index};
}

void ChunkPool::serve_waiters(std::vector<Ready>& ready) {
  while (!waiters_.empty() && shared_free() > 0) {
    auto w = std::move(waiters_.front());
    waiters_.pop_front();
    ready.push_back(Ready{
        .ex = std::move(w.ex), .handler = std::move(w.handler), .ec = {}, .chunk = pop_chunk(*w.lease)});
  }
}

void ChunkPool::complete(std::vector<Ready>& ready) {
  for (auto& r : ready) {
    // On the handler's own executor (its strand), never inline here.
    asio::post(r.ex, [h = std::move(r.handler), ec = r.ec, c = r.chunk]() mutable {
      std::move(h)(ec, c);
    });
  }
}

void ChunkPool::take(Lease& lease, asio::any_io_executor ex, Handler handler) {
  std::vector<Ready> ready;
  {
    const std::scoped_lock lock(mu_);
    const bool own = lease.held_.size() < options_.min_stream_chunks;
    if (own || (shared_free() > 0 && waiters_.empty())) {
      ready.push_back(Ready{
          .ex = std::move(ex), .handler = std::move(handler), .ec = {}, .chunk = pop_chunk(lease)});
    } else {
      waiters_.push_back(Waiter{.lease = &lease, .ex = std::move(ex), .handler = std::move(handler)});
    }
  }
  complete(ready);
}

void ChunkPool::give_back(Lease& lease, Chunk chunk) {
  OPENSSL_cleanse(chunk.data, chunk.size);
  std::vector<Ready> ready;
  {
    const std::scoped_lock lock(mu_);
    const auto it = std::ranges::find(lease.held_, chunk.index);
    if (it == lease.held_.end()) {
      return;  // not this lease's: ignore rather than corrupt the free list
    }
    lease.held_.erase(it);
    free_.push_back(chunk.index);
    if (lease.held_.size() < options_.min_stream_chunks) {
      ++reserved_outstanding_;  // back into its reservation
    }
    serve_waiters(ready);
  }
  complete(ready);
}

void ChunkPool::cancel(Lease& lease) {
  std::vector<Ready> ready;
  {
    const std::scoped_lock lock(mu_);
    for (auto it = waiters_.begin(); it != waiters_.end();) {
      if (it->lease == &lease) {
        ready.push_back(Ready{.ex = std::move(it->ex),
                              .handler = std::move(it->handler),
                              .ec = asio::error::operation_aborted,
                              .chunk = {}});
        it = waiters_.erase(it);
      } else {
        ++it;
      }
    }
  }
  complete(ready);
}

void ChunkPool::release(Lease& lease) {
  std::vector<Ready> ready;
  {
    const std::scoped_lock lock(mu_);
    for (auto it = waiters_.begin(); it != waiters_.end();) {
      if (it->lease == &lease) {
        ready.push_back(Ready{.ex = std::move(it->ex),
                              .handler = std::move(it->handler),
                              .ec = asio::error::operation_aborted,
                              .chunk = {}});
        it = waiters_.erase(it);
      } else {
        ++it;
      }
    }
    for (const auto index : lease.held_) {
      OPENSSL_cleanse(base_ + std::size_t{index} * options_.chunk_bytes, options_.chunk_bytes);
      free_.push_back(index);
    }
    const auto held = lease.held_.size();
    lease.held_.clear();
    // Its untaken reservation goes, as does the lease.
    if (held < options_.min_stream_chunks) {
      reserved_outstanding_ -= options_.min_stream_chunks - held;
    }
    --streams_;
    serve_waiters(ready);
  }
  complete(ready);
}

PoolStats ChunkPool::stats() const {
  const std::scoped_lock lock(mu_);
  return PoolStats{.chunk_bytes = options_.chunk_bytes,
                   .total_chunks = total_,
                   .free_chunks = static_cast<std::uint32_t>(free_.size()),
                   .streams = streams_,
                   .waiting = static_cast<std::uint32_t>(waiters_.size()),
                   .locked = locked_};
}

Lease::~Lease() {
  pool_->release(*this);
}

std::uint32_t Lease::held() const {
  const std::scoped_lock lock(pool_->mu_);
  return static_cast<std::uint32_t>(held_.size());
}

}  // namespace confide::edge
