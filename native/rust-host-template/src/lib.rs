//! Template for host-side native experiments (Rust).
//!
//! Use this for pieces that are hard to judge from JS alone: value
//! representations, handle tables, queues. It provides a counting allocator
//! (allocation counts matter as much as time) and
//! a JSONL record writer compatible with `npm run compare`.

use std::alloc::{GlobalAlloc, Layout, System};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::Instant;

/// Counts allocation requests and bytes. Install with `#[global_allocator]` in the binary.
pub struct CountingAlloc;

pub static ALLOCS: AtomicU64 = AtomicU64::new(0);
pub static BYTES: AtomicU64 = AtomicU64::new(0);

unsafe impl GlobalAlloc for CountingAlloc {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        ALLOCS.fetch_add(1, Ordering::Relaxed);
        BYTES.fetch_add(layout.size() as u64, Ordering::Relaxed);
        unsafe { System.alloc(layout) }
    }
    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        unsafe { System.dealloc(ptr, layout) }
    }
    unsafe fn realloc(&self, ptr: *mut u8, layout: Layout, new_size: usize) -> *mut u8 {
        ALLOCS.fetch_add(1, Ordering::Relaxed);
        BYTES.fetch_add(new_size as u64, Ordering::Relaxed);
        unsafe { System.realloc(ptr, layout, new_size) }
    }
}

pub struct Measurement {
    pub samples_ms: Vec<f64>,
    pub ops_per_sample: usize,
    pub allocs_per_op: f64,
    pub bytes_per_op: f64,
}

/// Time `samples` batches of `ops` calls after `warmup` batches, counting allocations.
pub fn measure(warmup: usize, samples: usize, ops: usize, mut f: impl FnMut(usize)) -> Measurement {
    for s in 0..warmup {
        for i in 0..ops {
            f(s * ops + i);
        }
    }
    let a0 = ALLOCS.load(Ordering::Relaxed);
    let b0 = BYTES.load(Ordering::Relaxed);
    let mut samples_ms = Vec::with_capacity(samples);
    for s in 0..samples {
        let t = Instant::now();
        for i in 0..ops {
            f((warmup + s) * ops + i);
        }
        samples_ms.push(t.elapsed().as_secs_f64() * 1000.0);
    }
    let total_ops = (samples * ops) as f64;
    // samples_ms was preallocated, so the timed loop adds no allocations of its own.
    Measurement {
        samples_ms,
        ops_per_sample: ops,
        allocs_per_op: (ALLOCS.load(Ordering::Relaxed) - a0) as f64 / total_ops,
        bytes_per_op: (BYTES.load(Ordering::Relaxed) - b0) as f64 / total_ops,
    }
}

/// Minimal JSON line in the shared result schema (latency fields only, no distribution:
/// `npm run compare` recomputes distributions from rawSampleMs).
pub fn record_line(backend: &str, workload: &str, m: &Measurement) -> String {
    let raw: Vec<String> = m.samples_ms.iter().map(|v| format!("{v}")).collect();
    format!(
        concat!(
            "{{\"type\":\"worklets-rewrite-bench\",\"schemaVersion\":1,\"runId\":\"native\",",
            "\"timestamp\":\"\",\"backend\":{{\"name\":\"{}\",\"version\":\"0\"}},",
            "\"environment\":{{\"engine\":\"rust-native\",\"engineVersion\":\"\",\"platform\":\"{}\",\"arch\":\"{}\",",
            "\"cpu\":\"\",\"target\":\"host\",\"buildConfiguration\":\"{}\"}},",
            "\"workload\":{{\"id\":\"{}\",\"kind\":\"latency\",\"description\":\"native host experiment\"}},",
            "\"method\":{{\"warmupSamples\":0,\"samples\":{},\"opsPerSample\":{},\"timer\":\"Instant\"}},",
            "\"msPerOp\":null,\"rawSampleMs\":[{}],",
            "\"metrics\":{{\"allocsPerOp\":{},\"bytesPerOp\":{}}},\"notes\":[]}}"
        ),
        backend,
        std::env::consts::OS,
        std::env::consts::ARCH,
        if cfg!(debug_assertions) { "debug" } else { "release" },
        workload,
        m.samples_ms.len(),
        m.ops_per_sample,
        raw.join(","),
        m.allocs_per_op,
        m.bytes_per_op,
    )
}
