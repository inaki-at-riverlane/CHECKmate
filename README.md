# `CHECKmate`

A `FileCheck` alternative that updates its own `CHECK` lines.

## The name

It delivers checkmate to stale `CHECK` lines - and it's your friendly mate,
doing the boring work for you.

## Why it exists

Updating `CHECK` lines by hand is awful and easy to get wrong. `CHECKmate` runs
your test suite with one extra flag and rewrites the expectations automatically,
leaving only a diff to review. Built in C++ on top of LLVM's support libraries,
so it's fast and fits right into the LLVM toolchain.

## Supported directives

`CHECK:`, `CHECK-NEXT:`, `CHECK-EMPTY:`, `CHECK-NOT:`, `CHECK-LABEL:`,
`CHECK-DAG:` and `CHECK-COUNT-n:`, with `FileCheck`'s pattern syntax:
`{{regex}}` for regular expressions and `[[VAR:regex]]` / `[[VAR]]` to define
and use string variables. The regex engine is LLVM's, and `{{regex}}` holds a
POSIX extended regular expression.

## Build

Builds as an external LLVM project. You need a checkout of LLVM.

```
cmake \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DCMAKE_C_COMPILER=clang \
  -DCMAKE_CXX_COMPILER=clang++ \
  -DLLVM_USE_LINKER=lld \
  -DLLVM_ENABLE_ASSERTIONS=ON \
  -DLLVM_USE_SANITIZER="Address;Undefined" \
  -DLLVM_TARGETS_TO_BUILD=host \
  -DLLVM_EXTERNAL_PROJECTS="CHECKmate" \
  -DLLVM_EXTERNAL_CHECKMATE_SOURCE_DIR="/path/to/CHECKmate" \
  -Bbuild \
  -GNinja \
  -S/path/to/llvm-project/llvm
ninja -C build CHECKmate
```

## Test

Tests live in `test/` and run with `lit`. Each test uses `split-file` to keep
the input and the check file together in a single `.test` file.

```
ninja -C build check-CHECKmate
```

Once the tools are built, run any subset directly:

```
./build/bin/llvm-lit -v test
./build/bin/llvm-lit -v test/CHECK-NEXT/same-line.test
```

## License

Apache-2.0 with LLVM exceptions, the same license as `FileCheck` and the rest
of LLVM. See [LICENSE](LICENSE).

Full disclosure: `CHECKmate` was vibe-coded, without a line-by-line review. It
is possible that much of the code is a hard copy of `FileCheck` or of other
LLVM code, which is why it carries `FileCheck`'s license.
