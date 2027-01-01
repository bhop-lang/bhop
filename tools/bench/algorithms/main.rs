use std::hint::black_box;
use std::time::Instant;

fn sequence(mut state: u32) -> [u32; 768] {
    std::array::from_fn(|_| {
        state = state.wrapping_mul(1664525).wrapping_add(1013904223);
        state >> 30
    })
}

fn lcs(a: &[u32], b: &[u32]) -> i32 {
    let mut row = [0; 769];
    for x in a {
        let mut diagonal = 0;
        for (j, y) in b.iter().enumerate() {
            let above = row[j + 1];
            row[j + 1] = if x == y {
                diagonal + 1
            } else {
                row[j].max(above)
            };
            diagonal = above;
        }
    }
    row[b.len()]
}

fn levenshtein(a: &[u32], b: &[u32]) -> i32 {
    let mut row: [i32; 769] = std::array::from_fn(|j| j as i32);
    for (i, x) in a.iter().enumerate() {
        let mut diagonal = row[0];
        row[0] = i as i32 + 1;
        for (j, y) in b.iter().enumerate() {
            let above = row[j + 1];
            row[j + 1] = (diagonal + i32::from(x != y)).min(1 + row[j].min(above));
            diagonal = above;
        }
    }
    row[b.len()]
}

fn smith_waterman(a: &[u32], b: &[u32]) -> i32 {
    let mut row = [0; 769];
    let mut best = 0;
    for x in a {
        let mut diagonal = 0;
        for (j, y) in b.iter().enumerate() {
            let above = row[j + 1];
            let score = diagonal + if x == y { 3 } else { -2 };
            row[j + 1] = 0.max(score).max(row[j].max(above) - 2);
            diagonal = above;
            best = best.max(row[j + 1]);
        }
    }
    best
}

fn knapsack() -> i32 {
    let mut best = [0; 4097];
    for i in 0..192 {
        let weight = 1 + i * 71 % 157;
        let value = (1 + i * 53 % 113) as i32;
        for cap in (weight..best.len()).rev() {
            best[cap] = best[cap].max(best[cap - weight] + value);
        }
    }
    best[4096]
}

fn subset_sum() -> i32 {
    let mut reachable = [false; 8193];
    reachable[0] = true;
    for i in 0..96 {
        let weight = 7 * (1 + i * 31 % 89);
        for cap in (weight..reachable.len()).rev() {
            reachable[cap] |= reachable[cap - weight];
        }
    }
    reachable.iter().filter(|&&hit| hit).count() as i32
}

fn cost(i: usize, j: usize) -> i32 {
    (1 + (i * 43 + j * 79 + i * j * 13) % 97) as i32
}

fn floyd_warshall() -> i32 {
    const N: usize = 96;
    let mut dist: [[i32; N]; N] =
        std::array::from_fn(|i| std::array::from_fn(|j| if i == j { 0 } else { cost(i, j) }));
    for k in 0..N {
        for i in 0..N {
            let via = dist[i][k];
            for j in 0..N {
                dist[i][j] = dist[i][j].min(via + dist[k][j]);
            }
        }
    }
    dist.iter().flatten().sum()
}

fn matrix_chain() -> i32 {
    const N: usize = 112;
    let dim: [i32; N + 1] = std::array::from_fn(|i| (2 + i * 47 % 83) as i32);
    let mut dp = [[0; N]; N];
    for len in 2..=N {
        for i in 0..=N - len {
            let j = i + len - 1;
            dp[i][j] = (i..j)
                .map(|k| dp[i][k] + dp[k + 1][j] + dim[i] * dim[k + 1] * dim[j + 1])
                .min()
                .unwrap();
        }
    }
    dp[0][N - 1]
}

fn held_karp() -> i32 {
    const N: usize = 13;
    const MASKS: usize = 1 << N;
    let mut dp = vec![[1_000_000; N]; MASKS];
    for j in 0..N {
        dp[1 << j][j] = cost(0, j + 1);
    }
    for mask in 1..MASKS {
        for j in 0..N {
            let bit = 1 << j;
            let prev = mask ^ bit;
            if mask & bit == 0 || prev == 0 {
                continue;
            }
            dp[mask][j] = (0..N)
                .filter(|k| prev & (1 << k) != 0)
                .map(|k| dp[prev][k] + cost(k + 1, j + 1))
                .min()
                .unwrap();
        }
    }
    (0..N)
        .map(|j| dp[MASKS - 1][j] + cost(j + 1, 0))
        .min()
        .unwrap()
}

