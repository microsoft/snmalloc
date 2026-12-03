// With the profiling store chained behind another secondary allocator, the
// allocation fast path must not consult that other allocator: it only needs
// the store, and only when a sample is pending.

#include "test/setup.h"

#include <cstddef>
#include <iostream>
#include <vector>

#if defined(SNMALLOC_PROFILE_SECONDARY_STORAGE) && \
  !defined(SNMALLOC_PROFILE_REFILL_SAMPLING)
#  include <snmalloc/backend/globalconfig.h>
#  include <snmalloc/mem/secondary/chain.h>
#  include <snmalloc/profile/secondary_store.h>
#  include <snmalloc/snmalloc_core.h>

namespace
{
  struct CountingFirst
  {
    static inline size_t allocate_calls = 0;

    static void initialize() noexcept {}

    template<typename Getter>
    static void* allocate(Getter&&)
    {
      allocate_calls++;
      return nullptr;
    }

    static bool owns(const void*)
    {
      return false;
    }

    static void deallocate(void*) {}

    static size_t alloc_size(const void*)
    {
      return 0;
    }
  };
}

namespace snmalloc
{
  using Config = StandardConfigClientMeta<
    NoClientMetaDataProvider,
    SecondaryAllocatorChain<CountingFirst, profile::ProfileSecondaryAllocator>>;
}

#  define SNMALLOC_PROVIDE_OWN_CONFIG
#  include <snmalloc/profile/profile.h>
#  include <snmalloc/snmalloc.h>

int main()
{
  constexpr size_t count = 20000;
  snmalloc::profile::Sampler::set_sampling_rate(0);
  std::vector<void*> live;
  live.reserve(count);
  for (size_t i = 0; i < count; i++)
    live.push_back(snmalloc::alloc(32));
  for (void* p : live)
    snmalloc::dealloc(p);

  // Refills still ask the chain; the fast path must not.
  if (CountingFirst::allocate_calls > count / 16)
  {
    std::cerr << "fast path consulted the first chain member "
              << CountingFirst::allocate_calls << " times\n";
    return 1;
  }

  // A pending sample still lands in the store.
  snmalloc::profile::Sampler::set_sampling_rate(1);
  void* sampled = nullptr;
  for (size_t i = 0; i < (1u << 16) && sampled == nullptr; i++)
  {
    void* p = snmalloc::alloc(32);
    if (snmalloc::profile::ProfileSecondaryAllocator::owns(p))
      sampled = p;
    else
      snmalloc::dealloc(p);
  }
  snmalloc::profile::Sampler::set_sampling_rate(0);
  if (sampled == nullptr)
  {
    std::cerr << "no sample reached the profiling store\n";
    return 1;
  }
  snmalloc::dealloc(sampled);
  return 0;
}
#else
int main()
{
  return 0;
}
#endif
