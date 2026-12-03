#pragma once

#include "../mem/mem.h"
#include "threadalloc.h"

#ifdef SNMALLOC_PROFILE
// Re-included so any translation unit instantiating a wrapper below has the
// hook template definitions available.
#  include "../profile/record.h"
#endif

namespace snmalloc
{
  template<SNMALLOC_CONCEPT(IsConfig) Config_ = Config>
  inline static void cleanup_unused()
  {
    static_assert(
      Config_::Options.AllocIsPoolAllocated,
      "Global cleanup is available only for pool-allocated configurations");
    // Call this periodically to free and coalesce memory allocated by
    // allocators that are not currently in use by any thread.
    // One atomic operation to extract the stack, another to restore it.
    // Handling the message queue for each stack is non-atomic.
    auto* first = AllocPool<Config_>::extract();
    auto* alloc = first;

    if (alloc == nullptr)
      return;

    decltype(alloc) last = alloc;
    while (alloc != nullptr)
    {
      alloc->flush();
      last = alloc;
      alloc = AllocPool<Config_>::extract(alloc);
    }

    AllocPool<Config_>::restore(first, last);
  }

  namespace detail
  {
    template<typename SA>
    auto secondary_lookup(uintptr_t a, uintptr_t& start, size_t& size, int)
      -> decltype(SA::lookup(a, start, size))
    {
      return SA::lookup(a, start, size);
    }

    template<typename SA>
    bool secondary_lookup(uintptr_t, uintptr_t&, size_t&, long)
    {
      return false;
    }

    template<typename SA>
    auto secondary_is_empty(int) -> decltype(SA::debug_is_empty())
    {
      return SA::debug_is_empty();
    }

    template<typename SA>
    bool secondary_is_empty(long)
    {
      return true;
    }

    /**
     * If a secondary allocator that tracks object bounds owns `p`, set
     * `start` and `size` to its object. Main-heap pointers return false
     * after one pagemap read.
     */
    template<SNMALLOC_CONCEPT(IsConfig) Config_>
    SNMALLOC_FAST_PATH_INLINE bool secondary_object(
      address_t p,
      const typename Config_::PagemapEntry& entry,
      address_t& start,
      size_t& size)
    {
      if constexpr (Config_::SecondaryAllocator::pass_through)
      {
        UNUSED(p, entry, start, size);
        return false;
      }
      else
      {
        static_assert(
          sizeof(address_t) == sizeof(uintptr_t),
          "secondary lookup needs address_t to be an integer address");
        uintptr_t s = 0;
        if (
          SNMALLOC_LIKELY(entry.is_owned()) ||
          !secondary_lookup<typename Config_::SecondaryAllocator>(
            static_cast<uintptr_t>(p), s, size, 0))
          return false;
        start = static_cast<address_t>(s);
        return true;
      }
    }
  } // namespace detail

  /**
    If you pass a pointer to a bool, then it returns whether all the
    allocators are empty. If you don't pass a pointer to a bool, then will
    raise an error all the allocators are not empty.
   */
  template<SNMALLOC_CONCEPT(IsConfig) Config_ = Config>
  inline static void debug_check_empty(bool* result = nullptr)
  {
    static_assert(
      Config_::Options.AllocIsPoolAllocated,
      "Global status is available only for pool-allocated configurations");
    // This is a debugging function. It checks that all memory from all
    // allocators has been freed.
    auto* alloc = AllocPool<Config_>::iterate();

#ifdef SNMALLOC_TRACING
    message<1024>("debug check empty: first {}", alloc);
#endif
    bool done = false;
    bool okay = true;

    while (!done)
    {
#ifdef SNMALLOC_TRACING
      message<1024>("debug_check_empty: Check all allocators!");
#endif
      done = true;
      alloc = AllocPool<Config_>::iterate();
      okay = true;

      while (alloc != nullptr)
      {
#ifdef SNMALLOC_TRACING
        message<1024>("debug check empty: {}", alloc);
#endif
        // Check that the allocator has freed all memory.
        // repeat the loop if empty caused message sends.
        if (alloc->debug_is_empty(&okay))
        {
          done = false;
#ifdef SNMALLOC_TRACING
          message<1024>("debug check empty: sent messages {}", alloc);
#endif
        }

#ifdef SNMALLOC_TRACING
        message<1024>("debug check empty: okay = {}", okay);
#endif
        alloc = AllocPool<Config_>::iterate(alloc);
      }
    }

    const bool secondary_okay =
      detail::secondary_is_empty<typename Config_::SecondaryAllocator>(0);
    okay = okay && secondary_okay;

    if (result != nullptr)
    {
      *result = okay;
      return;
    }

    if (!secondary_okay)
      error("debug_check_empty: secondary allocator still has live objects");

    // Redo check so abort is on allocator with allocation left.
    if (!okay)
    {
      alloc = AllocPool<Config_>::iterate();
      while (alloc != nullptr)
      {
        alloc->debug_is_empty(nullptr);
        alloc = AllocPool<Config_>::iterate(alloc);
      }
    }
  }

