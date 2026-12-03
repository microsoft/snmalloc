#pragma once

// Telemetry counters owned by an `Allocator`, plus the hooks its hot paths
// call to update them.
//
// Two build flags gate what exists here:
//   SNMALLOC_STATS_BASIC  per-thread frontend counters.
//   SNMALLOC_STATS_FULL   adds the per-size-class histogram; implies BASIC.
// With both off, `AllocStats` is an empty struct with empty hooks.
//
// Snapshots may read a live allocator from another thread, so counters use
// relaxed atomics. They order no allocator state.

#include "../ds/sizeclasstable.h"
#include "../ds_core/defines.h"

#ifdef SNMALLOC_STATS_BASIC
#  include "snmalloc/stl/atomic.h"
#endif

#include <cstdint>

namespace snmalloc
{
#ifdef SNMALLOC_STATS_BASIC
  /**
   * Per-thread frontend counters, embedded in every `Allocator`.
   *
   * Given its own cache line so counter writes do not false-share with
   * neighbouring `Allocator` fields.
   */
  struct alignas(CACHELINE_SIZE) FrontendStats
  {
    FrontendStats() noexcept = default;

    FrontendStats(const FrontendStats& other) noexcept
    {
      copy_from(other);
    }

    FrontendStats& operator=(const FrontendStats& other) noexcept
    {
      copy_from(other);
      return *this;
    }

    /// Allocations credited at slab refill (fast + slow).
    stl::Atomic<uint64_t> total_allocs{0};
    /// Slab-refill calls (one per `on_small_refill`).
    stl::Atomic<uint64_t> slow_path_allocs{0};

    /// Fast-path alloc count, i.e. `total_allocs - slow_path_allocs`.
    [[nodiscard]] uint64_t fast_path_allocs() const noexcept
    {
      return total_allocs.load(stl::memory_order_relaxed) -
        slow_path_allocs.load(stl::memory_order_relaxed);
    }

    /**
     * Deallocations of objects this allocator owns.
     *
     * Credited in advance at slab refill (one per object handed to the fast
     * free list), not per dealloc.  It therefore over-counts by however many
     * of those objects another thread ends up freeing; those frees bump
     * `remote_deallocs` instead.
     */
    stl::Atomic<uint64_t> fast_path_deallocs{0};
    /// Deallocations of objects owned by another allocator, routed through the
    /// remote dealloc cache.
    stl::Atomic<uint64_t> remote_deallocs{0};
    /// Number of times this thread drained its incoming message queue.
    stl::Atomic<uint64_t> message_queue_drains{0};
    /// Cross-thread messages dequeued by this thread.
    stl::Atomic<uint64_t> cross_thread_messages_received{0};

    /// Add another block's counters into this one.
    void accumulate(const FrontendStats& other) noexcept
    {
      total_allocs.fetch_add(
        other.total_allocs.load(stl::memory_order_relaxed),
        stl::memory_order_relaxed);
      slow_path_allocs.fetch_add(
        other.slow_path_allocs.load(stl::memory_order_relaxed),
        stl::memory_order_relaxed);
      fast_path_deallocs.fetch_add(
        other.fast_path_deallocs.load(stl::memory_order_relaxed),
        stl::memory_order_relaxed);
      remote_deallocs.fetch_add(
        other.remote_deallocs.load(stl::memory_order_relaxed),
        stl::memory_order_relaxed);
      message_queue_drains.fetch_add(
        other.message_queue_drains.load(stl::memory_order_relaxed),
        stl::memory_order_relaxed);
      cross_thread_messages_received.fetch_add(
        other.cross_thread_messages_received.load(stl::memory_order_relaxed),
        stl::memory_order_relaxed);
    }

  private:
    void copy_from(const FrontendStats& other) noexcept
    {
      total_allocs.store(
        other.total_allocs.load(stl::memory_order_relaxed),
        stl::memory_order_relaxed);
      slow_path_allocs.store(
        other.slow_path_allocs.load(stl::memory_order_relaxed),
        stl::memory_order_relaxed);
      fast_path_deallocs.store(
        other.fast_path_deallocs.load(stl::memory_order_relaxed),
        stl::memory_order_relaxed);
      remote_deallocs.store(
        other.remote_deallocs.load(stl::memory_order_relaxed),
        stl::memory_order_relaxed);
      message_queue_drains.store(
        other.message_queue_drains.load(stl::memory_order_relaxed),
        stl::memory_order_relaxed);
      cross_thread_messages_received.store(
        other.cross_thread_messages_received.load(stl::memory_order_relaxed),
        stl::memory_order_relaxed);
    }
  };

#endif // SNMALLOC_STATS_BASIC

#ifdef SNMALLOC_STATS_FULL
  /**
   * Per-thread histogram over small sizeclasses, embedded in every `Allocator`
   * alongside `FrontendStats`.  Arrays are indexed by `smallsizeclass_t`.
   *
   * Both counters only grow.  A free is counted by the thread that frees, so
   * after a cross-thread free the two counts are in different blocks and only
   * balance once the whole pool is summed.
   *
   * Given its own cache line for the same reason as `FrontendStats`.
   */
  struct alignas(CACHELINE_SIZE) SizeClassStats
  {
    stl::Atomic<uint64_t> cumulative_alloc[NUM_SMALL_SIZECLASSES]{};
    stl::Atomic<uint64_t> cumulative_dealloc[NUM_SMALL_SIZECLASSES]{};