fn primes() -> i32 {
    const N: usize = 250_000;
    let mut composite = [0u8; N + 1];
    let mut p = 2;
    while p * p <= N {
        if composite[p] == 0 {
            for m in (p * p..=N).step_by(p) {
                composite[m] = 1;
            }
        }
        p += 1;
    }
    composite[2..].iter().filter(|&&x| x == 0).count() as i32
}

const WHEEL_RES: [usize; 8] = [1, 7, 11, 13, 17, 19, 23, 29];
const WHEEL_MASK: [u8; 30] = [
    0, 1, 0, 0, 0, 0, 0, 2, 0, 0,
    0, 4, 0, 8, 0, 0, 0, 16, 0, 32,
    0, 0, 0, 64, 0, 0, 0, 0, 0, 128,
];

fn wheel_mark_dense(flags: &mut [u8], masks: &mut [u8; 4096], p: usize) {
    let span = 64 * p;
    masks[..p].fill(0);
    for &r in &WHEEL_RES {
        let prod = p * r;
        masks[prod / 30] |= WHEEL_MASK[prod % 30];
    }
    let mut copied = p;
    while copied < span {
        masks.copy_within(0..copied, copied);
        copied *= 2;
    }
    let end = flags.len();
    let mut offset = 0;
    while offset + span <= end {
        let dst = &mut flags[offset..offset + span];
        for (d, &m) in dst.iter_mut().zip(&masks[..span]) {
            *d |= m;
        }
        offset += span;
    }
    let rem = end - offset;
    for (d, &m) in flags[offset..end].iter_mut().zip(&masks[..rem]) {
        *d |= m;
    }
    flags[p / 30] ^= WHEEL_MASK[p % 30];
}

fn primes_wheel() -> i32 {
    const LIMIT: usize = 1_000_000;
    let nbytes = LIMIT / 30 + 1;
    let mut bits = vec![0u8; nbytes];
    let mut masks = [0u8; 4096];
    bits[0] = 1;
    'outer: for b in 0..nbytes {
        let base_n = 30 * b;
        if (base_n + 1) * (base_n + 1) > LIMIT {
            break;
        }
        for k in 0..8 {
            if (bits[b] & (1u8 << k)) != 0 {
                continue;
            }
            let r_p = WHEEL_RES[k];
            let p = base_n + r_p;
            if p * p > LIMIT {
                break 'outer;
            }
            if p < 64 {
                wheel_mark_dense(&mut bits, &mut masks, p);
            } else {
                for &r_q in &WHEEL_RES {
                    let q = if r_q >= r_p { base_n + r_q } else { base_n + 30 + r_q };
                    let prod = p * q;
                    if prod > LIMIT {
                        continue;
                    }
                    let mask = WHEEL_MASK[prod % 30];
                    let mut idx = prod / 30;
                    while idx < nbytes {
                        bits[idx] |= mask;
                        idx += p;
                    }
                }
            }
        }
    }
    let mut count = 3i32;
    let full = nbytes - 1;
    for &bv in &bits[..full] {
        count += 8 - bv.count_ones() as i32;
    }
    let bv = bits[full];
    let base_n = 30 * full;
    for k in 0..8 {
        let n = base_n + WHEEL_RES[k];
        if n <= LIMIT && (bv & (1u8 << k)) == 0 {
            count += 1;
        }
    }
    count
}

fn queens(cols: u32, left: u32, right: u32) -> i32 {
    const FULL: u32 = 4095;
    if cols == FULL {
        return 1;
    }
    let mut free = FULL & !(cols | left | right);
    let mut count = 0;
    while free != 0 {
        let bit = free & free.wrapping_neg();
        free ^= bit;
        count += queens(cols | bit, (left | bit) << 1, (right | bit) >> 1);
    }
    count
}

const MD5_K: [u32; 64] = [
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
];

const MD5_S: [u32; 64] = [
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
];

