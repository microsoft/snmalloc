// Over-aligned allocations must be weighted by the size the caller asked
// for, not by the aligned size, so the object-count estimate stays unbiased.

#include <cmath>
#include <iostream>
#include <snmalloc/override/rust_config.h>
#include <snmalloc/profile/profile.h>
#include <snmalloc/snmalloc.h>
#include <test/setup.h>
#include <vector>

int main()
{
#ifdef SNMALLOC_PROFILE
  constexpr size_t count = 100000;
  constexpr size_t rate = 1024;
  auto& samples = snmalloc::profile::SamplerGlobals::list();
  const size_t baseline = samples.debug_count();

  snmalloc::profile::Sampler::set_sampling_rate(rate);
  std::vector<void*> live;
  live.reserve(count);
  for (size_t i = 0; i < count; i++)
    live.push_back(snmalloc::alloc_aligned(64, 8));

  double estimate = 0;
  size_t n = 0;
  samples.snapshot([&](snmalloc::profile::SampledAlloc* s) {
    const size_t requested = s->requested_size.load(std::memory_order_relaxed);
    if (requested != 0)
      estimate +=
        static_cast<double>(s->weight) / static_cast<double>(requested);
    n++;
  });
  snmalloc::profile::Sampler::set_sampling_rate(0);
  for (void* p : live)
    snmalloc::dealloc(p);

  // About 6 standard deviations of a Poisson sample count.
  const double tolerance = 6.0 / std::sqrt(static_cast<double>(n - baseline));
  const double ratio = estimate / count;
  std::cout << "samples=" << n - baseline << " estimate=" << estimate
            << " ratio=" << ratio << " tolerance=" << tolerance << "\n";
  if (n <= baseline || std::fabs(ratio - 1.0) > tolerance)
  {
    std::cerr << "aligned allocation count estimate is biased\n";
    return 1;
  }
  if (samples.debug_count() != baseline)
  {
    std::cerr << "aligned samples did not drain\n";
    return 1;
  }
#endif
  return 0;
}
