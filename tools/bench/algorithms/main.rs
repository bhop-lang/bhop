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
        "n-queens" => queens(0, 0, 0),
        _ => panic!("unknown workload"),
    });
    let ns = start.elapsed().as_nanos();
    println!("{answer} {ns}");
}
