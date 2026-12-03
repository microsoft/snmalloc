#pragma once

#include "../ds/sizeclasstable.h"
#include "../ds_aal/flaglock.h"
#include "../ds_core/defines.h"
#include "allocation_sample_list.h"
#include "lifetime_histogram.h"
#include "node_pool.h"
#include "reentrancy_guard.h"
#include "sampler.h"
#include "secondary_traits.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <stddef.h>

#if defined(_WIN32)
#  include <windows.h>
#else
#  include <sys/mman.h>
#  include <unistd.h>
#endif

namespace snmalloc::profile
{
  struct PendingSecondarySample
  {
    SampledAlloc* node{nullptr};
  };

  inline thread_local PendingSecondarySample pending_secondary_sample;

  inline void
  prepare_current_countdown_sample(size_t requested, size_t allocated) noexcept
  {
    if (pending_secondary_sample.node != nullptr)
    {
      SamplerGlobals::pool().release(pending_secondary_sample.node);
      pending_secondary_sample.node = nullptr;
    }
    if (tl_record_alloc(0, requested, allocated, false))
    {
      auto* node = tl_sampler.last_sample();
      if (node != nullptr)
      {
        node->alloc_ts_ns = static_cast<uint64_t>(
          std::chrono::steady_clock::now().time_since_epoch().count());
        pending_secondary_sample.node = node;
      }
    }
  }

  /**
   * Holds sampled allocations outside the main heap, one OS mapping each.
   *
   * Every live block owns a sample, so there are at most `NodePool`
   * capacity live blocks. They are kept in an array sorted by address, so
   * exact and interior lookups are a binary search. A few freed mappings are
   * cached for reuse; the rest are returned to the OS.
   */
  class ProfileSecondaryAllocator
  {
    struct Block
    {
      Block* next;
      void* user;
      size_t capacity;
      size_t usable;
      size_t mapping_size;
      SampledAlloc* sample;
    };

    static constexpr size_t kIndexCapacity = NodePool<>::capacity();
    static constexpr size_t kMaxCachedBlocks = 16;
    static constexpr size_t kMaxCachedBytes = size_t{1} << 20;

    static inline FlagWord lock_{};
    static inline Block** live_ = nullptr;
    static inline size_t live_count_ = 0;
    static inline Block* cache_ = nullptr;
    static inline size_t cached_blocks_ = 0;
    static inline size_t cached_bytes_ = 0;

    // Live-block count per hashed 1 MiB granule. A zero count rejects a
    // foreign pointer without taking the lock.
    static constexpr size_t kGranuleBits = 20;
    static constexpr size_t kFilterBits = 12;
    static constexpr size_t kFilterSize = size_t{1} << kFilterBits;
    static inline std::atomic<uint32_t> filter_[kFilterSize]{};

    static size_t page_size() noexcept
    {
#if defined(_WIN32)
      SYSTEM_INFO info;
      ::GetSystemInfo(&info);
      return info.dwPageSize;
#else
      long result = ::sysconf(_SC_PAGESIZE);
      return result > 0 ? static_cast<size_t>(result) : 4096;
#endif
    }