  template<SNMALLOC_CONCEPT(IsConfig) Config_ = Config>
  inline static void debug_in_use(size_t count)
  {
    static_assert(
      Config_::Options.AllocIsPoolAllocated,
      "Global status is available only for pool-allocated configurations");
    auto alloc = AllocPool<Config_>::iterate();
    while (alloc != nullptr)
    {
      if (alloc->debug_is_in_use())
      {
        if (count == 0)
        {
          error("ERROR: allocator in use.");
        }
        count--;
      }
      alloc = AllocPool<Config_>::iterate(alloc);
    }

    if (count != 0)
    {
      error("Error: two few allocators in use.");
    }
  }

  /**
   * Returns the number of remaining bytes in an object.
   *
   * auto p = (char*)malloc(size)
   * remaining_bytes(p + n) == size - n     provided n < size
   */
  template<SNMALLOC_CONCEPT(IsConfig) Config_ = Config>
  size_t SNMALLOC_FAST_PATH_INLINE remaining_bytes(address_t p)
  {
    const auto& entry = Config_::Backend::template get_metaentry<true>(p);
    address_t start;
    size_t size;
    if (detail::secondary_object<Config_>(p, entry, start, size))
      return start + size - p;

    auto sizeclass = entry.get_sizeclass();
    return snmalloc::remaining_bytes(sizeclass, p);
  }

  template<SNMALLOC_CONCEPT(IsConfig) Config_ = Config>
  size_t SNMALLOC_FAST_PATH_INLINE remaining_bytes(const void* p)
  {
    return remaining_bytes(address_cast(p));
  }

  /**
   * Returns the byte offset into an object.
   *
   * auto p = (char*)malloc(size)
   * index_in_object(p + n) == n     provided n < size
   */
  template<SNMALLOC_CONCEPT(IsConfig) Config_ = Config>
  static inline size_t index_in_object(address_t p)
  {
    const auto& entry = Config_::Backend::template get_metaentry<true>(p);
    address_t start;
    size_t size;
    if (detail::secondary_object<Config_>(p, entry, start, size))
      return p - start;

    auto sizeclass = entry.get_sizeclass();
    return snmalloc::index_in_object(sizeclass, p);
  }

  enum Boundary
  {
    /**
     * The location of the first byte of this allocation.
     */
    Start,
    /**
     * The location of the last byte of the allocation.
     */
    End,
    /**
     * The location one past the end of the allocation.  This is mostly useful
     * for bounds checking, where anything less than this value is safe.
     */
    OnePastEnd
  };

  /**
   * Returns the Start/End of an object allocated by this allocator
   *
   * It is valid to pass any pointer, if the object was not allocated
   * by this allocator, then it give the start and end as the whole of
   * the potential pointer space.
   */
  template<
    Boundary location = Start,
    SNMALLOC_CONCEPT(IsConfig) Config_ = Config>
  inline static void* external_pointer(void* p)
  {
    /*
     * Note that:
     * * each case uses `pointer_offset`, so that on CHERI, our behaviour is
     *   monotone with respect to the capability `p`.
     *
     * * the returned pointer could be outside the CHERI bounds of `p`, and
     *   thus not something that can be followed.
     *
     * * we don't use capptr_from_client()/capptr_reveal(), to avoid the
     *   syntactic clutter.  By inspection, `p` flows only to address_cast
     *   and pointer_offset, and so there's no risk that we follow or act
     *   to amplify the rights carried by `p`.
     */
    if constexpr (location == Start)
    {
      size_t index = index_in_object<Config_>(address_cast(p));
      return pointer_offset(p, 0 - index);
    }
    else if constexpr (location == End)
    {
      return pointer_offset(p, remaining_bytes(address_cast(p)) - 1);
    }
    else
    {
      return pointer_offset(p, remaining_bytes(address_cast(p)));
    }
  }

