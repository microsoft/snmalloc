#![cfg(feature = "profiling")]

use snmalloc_rs::{HeapProfile, SnMalloc, Weight};
use std::alloc::{GlobalAlloc, Layout};
#[cfg(feature = "symbolicate")]
use std::collections::HashMap;
use std::collections::HashSet;
use std::sync::{Mutex, MutexGuard, OnceLock};

const RATE: usize = 512;
const N_ALLOCS: usize = 5_000;
const SIZE: usize = 64;

fn workload_lock() -> MutexGuard<'static, ()> {
    static LOCK: OnceLock<Mutex<()>> = OnceLock::new();
    LOCK.get_or_init(|| Mutex::new(()))
        .lock()
        .unwrap_or_else(|poison| poison.into_inner())
}

fn run_workload(min_samples: usize) -> (HeapProfile, Box<dyn FnOnce()>) {
    let a = SnMalloc::new();
    let saved = a.sampling_rate();
    a.set_sampling_rate(RATE);

    let layout = Layout::from_size_align(SIZE, 8).expect("valid layout");
    let mut ptrs: Vec<*mut u8> = Vec::with_capacity(N_ALLOCS);
    for _ in 0..N_ALLOCS {
        // SAFETY: layout is non-zero, every pointer is fed back to
        // dealloc in the cleanup closure.
        let p = unsafe { a.alloc(layout) };
        assert!(!p.is_null(), "snmalloc alloc returned NULL");
        ptrs.push(p);
    }

    let snap = a.snapshot();
    assert!(
        snap.len() >= min_samples,
        "expected at least {} samples; got {}.  Increase N_ALLOCS or \
         check the SNMALLOC_PROFILE wiring.",
        min_samples,
        snap.len()
    );

    let cleanup = Box::new(move || {
        let a = SnMalloc::new();
        for p in ptrs {
            // SAFETY: each `p` came from `alloc(layout)` above and
            // has not been freed yet.
            unsafe { a.dealloc(p, layout) };
        }
        a.set_sampling_rate(saved);
    });

    (snap, cleanup)
}

const WIRE_TYPE_VARINT: u32 = 0;
const WIRE_TYPE_LEN: u32 = 2;

fn read_varint(buf: &[u8]) -> (u64, usize) {
    let mut value: u64 = 0;
    let mut shift: u32 = 0;
    for (i, &b) in buf.iter().enumerate() {
        value |= ((b & 0x7f) as u64) << shift;
        if b & 0x80 == 0 {
            return (value, i + 1);
        }
        shift += 7;
        assert!(shift < 64, "varint overflow at offset {}", i);
    }
    panic!("truncated varint");
}

fn walk<F: FnMut(u32, u32, &[u8])>(buf: &[u8], mut visit: F) {
    let mut i: usize = 0;
    while i < buf.len() {
        let (tag, n) = read_varint(&buf[i..]);
        i += n;
        let field = (tag >> 3) as u32;
        let wire = (tag & 0x7) as u32;
        match wire {
            WIRE_TYPE_LEN => {
                let (len, n) = read_varint(&buf[i..]);
                i += n;
                let end = i + len as usize;
                visit(field, wire, &buf[i..end]);
                i = end;
            }
            WIRE_TYPE_VARINT => {
                let start = i;
                let (_v, n) = read_varint(&buf[i..]);
                i += n;
                visit(field, wire, &buf[start..start + n]);
            }
            _ => panic!("unsupported wire type {} for field {}", wire, field),
        }
    }
}

#[derive(Default, Debug)]
struct DecodedProfile {
    sample_type_count: usize,
    sample_count: usize,
    location_count: usize,
    function_count: usize,
    strings: Vec<String>,
    inuse_objects_total: i64,
    inuse_space_total: i64,
    default_sample_type: Option<i64>,
    period_type: Option<(i64, i64)>,
    period: Option<i64>,
    drop_frames: Option<i64>,
}

