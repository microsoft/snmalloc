// Main-heap pointers must not reach a secondary allocator's ownership check:
// for a profiling secondary that check can take a global lock.

#include "test/setup.h"

#include <cstddef>
#include <iostream>
#include <snmalloc/backend/globalconfig.h>
#include <snmalloc/snmalloc_core.h>

namespace
{
  struct CountingSecondary
  {
    static constexpr inline bool pass_through = false;
    static inline size_t owns_calls = 0;

    static void initialize() noexcept {}

    template<typename Getter>
    static void* allocate(Getter&&)
    {
      return nullptr;
    }

    static bool owns(const void*)
    {
      owns_calls++;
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
  using Config =
    StandardConfigClientMeta<NoClientMetaDataProvider, CountingSecondary>;
}

#define SNMALLOC_PROVIDE_OWN_CONFIG
#include <snmalloc/snmalloc.h>

int main()
{
  void* p = snmalloc::libc::malloc(40);
  for (size_t i = 0; i < 1000; i++)
    p = snmalloc::libc::realloc(p, 40 + (i & 7));
  if (CountingSecondary::owns_calls != 0)
  {
    std::cerr << "main-heap realloc asked the secondary allocator "
              << CountingSecondary::owns_calls << " times\n";
    return 1;
  }
  int local = 0;
  if (snmalloc::secondary_owns(&local) || CountingSecondary::owns_calls != 1)
  {
    std::cerr << "foreign pointer did not reach the secondary allocator\n";
    return 1;
  }
  snmalloc::libc::free(p);
  return 0;
}