  /**
   * @brief Get the client meta data for the snmalloc allocation covering this
   * pointer.
   */
  template<SNMALLOC_CONCEPT(IsConfig) Config_ = Config>
  typename Config_::ClientMeta::DataRef get_client_meta_data(void* p)
  {
    const auto& entry = Config_::Backend::get_metaentry(address_cast(p));

    size_t index = slab_index(entry.get_sizeclass(), address_cast(p));

    auto* meta_slab = entry.get_slab_metadata();

    if (SNMALLOC_UNLIKELY(entry.is_backend_owned()))
    {
      error("Cannot access meta-data for write for freed memory!");
    }

    if (SNMALLOC_UNLIKELY(meta_slab == nullptr))
    {
      error(
        "Cannot access meta-data for non-snmalloc object in writable form!");
    }

    return meta_slab->get_meta_for_object(index);
  }

  /**
   * @brief Get the client meta data for the snmalloc allocation covering this
   * pointer.
   */
  template<SNMALLOC_CONCEPT(IsConfig) Config_ = Config>
  stl::add_const_t<typename Config_::ClientMeta::DataRef>
  get_client_meta_data_const(void* p)
  {
    const auto& entry =
      Config_::Backend::template get_metaentry<true>(address_cast(p));

    size_t index = slab_index(entry.get_sizeclass(), address_cast(p));

    auto* meta_slab = entry.get_slab_metadata();

    if (SNMALLOC_UNLIKELY((meta_slab == nullptr) || (entry.is_backend_owned())))
    {
      static typename Config_::ClientMeta::StorageType null_meta_store{};
      return Config_::ClientMeta::get(&null_meta_store, 0);
    }

    return meta_slab->get_meta_for_object(index);
  }

  /**
   * @brief Checks that the supplied size of the allocation matches the size
   * snmalloc believes the allocation is.  Only performs the check if
   *     mitigations(sanity_checks)
   * is enabled.
   */
  template<SNMALLOC_CONCEPT(IsConfig) Config_ = Config>
  SNMALLOC_FAST_PATH_INLINE void check_size(void* p, size_t size)
  {
    if constexpr (mitigations(sanity_checks))
    {
      const auto& entry = Config_::Backend::get_metaentry(address_cast(p));
      if (!entry.is_owned())
        return;
      size = size == 0 ? 1 : size;
      auto sc = size_to_sizeclass_full(size);
      auto pm_sc = entry.get_sizeclass();
      auto rsize = sizeclass_full_to_size(sc);
      auto pm_size = sizeclass_full_to_size(pm_sc);
      snmalloc_check_client(
        mitigations(sanity_checks),
        (sc == pm_sc) || (p == nullptr),
        "Dealloc rounded size mismatch: {} != {}",
        rsize,
        pm_size);
    }
    else
      UNUSED(p, size);
  }

  template<SNMALLOC_CONCEPT(IsConfig) Config_ = Config>
  SNMALLOC_FAST_PATH_INLINE bool secondary_owns(const void* p)
  {
    if constexpr (Config_::SecondaryAllocator::pass_through)
    {
      UNUSED(p);
      return false;
    }
    else
    {
      // Main-heap pointers never belong to the secondary allocator.
      if (
        p == nullptr ||
        Config_::Backend::template get_metaentry<true>(address_cast(p))
          .is_owned())
        return false;
      return Config_::SecondaryAllocator::owns(p);
    }
  }

