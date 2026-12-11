#[derive(Default)]
struct Node {
    value: u64,
    outgoing: Vec<usize>,
    incoming: Vec<usize>,
}

type Graph = Vec<Option<Node>>;

fn connect(g: &mut Graph, a: usize, b: usize) {
    let outgoing = &g[a].as_ref().unwrap().outgoing;
    let incoming = &g[b].as_ref().unwrap().incoming;
    let exists = if outgoing.len() <= incoming.len() { outgoing.contains(&b) } else { incoming.contains(&a) };
    if !exists {
        g[a].as_mut().unwrap().outgoing.push(b);
        g[b].as_mut().unwrap().incoming.push(a);
    }
}

fn unlink(keys: &mut Vec<usize>, id: usize) {
    let i = keys.iter().position(|&key| key == id).unwrap();
    keys.swap_remove(i);
}

fn remove(g: &mut Graph, id: usize) {
    let node = g[id].take().unwrap();
    for b in node.outgoing {
        if b != id { unlink(&mut g[b].as_mut().unwrap().incoming, id); }
    }
    for a in node.incoming {
        if a != id { unlink(&mut g[a].as_mut().unwrap().outgoing, id); }
    }
}

fn checksum(g: &Graph) -> u64 {
    g.iter().flatten().map(|n| {
        n.value + n.outgoing.iter().map(|&b| n.value * g[b].as_ref().unwrap().value).sum::<u64>()
    }).sum()
}

fn main() {
    const N: usize = 49152;
    let node = |value| Some(Node { value, ..Node::default() });
    if std::env::args().nth(1).as_deref() == Some("hub") {
        const LEAVES: usize = 8192;
        let mut g: Graph = (1..=LEAVES as u64 + 1).map(node).collect();
        for b in 1..=LEAVES { connect(&mut g, 0, b); }
        let built = checksum(&g);
        for i in 0..LEAVES { remove(&mut g, 1 + (i * 4051) % LEAVES); }
        println!("{} {}", built, checksum(&g));
        return;
    }
    let mut g: Graph = (1..=N as u64).map(node).collect();
    for i in 0..N {
        for step in [1, 17, 257] { connect(&mut g, i, (i + step) % N); }
    }
    for i in (0..N).step_by(3) { remove(&mut g, i); }
    let partial = checksum(&g);
    for i in (0..N).step_by(3) { g[i] = node((N + i + 1) as u64); }
    for i in 0..N {
        for step in [1, 17, 257] {
            let j = (i + step) % N;
            if i % 3 == 0 || j % 3 == 0 { connect(&mut g, i, j); }
        }
    }
    println!("{} {}", partial, checksum(&g));
}
