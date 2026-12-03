// Links the static C shim and checks that `snmalloc_get_full_stats` reads the
// allocator that the shim's malloc uses.

#include <snmalloc/global/stats_export.h>
#include <stddef.h>
#include <stdio.h>

extern "C" void* sn_malloc(size_t);
extern "C" void sn_free(void*);

int main()
{
  void* ps[1000];
  for (auto& p : ps)
    p = sn_malloc(48);
  for (auto& p : ps)
    sn_free(p);

  snmalloc_full_stats s;
  snmalloc_get_full_stats(&s);
  if (s.bytes_in_use == 0)
  {
    printf("bytes_in_use is 0 after 1000 mallocs\n");
    return 1;
  }
#ifdef SNMALLOC_STATS_BASIC
  if (s.fast_path_allocs + s.slow_path_allocs < 1000)
  {
    printf(
      "only %llu allocs counted for 1000 mallocs\n",
      static_cast<unsigned long long>(s.fast_path_allocs + s.slow_path_allocs));
    return 1;
  }
#endif
  printf("stats_export shim: ok\n");
  return 0;
}
