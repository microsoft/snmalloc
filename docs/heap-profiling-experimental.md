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
mapping. Lookups are a binary search over an address-sorted index. A
per-1 MiB live-block count filter rejects most other pointers without taking
the lock.
Up to 16 freed mappings (1 MiB) are kept for reuse; the rest are unmapped.

### Benchmark results

Measured with `snmalloc-rs/benches/profile_latency.rs` and
`profile_bench.rs` on an Apple M4 Pro (macOS 26.7, rustc 1.99.1), single
thread, release builds. Every measurement is a fresh process; 10 rounds,
with the design order rotated each round. Values are mean ± 95% CI
(Student t) across rounds. The baseline is this branch with profiling
compiled out. Sampling interval 512 KiB unless stated.

Instructions per operation (hardware counter) and batch latency, where a
batch is 64 allocations then 64 frees. Profiling builds keep frame pointers
for stack walks, so the table also shows profiling compiled out with frame
pointers kept; that alone costs about 1 instruction per malloc and per free.

| design | 32 B malloc | 32 B free | 32 B p99 | 32 B p99.9 | 4 KiB p99 | 4 KiB p99.9 |
|---|---|---|---|---|---|---|
| compiled out | 52.9 ± 0.0 | 43.5 ± 0.0 | 346 ± 74 ns | 471 ± 129 ns | 6.5 ± 1.2 µs | 38 ± 21 µs |
| compiled out, frame pointers | +1.1 ± 0.0 | +1.0 ± 0.0 | 325 ± 56 ns | 467 ± 134 ns | 5.5 ± 0.9 µs | 17 ± 8 µs |
| countdown, main heap | +34.1 ± 0.0 | +28.1 ± 0.0 | 450 ± 12 ns | 625 ± 99 ns | 11.6 ± 2.6 µs | 34 ± 27 µs |
| refill, main heap | +3.2 ± 0.1 | +31.1 ± 0.0 | 375 ± 0 ns | 608 ± 66 ns | 11.2 ± 1.2 µs | 36 ± 22 µs |
| countdown, secondary | +80.1 ± 0.0 | +1.0 ± 0.0 | 671 ± 207 ns | 1188 ± 647 ns | 5.8 ± 1.0 µs | 20 ± 13 µs |
| refill, secondary | +2.3 ± 0.0 | +4.0 ± 0.0 | 333 ± 0 ns | 579 ± 70 ns | 5.4 ± 0.8 µs | 16 ± 9 µs |

- Keeping samples on the main heap adds about 30 instructions to every
  free, because the free path has to check for a sample. Secondary storage
  removes that check.
- With refill sampling the refill makes ordinary calls. Inlined into malloc,
  that made the compiler save five more register pairs on every entry, so
  the refill body is kept out of line when refill sampling is on. The malloc
  fast path is 26 instructions to the first return without profiling and 27
  with refill (the extra one is the frame pointer).
- Countdown sampling still pays a thread-local countdown call on every
  malloc. Moving the secondary allocation out of line shrank its malloc code
  from 221 to 52 instructions to the first return, but saved only about 3
  instructions per call.
- The cost changes by at most 8 instructions as the interval goes from
  4 MiB down to 64 KiB. At 4 KiB (about 8 samples per 1000 allocations)
  refill + secondary costs +58 per malloc and +37 per free.

Criterion throughput, ns per allocation (sampling active):

| design | 32 B batch | 32 B immediate free | mixed sizes | 4 KiB batch |
|---|---|---|---|---|
| compiled out | 3.61 ± 0.13 | 3.15 ± 0.06 | 9.60 ± 0.08 | 56.4 ± 2.2 |
| compiled out, frame pointers | 3.64 ± 0.16 | 3.14 ± 0.05 | 9.59 ± 0.33 | 58.6 ± 3.7 |
| countdown, main heap | 5.44 ± 0.17 | 5.27 ± 0.21 | 12.21 ± 0.65 | 75.2 ± 5.2 |
| refill, main heap | 4.46 ± 0.12 | 4.19 ± 0.19 | 13.00 ± 0.09 | 73.4 ± 3.9 |
| countdown, secondary | 6.40 ± 0.09 | 5.91 ± 0.02 | 13.02 ± 0.04 | 58.0 ± 0.5 |
| refill, secondary | 3.74 ± 0.12 | 3.24 ± 0.14 | 12.85 ± 0.34 | 58.9 ± 1.9 |

Mixed sizes run 16 B to 16 KiB, about one sample per 64-allocation batch,
so they show the cost of taking samples rather than of the fast path.

Peak footprint with 200,000 live 64 B objects (12.2 MiB of data):

| design | 512 KiB interval | 4 KiB interval |
|---|---|---|
| compiled out | 15.0 MiB | – |
| countdown, main heap | 15.4 MiB | 28.2 MiB |
| refill, main heap | 15.4 MiB | 28.3 MiB |
| countdown, secondary | 15.5 MiB | 64.3 MiB |
| refill, secondary | 15.5 MiB | 63.1 MiB |

- The sample-node pool reserves room for 16,384 nodes of 384 B (6 MiB) but
  touches pages only as nodes are first used, so profiling costs about
  0.5 MiB at the default interval.
- Secondary storage maps a page-rounded block per live sample (16 KiB pages
  on this machine), so at a 4 KiB interval it costs about 35 MiB more than
  the main heap. At the default interval that is about 24 live samples, or
  0.4 MiB. tcmalloc also gives each sampled object its own page, so packing
  samples is left until an aggressive interval needs it.
