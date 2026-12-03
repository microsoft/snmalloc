#pragma once

// Page mapping for profiler storage. The profiler must not allocate from
// snmalloc, and the PAL cannot return memory to the OS, so it maps pages
// directly.

#include "../ds_core/defines.h"

#include <stddef.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <sys/mman.h>
#  include <unistd.h>
#endif

namespace snmalloc::profile::os
{
  inline size_t page_size() noexcept
  {
    static const size_t size = [] {
#if defined(_WIN32)
      SYSTEM_INFO info;
      ::GetSystemInfo(&info);
      return static_cast<size_t>(info.dwPageSize);
#else
      long result = ::sysconf(_SC_PAGESIZE);
      return result > 0 ? static_cast<size_t>(result) : size_t{4096};
#endif
    }();
    return size;
  }

  /// Zeroed, read-write pages, or nullptr.
  inline void* map(size_t bytes) noexcept
  {
#if defined(_WIN32)
    return ::VirtualAlloc(
      nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    void* p = ::mmap(
      nullptr,
      bytes,
      PROT_READ | PROT_WRITE,
      MAP_PRIVATE | MAP_ANONYMOUS,
      -1,
      0);
    return p == MAP_FAILED ? nullptr : p;
#endif
  }

  /// Unmap part of a mapping. Returns false where that is not supported.
  inline bool unmap_part(void* p, size_t bytes) noexcept
  {
#if defined(_WIN32)
    UNUSED(p, bytes);
    return false;
#else
    return bytes == 0 || ::munmap(p, bytes) == 0;
#endif
  }

  /// Release a whole mapping returned by `map`.
  inline void unmap(void* p, size_t bytes) noexcept
  {
#if defined(_WIN32)
    UNUSED(bytes);
    ::VirtualFree(p, 0, MEM_RELEASE);
#else
    ::munmap(p, bytes);
#endif
  }
} // namespace snmalloc::profile::os
