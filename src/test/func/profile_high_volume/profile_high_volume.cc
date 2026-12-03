// High sample-count behaviour:
//
// 1. Pool exhaustion. With more live samples than the node pool holds, a
//    sample can fire without a node; allocation must still succeed.
// 2. Slab reuse. A sampled slab's profile-slot array must be reclaimed when
//    the slab is released, so recycling slabs does not grow memory.

#include <cstddef>
#include <iostream>
#include <snmalloc/override/rust_config.h>
#include <snmalloc/profile/profile.h>
#include <snmalloc/snmalloc.h>
#include <test/setup.h>
#include <vector>
#if defined(SNMALLOC_PROFILE) && \
  !defined(SNMALLOC_PROFILE_SECONDARY_STORAGE) && !defined(_WIN32)
#  define TEST_SLAB_REUSE
#  include <sys/resource.h>

static long peak_rss()
{
  rusage usage{};
  getrusage(RUSAGE_SELF, &usage);
  return usage.ru_maxrss;
}
#endif

int main()
{
#ifdef SNMALLOC_PROFILE
  setup();
  auto& samples = snmalloc::profile::SamplerGlobals::list();
  const size_t baseline = samples.debug_count();

  // More live objects than the pool can track, each sampled.
  {
    const size_t live =
      snmalloc::profile::SamplerGlobals::pool().capacity() * 2;
    snmalloc::profile::Sampler::set_sampling_rate(1);
    std::vector<void*> ptrs(live);
    for (auto& p : ptrs)
    {
      p = snmalloc::alloc(64);
      if (p == nullptr)
      {
        std::cerr << "allocation failed with the sample pool exhausted\n";
        return 1;
      }
    }
    for (void* p : ptrs)
      snmalloc::dealloc(p);
    if (samples.debug_count() != baseline)
    {
      std::cerr << "samples did not drain after pool exhaustion\n";
      return 1;
    }
  }

#  ifdef TEST_SLAB_REUSE
  // Each round frees every object, so the slabs return to the backend and are
  // handed out again.
  {
    snmalloc::profile::Sampler::set_sampling_rate(4096);
    constexpr size_t batch = 2048;
    std::vector<void*> ptrs(batch);
    long warm = 0;
    for (size_t round = 0; round < 200; round++)
    {
      for (auto& p : ptrs)
        p = snmalloc::alloc(4096);
      for (void* p : ptrs)
        snmalloc::dealloc(p);
      if (round == 20)
        warm = peak_rss();
      if (round > 20 && peak_rss() > warm * 2)
      {
        std::cerr << "peak RSS grew from " << warm << " to " << peak_rss()
                  << " while recycling sampled slabs\n";
        return 1;
      }
    }
  }
#  endif

  snmalloc::profile::Sampler::set_sampling_rate(0);
#endif
  return 0;
}
