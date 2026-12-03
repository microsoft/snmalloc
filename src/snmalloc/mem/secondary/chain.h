#pragma once

#include "snmalloc/ds_core/defines.h"

#include <stddef.h>
#include <stdint.h>

namespace snmalloc
{
  template<typename First, typename Second>
  class SecondaryAllocatorChain
  {
    template<typename T>
    static auto cancel_pending(int) noexcept
      -> decltype(T::cancel_pending(), void())
    {
      T::cancel_pending();
    }

    template<typename>
    static void cancel_pending(long) noexcept
    {}

    template<typename T>
    static auto has_pending(int) noexcept -> decltype(T::has_pending())
    {
      return T::has_pending();
    }

    template<typename>
    static bool has_pending(long) noexcept
    {
      return false;
    }

    template<typename T>
    static auto lookup(uintptr_t a, uintptr_t& start, size_t& size, int)
      -> decltype(T::lookup(a, start, size))
    {
      return T::lookup(a, start, size);
    }

    template<typename>
    static bool lookup(uintptr_t, uintptr_t&, size_t&, long)
    {
      return false;
    }

    template<typename T>
    static auto debug_is_empty(int) -> decltype(T::debug_is_empty())
    {
      return T::debug_is_empty();
    }

    template<typename>
    static bool debug_is_empty(long)
    {
      return true;
    }

  public:
    static constexpr inline bool pass_through = false;

    static void initialize() noexcept
    {
      First::initialize();
      Second::initialize();
    }

    template<class SizeAlign>
    SNMALLOC_FAST_PATH static void* allocate(SizeAlign&& getter)
    {
      // A member holding work for this allocation goes first, so the other
      // cannot take the allocation and drop that work.
      if (SNMALLOC_UNLIKELY(has_pending<Second>(0)))
      {
        if (void* p = Second::allocate(getter))
          return p;
        return First::allocate(getter);
      }
      if (void* p = First::allocate(getter))
      {
        cancel_pending<Second>(0);
        return p;
      }
      return Second::allocate(getter);
    }

    SNMALLOC_FAST_PATH static bool owns(const void* pointer)
    {
      return First::owns(pointer) || Second::owns(pointer);
    }

    SNMALLOC_FAST_PATH static void deallocate(void* pointer)
    {
      if (First::owns(pointer))
        First::deallocate(pointer);
      else
        Second::deallocate(pointer);
    }

    SNMALLOC_FAST_PATH static size_t alloc_size(const void* pointer)
    {
      if (First::owns(pointer))
        return First::alloc_size(pointer);
      return Second::alloc_size(pointer);
    }

    static bool lookup(uintptr_t a, uintptr_t& start, size_t& size)
    {
      return lookup<First>(a, start, size, 0) ||
        lookup<Second>(a, start, size, 0);
    }

    static bool debug_is_empty()
    {
      return debug_is_empty<First>(0) && debug_is_empty<Second>(0);
    }
  };
} // namespace snmalloc
