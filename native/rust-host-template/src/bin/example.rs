//! Example experiment: one heap node per value vs one contiguous buffer.
//! Replace with your own. Run: cargo run --release --bin example >> ../../results/native.jsonl

use std::hint::black_box;
use std::sync::Arc;
use worklets_host_bench_template::{measure, record_line, CountingAlloc};

#[global_allocator]
static GLOBAL: CountingAlloc = CountingAlloc;

const VALUES: usize = 256;

fn main() {
    let per_node = measure(50, 200, 10, |seed| {
        let nodes: Vec<Arc<f64>> = (0..VALUES).map(|i| Arc::new((i + seed) as f64)).collect();
        black_box(nodes);
    });
    println!("{}", record_line("rust-per-node-arc", "native/capture-256-numbers", &per_node));

    let packed = measure(50, 200, 10, |seed| {
        let buf: Vec<f64> = (0..VALUES).map(|i| (i + seed) as f64).collect();
        black_box(buf);
    });
    println!("{}", record_line("rust-packed-buffer", "native/capture-256-numbers", &packed));

    eprintln!(
        "per-node: {:.1} allocs/op, packed: {:.1} allocs/op",
        per_node.allocs_per_op, packed.allocs_per_op
    );
}
