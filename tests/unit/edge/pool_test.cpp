#include "edge/pool.hpp"

#include <gtest/gtest.h>

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/io_context.hpp>

#include <algorithm>
#include <vector>

using confide::common::ErrCode;
using confide::edge::Chunk;
using confide::edge::ChunkPool;
using confide::edge::Lease;
using confide::edge::PoolOptions;

namespace asio = boost::asio;

namespace {

// 8 chunks of 4 KiB, 2 guaranteed per stream, up to 3 streams.
std::shared_ptr<ChunkPool> small_pool() {
  auto p = ChunkPool::create(PoolOptions{.max_bytes = 8 * 4096,
                                         .chunk_bytes = 4096,
                                         .min_stream_chunks = 2,
                                         .max_streams = 3,
                                         .lock = false});
  EXPECT_TRUE(p) << p.error().detail;
  return *p;
}

// Takes one chunk on `io`; `got` is set when it arrives.
void take(asio::io_context& io, Lease& lease, std::vector<Chunk>& got,
          boost::system::error_code* err = nullptr) {
  lease.async_take(asio::bind_executor(io, [&got, err](boost::system::error_code ec, Chunk c) {
    if (err != nullptr) {
      *err = ec;
    }
    if (!ec) {
      got.push_back(c);
    }
  }));
}

}  // namespace

TEST(ChunkPool, AdmissionReservesAndThrottles) {
  auto pool = small_pool();
  auto a = pool->admit();
  auto b = pool->admit();
  auto c = pool->admit();
  ASSERT_TRUE(a && b && c);
  auto d = pool->admit();
  ASSERT_FALSE(d);
  EXPECT_EQ(d.error().code, ErrCode::throttled);  // max_streams
  c->reset();
  EXPECT_TRUE(pool->admit());
}

TEST(ChunkPool, ReservedChunksArriveAtOnceEvenWhenTheRestIsTaken) {
  auto pool = small_pool();
  asio::io_context io;
  auto greedy = pool->admit().value();
  auto late = pool->admit().value();
  std::vector<Chunk> g;
  std::vector<Chunk> l;
  for (int i = 0; i < 8; ++i) {
    take(io, *greedy, g);
  }
  io.run();
  io.restart();
  // 2 own + 4 shared; the late stream's 2 stay reserved.
  EXPECT_EQ(g.size(), 6U);
  EXPECT_EQ(pool->stats().waiting, 2U);
  take(io, *late, l);
  take(io, *late, l);
  io.run();
  io.restart();
  EXPECT_EQ(l.size(), 2U);
  // A third stream doesn't fit any more: no reservation left.
  EXPECT_EQ(pool->admit().error().code, ErrCode::throttled);
}

TEST(ChunkPool, FreedChunkGoesToTheLongestWaiter) {
  auto pool = small_pool();
  asio::io_context io;
  auto a = pool->admit().value();
  auto b = pool->admit().value();
  std::vector<Chunk> ga;
  std::vector<Chunk> gb;
  // a: 2 own + 4 shared = all of it.
  for (int i = 0; i < 6; ++i) {
    take(io, *a, ga);
  }
  take(io, *b, gb);
  take(io, *b, gb);
  io.run();
  io.restart();
  ASSERT_EQ(ga.size(), 6U);
  ASSERT_EQ(gb.size(), 2U);
  take(io, *b, gb);  // b waits first
  take(io, *a, ga);  // then a
  io.run();
  io.restart();
  EXPECT_EQ(pool->stats().waiting, 2U);
  a->give_back(ga.back());  // a frees one: b gets it
  ga.pop_back();
  io.run();
  io.restart();
  EXPECT_EQ(gb.size(), 3U);
  EXPECT_EQ(ga.size(), 5U);
}

TEST(ChunkPool, ChunksAreZeroedAndReturnedWithTheLease) {
  auto pool = small_pool();
  asio::io_context io;
  std::vector<Chunk> got;
  {
    auto a = pool->admit().value();
    for (int i = 0; i < 4; ++i) {
      take(io, *a, got);
    }
    io.run();
    io.restart();
    ASSERT_EQ(got.size(), 4U);
    for (auto& c : got) {
      std::ranges::fill(c.span(), std::byte{0x5a});
    }
    a->give_back(got[0]);
    EXPECT_TRUE(std::ranges::all_of(got[0].span(), [](std::byte b) { return b == std::byte{0}; }));
    EXPECT_EQ(pool->stats().free_chunks, 5U);
  }  // the lease goes: every chunk comes back
  EXPECT_EQ(pool->stats().free_chunks, 8U);
  EXPECT_EQ(pool->stats().streams, 0U);
  for (auto& c : got) {
    EXPECT_TRUE(std::ranges::all_of(c.span(), [](std::byte b) { return b == std::byte{0}; }));
  }
}

TEST(ChunkPool, CancelEndsAWait) {
  auto pool = small_pool();
  asio::io_context io;
  auto a = pool->admit().value();
  auto b = pool->admit().value();
  std::vector<Chunk> ga;
  for (int i = 0; i < 6; ++i) {
    take(io, *a, ga);
  }
  io.run();
  io.restart();
  boost::system::error_code ec;
  std::vector<Chunk> more;
  take(io, *a, more, &ec);
  io.run();
  io.restart();
  EXPECT_TRUE(more.empty());
  a->cancel();
  io.run();
  EXPECT_EQ(ec, asio::error::operation_aborted);
  EXPECT_EQ(pool->stats().waiting, 0U);
}

TEST(ChunkPool, TooSmallIsRefused) {
  auto p = ChunkPool::create(
      PoolOptions{.max_bytes = 4096, .chunk_bytes = 4096, .min_stream_chunks = 2, .lock = false});
  ASSERT_FALSE(p);
  EXPECT_EQ(p.error().code, ErrCode::validation);
}
