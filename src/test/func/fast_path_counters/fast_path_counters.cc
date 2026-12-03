// SPDX-License-Identifier: MIT
//
// Per-thread frontend cache stats.
//
// Verifies the alloc/dealloc counter wiring in
// `src/snmalloc/mem/corealloc.h` by:
//
//   1. Allocating a batch of small objects on a single thread and
//      observing that `fast_path_allocs` rises by at least
//      `N - 1` (we allow one slow refill for the very first slab).
//
//   2. Freeing those allocations on the same thread and observing
//      `fast_path_deallocs` rise by the same amount.
//
//   3. Driving a cross-thread free from a worker thread and observing
//      `remote_deallocs` rise on the worker and
//      `cross_thread_messages_received` rise on the main thread once
//      it has drained the queue.
//
// The test reads counters via a local re-implementation of the
// `snmalloc_get_full_stats` aggregation loop (walks
// `AllocPool::iterate()`).  This
// keeps the test self-contained -- the C ABI symbol itself lives in
// `src/snmalloc/override/stats_export_impl.h`, which is only compiled into
// the libsnmalloc shims, not the per-test executables.

// This test exercises only the BASIC (FrontendStats) counters and so is
// gated on SNMALLOC_STATS_BASIC.  Both `SNMALLOC_STATS=ON` (legacy alias)
// and `SNMALLOC_STATS_FULL=ON` implicitly enable BASIC and therefore reach
// the assertions below.
#ifdef SNMALLOC_STATS_BASIC
#  include <atomic>
#  include <iostream>
#  include <snmalloc/snmalloc.h>
#  include <thread>
#  include <vector>
#endif

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef SNMALLOC_STATS_BASIC

int main(int /*argc*/, char** /*argv*/)
{
  // No-op when SNMALLOC_STATS_BASIC is off.  The build matrix wants
  // the test binary to link cleanly even without the feature flag so
  // CI doesn't grow a conditional test target.
  fprintf(stderr, "fast_path_counters: SNMALLOC_STATS_BASIC=OFF, skipping\n");
  return 0;
}

#else

namespace
{
  // Local equivalent of the `snmalloc_get_full_stats` aggregation in
  // `src/snmalloc/override/stats_export_impl.h`.  Defined here so the
  // test does not need to link the libsnmalloc-shim TU.
  snmalloc::FrontendStats snapshot()
  {
    using namespace snmalloc;
    FrontendStats agg{};
    using AllocT = Allocator<Alloc::Config>;
    for (AllocT* a = AllocPool<Alloc::Config>::iterate(); a != nullptr;
         a = AllocPool<Alloc::Config>::iterate(a))
    {
      agg.accumulate(a->alloc_stats.frontend);
    }
    return agg;
  }

  void check_ge(uint64_t actual, uint64_t expected, const char* name)
  {
    if (actual < expected)
    {
      std::cerr << "fast_path_counters: " << name << " expected >= " << expected
                << ", got " << actual << "\n";
      std::exit(1);
    }
    std::cout << "fast_path_counters: " << name << " = " << actual
              << " (>= " << expected << ")\n";
  }
} // namespace

