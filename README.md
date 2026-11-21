# Single-threaded concurrency

One thread, many waits. A coroutine keeps its stack across a wait. A watcher runs and returns.
API in [include/stc.h](include/stc.h).

Linux, macOS, and Windows, on x64 and arm64.

## Build

```sh
cmake -B build && cmake --build build && ctest --test-dir build
```

On Windows, use Clang:

```sh
cmake -B build -T ClangCL && cmake --build build --config Release && ctest --test-dir build -C Release --output-on-failure
```

See [CMakeLists.txt](CMakeLists.txt) and [tests/CMakeLists.txt](tests/CMakeLists.txt) for
options and dependencies.

## Style

Run the [build](#build) step first when `compile_commands.json` is missing or stale.

`--experimental-custom-checks` is required for `CustomChecks` in `.clang-tidy`.

To fix formatting, rerun the clang-format command below with `-i` in place of
`--dry-run --Werror`.

```sh
clang-format-23 --dry-run --Werror $(find include src examples tests -type f -name '*.[ch]' | sort)
clang-tidy-23 --experimental-custom-checks $(jq -r '.[].file' compile_commands.json | grep -E '/(src|include|tests|examples)/.*\.c$' | grep -v '/_deps/' | sort -u)
```