fn decode_profile(buf: &[u8]) -> DecodedProfile {
    let mut out = DecodedProfile::default();
    walk(buf, |field, wire, payload| match (field, wire) {
        (1, WIRE_TYPE_LEN) => out.sample_type_count += 1,
        (2, WIRE_TYPE_LEN) => {
            out.sample_count += 1;
            let mut values: Vec<i64> = Vec::new();
            walk(payload, |sf, sw, sp| {
                if sf == 2 && sw == WIRE_TYPE_LEN {
                    let mut j = 0usize;
                    while j < sp.len() {
                        let (v, n) = read_varint(&sp[j..]);
                        j += n;
                        values.push(v as i64);
                    }
                }
            });
            if let Some(v) = values.first() {
                out.inuse_objects_total += *v;
            }
            if let Some(v) = values.get(1) {
                out.inuse_space_total += *v;
            }
        }
        (4, WIRE_TYPE_LEN) => out.location_count += 1,
        (5, WIRE_TYPE_LEN) => out.function_count += 1,
        (6, WIRE_TYPE_LEN) => {
            out.strings
                .push(String::from_utf8_lossy(payload).into_owned());
        }
        (11, WIRE_TYPE_LEN) => {
            let mut ids = (0i64, 0i64);
            walk(payload, |pf, pw, pp| {
                if pw == WIRE_TYPE_VARINT {
                    let (v, _) = read_varint(pp);
                    match pf {
                        1 => ids.0 = v as i64,
                        2 => ids.1 = v as i64,
                        _ => {}
                    }
                }
            });
            out.period_type = Some(ids);
        }
        (7, WIRE_TYPE_VARINT) => {
            let (v, _) = read_varint(payload);
            out.drop_frames = Some(v as i64);
        }
        (12, WIRE_TYPE_VARINT) => {
            let (v, _) = read_varint(payload);
            out.period = Some(v as i64);
        }
        (14, WIRE_TYPE_VARINT) => {
            let (v, _) = read_varint(payload);
            out.default_sample_type = Some(v as i64);
        }
        _ => {}
    });
    out
}

#[cfg(feature = "symbolicate")]
/// Every sample's stack as function names: one entry per location,
/// innermost first, each holding that location's lines innermost first.
fn decode_stacks(buf: &[u8]) -> Vec<Vec<Vec<String>>> {
    let mut strings: Vec<String> = Vec::new();
    let mut functions: HashMap<u64, u64> = HashMap::new();
    let mut locations: HashMap<u64, Vec<u64>> = HashMap::new();
    let mut samples: Vec<Vec<u64>> = Vec::new();
    let varint_of = |payload: &[u8]| read_varint(payload).0;
    walk(buf, |field, wire, payload| match (field, wire) {
        (2, WIRE_TYPE_LEN) => {
            let mut ids = Vec::new();
            walk(payload, |sf, sw, sp| {
                if sf == 1 && sw == WIRE_TYPE_LEN {
                    let mut j = 0usize;
                    while j < sp.len() {
                        let (v, n) = read_varint(&sp[j..]);
                        j += n;
                        ids.push(v);
                    }
                }
            });
            samples.push(ids);
        }
        (4, WIRE_TYPE_LEN) => {
            let mut id = 0;
            let mut lines = Vec::new();
            walk(payload, |lf, lw, lp| match (lf, lw) {
                (1, WIRE_TYPE_VARINT) => id = varint_of(lp),
                (4, WIRE_TYPE_LEN) => walk(lp, |f, w, p| {
                    if f == 1 && w == WIRE_TYPE_VARINT {
                        lines.push(varint_of(p));
                    }
                }),
                _ => {}
            });
            locations.insert(id, lines);
        }
        (5, WIRE_TYPE_LEN) => {
            let (mut id, mut name) = (0, 0);
            walk(payload, |ff, fw, fp| match (ff, fw) {
                (1, WIRE_TYPE_VARINT) => id = varint_of(fp),
                (2, WIRE_TYPE_VARINT) => name = varint_of(fp),
                _ => {}
            });
            functions.insert(id, name);
        }
        (6, WIRE_TYPE_LEN) => strings.push(String::from_utf8_lossy(payload).into_owned()),
        _ => {}
    });
    samples
        .iter()
        .map(|ids| {
            ids.iter()
                .map(|id| {
                    locations[id]
                        .iter()
                        .map(|f| strings[functions[f] as usize].clone())
                        .collect()
                })
                .collect()
        })
        .collect()
}

