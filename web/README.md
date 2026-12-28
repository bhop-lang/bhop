# BunnyHopper on a web page

`make web` builds a static site into `build/web`: a playground in which the
compiler itself runs in the browser, and a page that calls BunnyHopper functions
from JavaScript. To try it, run

```sh
python3 tools/web/build.py --serve 8000
```

and open <http://localhost:8000/>. Any web server can host the directory.

## Running a program

```sh
bhopc build --target=wasm64-web --opt=3 app.bhop -o app.wasm
```

Serve `app.wasm` with `bhop.mjs`, `numeric.mjs` and `memfs.mjs`:

```js
import { load } from './bhop.mjs';

const program = await load(fetch('app.wasm'), { stdout: (text) => log.append(text) });
const status = await program.run();   // runs `main`
program.exports.add(1, 2);            // calls @export("add")
await program.call('fetch_all', 3);   // for an export that may sleep or wait for tasks
```

Integers of up to 32 bits and floats are JavaScript numbers. 64-bit integers and
pointers are BigInts. `program.allocate(text)` copies text or bytes into the
module, and `program.exports.free` releases it. `program.bytes`, `program.text`
and `program.cstring` read the module's memory.

A panic prints its report to `stderr` and throws an `ExitStatus` with status 101.

`load` takes these options:

| Option | Meaning |
|---|---|
| `stdout`, `stderr` | called with text as it is written; the console by default |
| `stdin` | text, or a function that returns the next piece, or `null` at the end; it may return a promise |
| `imports` | JavaScript functions for the program's own `extern fn` declarations |
| `fs`, `cwd` | the files the program sees, a `MemFs`, and the directory it starts in |
| `stackSwitching` | `false` to do without JavaScript Promise Integration |

`supported()` tells whether the browser has 64-bit WebAssembly memory, and
`hasStackSwitching()` whether waiting tasks can give way to others. The code has
been tested in Chrome 159 and Node 24.

## Running the compiler

`compiler.mjs` wraps the compiler built for wasm64:

```js
import { Compiler, download } from './compiler.mjs';

const compiler = await Compiler.create({ wasm: download('bhopc.wasm.gz'), library: files });
const { ok, wasm, output } = await compiler.build(source);
```

`library` maps the paths of the standard library's sources to their text.
`make web` writes it as `library.json.gz`.

## Tests

`make test-wasm` tests the JavaScript host and what the compiler refuses.
`make conformance-wasm` runs the language's conformance tests on wasm64 under
Node. Those that the target cannot pass are listed in [`known-failures.txt`](../tests/wasm/known-failures.txt).
