// Sampled objects freed from a static destructor must not touch profiler
// state that has already been destroyed.

#include <cstdio>
#include <snmalloc/override/rust_config.h>
#include <snmalloc/profile/profile.h>
#include <snmalloc/snmalloc.h>
#include <test/setup.h>

namespace
{
  constexpr size_t count = 4096;

  // Constructed before the profiler's globals, so destroyed after them.
  struct Holder
  {
    void* ptrs[count]{};

    ~Holder()
    {
      for (void* p : ptrs)
        snmalloc::dealloc(p);
      std::puts("freed during static destruction");
    }
  };

  Holder holder;
} // namespace

int main()
{
  setup();
#ifdef SNMALLOC_PROFILE
  snmalloc::profile::Sampler::set_sampling_rate(4096);
  for (auto& p : holder.ptrs)
    p = snmalloc::alloc(256);
  if (snmalloc::profile::SamplerGlobals::list().debug_count() == 0)
  {
    std::fprintf(stderr, "no samples were taken\n");
    return 1;
  }
#endif
  return 0;
}
