use regex::Regex;
use std::env;
use std::fs;
use std::time::Instant;

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.len() < 5 {
        panic!("usage: rust-regex-bench MODE PATTERN FILE ITERS");
    }
    let mode = &args[1];
    let pattern = &args[2];
    let file = &args[3];
    let iters: usize = args[4].parse().expect("bad iters");
    let haystack = fs::read_to_string(file).expect("read failed");
    let rx = Regex::new(pattern).expect("compile failed");

    let mut checksum: usize = 0;
    let start = Instant::now();
    match mode.as_str() {
        "is_match" => {
            for _ in 0..iters {
                if rx.is_match(&haystack) {
                    checksum += 1;
                }
            }
        }
        "find_all" => {
            for _ in 0..iters {
                for m in rx.find_iter(&haystack) {
                    checksum += m.len();
                }
            }
        }
        "captures_all" => {
            for _ in 0..iters {
                for c in rx.captures_iter(&haystack) {
                    if let Some(m) = c.get(0) {
                        checksum += m.len();
                    }
                }
            }
        }
        _ => panic!("unknown mode"),
    }
    let ns = start.elapsed().as_nanos();
    println!("{{\"elapsed_ns\":{},\"checksum\":{}}}", ns, checksum);
}