#[test]
fn write_pprof_smoke() {
    let _lock = workload_lock();
    let a = SnMalloc::new();
    if !a.profiling_supported() {
        return;
    }

    let (snap, cleanup) = run_workload(50);

    let mut buf: Vec<u8> = Vec::new();
    snap.write_pprof(&mut buf, Weight::Allocated)
        .expect("Vec<u8> write is infallible");
    assert!(!buf.is_empty(), "pprof bytes unexpectedly empty");

    assert_ne!(
        buf[0], 0x1f,
        "pprof output unexpectedly looks gzipped; first byte = 0x{:02x}",
        buf[0]
    );
    assert_eq!(
        buf[0], 0x0a,
        "expected first byte = 0x0a (field 1 sample_type tag); got 0x{:02x}",
        buf[0]
    );

    let decoded = decode_profile(&buf);
    assert_eq!(
        decoded.sample_type_count, 2,
        "must emit exactly two sample_type axes; got {}",
        decoded.sample_type_count
    );
    assert_eq!(
        decoded.sample_count,
        snap.len(),
        "encoded sample count ({}) must match HeapProfile::len ({})",
        decoded.sample_count,
        snap.len()
    );
    assert!(
        decoded.function_count > 0,
        "must emit at least one Function record"
    );
    assert!(
        decoded.location_count > 0,
        "must emit at least one Location record"
    );
    assert!(!decoded.strings.is_empty());
    assert_eq!(decoded.strings[0], "");
    for needle in &["inuse_objects", "inuse_space", "count", "bytes", "space"] {
        assert!(
            decoded.strings.iter().any(|s| s == needle),
            "string table missing required entry {:?}; got: {:?}",
            needle,
            decoded.strings
        );
    }
    let dst = decoded
        .default_sample_type
        .expect("default_sample_type missing");
    assert_eq!(
        decoded.strings[dst as usize], "inuse_space",
        "default_sample_type must point at \"inuse_space\""
    );
    let (period_type, period_unit) = decoded.period_type.expect("period_type missing");
    assert_eq!(decoded.strings[period_type as usize], "space");
    assert_eq!(decoded.strings[period_unit as usize], "bytes");
    assert_eq!(decoded.period, Some(RATE as i64));
    cleanup();
}

#[test]
fn write_pprof_empty_snapshot() {
    let p = HeapProfile::default();
    assert!(p.is_empty());

    let mut buf: Vec<u8> = Vec::new();
    p.write_pprof(&mut buf, Weight::Allocated)
        .expect("empty profile write is infallible");
    assert!(
        !buf.is_empty(),
        "even an empty Profile must contain the sample_type axes + string \
         table; got zero bytes"
    );

    let decoded = decode_profile(&buf);
    assert_eq!(decoded.sample_count, 0);
    assert_eq!(decoded.location_count, 0);
    assert_eq!(decoded.function_count, 0);
    assert_eq!(decoded.sample_type_count, 2);
    assert!(decoded.default_sample_type.is_some());
    assert!(decoded.strings.iter().any(|s| s == "inuse_space"));
    assert!(decoded.strings.iter().any(|s| s == "inuse_objects"));
    assert!(decoded.period_type.is_some());
    assert_eq!(decoded.period, None);
}

/// Frees the test's objects and restores the sampling rate even when an
/// assertion fails, so later tests do not run at this test's rate.
struct LiveObjects {
    ptrs: Vec<usize>,
    layout: Layout,
    saved_rate: usize,
}

impl Drop for LiveObjects {
    fn drop(&mut self) {
        let a = SnMalloc::new();
        for &p in &self.ptrs {
            // SAFETY: allocated with `layout` and not yet freed.
            unsafe { a.dealloc(p as *mut u8, self.layout) };
        }
        a.set_sampling_rate(self.saved_rate);
    }
}

