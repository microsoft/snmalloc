// A sample prepared for an allocation that a thread never makes must go
// back to the node pool when the thread exits.

#include <iostream>
#include <snmalloc/override/rust_config.h>
#include <snmalloc/profile/profile.h>
#include <snmalloc/snmalloc.h>
#include <test/setup.h>
#include <thread>
#include <vector>

#if defined(SNMALLOC_PROFILE_SECONDARY_STORAGE) && \
  !defined(SNMALLOC_PROFILE_REFILL_SAMPLING)
namespace
{
  size_t free_nodes()
  {
    auto& pool = snmalloc::profile::SamplerGlobals::pool();
    std::vector<snmalloc::profile::SampledAlloc*> taken;
    taken.reserve(pool.capacity());
    while (auto* n = pool.acquire())
      taken.push_back(n);
    for (auto* n : taken)
      pool.release(n);
    return taken.size();
  }
}

int main()
{
  using Secondary = snmalloc::Config::SecondaryAllocator;
  snmalloc::profile::Sampler::set_sampling_rate(1);
  const size_t before = free_nodes();

  for (size_t t = 0; t < 8; t++)
  {
    std::thread([] {
      snmalloc::dealloc(snmalloc::alloc(16));
      for (size_t i = 0; i < 1024 && !Secondary::has_pending(); i++)
        snmalloc::profile::prepare_current_countdown_sample(1, 1);
      if (!Secondary::has_pending())
        std::cerr << "could not prepare a sample\n";
    }).join();
  }

  snmalloc::profile::Sampler::set_sampling_rate(0);
  const size_t after = free_nodes();
  if (after != before)
  {
    std::cerr << "thread exit leaked " << before - after << " pool nodes\n";
    return 1;
  }
  return 0;
}
#else
int main()
{
  return 0;
}
#endif
