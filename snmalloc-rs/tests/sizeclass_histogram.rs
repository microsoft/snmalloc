#![cfg(feature = "stats-full")]

use snmalloc_rs::SnMalloc;
use std::alloc::{GlobalAlloc, Layout};

#[global_allocator]
static ALLOC: SnMalloc = SnMalloc;

const N: usize = 100;

const ALLOC_SIZE: usize = 32;

/// The live count is summed over every thread, so a test thread exiting and
/// freeing a small string can move it by one.  Tests that check exact live
/// deltas use a size class that the test harness does not.
const QUIET_SIZE: usize = 1792;

/// The snapshot sums every thread, so tests that check exact deltas must not
/// run alongside tests that allocate in other threads.
///
/// Secondary-storage builds put sampled objects outside the size classes,
/// where these counters do not see them, so sampling is off while held.
struct Serial {
    _lock: std::sync::MutexGuard<'static, ()>,
    #[cfg(feature = "profile-secondary-storage")]
    rate: u64,
}

fn serial() -> Serial {
    static LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());
    let lock = LOCK.lock().unwrap_or_else(|e| e.into_inner());
    #[cfg(feature = "profile-secondary-storage")]
    let rate = {
        let rate = SnMalloc::sample_interval();
        SnMalloc::set_sample_interval(0);
        rate
    };
    Serial {
        _lock: lock,
        #[cfg(feature = "profile-secondary-storage")]
        rate,
    }
}

#[cfg(feature = "profile-secondary-storage")]
impl Drop for Serial {
    fn drop(&mut self) {
        SnMalloc::set_sample_interval(self.rate);
    }
}

fn dominant_class(before: &[u64], after: &[u64]) -> Option<(usize, u64)> {
    let mut best: Option<(usize, u64)> = None;
    for (i, (b, a)) in before.iter().zip(after.iter()).enumerate() {
        let delta = a.saturating_sub(*b);
        if delta == 0 {
            continue;
        }
        match best {
            None => best = Some((i, delta)),
            Some((_, d)) if delta > d => best = Some((i, delta)),
            _ => {}
        }
    }
    best
}

#[test]
fn cumulative_alloc_per_class_rises() {
    let _serial = serial();
    let alloc = SnMalloc::new();
    let before = SnMalloc::full_stats();

    let layout = Layout::from_size_align(QUIET_SIZE, 16).unwrap();
    let mut ptrs = Vec::with_capacity(N);
    for _ in 0..N {
        let p = unsafe { alloc.alloc(layout) };
        assert!(!p.is_null(), "alloc must succeed");
        ptrs.push(p);
    }

    let after = SnMalloc::full_stats();

    let (sc, alloc_delta) = dominant_class(
        &before.cumulative_alloc_by_class,
        &after.cumulative_alloc_by_class,
    )
    .expect(
        "at least one cumulative_alloc_by_class slot must rise after \
         100 same-size allocations",
    );

    assert!(
        alloc_delta >= N as u64,
        "cumulative_alloc_by_class[{}] delta (={}) must rise by at \
         least N={} after {} allocations of size {}",
        sc,
        alloc_delta,
        N,
        N,
        QUIET_SIZE,
    );

    let live_count_delta =
        after.total_live_count_by_class[sc] - before.total_live_count_by_class[sc];
    assert!(
        live_count_delta >= N as u64,
        "total_live_count_by_class[{}] delta (={}) must rise by at \
         least N={} after {} allocations (no frees yet)",
        sc,
        live_count_delta,
        N,
        N,
    );

    let live_bytes_delta =
        after.total_live_bytes_by_class[sc] - before.total_live_bytes_by_class[sc];
    assert!(
        live_bytes_delta >= (live_count_delta) * QUIET_SIZE as u64,
        "total_live_bytes_by_class[{}] delta (={}) must be >= \
         live_count_delta ({}) * QUIET_SIZE ({})",
        sc,
        live_bytes_delta,
        live_count_delta,
        QUIET_SIZE,
    );

    for p in ptrs.drain(..) {
        unsafe { alloc.dealloc(p, layout) };
    }

    let post_free = SnMalloc::full_stats();

    assert!(
        post_free.cumulative_alloc_by_class[sc] >= after.cumulative_alloc_by_class[sc],
        "cumulative_alloc_by_class[{}] is monotone (after={}, \
         post_free={})",
        sc,
        after.cumulative_alloc_by_class[sc],
        post_free.cumulative_alloc_by_class[sc],
    );

    let dealloc_delta =
        post_free.cumulative_dealloc_by_class[sc] - before.cumulative_dealloc_by_class[sc];
    assert!(
        dealloc_delta >= N as u64,
        "cumulative_dealloc_by_class[{}] delta (={}) must rise by \
         at least N={} after {} frees on the same thread",
        sc,
        dealloc_delta,
        N,
        N,
    );

    assert!(
        post_free.total_live_count_by_class[sc] <= after.total_live_count_by_class[sc],
        "total_live_count_by_class[{}] must not rise after frees \
         (after={}, post_free={})",
        sc,
        after.total_live_count_by_class[sc],
        post_free.total_live_count_by_class[sc],
    );

    let live_drop = after.total_live_count_by_class[sc] - post_free.total_live_count_by_class[sc];
    assert!(
        live_drop >= N as u64,
        "total_live_count_by_class[{}] must drop by at least N={} \
         after {} same-thread frees (after={}, post_free={})",
        sc,
        N,
        N,
        after.total_live_count_by_class[sc],
        post_free.total_live_count_by_class[sc],
    );
}

