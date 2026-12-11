# Scoped references

Ordinary BunnyHopper code uses parameter modes (`x: T`, `x: mut T`, `x: move T`)
rather than reference types. Scoped references (`&T`, `&mut T`) exist for
short-lived borrows returned from lookups or held inside local views/writers.

## Rules

- **Initialize at declaration**: a `&T`, `&mut T`, or struct holding one must
  be initialized when declared and cannot be reassigned (`=`, `swap`, `replace`,
  `take`).
- **Block-scoped**: a scoped value never escapes its block and cannot be stored
  in globals, heap containers (`List`, `Map`, `Box`), `shared fn`, or `spawn`.
- **Return borrows**: a function returning a scoped type borrows only from its
  borrowed, non-temporary inputs (conservatively all of them).
- **Generic parameters**: mark a type parameter `scoped` (`[scoped W: RecordWriter]`)
  to allow callers to instantiate it with a scoped struct.

## Idiomatic usage

```c
fn bump_hit(m: mut Map[str, u64], key: str) {
    if let (v = m.get_mut(key)) {
        *v += 1;
    }
}
```

For map lookups you can also use block methods (`m.with`, `m.update`,
`m.upsert`) or clone out with `maps.get` (`bhopc info Map`, `bhopc info std/maps`).
Full specification: [spec/07-memory.md](../../spec/07-memory.md).