  template<SNMALLOC_CONCEPT(IsConfig) Config_ = Config>
  SNMALLOC_FAST_PATH_INLINE size_t alloc_size(const void* p_raw)
  {
    const auto& entry = Config_::Backend::get_metaentry(address_cast(p_raw));

    if (SNMALLOC_UNLIKELY(
          !Config_::SecondaryAllocator::pass_through && !entry.is_owned() &&
          p_raw != nullptr))
      return Config_::SecondaryAllocator::alloc_size(p_raw);
    // TODO What's the domestication policy here?  At the moment we just
    // probe the pagemap with the raw address, without checks.  There could
    // be implicit domestication through the `Config::Pagemap` or
    // we could just leave well enough alone.

    // Note that alloc_size should return 0 for nullptr.
    // Other than nullptr, we know the system will be initialised as it must
    // be called with something we have already allocated.
    //
    // To handle this case we require the uninitialised pagemap contain an
    // entry for the first chunk of memory, that states it represents a
    // large object, so we can pull the check for null off the fast path.

    return sizeclass_full_to_size(entry.get_sizeclass());
  }

  template<size_t size, typename Conts = Uninit, size_t align = 1>
  SNMALLOC_FAST_PATH_INLINE void* alloc()
  {
    constexpr size_t sz = aligned_size(align, size);
    profile::prepare_alloc<Config>(sz, sz);
    void* p;
    if constexpr (is_small_sizeclass(sz))
    {
      constexpr auto sc = size_to_sizeclass_const(sz);
      p = ThreadAlloc::get().template alloc<Conts, ThreadAlloc::CheckInit>(sc);
    }
    else
    {
      p = ThreadAlloc::get().template alloc<Conts, ThreadAlloc::CheckInit>(sz);
    }
    // Every public alloc entry point runs through one of the wrappers in this
    // file, so a hook per wrapper covers them all. It runs after the inner
    // alloc so `p` and its pagemap entry are valid. No-op when profiling is
    // disabled.
    profile::on_alloc<Config>(p, sz, sz);
    return p;
  }

  template<typename Conts = Uninit, size_t align = 1>
  SNMALLOC_FAST_PATH_INLINE void* alloc(size_t size)
  {
    const size_t sz = aligned_size(align, size);
    profile::prepare_alloc<Config>(size, sz);
    void* p = ThreadAlloc::get().alloc<Conts, ThreadAlloc::CheckInit>(sz);
    profile::on_alloc<Config>(p, size, sz);
    return p;
  }

  /**
   * Allocate a block for a known small sizeclass.
   * The sizeclass can be computed at compile time with size_to_sizeclass_const.
   */
  template<typename Conts = Uninit>
  SNMALLOC_FAST_PATH_INLINE void* alloc(smallsizeclass_t sizeclass)
  {
    const size_t sz = sizeclass_to_size(sizeclass);
    profile::prepare_alloc<Config>(sz, sz);
    void* p = ThreadAlloc::get().template alloc<Conts, ThreadAlloc::CheckInit>(
      sizeclass);
    profile::on_alloc<Config>(p, sz, sz);
    return p;
  }

  template<typename Conts = Uninit>
  SNMALLOC_FAST_PATH_INLINE void* alloc_aligned(size_t align, size_t size)
  {
    const size_t sz = aligned_size(align, size);
    profile::prepare_alloc<Config>(size, sz);
    void* p = ThreadAlloc::get().alloc<Conts, ThreadAlloc::CheckInit>(sz);
    profile::on_alloc<Config>(p, size, sz);
    return p;
  }

  SNMALLOC_API void dealloc(void* p)
  {
    ThreadAlloc::get().dealloc<ThreadAlloc::CheckInit>(p);
  }

  SNMALLOC_API void dealloc(void* p, size_t size)
  {
    check_size(p, size);
    ThreadAlloc::get().dealloc<ThreadAlloc::CheckInit>(p);
  }

  template<size_t size>
  SNMALLOC_FAST_PATH_INLINE void dealloc(void* p)
  {
    check_size(p, size);
    ThreadAlloc::get().dealloc<ThreadAlloc::CheckInit>(p);
  }

  SNMALLOC_API void dealloc(void* p, size_t size, size_t align)
  {
    auto rsize = aligned_size(align, size);
    check_size(p, rsize);
    ThreadAlloc::get().dealloc<ThreadAlloc::CheckInit>(p);
  }

  SNMALLOC_API void debug_teardown()
  {
    return ThreadAlloc::teardown();
  }

  template<SNMALLOC_CONCEPT(IsConfig) Config_ = Config>
  SNMALLOC_FAST_PATH_INLINE bool is_owned(void* p)
  {
    const auto& entry = Config_::Backend::get_metaentry(address_cast(p));
    return entry.is_owned();
  }
} // namespace snmalloc
