// SPDX-License-Identifier: MIT
//
// Implementation of `snmalloc_get_full_stats`, declared in
// `src/snmalloc/global/stats_export.h`.  Read-only: mutates no allocator
// state.
//
// It reads the allocator of the current config, so include it once per
// library, after that library has chosen its config: stats_export.cc for
// the C/C++ shims, rust.cc for the Rust shim.

#pragma once

#include "snmalloc/global/stats_export.h"

// SNMALLOC_PROFILE produces the lifetime histogram; SNMALLOC_STATS_FULL is
// what exposes it here.  Both are required.
#if defined(SNMALLOC_PROFILE) && defined(SNMALLOC_STATS_FULL)
#  include "snmalloc/profile/lifetime_histogram.h"
#endif

#include <string.h>

extern "C" SNMALLOC_EXPORT void
snmalloc_get_full_stats(struct snmalloc_full_stats* out)
{
  using namespace snmalloc;

  if (out == nullptr)
    return;

  // Zero everything first so unpopulated fields, including unused
  // `reserved[]` slots, read as zero.
  memset(out, 0, sizeof(*out));

  out->version = SNMALLOC_FULL_STATS_VERSION;

  // Same `StatsRange` counters that `sn_rust_statistics` and
  // `get_malloc_info_v1` report.
  //
  // Each counter is read on its own while other threads keep allocating, so
  // the reads can be from slightly different moments.  The clamps below keep
  // the relations that always hold for the real memory.
  out->bytes_in_use =
    static_cast<uint64_t>(Alloc::Config::Backend::get_current_usage());
  // The peak is raised just after the usage, so it can briefly lag.
  out->peak_bytes_in_use = bits::max<uint64_t>(
    static_cast<uint64_t>(Alloc::Config::Backend::get_peak_usage()),
    out->bytes_in_use);

  // The commit figures come from `BackendFragCounters`, which
  // `CommitRange<PAL>` maintains.
  {
    auto frag = snmalloc::get_backend_frag_stats();
    out->bytes_committed = frag.bytes_committed;
    out->bytes_decommitted_to_os = frag.bytes_decommitted_to_os;
    // snmalloc only maps memory it holds a backend reservation for, so this
    // is `bytes_in_use`.  Committed memory is mapped too, but the commit
    // count rises before the usage does and falls after it, so take the
    // larger.
    out->bytes_mapped = bits::max(out->bytes_in_use, out->bytes_committed);

    // The free-chunk histogram occupies the first
    // `SNMALLOC_FULL_STATS_FREECHUNK_BUCKETS` slots of `reserved[]`.
    static_assert(
      SNMALLOC_FULL_STATS_FREECHUNK_BUCKETS <=
        SNMALLOC_FULL_STATS_RESERVED_SLOTS,
      "Free-chunk histogram must fit in reserved[] slot pool.");
    static_assert(
      static_cast<size_t>(SNMALLOC_FULL_STATS_FREECHUNK_BUCKETS) ==
        snmalloc::LargeBuddyFreeChunkHistogram::NUM_BUCKETS,
      "Free-chunk histogram bucket count must match the C ABI macro.");
    for (size_t i = 0; i < SNMALLOC_FULL_STATS_FREECHUNK_BUCKETS; ++i)
    {
      out->reserved[i] = frag.free_chunk_count_by_log_size[i];
    }
  }

  // Lifetime histogram, filled in on the dealloc path of a sampled
  // allocation.  Guarded so a non-profile build does not have to link the
  // singleton accessor at all; those builds leave the field zero.
#if defined(SNMALLOC_PROFILE) && defined(SNMALLOC_STATS_FULL)
  {
    auto& hist = snmalloc::profile::LifetimeHistogram::get();
    static_assert(
      snmalloc::profile::kLifetimeBuckets ==
        SNMALLOC_FULL_STATS_LIFETIME_BUCKETS,
      "LifetimeHistogram bucket count must match "
      "SNMALLOC_FULL_STATS_LIFETIME_BUCKETS");
    for (size_t i = 0; i < SNMALLOC_FULL_STATS_LIFETIME_BUCKETS; ++i)
      out->lifetime_buckets_ns[i] = hist.bucket(i);
  }
#endif

#ifdef SNMALLOC_STATS_BASIC
  // Sum the counters of every allocator in the pool.  Allocators are never
  // freed, so this includes those of threads that have exited.
  //
  // The per-class arrays only exist in a FULL build, so their aggregation is
  // nested under the FULL guard below.
  {
    FrontendStats agg{};
#  ifdef SNMALLOC_STATS_FULL
    SizeClassStats sc_agg{};
#  endif
    using AllocT = Allocator<Alloc::Config>;
    for (AllocT* a = AllocPool<Alloc::Config>::iterate(); a != nullptr;
         a = AllocPool<Alloc::Config>::iterate(a))
    {
      agg.accumulate(a->alloc_stats.frontend);
#  ifdef SNMALLOC_STATS_FULL
      sc_agg.accumulate(a->alloc_stats.sizeclass);
#  endif
    }

    out->fast_path_allocs = agg.fast_path_allocs();
    out->slow_path_allocs =
      agg.slow_path_allocs.load(stl::memory_order_relaxed);
    out->fast_path_deallocs =
      agg.fast_path_deallocs.load(stl::memory_order_relaxed);
    out->remote_deallocs = agg.remote_deallocs.load(stl::memory_order_relaxed);
    out->message_queue_drains =
      agg.message_queue_drains.load(stl::memory_order_relaxed);
    out->cross_thread_messages_received =
      agg.cross_thread_messages_received.load(stl::memory_order_relaxed);

#  ifdef SNMALLOC_STATS_FULL
    // Copy the per-class arrays out.  Slots past `NUM_SMALL_SIZECLASSES` are
    // left zero by the `memset` above.
    static_assert(
      NUM_SMALL_SIZECLASSES <= SNMALLOC_FULL_STATS_SIZECLASS_SLOTS,
      "Per-class histogram has fewer FFI slots than snmalloc's "
      "small-class count; bump SNMALLOC_FULL_STATS_SIZECLASS_SLOTS "
      "to keep the FullAllocStats wire format wide enough.");
    for (size_t i = 0; i < NUM_SMALL_SIZECLASSES; i++)
    {
      const uint64_t alloc =
        sc_agg.cumulative_alloc[i].load(stl::memory_order_relaxed);
      const uint64_t dealloc =
        sc_agg.cumulative_dealloc[i].load(stl::memory_order_relaxed);
      // Other threads keep counting while we sum, so a free can be seen
      // without its allocation.  Clamp rather than wrap.
      const uint64_t live = alloc > dealloc ? alloc - dealloc : 0;
      out->total_live_count_by_class[i] = live;
      // Every object in a small sizeclass has the same size.
      out->total_live_bytes_by_class[i] =
        live * sizeclass_to_size(static_cast<smallsizeclass_t>(i));
      out->cumulative_alloc_by_class[i] = alloc;
      out->cumulative_dealloc_by_class[i] = dealloc;
    }
#  endif // SNMALLOC_STATS_FULL
  }
#endif // SNMALLOC_STATS_BASIC
}