int main(int /*argc*/, char** /*argv*/)
{
  using namespace snmalloc;

  // --------------------------------------------------------------------
  // Part 1: single-thread fast-path alloc/dealloc.
  // --------------------------------------------------------------------
  //
  // Allocate `N` small objects of one sizeclass on the main thread.
  // The first allocation forces a slow refill (slab open) which
  // bumps `slow_path_allocs` by 1; every subsequent allocation hits
  // the fast free list.  We require `fast_path_allocs` to rise by
  // at least `N - 1`.

  constexpr size_t N = 1000;
  constexpr size_t kObjSize = 32; // small sizeclass

  auto before = snapshot();

  std::vector<void*> ptrs;
  ptrs.reserve(N);
  for (size_t i = 0; i < N; ++i)
  {
    void* p = snmalloc::alloc(kObjSize);
    if (p == nullptr)
    {
      std::cerr << "alloc failed at i=" << i << "\n";
      return 1;
    }
    ptrs.push_back(p);
  }

  auto after_alloc = snapshot();
  // Decode via accessors; the underlying field is a single packed
  // 64-bit word.
  uint64_t alloc_delta =
    after_alloc.fast_path_allocs() - before.fast_path_allocs();
  // Every slow refill consumes one "missed fast-path" slot (the
  // pointer returned by the refill itself does not pass through the
  // fast-path counter), so for N allocs of one sizeclass we expect
  // `fast_path_allocs >= N - K` where K is the number of refills.
  // In practice for `N=1000, sizeclass=32` we observe K ~= 2 (the
  // first slab fills, then one further refill once it drains).
  // We require `>= N - 10` here as a comfortable lower bound that
  // still detects "fast-path counter never bumped" regressions.
  check_ge(alloc_delta, N - 10, "fast_path_allocs delta (1k allocs)");

  // Free everything; same sizeclass -> all hits the local-owner
  // branch in `dealloc`.  We expect a 1:1 rise in `fast_path_deallocs`.
  for (void* p : ptrs)
    snmalloc::dealloc(p);
  ptrs.clear();

  auto after_dealloc = snapshot();
  uint64_t dealloc_delta =
    after_dealloc.fast_path_deallocs - after_alloc.fast_path_deallocs;
  check_ge(dealloc_delta, N, "fast_path_deallocs delta (1k frees)");

  // Large objects are not in the alloc counts, so not in the dealloc
  // counts either.
  {
    auto before_large = snapshot();
    snmalloc::dealloc(snmalloc::alloc(1 << 20));
    auto after_large = snapshot();
    if (
      after_large.fast_path_deallocs != before_large.fast_path_deallocs ||
      after_large.total_allocs != before_large.total_allocs)
    {
      std::cerr << "large alloc/free moved the small-object counters\n";
      return 1;
    }
  }

  // --------------------------------------------------------------------
  // Part 2: cross-thread free.
  // --------------------------------------------------------------------
  //
  // Worker thread frees a pointer that the main thread allocated.
  // Because the pointer's slab is owned by the main thread, the
  // worker's `dealloc` goes through the remote branch and bumps
  // `remote_deallocs` on the worker.  The remote post sends a
  // message into the main thread's queue; the main thread observes
  // it on the next call into `handle_message_queue_slow`, which
  // bumps `cross_thread_messages_received` and `message_queue_drains`.

  auto before_remote = snapshot();

  // Pre-allocate many cross-pointers on the main thread so the
  // worker can free them all and overflow its remote_dealloc_cache
  // -- this forces an in-thread `post()` (via `dealloc_remote_slow`)
  // rather than relying on the teardown flush.  Each object is a
  // large enough size that 128 frees roughly fill REMOTE_CACHE
  // (typically 16-128 KiB), guaranteeing the cache exhausts and
  // posts mid-thread.
  constexpr int K = 128;
  constexpr size_t kCrossObjSize = 512;
  std::vector<void*> cross_ptrs;
  cross_ptrs.reserve(K);
  for (int i = 0; i < K; ++i)
  {
    void* q = snmalloc::alloc(kCrossObjSize);
    if (q == nullptr)
    {
      std::cerr << "cross_ptrs alloc failed at i=" << i << "\n";
      return 1;
    }
    cross_ptrs.push_back(q);
  }

  std::atomic<bool> start{false};

  std::thread worker([&] {
    while (!start.load(std::memory_order_acquire))
      std::this_thread::yield();
    // Free all cross-pointers; each one is from main, so the
    // worker's `dealloc` takes the remote branch.  K * 512 bytes
    // is large enough (64 KiB) to overflow the worker's
    // remote-dealloc-cache and force at least one in-thread
    // `post()` via `dealloc_remote_slow` -- which delivers the
    // messages into main's queue immediately, not just at thread
    // teardown.
    for (int i = 0; i < K; ++i)
      snmalloc::dealloc(cross_ptrs[static_cast<size_t>(i)]);
  });
  start.store(true, std::memory_order_release);
  worker.join();

  // Worker has exited; its allocator is back in the pool, which the
  // snapshot still walks.  `remote_deallocs` should have risen by at
  // least K (one per cross-thread free).
  auto after_remote_free = snapshot();
  uint64_t remote_delta =
    after_remote_free.remote_deallocs - before_remote.remote_deallocs;
  check_ge(
    remote_delta,
    static_cast<uint64_t>(K),
    "remote_deallocs delta after worker exit");

  // Drive the slow path on main: each fresh sizeclass starts with
  // an empty fast free list and routes through
  // `handle_message_queue`, which is where the
  // `cross_thread_messages_received` counter lives.  Run many
  // iterations across many sizeclasses to maximise the chance of
  // taking the slow path (and to be robust against the exact set
  // of sizeclasses already populated by Part 1).
  for (int rep = 0; rep < 256; ++rep)
  {
    size_t sz = static_cast<size_t>(16 + (rep * 17) % 256);
    void* p = snmalloc::alloc(sz);
    if (p != nullptr)
      snmalloc::dealloc(p);
  }

  auto after_drain = snapshot();
  uint64_t msg_delta = after_drain.cross_thread_messages_received -
    before_remote.cross_thread_messages_received;
  uint64_t drain_delta =
    after_drain.message_queue_drains - before_remote.message_queue_drains;

  check_ge(msg_delta, 1, "cross_thread_messages_received delta");
  check_ge(drain_delta, 1, "message_queue_drains delta");

  // --------------------------------------------------------------------
  // Part 3: sanity assert on `slow_path_allocs`.
  // --------------------------------------------------------------------
  // Total slow-path allocs across the run should be at least one
  // (the first slab open).
  if (after_drain.slow_path_allocs < 1)
  {
    std::cerr << "expected slow_path_allocs >= 1, got "
              << after_drain.slow_path_allocs << "\n";
    return 1;
  }
  std::cout << "fast_path_counters: slow_path_allocs (end) = "
            << after_drain.slow_path_allocs << "\n";

  // --------------------------------------------------------------------
  // Part 4: frees that are not remote.
  // --------------------------------------------------------------------
  // `free(NULL)` is not a remote free.
  auto before_null = snapshot();
  for (int i = 0; i < 1000; ++i)
    snmalloc::dealloc(nullptr);
  auto after_null = snapshot();
  if (after_null.remote_deallocs != before_null.remote_deallocs)
  {
    std::cerr << "free(NULL) counted as remote: "
              << after_null.remote_deallocs - before_null.remote_deallocs
              << "\n";
    return 1;
  }

  // A thread whose first call is a free starts on the shared read-only
  // allocator; the free must be counted once, by its real allocator.
  void* first = snmalloc::alloc(kCrossObjSize);
  auto before_first = snapshot();
  std::thread first_free([first] {
    snmalloc::dealloc(nullptr);
    snmalloc::dealloc(first);
  });
  first_free.join();
  auto after_first = snapshot();
  if (after_first.remote_deallocs - before_first.remote_deallocs != 1)
  {
    std::cerr << "first-operation free counted "
              << after_first.remote_deallocs - before_first.remote_deallocs
              << " times\n";
    return 1;
  }

  // --------------------------------------------------------------------
  // Part 5: snapshot while new threads join the pool.
  // --------------------------------------------------------------------
  // Under TSan this reports a race if the pool walk is not synchronised
  // with `AllocPool::acquire`.
  {
    std::atomic<bool> stop{false};
    std::vector<std::thread> spawners;
    for (int i = 0; i < 4; ++i)
      spawners.emplace_back([&stop] {
        while (!stop.load(std::memory_order_relaxed))
        {
          std::thread t([] { snmalloc::dealloc(snmalloc::alloc(48)); });
          t.join();
        }
      });
    uint64_t last = 0;
    for (int k = 0; k < 2000; ++k)
    {
      uint64_t now = snapshot().total_allocs;
      if (now < last)
      {
        std::cerr << "total_allocs went backwards: " << last << " -> " << now
                  << "\n";
        return 1;
      }
      last = now;
    }
    stop.store(true, std::memory_order_relaxed);
    for (auto& t : spawners)
      t.join();
  }

  std::cout << "fast_path_counters: all checks passed\n";
  return 0;
}

#endif // SNMALLOC_STATS_BASIC