    /// Add another block's per-class counters into this one.
    void accumulate(const SizeClassStats& other) noexcept
    {
      for (size_t i = 0; i < NUM_SMALL_SIZECLASSES; i++)
      {
        cumulative_alloc[i].fetch_add(
          other.cumulative_alloc[i].load(stl::memory_order_relaxed),
          stl::memory_order_relaxed);
        cumulative_dealloc[i].fetch_add(
          other.cumulative_dealloc[i].load(stl::memory_order_relaxed),
          stl::memory_order_relaxed);
      }
    }
  };
#endif // SNMALLOC_STATS_FULL

  /**
   * An allocator's telemetry state, plus the hooks its hot paths call.
   *
   * The allocator only ever updates counters through these `on_*` methods.
   * When neither stats tier is enabled this is an empty struct with empty
   * methods, so the member costs no bytes and the calls compile away.
   */
  struct AllocStats
  {
#ifdef SNMALLOC_STATS_BASIC
    /// Frontend counters for this thread.
    FrontendStats frontend{};
#endif
#ifdef SNMALLOC_STATS_FULL
    /// Per-size-class histogram for this thread.
    SizeClassStats sizeclass{};
#endif

    /// One entry into the message-queue slow path (one drain attempt).
    SNMALLOC_FAST_PATH_INLINE void on_message_queue_drain() noexcept
    {
#ifdef SNMALLOC_STATS_BASIC
      frontend.message_queue_drains.fetch_add(1, stl::memory_order_relaxed);
#endif
    }

    /// One cross-thread message dequeued by this (destination) thread.
    SNMALLOC_FAST_PATH_INLINE void on_message_received() noexcept
    {
#ifdef SNMALLOC_STATS_BASIC
      frontend.cross_thread_messages_received.fetch_add(
        1, stl::memory_order_relaxed);
#endif
    }

    /// Small allocation served from an existing free list.
    SNMALLOC_FAST_PATH_INLINE void
    on_small_alloc_fast(smallsizeclass_t sizeclass_idx) noexcept
    {
#ifdef SNMALLOC_STATS_BASIC
      frontend.total_allocs.fetch_add(1, stl::memory_order_relaxed);
#  ifdef SNMALLOC_STATS_FULL
      sizeclass.cumulative_alloc[sizeclass_idx].fetch_add(
        1, stl::memory_order_relaxed);
#  else
      UNUSED(sizeclass_idx);
#  endif
#else
      UNUSED(sizeclass_idx);
#endif
    }

    /// Slab refill: one slow allocation.
    SNMALLOC_FAST_PATH_INLINE void
    on_small_refill(smallsizeclass_t sizeclass_idx) noexcept
    {
#ifdef SNMALLOC_STATS_BASIC
      frontend.total_allocs.fetch_add(1, stl::memory_order_relaxed);
      frontend.slow_path_allocs.fetch_add(1, stl::memory_order_relaxed);
#  ifdef SNMALLOC_STATS_FULL
      sizeclass.cumulative_alloc[sizeclass_idx].fetch_add(
        1, stl::memory_order_relaxed);
#  else
      UNUSED(sizeclass_idx);
#  endif
#else
      UNUSED(sizeclass_idx);
#endif
    }

    /// Dealloc of an object this thread owns.
    SNMALLOC_FAST_PATH_INLINE void
    on_local_dealloc(sizeclass_t sc_full) noexcept
    {
#ifdef SNMALLOC_STATS_BASIC
      frontend.fast_path_deallocs.fetch_add(1, stl::memory_order_relaxed);
#  ifdef SNMALLOC_STATS_FULL
      // Only small sizeclasses are in the histogram.
      if (sc_full.is_small())
      {
        sizeclass.cumulative_dealloc[sc_full.as_small()].fetch_add(
          1, stl::memory_order_relaxed);
      }
#  else
      UNUSED(sc_full);
#  endif
#else
      UNUSED(sc_full);
#endif
    }

    /// Dealloc of an object owned by another allocator, routed through this
    /// thread's remote dealloc cache.
    SNMALLOC_FAST_PATH_INLINE void
    on_remote_dealloc(sizeclass_t sc_full) noexcept
    {
#ifdef SNMALLOC_STATS_BASIC
      frontend.remote_deallocs.fetch_add(1, stl::memory_order_relaxed);
#  ifdef SNMALLOC_STATS_FULL
      if (sc_full.is_small())
      {
        sizeclass.cumulative_dealloc[sc_full.as_small()].fetch_add(
          1, stl::memory_order_relaxed);
      }
#  else
      UNUSED(sc_full);
#  endif
#else
      UNUSED(sc_full);
#endif
    }
  };
} // namespace snmalloc
