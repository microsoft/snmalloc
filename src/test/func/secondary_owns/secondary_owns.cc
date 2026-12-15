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

  // Freed main-heap chunks returned to the backend must neither trip the
  // `!is_backend_owned()` assertion in `is_owned()` nor query the secondary
  // allocator during external-pointer / remaining-bytes / ownership queries.
  constexpr size_t count = snmalloc::MIN_CHUNK_SIZE;
  void* allocs[count];
  for (size_t i = 0; i < count; i++)
    allocs[i] = snmalloc::alloc(snmalloc::MIN_CHUNK_BITS / 2);
  for (size_t i = 1; i < count; i++)
    snmalloc::dealloc(allocs[i]);

  bool saw_backend_owned = false;
  const size_t calls_before = CountingSecondary::owns_calls;
  for (size_t i = 0; i < count; i++)
  {
    if (snmalloc::Config::Backend::template get_metaentry<true>(
          snmalloc::address_cast(allocs[i]))
          .is_backend_owned())
      saw_backend_owned = true;
    (void)snmalloc::external_pointer<snmalloc::Start>(allocs[i]);
    (void)snmalloc::remaining_bytes(allocs[i]);
    if (snmalloc::secondary_owns(allocs[i]))
    {
      std::cerr << "freed main-heap pointer reported as secondary-owned\n";
      return 1;
    }
  }
  if (!saw_backend_owned)
  {
    std::cerr << "expected at least one freed chunk to be backend-owned\n";
    return 1;
  }
  if (CountingSecondary::owns_calls != calls_before)
  {
    std::cerr << "freed main-heap pointer reached the secondary allocator "
              << (CountingSecondary::owns_calls - calls_before) << " times\n";
    return 1;
  }
  snmalloc::dealloc(allocs[0]);
  return 0;
}
