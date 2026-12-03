#pragma once

#include "../stl/type_traits.h"

namespace snmalloc
{
  template<typename First, typename Second>
  class SecondaryAllocatorChain;
}

namespace snmalloc::profile
{
  /**
   * True for a secondary allocator that stores sampled allocations.
   * Specialised by the profiling secondary allocator.
   */
  template<typename SecondaryAllocator>
  inline constexpr bool secondary_holds_samples_v = false;

  template<typename First, typename Second>
  inline constexpr bool
    secondary_holds_samples_v<SecondaryAllocatorChain<First, Second>> =
      secondary_holds_samples_v<First> || secondary_holds_samples_v<Second>;

  /**
   * The allocator that stores samples: `SA` itself, or the chain member
   * that does. The allocation fast path calls it directly, so other chain
   * members are not consulted on every allocation.
   */
  template<typename SA>
  struct SampleHolder
  {
    using type = SA;
  };

  template<typename First, typename Second>
  struct SampleHolder<SecondaryAllocatorChain<First, Second>>
  {
    using type = typename stl::conditional_t<
      secondary_holds_samples_v<First>,
      SampleHolder<First>,
      SampleHolder<Second>>::type;
  };

  template<typename SA>
  using sample_holder_t = typename SampleHolder<SA>::type;

  /**
   * Does `Config` put sampled allocations in its secondary allocator rather
   * than in the main heap?
   */
  template<typename Config>
  inline constexpr bool samples_in_secondary_v =
    secondary_holds_samples_v<typename Config::SecondaryAllocator>;
} // namespace snmalloc::profile
