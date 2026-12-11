package main

import (
	"fmt"
	"os"
)

type node struct {
	value              uint64
	outgoing, incoming map[int]bool
}

type graph map[int]*node

func (g graph) insert(id int) {
	g[id] = &node{uint64(id), make(map[int]bool), make(map[int]bool)}
}

func (g graph) connect(a, b int) {
	g[a].outgoing[b] = true
	g[b].incoming[a] = true
}

func (g graph) remove(id int) {
	n := g[id]
	for b := range n.outgoing {
		delete(g[b].incoming, id)
	}
	for a := range n.incoming {
		delete(g[a].outgoing, id)
	}
	delete(g, id)
}

func (g graph) checksum() uint64 {
	var sum uint64
	for _, n := range g {
		sum += n.value
		for b := range n.outgoing {
			sum += n.value * g[b].value
		}
	}
	return sum
}

func main() {
	if len(os.Args) > 1 && os.Args[1] == "hub" {
		const leaves = 8192
		g := make(graph, leaves+1)
		for i := 1; i <= leaves+1; i++ {
			g.insert(i)
		}
		for i := 0; i < leaves; i++ {
			g.connect(1, i+2)
		}
		built := g.checksum()
		for i := 0; i < leaves; i++ {
			g.remove(2 + (i*4051)%leaves)
		}
		fmt.Println(built, g.checksum())
		return
	}
	const n = 49152
	steps := [...]int{1, 17, 257}
	g := make(graph, n)
	ids := make([]int, n)
	for i := range ids {
		ids[i] = i + 1
		g.insert(ids[i])
	}
	for i := range ids {
		for _, step := range steps {
			g.connect(ids[i], ids[(i+step)%n])
		}
	}
	for i := 0; i < n; i += 3 {
		g.remove(ids[i])
	}
	partial := g.checksum()
	for i := 0; i < n; i += 3 {
		ids[i] += n
		g.insert(ids[i])
	}
	for i := range ids {
		for _, step := range steps {
			j := (i + step) % n
			if i%3 == 0 || j%3 == 0 {
				g.connect(ids[i], ids[j])
			}
		}
	}
	fmt.Println(partial, g.checksum())
}
