struct Node {
    let value: UInt64
    var outgoing = Set<Int>()
    var incoming = Set<Int>()
}

struct Graph {
    var nodes = [Int: Node]()

    mutating func insert(_ id: Int) { nodes[id] = Node(value: UInt64(id)) }

    mutating func connect(_ a: Int, _ b: Int) {
        if nodes[a]!.outgoing.insert(b).inserted { nodes[b]!.incoming.insert(a) }
    }

    mutating func remove(_ id: Int) {
        let n = nodes.removeValue(forKey: id)!
        for b in n.outgoing where b != id { nodes[b]!.incoming.remove(id) }
        for a in n.incoming where a != id { nodes[a]!.outgoing.remove(id) }
    }

    func checksum() -> UInt64 {
        var sum: UInt64 = 0
        for n in nodes.values {
            sum += n.value
            for b in n.outgoing { sum += n.value * nodes[b]!.value }
        }
        return sum
    }
}

func hub() {
    let leaves = 8192
    var g = Graph()
    for id in 1...(leaves + 1) { g.insert(id) }
    for i in 0..<leaves { g.connect(1, i + 2) }
    let built = g.checksum()
    for i in 0..<leaves { g.remove(2 + (i * 4051) % leaves) }
    print(built, g.checksum())
}

func ring() {
    let n = 49152
    let steps = [1, 17, 257]
    var g = Graph()
    var ids = Array(1...n)
    for id in ids { g.insert(id) }
    for i in ids.indices {
        for step in steps { g.connect(ids[i], ids[(i + step) % n]) }
    }
    for i in stride(from: 0, to: n, by: 3) { g.remove(ids[i]) }
    let partial = g.checksum()
    for i in stride(from: 0, to: n, by: 3) { ids[i] += n; g.insert(ids[i]) }
    for i in ids.indices {
        for step in steps {
            let j = (i + step) % n
            if i % 3 == 0 || j % 3 == 0 { g.connect(ids[i], ids[j]) }
        }
    }
    print(partial, g.checksum())
}

if CommandLine.arguments.dropFirst().first == "hub" { hub() } else { ring() }
