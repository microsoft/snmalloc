//! Instruction counts and per-batch latency percentiles for each profiling
//! design. Complements `profile_bench`, whose Criterion means hide the rare
//! slow batches where a refill or a sample happens.
//!
//! ```text
//! cargo bench --bench profile_latency [--features <design feature>] -- [instr|latency|rss]
//! ```
//!
//! `SNMALLOC_PROFILE_BENCH_RATE` sets the sampling interval in bytes
//! (default 524288; `0` disables sampling at runtime). Instruction counts
//! use `proc_pid_rusage` and are only reported on macOS.

use std::alloc::{alloc, dealloc, Layout};
use std::hint::black_box;
use std::time::Instant;

use snmalloc_rs::{HeapProfile, SnMalloc};

#[global_allocator]
static GLOBAL: SnMalloc = SnMalloc;

const BATCH: usize = 64;

fn design_label() -> &'static str {
    if !cfg!(feature = "profiling") {
        "compiled-off"
    } else if cfg!(feature = "profile-refill-secondary") {
        "refill-secondary"
    } else if cfg!(feature = "profile-refill-sampling") {
        "refill-main"
    } else if cfg!(feature = "profile-secondary-storage") {
        "countdown-secondary"
    } else {
        "countdown-main"
    }
}

#[cfg(target_os = "macos")]
mod counters {
    use std::os::raw::{c_int, c_void};

    extern "C" {
        fn proc_pid_rusage(pid: c_int, flavor: c_int, buffer: *mut c_void) -> c_int;
    }

    const RUSAGE_INFO_V4: c_int = 4;
    // Offsets in u64 words into `struct rusage_info_v4`: a 16-byte uuid
    // followed by u64 fields.
    const LIFETIME_MAX_PHYS_FOOTPRINT: usize = 2 + 28;
    const INSTRUCTIONS: usize = 2 + 29;

    fn read() -> [u64; 64] {
        let mut buf = [0u64; 64];
        // SAFETY: the buffer is larger than `rusage_info_v4`.
        let rc = unsafe {
            proc_pid_rusage(
                std::process::id() as c_int,
                RUSAGE_INFO_V4,
                buf.as_mut_ptr().cast(),
            )
        };
        assert_eq!(rc, 0, "proc_pid_rusage failed");
        buf
    }

    pub fn instructions() -> Option<u64> {
        Some(read()[INSTRUCTIONS])
    }

    pub fn peak_footprint() -> Option<u64> {
        Some(read()[LIFETIME_MAX_PHYS_FOOTPRINT])
    }
}

#[cfg(not(target_os = "macos"))]
mod counters {
    pub fn instructions() -> Option<u64> {
        None
    }

    pub fn peak_footprint() -> Option<u64> {
        None
    }
}

#[inline(always)]
fn hold_batch(layout: Layout) {
    let mut ptrs = [core::ptr::null_mut::<u8>(); BATCH];
    for p in ptrs.iter_mut() {
        // SAFETY: non-zero layout; freed below with the same layout.
        *p = unsafe { alloc(layout) };
        black_box(*p);
    }
    for p in ptrs.iter() {
        // SAFETY: allocated above with `layout`.
        unsafe { dealloc(*p, layout) };
    }
}

#[inline(always)]
fn empty_batch() {
    let mut ptrs = [core::ptr::null_mut::<u8>(); BATCH];
    for p in ptrs.iter_mut() {
        *p = black_box(core::ptr::null_mut());
    }
    for p in ptrs.iter() {
        black_box(*p);
    }
}

fn instructions_per_op(iters: usize, f: impl Fn()) -> Option<f64> {
    f();
    let before = counters::instructions()?;
    for _ in 0..iters {
        f();
    }
    let after = counters::instructions()?;
    Some((after - before) as f64 / (iters * BATCH) as f64)
}

fn run_instr() {
    const ITERS: usize = 2_000_000;
    let base = instructions_per_op(ITERS, empty_batch);
    for size in [32usize, 4096] {
        let layout = Layout::from_size_align(size, 8).unwrap();
        let total = instructions_per_op(ITERS, || hold_batch(layout));
        if let (Some(t), Some(b)) = (total, base) {
            println!(
                "instr design={} size={} alloc+free={:.2}",
                design_label(),
                size,
                t - b
            );
        } else {
            println!("instr unsupported on this platform");
            return;
        }
    }
}

fn sampled_frees() -> u64 {
    HeapProfile::lifetime_histogram().iter().sum()
}