#[test]
fn cumulative_monotone_invariant_holds() {
    let _serial = serial();
    let alloc = SnMalloc::new();
    let layout = Layout::from_size_align(48, 16).unwrap();
    let mut ptrs = Vec::with_capacity(16);
    for _ in 0..16 {
        let p = unsafe { alloc.alloc(layout) };
        assert!(!p.is_null());
        ptrs.push(p);
    }
    for p in ptrs.drain(..8) {
        unsafe { alloc.dealloc(p, layout) };
    }

    let snap = SnMalloc::full_stats();

    for i in 0..snap.cumulative_alloc_by_class.len() {
        let a = snap.cumulative_alloc_by_class[i];
        let d = snap.cumulative_dealloc_by_class[i];

        assert!(
            a >= d,
            "class {}: cumulative_alloc ({}) must be >= \
             cumulative_dealloc ({})",
            i,
            a,
            d,
        );
    }

    for p in ptrs.drain(..) {
        unsafe { alloc.dealloc(p, layout) };
    }
}

/// Threads that exit must not take their counts with them, so the summed
/// cumulative counters never go backwards between snapshots.
#[test]
fn cumulative_counts_survive_thread_exit() {
    let _serial = serial();
    let stop = std::sync::Arc::new(std::sync::atomic::AtomicBool::new(false));
    let churn = {
        let stop = stop.clone();
        std::thread::spawn(move || {
            while !stop.load(std::sync::atomic::Ordering::Relaxed) {
                std::thread::spawn(|| {
                    let alloc = SnMalloc::new();
                    let layout = Layout::from_size_align(ALLOC_SIZE, 16).unwrap();
                    for _ in 0..64 {
                        let p = unsafe { alloc.alloc(layout) };
                        assert!(!p.is_null());
                        unsafe { alloc.dealloc(p, layout) };
                    }
                })
                .join()
                .unwrap();
            }
        })
    };

    let total =
        |s: &snmalloc_rs::FullAllocStats| -> u64 { s.cumulative_dealloc_by_class.iter().sum() };
    let mut prev = total(&SnMalloc::full_stats());
    let mut went_back = None;
    for _ in 0..20_000 {
        let now = total(&SnMalloc::full_stats());
        if now < prev {
            went_back = Some((prev, now));
            break;
        }
        prev = now;
    }
    stop.store(true, std::sync::atomic::Ordering::Relaxed);
    churn.join().unwrap();

    assert!(
        went_back.is_none(),
        "summed cumulative_dealloc_by_class went backwards: {:?}",
        went_back
    );
}

