#pragma once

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
   * Does `Config` put sampled allocations in its secondary allocator rather
   * than in the main heap?
   */
  template<typename Config>
  inline constexpr bool samples_in_secondary_v =
    secondary_holds_samples_v<typename Config::SecondaryAllocator>;
} // namespace snmalloc::profile