/// Counts allocation and deallocation separately by reading the counter at
/// each phase boundary, then subtracts the cost of an empty phase.
fn run_split() {
    const N: usize = 4096;
    const ROUNDS: usize = 2000;
    let mut ptrs = vec![core::ptr::null_mut::<u8>(); N];
    let overhead = {
        let mut total = 0;
        for _ in 0..ROUNDS {
            let a = counters::instructions();
            let b = counters::instructions();
            match (a, b) {
                (Some(a), Some(b)) => total += b - a,
                _ => {
                    println!("split unsupported on this platform");
                    return;
                }
            }
        }
        total as f64 / ROUNDS as f64
    };
    for size in [32usize, 4096] {
        let layout = Layout::from_size_align(size, 8).unwrap();
        let (mut ia, mut id) = (0u64, 0u64);
        let s0 = sampled_frees();
        for round in 0..=ROUNDS {
            let t0 = counters::instructions().unwrap();
            for p in ptrs.iter_mut() {
                // SAFETY: non-zero layout; freed below with the same layout.
                *p = unsafe { alloc(layout) };
            }
            let t1 = counters::instructions().unwrap();
            black_box(&ptrs);
            let t2 = counters::instructions().unwrap();
            for p in ptrs.iter() {
                // SAFETY: allocated above with `layout`.
                unsafe { dealloc(*p, layout) };
            }
            let t3 = counters::instructions().unwrap();
            if round > 0 {
                ia += t1 - t0;
                id += t3 - t2;
            }
        }
        let ops = (N * ROUNDS) as f64;
        let per = |x: u64| (x as f64 - overhead * ROUNDS as f64) / ops;
        println!(
            "split design={} size={} alloc={:.2} free={:.2} samples_per_1k_ops={:.3}",
            design_label(),
            size,
            per(ia),
            per(id),
            (sampled_frees() - s0) as f64 * 1000.0 / (ops + N as f64)
        );
    }
}

fn percentile(sorted: &[u64], p: f64) -> u64 {
    let idx = ((sorted.len() as f64 - 1.0) * p).round() as usize;
    sorted[idx]
}

fn run_latency() {
    const BATCHES: usize = 2_000_000;
    for size in [32usize, 4096] {
        let layout = Layout::from_size_align(size, 8).unwrap();
        for _ in 0..10_000 {
            hold_batch(layout);
        }
        let mut ns = Vec::with_capacity(BATCHES);
        for _ in 0..BATCHES {
            let t = Instant::now();
            hold_batch(layout);
            ns.push(t.elapsed().as_nanos() as u64);
        }
        ns.sort_unstable();
        println!(
            "latency design={} size={} p50={} p90={} p99={} p999={} p9999={} max={}",
            design_label(),
            size,
            percentile(&ns, 0.50),
            percentile(&ns, 0.90),
            percentile(&ns, 0.99),
            percentile(&ns, 0.999),
            percentile(&ns, 0.9999),
            ns[ns.len() - 1]
        );
    }
}

fn run_rss() {
    const LIVE: usize = 200_000;
    let layout = Layout::from_size_align(64, 8).unwrap();
    let ptrs: Vec<*mut u8> = (0..LIVE)
        // SAFETY: non-zero layout; freed below.
        .map(|_| unsafe { alloc(layout) })
        .collect();
    black_box(&ptrs);
    let peak = counters::peak_footprint();
    for p in ptrs {
        // SAFETY: allocated above with `layout`.
        unsafe { dealloc(p, layout) };
    }
    match peak {
        Some(b) => println!(
            "rss design={} live={}x64B peak_footprint_kib={}",
            design_label(),
            LIVE,
            b / 1024
        ),
        None => println!("rss unsupported on this platform"),
    }
}

fn main() {
    let rate: usize = std::env::var("SNMALLOC_PROFILE_BENCH_RATE")
        .ok()
        .and_then(|s| s.parse().ok())
        .unwrap_or(524_288);
    SnMalloc::new().set_sampling_rate(rate);

    let mode = std::env::args()
        .skip(1)
        .find(|a| !a.starts_with('-'))
        .unwrap_or_else(|| "all".into());
    match mode.as_str() {
        "instr" => run_instr(),
        "split" => run_split(),
        "latency" => run_latency(),
        // The footprint counter is a process lifetime peak, so `rss` only
        // means something in a process of its own.
        "rss" => run_rss(),
        "all" => {
            run_instr();
            run_split();
            run_latency();
        }
        other => panic!("unknown mode {other}; expected instr, split, latency, rss or all"),
    }
    let freed = sampled_frees();
    println!(
        "samples design={} rate={} sampled_frees={}",
        design_label(),
        rate,
        freed
    );
}