/// Allocate `n` objects of `size` bytes on a fresh thread at `rate`, then
/// compare the pprof estimates with the live heap they describe. Only
/// samples of these objects are counted, so other live samples in the
/// process do not matter.
fn check_inuse_estimates(size: usize, rate: usize, n: usize) {
    let a = SnMalloc::new();
    let saved_rate = a.sampling_rate();
    a.set_sampling_rate(rate);
    let layout = Layout::from_size_align(size, 8).unwrap();

    // A fresh thread draws its countdowns at `rate`.
    let ptrs: Vec<usize> = std::thread::spawn(move || {
        let a = SnMalloc::new();
        (0..n)
            .map(|_| {
                // SAFETY: non-zero layout; freed by `LiveObjects`.
                let p = unsafe { a.alloc(layout) };
                assert!(!p.is_null());
                p as usize
            })
            .collect()
    })
    .join()
    .unwrap();
    let objects = LiveObjects {
        ptrs,
        layout,
        saved_rate,
    };

    let live: HashSet<usize> = objects.ptrs.iter().copied().collect();
    let samples: Vec<_> = a
        .snapshot()
        .samples()
        .iter()
        .filter(|s| live.contains(&(s.alloc_ptr as usize)))
        .cloned()
        .collect();
    let taken = samples.len();
    let allocated = samples.first().map_or(0, |s| s.allocated_size);
    let snap = HeapProfile::from_samples(samples);

    let mut buf: Vec<u8> = Vec::new();
    snap.write_pprof(&mut buf, Weight::Allocated).unwrap();
    let decoded = decode_profile(&buf);

    // The weight sum has relative SD of about 1/sqrt(samples).
    let expected_samples = (n * size) as f64 / rate as f64;
    let tolerance = 6.0 / expected_samples.sqrt();
    let check = |what: &str, got: f64, want: f64| {
        let ratio = got / want;
        assert!(
            (ratio - 1.0).abs() <= tolerance,
            "{size} B: {what} estimate {got:.0}, live {want:.0} \
             (ratio {ratio:.3}, allowed +/-{tolerance:.3}, {taken} samples)"
        );
    };
    check("objects", decoded.inuse_objects_total as f64, n as f64);
    check(
        "space",
        decoded.inuse_space_total as f64,
        (n * allocated) as f64,
    );
    check(
        "requested bytes",
        snap.total_requested_bytes() as f64,
        (n * size) as f64,
    );
    drop(objects);
}

#[test]
fn pprof_inuse_estimates_match_live_heap() {
    let _lock = workload_lock();
    if !SnMalloc::new().profiling_supported() {
        return;
    }

    // 8 and 40 are not size-class sizes. The 8 B case takes about 6,250
    // samples (12,500 with refill sampling, which debits 16 B objects), so
    // its +/-7.6% bound catches a divisor of `requested_size + 1` (-11%),
    // and stays under the sample pool's 16,384 nodes.
    check_inuse_estimates(8, 1024, 800_000);
    check_inuse_estimates(40, 1024, 100_000);
    check_inuse_estimates(64, 1024, 80_000);
    check_inuse_estimates(4096, 16 * 1024, 20_000);
}

#[cfg(feature = "symbolicate")]
#[inline(never)]
unsafe fn allocation_bridge(a: &SnMalloc, layout: Layout) -> *mut u8 {
    // SAFETY: forwarded unchanged to the caller, which owns the allocation.
    std::hint::black_box(unsafe { a.alloc(layout) })
}

#[cfg(feature = "symbolicate")]
#[inline(never)]
unsafe fn app_alloc(a: &SnMalloc, layout: Layout) -> *mut u8 {
    // SAFETY: forwarded unchanged to the caller, which owns the allocation.
    std::hint::black_box(unsafe { allocation_bridge(a, layout) })
}

#[cfg(feature = "symbolicate")]
#[test]
fn pprof_stack_starts_at_application_allocation_site() {
    let _lock = workload_lock();
    let a = SnMalloc::new();
    if !a.profiling_supported() {
        return;
    }

    let saved = a.sampling_rate();
    a.set_sampling_rate(1);
    let layout = Layout::from_size_align(SIZE, 8).expect("valid layout");
    let mut ptrs = Vec::with_capacity(256);
    for _ in 0..256 {
        // SAFETY: every returned pointer is released below with the same layout.
        let p = unsafe { app_alloc(&a, layout) };
        assert!(!p.is_null());
        ptrs.push(p);
    }

    let profile = a.snapshot();
    let mut buf = Vec::new();
    profile
        .write_pprof(&mut buf, Weight::Allocated)
        .expect("Vec<u8> write is infallible");
    let stacks = decode_stacks(&buf);

    // Other allocations made while sampling is on (the test harness, `ptrs`)
    // are sampled too; only the ones that went through `app_alloc` count.
    let app_stacks: Vec<&Vec<Vec<String>>> = stacks
        .iter()
        .filter(|stack| stack.iter().flatten().any(|f| f.ends_with("app_alloc")))
        .collect();
    assert!(
        app_stacks.len() >= 128,
        "only {} of {} samples reached app_alloc",
        app_stacks.len(),
        stacks.len()
    );
    for stack in app_stacks {
        let leaf = &stack[0][0];
        assert!(
            leaf.ends_with("allocation_bridge"),
            "pprof stack must start at the allocation site, got {leaf:?} in {stack:?}"
        );
    }

    for p in ptrs {
        // SAFETY: each pointer came from app_alloc with this layout.
        unsafe { a.dealloc(p, layout) };
    }
    a.set_sampling_rate(saved);
}
