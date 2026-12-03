# Experimental refill sampling and secondary sample storage

The implementation is gated by independent build defines:

- `SNMALLOC_PROFILE_REFILL_SAMPLING`
- `SNMALLOC_PROFILE_SECONDARY_STORAGE`
- `SNMALLOC_PROFILE_REFILL_SECONDARY` (enables both)

Every experimental define requires `SNMALLOC_PROFILE`. With all experimental
defines off, the existing per-allocation sampler and profile-slot storage are
unchanged.

## Comparing a live HEAP profile with tcmalloc

Build snmalloc with `SNMALLOC_PROFILE` only: leave
`SNMALLOC_PROFILE_REFILL_SAMPLING`,
`SNMALLOC_PROFILE_SECONDARY_STORAGE`, and
`SNMALLOC_PROFILE_REFILL_SECONDARY` disabled. That comparable path advances
one Poisson countdown with each allocation's requested bytes. Refill sampling
advances by sizeclass bytes and therefore does not represent the same byte
stream.

Run the same workload under each allocator and record both sampling
intervals. snmalloc defaults to 512 KiB, while tcmalloc commonly uses a larger
interval (about 2 MiB). Compare weighted live bytes in the pprof
`inuse_space` view, not raw sample counts:

```sh
go tool pprof -sample_index=inuse_space snmalloc-heap.pb
go tool pprof -sample_index=space tcmalloc-heap.pb
```

The snmalloc profile records `period_type = ("space", "bytes")` and the
active interval. Its live-space estimate is
`weight * allocated_size / requested_size`. tcmalloc divides by
`requested_size + 1` because its sampler debits one extra byte per
allocation; snmalloc's does not.
Stack capture skips the sampler's own frame. In symbolicated pprof output,
leading allocator frames (`snmalloc::`, `snmalloc_rs::`, `snmalloc_sys::`,
`sn_rust_`, and their mangled forms) are removed so the leaf is the
application's allocation site. Inlined functions get one pprof line each,
and allocator functions inlined into application code are dropped too. Every
profile also sets `drop_frames` to the same set, so `go tool pprof` hides
them when it symbolizes the profile itself.

## Alloc: trim the freelist at refill

The refill sampler has one Poisson byte countdown per small sizeclass and a
separate stream for large slow-path allocations. It does not use a global
refill budget. A refill transfers only the ordinary objects before the next
sample. The following allocation reaches `small_refill`, where the combined
variant returns one secondary sample and redraws that class's countdown.
Independent rate-`1 / sampling_rate` processes superpose, so the expected
aggregate sample count remains total allocated sizeclass bytes divided by the
configured sampling rate. This is intentionally not requested-byte sampling:
at refill time the allocator knows the sizeclass of future objects but not
their eventual requested sizes. Workloads with requests substantially below
their sizeclass capacity therefore have a different sampling identity from the
current requested-byte profiler.

`freelist::Builder::close_prefix` detaches a signed prefix and retains all
surplus in the builder. This works with the two-list `random_preserve` builder.
Full close resets tracked length for both randomized and ordinary builders;
otherwise a later append would inherit a stale count and could make slab
`needed_` reach unused prematurely.
`FrontendSlabMetadata::alloc_free_list` reports the exact number transferred,
including the object immediately returned to the current allocation; that
exact count is the sampler debit.

The per-allocation `on_alloc` countdown compiles away in refill mode.

In the refill-only build, a fired node remains pending while the current
main-heap refill object is obtained. The allocator then fills in its address,
sizes, and timestamp, installs the existing `ProfileSlot`, and broadcasts it.
Only ordinary objects transferred behind that sampled return object debit the
newly drawn interval.

Pending main-heap samples survive lazy allocator initialization. Backend
allocation failure cancels and recycles the pending node. During profiler
reentrancy, one ordinary object may pass while a due countdown remains
negative; the next non-reentrant refill retries the sample and preserves the
overshoot in its weight.
Prepared nodes are not inserted into the global live list until their actual
main-heap or secondary address and size fields are complete, so concurrent
snapshots cannot observe a zero-address pending record.

An OOM after a refill decision consumes that experimental sample interval.
The pending node is cancelled without leaking or carrying stale state into the
next allocation; restoring the exact pre-draw Poisson state would require
rollback of sampler PRNG and countdown state.

## Free: put samples in the secondary allocator

`ProfileSecondaryAllocator` reserves mappings directly from the OS. Mappings
remain registered for process lifetime and inactive blocks are reused; they
are never concurrently unmapped. Exact-base ownership, capacity, and free are
looked up under a small allocator-local spin lock. No operation recursively
calls snmalloc.

Secondary configurations use `NoClientMetaDataProvider`, so ordinary owned
frees do not inspect profile slots and alloc/dealloc hooks compile away.
Sample nodes still use the existing process-global `SampledList` and
`NodePool`, including requested/allocated size, interval, weight, thread,
timestamp, and stack.

`SecondaryAllocatorChain` dispatches `deallocate` and `alloc_size` by exact
ownership. GWP-ASan is first when both are enabled. When GWP-ASan takes an
allocation that the profiler had picked, the pending sample is dropped, so
the profile under-counts by GWP-ASan's own (very low) sampling rate. Stacks
captured in the secondary path start inside snmalloc; pprof output names
those frames in `drop_frames`, and the Rust `CallSite` view skips them.
Secondary allocations always take realloc's allocate-copy-free path, even
when the requested size would otherwise remain in the same sizeclass.
`calloc` still zeroes through the normal continuation after the secondary
allocation succeeds.

The secondary-only build retains the current per-allocation countdown but
prepares its decision before allocation, allowing a fired small fast-path
request to be routed to secondary storage without recording a main-heap
allocation first.

## Status

All five builds (profiling off, profiling, refill, secondary, and both) pass
the CMake test suite. The profile tests also pass under ThreadSanitizer in
the profiling and combined builds. CI runs the profiling build's profile
tests under TSan and ASan.

The secondary allocator gives each live sample its own page-rounded OS
mapping. Lookups are a binary search over an address-sorted index, and a
pointer outside the live address range is rejected without taking the lock.
Up to 16 freed mappings (1 MiB) are kept for reuse; the rest are unmapped.

Throughput, tail latency, and memory are measured with
`snmalloc-rs/benches/profile_bench.rs` and `profile_latency.rs`, one variant
per process. Results will be added here once they are re-run on the fixed
build.