    static void* map(size_t bytes) noexcept
    {
#if defined(_WIN32)
      return ::VirtualAlloc(
        nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
      void* p = ::mmap(
        nullptr,
        bytes,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS,
        -1,
        0);
      return p == MAP_FAILED ? nullptr : p;
#endif
    }

    static void unmap(void* p, size_t bytes) noexcept
    {
#if defined(_WIN32)
      UNUSED(bytes);
      ::VirtualFree(p, 0, MEM_RELEASE);
#else
      ::munmap(p, bytes);
#endif
    }

    static uintptr_t start_of(const Block* b) noexcept
    {
      return reinterpret_cast<uintptr_t>(b->user);
    }

    static size_t filter_slot(uintptr_t granule) noexcept
    {
      return static_cast<size_t>(
        (static_cast<uint64_t>(granule) * 0x9E3779B97F4A7C15ULL) >>
        (64 - kFilterBits));
    }

    /// Count `b` in (or out of) the filter slot of every granule it touches.
    static void filter_update(const Block* b, bool add) noexcept
    {
      auto update = [add](std::atomic<uint32_t>& slot) {
        if (add)
          slot.fetch_add(1, std::memory_order_release);
        else
          slot.fetch_sub(1, std::memory_order_release);
      };
      const uintptr_t first = start_of(b) >> kGranuleBits;
      const uintptr_t last = (start_of(b) + b->usable - 1) >> kGranuleBits;
      if (last - first >= kFilterSize)
      {
        for (auto& slot : filter_)
          update(slot);
        return;
      }
      for (uintptr_t g = first; g <= last; g++)
        update(filter_[filter_slot(g)]);
    }

    static bool maybe_live(uintptr_t a) noexcept
    {
      return filter_[filter_slot(a >> kGranuleBits)].load(
               std::memory_order_acquire) != 0;
    }

    /// Number of live blocks starting at or below `a`. Lock held.
    static size_t upper_bound(uintptr_t a) noexcept
    {
      size_t lo = 0;
      size_t hi = live_count_;
      while (lo < hi)
      {
        const size_t mid = lo + (hi - lo) / 2;
        if (start_of(live_[mid]) <= a)
          lo = mid + 1;
        else
          hi = mid;
      }
      return lo;
    }

    /// Index of the live block containing `a`, or `live_count_`. Lock held.
    static size_t index_containing(uintptr_t a) noexcept
    {
      const size_t i = upper_bound(a);
      if (i == 0)
        return live_count_;
      const Block* b = live_[i - 1];
      return a < start_of(b) + b->usable ? i - 1 : live_count_;
    }

    static Block* find_exact(const void* p) noexcept
    {
      const size_t i = index_containing(reinterpret_cast<uintptr_t>(p));
      if (i == live_count_ || live_[i]->user != p)
        return nullptr;
      return live_[i];
    }

    /// Lock held.
    static bool insert_live(Block* b) noexcept
    {
      if (live_ == nullptr)
      {
        live_ = static_cast<Block**>(map(kIndexCapacity * sizeof(Block*)));
        if (live_ == nullptr)
          return false;
      }
      if (live_count_ == kIndexCapacity)
        return false;
      const size_t i = upper_bound(start_of(b));
      std::memmove(
        &live_[i + 1], &live_[i], (live_count_ - i) * sizeof(Block*));
      live_[i] = b;
      live_count_++;
      filter_update(b, true);
      return true;
    }

    /// Lock held.
    static Block* remove_live(const void* p) noexcept
    {
      if (live_count_ == 0)
        return nullptr;
      const size_t i = index_containing(reinterpret_cast<uintptr_t>(p));
      if (i == live_count_ || live_[i]->user != p)
        return nullptr;
      Block* b = live_[i];
      std::memmove(
        &live_[i], &live_[i + 1], (live_count_ - i - 1) * sizeof(Block*));
      live_count_--;
      filter_update(b, false);
      return b;
    }

    static Block* take_cached(size_t capacity, size_t align) noexcept
    {
      FlagLock guard{lock_};
      for (Block** link = &cache_; *link != nullptr; link = &(*link)->next)
      {
        Block* b = *link;
        if (b->capacity >= capacity && (start_of(b) & (align - 1)) == 0)
        {
          *link = b->next;
          cached_blocks_--;
          cached_bytes_ -= b->mapping_size;
          return b;
        }
      }
      return nullptr;
    }

    static void release_block(Block* b) noexcept
    {
      {
        FlagLock guard{lock_};
        if (
          cached_blocks_ < kMaxCachedBlocks &&
          b->mapping_size <= kMaxCachedBytes - cached_bytes_)
        {
          b->next = cache_;
          cache_ = b;
          cached_blocks_++;
          cached_bytes_ += b->mapping_size;
          return;
        }
      }
      unmap(b, b->mapping_size);
    }

    static Block* map_block(size_t capacity, size_t align) noexcept
    {
      const size_t page = page_size();
      const size_t align_slop = align - 1;
      if (capacity > SIZE_MAX - sizeof(Block) - align_slop - (page - 1))
        return nullptr;
      const size_t needed = sizeof(Block) + align_slop + capacity;
      const size_t mapping_size = (needed + page - 1) & ~(page - 1);
      void* mapping = map(mapping_size);
      if (mapping == nullptr)
        return nullptr;
      Block* block = new (mapping) Block{};
      uintptr_t user = reinterpret_cast<uintptr_t>(block + 1);
      user = (user + align - 1) & ~(align - 1);
      block->user = reinterpret_cast<void*>(user);
      block->capacity =
        mapping_size - (user - reinterpret_cast<uintptr_t>(block));
      block->mapping_size = mapping_size;
      return block;
    }

  public:
    static constexpr inline bool pass_through = false;

    static void initialize() noexcept {}

    /// Decide now whether the allocation about to be made is sampled.
    static void prepare_sample(size_t requested, size_t allocated) noexcept
    {
      prepare_current_countdown_sample(requested, allocated);
    }

    static void cancel_pending() noexcept
    {
      SampledAlloc* sample =
        stl::exchange(pending_secondary_sample.node, nullptr);
      SamplerGlobals::pool().release(sample);
    }

    [[nodiscard]] static bool has_pending() noexcept
    {
      return pending_secondary_sample.node != nullptr;
    }

    template<class SizeAlign>
    SNMALLOC_FAST_PATH static void* allocate(SizeAlign&& getter)
    {
      SampledAlloc* sample = pending_secondary_sample.node;
      if (sample == nullptr)
        return nullptr;
      auto [size, align] = getter();
      if (size > (SIZE_MAX / 2) || align == 0 || (align & (align - 1)) != 0)
      {
        cancel_pending();
        return nullptr;
      }
      const size_t usable = round_size(size);
      if (usable < size)
      {
        cancel_pending();
        return nullptr;
      }
      if (align < alignof(void*))
        align = alignof(void*);

      Block* block = take_cached(usable, align);
      if (block == nullptr)
        block = map_block(usable, align);
      if (block == nullptr)
      {
        cancel_pending();
        return nullptr;
      }
      block->usable = usable;
      block->sample = sample;

      bool inserted;
      {
        FlagLock guard{lock_};
        inserted = insert_live(block);
      }
      if (!inserted)
      {
        release_block(block);
        cancel_pending();
        return nullptr;
      }

      // `requested_size` was set when the sample was prepared; `size` here
      // may already include alignment padding.
      sample->alloc_addr = start_of(block);
      sample->allocated_size.store(usable, std::memory_order_relaxed);
      pending_secondary_sample.node = nullptr;
      SamplerGlobals::list().push(sample);
      {
        ReentrancyGuard broadcast_guard;
        AllocationSampleList::global().broadcast(*sample);
      }
      return block->user;
    }

    SNMALLOC_FAST_PATH
    static void deallocate(void* pointer)
    {
      Block* block = nullptr;
      if (maybe_live(reinterpret_cast<uintptr_t>(pointer)))
      {
        FlagLock guard{lock_};
        block = remove_live(pointer);
      }
      snmalloc_check_client(
        mitigations(sanity_checks),
        block != nullptr,
        "Not allocated by profiling secondary allocator");
      if (block == nullptr)
        return;

      SampledAlloc* sample = stl::exchange(block->sample, nullptr);
      if (sample != nullptr)
      {
        const uint64_t now = static_cast<uint64_t>(
          std::chrono::steady_clock::now().time_since_epoch().count());
        const uint64_t lifetime =
          now > sample->alloc_ts_ns ? now - sample->alloc_ts_ns : 1;
        LifetimeHistogram::get().record_lifetime_ns(lifetime);
        SamplerGlobals::list().remove(sample);
        SamplerGlobals::pool().release(sample);
      }
      release_block(block);
    }

    SNMALLOC_FAST_PATH
    static size_t alloc_size(const void* pointer)
    {
      if (!maybe_live(reinterpret_cast<uintptr_t>(pointer)))
        return 0;
      FlagLock guard{lock_};
      Block* block = find_exact(pointer);
      return block == nullptr ? 0 : block->usable;
    }

    SNMALLOC_FAST_PATH
    static bool owns(const void* pointer)
    {
      if (!maybe_live(reinterpret_cast<uintptr_t>(pointer)))
        return false;
      FlagLock guard{lock_};
      return find_exact(pointer) != nullptr;
    }

    /**
     * If `a` is inside a live block, set `start` and `size` to that block's
     * start and usable size.
     */
    static bool lookup(uintptr_t a, uintptr_t& start, size_t& size) noexcept
    {
      if (!maybe_live(a))
        return false;
      FlagLock guard{lock_};
      const size_t i = index_containing(a);
      if (i == live_count_)
        return false;
      start = start_of(live_[i]);
      size = live_[i]->usable;
      return true;
    }

    static bool debug_is_empty() noexcept
    {
      FlagLock guard{lock_};
      return live_count_ == 0;
    }
  };

  template<>
  inline constexpr bool secondary_holds_samples_v<ProfileSecondaryAllocator> =
    true;
} // namespace snmalloc::profile
