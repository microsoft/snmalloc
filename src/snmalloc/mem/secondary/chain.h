#pragma once

#include "snmalloc/ds_core/defines.h"
#include "snmalloc/mem/secondary/optional.h"

#include <stddef.h>

namespace snmalloc
{
  template<typename First, typename Second>
  class SecondaryAllocatorChain
  {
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
      if (SNMALLOC_UNLIKELY(secondary::has_pending<Second>(0)))
      {
        if (void* p = Second::allocate(getter))
          return p;
        return First::allocate(getter);
      }
      if (void* p = First::allocate(getter))
      {
        secondary::cancel_pending<Second>(0);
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

    static bool lookup(address_t a, address_t& start, size_t& size)
    {
      return secondary::lookup<First>(a, start, size, 0) ||
        secondary::lookup<Second>(a, start, size, 0);
    }

    static bool debug_is_empty()
    {
      return secondary::debug_is_empty<First>(0) &&
        secondary::debug_is_empty<Second>(0);
    }
  };
} // namespace snmalloc
