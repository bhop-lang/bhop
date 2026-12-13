use blake2::{Blake2b512, Blake2s256};
use hmac::{Hmac, Mac};
use md5::{Digest, Md5};
use sha2::{Sha256, Sha512};
use sha3::Sha3_256;
use std::hint::black_box;
use std::time::Instant;

fn to_hex(bytes: &[u8]) -> String {
    let mut s = String::with_capacity(bytes.len() * 2);
    for &b in bytes {
        use std::fmt::Write;
        let _ = write!(&mut s, "{b:02x}");
    }
    s
}

fn bench_digest<D: Digest>(chunk: &[u8]) -> String {
    let mut h = D::new();
    for _ in 0..256 {
        h.update(chunk);
    }
    to_hex(&h.finalize())
}

fn bench_blake3(chunk: &[u8]) -> String {
    let mut h = blake3::Hasher::new();
    for _ in 0..256 {
        h.update(chunk);
    }
    to_hex(h.finalize().as_bytes())
}

fn bench_hmac_sha256(chunk: &[u8]) -> String {
    type HmacSha256 = Hmac<Sha256>;
    let mut m = HmacSha256::new_from_slice(b"bunnyhopper-hmac-benchmark-key-32").unwrap();
    for _ in 0..256 {
        m.update(chunk);
    }
    to_hex(&m.finalize().into_bytes())
}

fn main() {
    let case = std::env::args().nth(1).expect("expected workload name");
    let mut chunk = [0u8; 4096];
    for i in 0..4096 {
        chunk[i] = ((i * 31 + 17) & 0xff) as u8;
    }
    let chunk = black_box(chunk);
    let start = Instant::now();
    let hex = black_box(match case.as_str() {
        "md5" => bench_digest::<Md5>(&chunk),
        "sha256" => bench_digest::<Sha256>(&chunk),
        "sha512" => bench_digest::<Sha512>(&chunk),
        "sha3-256" => bench_digest::<Sha3_256>(&chunk),
        "blake2b" => bench_digest::<Blake2b512>(&chunk),
        "blake2s" => bench_digest::<Blake2s256>(&chunk),
        "blake3" => bench_blake3(&chunk),
        "hmac-sha256" => bench_hmac_sha256(&chunk),
        _ => panic!("unknown digest workload"),
    });
    let ns = start.elapsed().as_nanos();
    println!("{hex} {ns}");
}
