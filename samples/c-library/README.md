# Exporting a BunnyHopper library to C (header + static & shared libraries)

This sample builds a pure BunnyHopper library (`src/geom.bhop`) with `@export`
functions (spec §13.5), generates a C header (`build/geom.h`), produces both a
static archive (`build/libgeom.a`) and a shared library (`build/libgeom.dylib`
on macOS / `build/libgeom.so` on Linux), and links a plain C11 program
(`c_caller/main.c`) against each.

## Run BunnyHopper unit tests

```sh
cd samples/c-library
bhopc test
```

## Build header + static library and link from C

```sh
cd samples/c-library
bhopc build --emit-lib=static --emit-header build/geom.h
cc -std=c11 -Ibuild c_caller/main.c build/libgeom.a -lm -pthread -o build/caller_static
./build/caller_static
```

## Build shared library and link from C

On macOS:

```sh
cd samples/c-library
bhopc build --emit-lib=shared --emit-header build/geom.h
cc -std=c11 -Ibuild c_caller/main.c -Lbuild -lgeom -Wl,-rpath,@executable_path -o build/caller_shared
./build/caller_shared
```

On Linux:

```sh
cd samples/c-library
bhopc build --emit-lib=shared --emit-header build/geom.h
cc -std=c11 -Ibuild c_caller/main.c -Lbuild -lgeom -Wl,-rpath,'$ORIGIN' -o build/caller_shared
./build/caller_shared
```
