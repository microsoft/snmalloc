#pragma once

#include "../../aal/aal.h"

#include <stddef.h>

namespace snmalloc::secondary
{
  // Optional secondary-allocator members. Each helper calls the member when
  // `SA` has it and otherwise returns the default.

  template<typename SA>
  auto cancel_pending(int) noexcept -> decltype(SA::cancel_pending(), void())
  {
    SA::cancel_pending();
  }

  template<typename>
  void cancel_pending(long) noexcept
  {}

  template<typename SA>
  auto has_pending(int) noexcept -> decltype(SA::has_pending())
  {
    return SA::has_pending();
  }

  template<typename>
  bool has_pending(long) noexcept
  {
    return false;
  }

  /// Bounds of the object containing `a`, for allocators that track them.
  template<typename SA>
  auto lookup(address_t a, address_t& start, size_t& size, int)
    -> decltype(SA::lookup(a, start, size))
  {
    return SA::lookup(a, start, size);
  }

  template<typename>
  bool lookup(address_t, address_t&, size_t&, long)
  {
    return false;
  }

  template<typename SA>
  auto debug_is_empty(int) -> decltype(SA::debug_is_empty())
  {
    return SA::debug_is_empty();
  }

  template<typename>
  bool debug_is_empty(long)
  {
    return true;
  }
} // namespace snmalloc::secondary