/// A cross-thread free counts as a free at once, and the owning thread
/// receiving it later must not change the per-class counts.
#[test]
fn cumulative_alloc_stable_across_remote_free() {
    let _serial = serial();
    // A quiet size class (see `QUIET_SIZE`) different from that one.
    const SIZE: usize = 896;
    // Enough bytes to overflow the remote cache, so the frees are sent.
    const COUNT: usize = 2048;
    let layout = Layout::from_size_align(SIZE, 16).unwrap();
    let class_of = |s: &snmalloc_rs::FullAllocStats| -> usize {
        // The class whose live count holds our objects.
        (0..s.total_live_count_by_class.len())
            .find(|&i| {
                s.total_live_count_by_class[i] != 0
                    && s.total_live_bytes_by_class[i] / s.total_live_count_by_class[i]
                        == SIZE as u64
            })
            .expect("a size class for SIZE")
    };

    let (to_main, from_owner) = std::sync::mpsc::channel::<Vec<usize>>();
    let (go, wait) = std::sync::mpsc::channel::<()>();
    let (done, from_done) = std::sync::mpsc::channel::<()>();
    let owner = std::thread::spawn(move || {
        let alloc = SnMalloc::new();
        let ptrs = (0..COUNT)
            .map(|_| unsafe { alloc.alloc(layout) } as usize)
            .collect();
        to_main.send(ptrs).unwrap();
        wait.recv().unwrap();
        // First use of these sizes takes the slow path, which reads the
        // message queue and so receives the remote frees.
        let mut keep = Vec::new();
        for size in [1024usize, 2048, 4096, 8192] {
            let l = Layout::from_size_align(size, 16).unwrap();
            keep.push((unsafe { alloc.alloc(l) }, l));
        }
        for (p, l) in keep {
            unsafe { alloc.dealloc(p, l) };
        }
        done.send(()).unwrap();
        wait.recv().unwrap();
    });

    let ptrs = from_owner.recv().unwrap();
    let allocated = SnMalloc::full_stats();
    let sc = class_of(&allocated);
    std::thread::spawn(move || {
        let alloc = SnMalloc::new();
        for p in ptrs {
            unsafe { alloc.dealloc(p as *mut u8, layout) };
        }
    })
    .join()
    .unwrap();

    let sent = SnMalloc::full_stats();
    go.send(()).unwrap();
    from_done.recv().unwrap();
    let received = SnMalloc::full_stats();
    go.send(()).unwrap();
    owner.join().unwrap();

    assert!(
        received.remote_deallocs >= sent.remote_deallocs
            && received.cross_thread_messages_received > sent.cross_thread_messages_received,
        "owner did not receive the remote frees",
    );
    let live_drop = allocated.total_live_count_by_class[sc] - sent.total_live_count_by_class[sc];
    assert!(
        live_drop >= COUNT as u64,
        "live count of class {} dropped by {} after {} remote frees",
        sc,
        live_drop,
        COUNT,
    );
    assert_eq!(
        received.total_live_count_by_class[sc], sent.total_live_count_by_class[sc],
        "receiving the remote frees changed the live count of class {}",
        sc,
    );
    assert!(
        received.cumulative_alloc_by_class[sc] >= sent.cumulative_alloc_by_class[sc],
        "cumulative_alloc_by_class[{}] fell from {} to {} when the owner \
         received the remote frees",
        sc,
        sent.cumulative_alloc_by_class[sc],
        received.cumulative_alloc_by_class[sc],
    );
}