fn md5_block(h: &mut [u32; 4], b: &[u8]) {
    let mut m = [0u32; 16];
    for i in 0..16 {
        m[i] = u32::from_le_bytes([b[4 * i], b[4 * i + 1], b[4 * i + 2], b[4 * i + 3]]);
    }
    let (mut a, mut bb, mut c, mut d) = (h[0], h[1], h[2], h[3]);
    for i in 0..64 {
        let (f, g) = if i < 16 {
            ((bb & c) | (!bb & d), i)
        } else if i < 32 {
            ((d & bb) | (!d & c), (5 * i + 1) % 16)
        } else if i < 48 {
            (bb ^ c ^ d, (3 * i + 5) % 16)
        } else {
            (c ^ (bb | !d), (7 * i) % 16)
        };
        let t = d;
        d = c;
        c = bb;
        bb = bb.wrapping_add(
            a.wrapping_add(f)
                .wrapping_add(MD5_K[i])
                .wrapping_add(m[g])
                .rotate_left(MD5_S[i]),
        );
        a = t;
    }
    h[0] = h[0].wrapping_add(a);
    h[1] = h[1].wrapping_add(bb);
    h[2] = h[2].wrapping_add(c);
    h[3] = h[3].wrapping_add(d);
}

struct Md5Hasher {
    h: [u32; 4],
    buf: [u8; 64],
    fill: usize,
    total: u64,
}

impl Md5Hasher {
    fn new() -> Self {
        Self {
            h: [0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476],
            buf: [0u8; 64],
            fill: 0,
            total: 0,
        }
    }

    fn update(&mut self, data: &[u8]) {
        self.total = self.total.wrapping_add(data.len() as u64);
        let mut at = 0;
        if self.fill > 0 {
            while self.fill < 64 && at < data.len() {
                self.buf[self.fill] = data[at];
                self.fill += 1;
                at += 1;
            }
            if self.fill < 64 {
                return;
            }
            let block = self.buf;
            md5_block(&mut self.h, &block);
            self.fill = 0;
        }
        while data.len() - at >= 64 {
            md5_block(&mut self.h, &data[at..at + 64]);
            at += 64;
        }
        while at < data.len() {
            self.buf[self.fill] = data[at];
            self.fill += 1;
            at += 1;
        }
    }

    fn finish(&mut self) -> [u8; 16] {
        let bits = self.total << 3;
        let mut tail = self.buf;
        let mut fill = self.fill;
        tail[fill] = 0x80;
        fill += 1;
        if fill > 56 {
            for b in &mut tail[fill..64] {
                *b = 0;
            }
            md5_block(&mut self.h, &tail);
            fill = 0;
        }
        for b in &mut tail[fill..56] {
            *b = 0;
        }
        tail[56..64].copy_from_slice(&bits.to_le_bytes());
        md5_block(&mut self.h, &tail);
        let mut out = [0u8; 16];
        for i in 0..4 {
            out[4 * i..4 * i + 4].copy_from_slice(&self.h[i].to_le_bytes());
        }
        out
    }
}

fn md5_hash() -> i32 {
    let mut chunk = [0u8; 4096];
    for i in 0..4096 {
        chunk[i] = ((i * 31 + 17) & 0xff) as u8;
    }
    let mut h = Md5Hasher::new();
    for _ in 0..256 {
        h.update(&chunk);
    }
    let out = h.finish();
    (u32::from_le_bytes([out[0], out[1], out[2], out[3]]) & 0x7fff_ffff) as i32
}

fn main() {
    let case = std::env::args().nth(1).expect("expected workload name");
    let a = black_box(sequence(17));
    let b = black_box(sequence(53));
    let start = Instant::now();
    let answer = black_box(match case.as_str() {
        "lcs" => lcs(&a, &b),
        "levenshtein" => levenshtein(&a, &b),
        "smith-waterman" => smith_waterman(&a, &b),
        "knapsack" => knapsack(),
        "subset-sum" => subset_sum(),
        "floyd-warshall" => floyd_warshall(),
        "matrix-chain" => matrix_chain(),
        "held-karp" => held_karp(),
        "primes" => primes(),
        "primes-wheel" => primes_wheel(),
        "n-queens" => queens(0, 0, 0),
        "md5" => md5_hash(),
        _ => panic!("unknown workload"),
    });
    let ns = start.elapsed().as_nanos();
    println!("{answer} {ns}");
}
