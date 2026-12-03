// Freeing a sampled object from inside the profiler, e.g. from a streaming
// handler, must still retire its sample.

#include <iostream>
#include <snmalloc/override/rust_config.h>
#include <snmalloc/profile/profile.h>
#include <snmalloc/snmalloc.h>
#include <test/setup.h>

int main()
{
#if defined(SNMALLOC_PROFILE) && !defined(SNMALLOC_PROFILE_SECONDARY_STORAGE)
  auto& samples = snmalloc::profile::SamplerGlobals::list();
  const size_t baseline = samples.debug_count();
  snmalloc::profile::Sampler::set_sampling_rate(1);
  void* sampled = nullptr;
  for (size_t i = 0; i < (1u << 16) && sampled == nullptr; i++)
  {
    void* p = snmalloc::alloc(32);
    if (samples.debug_count() != baseline)
      sampled = p;
    else
      snmalloc::dealloc(p);
  }
  snmalloc::profile::Sampler::set_sampling_rate(0);
  if (sampled == nullptr)
  {
    std::cerr << "no sample taken\n";
    return 1;
  }

  snmalloc::profile::profile_in_progress = 1;
  snmalloc::dealloc(sampled);
  snmalloc::profile::profile_in_progress = 0;

  if (samples.debug_count() != baseline)
  {
    std::cerr << "sample freed inside the profiler is still listed\n";
    return 1;
  }
#endif
  return 0;
}
