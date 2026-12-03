#pragma once

// Heap-profiler hook entry points, declared unconditionally so the allocator
// can call them without an `#ifdef` at each call site.
//
// Under SNMALLOC_PROFILE these are defined in profile/record.h; otherwise
// they are empty inline no-ops, so a non-profile build compiles them away and
// never pulls in the profiler headers.

#include "../ds_core/defines.h"
#include "../ds_core/sizeclassstatic.h"
#include "secondary_traits.h"

#include <stdint.h>

namespace snmalloc::profile
{
#ifdef SNMALLOC_PROFILE_REFILL_SAMPLING
  inline constexpr bool refill_sampling = true;
#else
  inline constexpr bool refill_sampling = false;
#endif

#ifdef SNMALLOC_PROFILE
  template<typename Config>
  SNMALLOC_FAST_PATH_INLINE void
  prepare_alloc(size_t requested, size_t allocated) noexcept;

  template<typename Config>
  SNMALLOC_FAST_PATH_INLINE void
  on_alloc(void* p, size_t requested, size_t allocated) noexcept;

  /// In-place realloc only; see record.h.
  template<typename Config>
  SNMALLOC_FAST_PATH_INLINE void
  on_realloc(void* p, size_t requested, size_t allocated) noexcept;

  template<typename Config>
  SNMALLOC_FAST_PATH_INLINE void
  on_dealloc(void* p, const typename Config::PagemapEntry& entry) noexcept;

  /// Drop any sample prepared for an allocation that will not happen.
  template<typename Config>
  void cancel_sample() noexcept;
#else
  template<typename Config>
  SNMALLOC_FAST_PATH_INLINE void
  prepare_alloc(size_t requested, size_t allocated) noexcept
  {
    UNUSED(requested, allocated);
  }

  template<typename Config>
  SNMALLOC_FAST_PATH_INLINE void
  on_alloc(void* p, size_t requested, size_t allocated) noexcept
  {
    UNUSED(p, requested, allocated);
  }

  template<typename Config>
  SNMALLOC_FAST_PATH_INLINE void
  on_realloc(void* p, size_t requested, size_t allocated) noexcept
  {
    UNUSED(p, requested, allocated);
  }

  template<typename Config>
  SNMALLOC_FAST_PATH_INLINE void
  on_dealloc(void* p, const typename Config::PagemapEntry& entry) noexcept
  {
    UNUSED(p);
    UNUSED(entry);
  }

  template<typename Config>
  SNMALLOC_FAST_PATH_INLINE void cancel_sample() noexcept
  {}
#endif

  // Refill sampling: the sampling decision is made when a free list is
  // refilled, and the refill hands out only the objects before the next
  // sample point.
#ifdef SNMALLOC_PROFILE_REFILL_SAMPLING
  template<typename Config>
  void prepare_refill_sample(
    smallsizeclass_t sizeclass, size_t object_size, size_t requested) noexcept;

  template<typename Config>
  void prepare_large_sample(size_t requested) noexcept;

  /// Most objects the refill may move to the fast free list.
  template<typename Config>
  uint16_t refill_transfer_limit(
    smallsizeclass_t sizeclass, size_t object_size) noexcept;

  template<typename Config>
  void refill_debit(
    smallsizeclass_t sizeclass,
    size_t object_size,
    uint16_t transferred) noexcept;

  /// Publish the sample prepared for main-heap allocation `p`, if any.
  template<typename Config>
  void finalize_sample(void* p, size_t requested, size_t allocated) noexcept;
#else
  template<typename Config>
  SNMALLOC_FAST_PATH_INLINE void prepare_refill_sample(
    smallsizeclass_t sizeclass, size_t object_size, size_t requested) noexcept
  {
    UNUSED(sizeclass, object_size, requested);
  }

  template<typename Config>
  SNMALLOC_FAST_PATH_INLINE void prepare_large_sample(size_t requested) noexcept
  {
    UNUSED(requested);
  }

  template<typename Config>
  SNMALLOC_FAST_PATH_INLINE uint16_t
  refill_transfer_limit(smallsizeclass_t sizeclass, size_t object_size) noexcept
  {
    UNUSED(sizeclass, object_size);
    return UINT16_MAX;
  }

  template<typename Config>
  SNMALLOC_FAST_PATH_INLINE void refill_debit(
    smallsizeclass_t sizeclass,
    size_t object_size,
    uint16_t transferred) noexcept
  {
    UNUSED(sizeclass, object_size, transferred);
  }

  template<typename Config>
  SNMALLOC_FAST_PATH_INLINE void
  finalize_sample(void* p, size_t requested, size_t allocated) noexcept
  {
    UNUSED(p, requested, allocated);
  }
#endif
} // namespace snmalloc::profile
