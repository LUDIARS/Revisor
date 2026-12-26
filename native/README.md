# Revisor native (C++)

The C++ port of Revisor, built beside the Node version. The plan and the stage table are in
[spec/plan/native-migration.md](../spec/plan/native-migration.md). Until the last stage the Node
version (`src/`) stays the one that runs; this directory only adds code.

## Build

Needs CMake 3.25+ (for the presets), a C++23 compiler (MSVC 2022, GCC 13, Clang 18), Ninja on Linux, OpenSSL 3+, and
the `lib/lapilli`, `lib/portus` and `lib/celeritas` submodules
(`git submodule update --init lib/lapilli lib/portus lib/celeritas`). CMake fetches Lorica,
nlohmann_json 3.11.3, the Boost 1.87 headers (Asio, Beast, Regex) and SQLite 3.47.2, each pinned by
commit or SHA-256.

Configure under a UTF-8 locale: Boost's archive holds non-ASCII file names.

```sh
LANG=C.UTF-8 LC_ALL=C.UTF-8 cmake -S native -B native/build --preset ninja-dev
cmake --build native/build
ctest --test-dir native/build --output-on-failure
```

On Windows: `cmake -S native -B native/build -A x64`, then `cmake --build native/build --config Release`.
Presets (`native/CMakePresets.json`): `ninja-dev` builds, `verify` also makes every warning an error
(use it with Clang; CI does the same with MSVC through `-DLUDIARS_CXX_WARNINGS_AS_ERRORS=ON`), and
`fuzz` builds the libFuzzer entries. The compiler settings come from
`cmake/LudiarsCxxBaseline.cmake`, a copy of the one in AIFormat (`cpp/`): change it there and
copy it again, never here. GCC is built without the errors, because its `-Wnull-dereference` reports
the standard library and Boost.

`-DREVISOR_NATIVE_SQLITE=OFF` skips the SQLite download (stages 0-2 do not use it).

## Parity with Node

```sh
npm ci
node native/tests/parity/logic-parity.mjs --bin native/build/revisor-native [--repo <checkout>]...
```

`revisor-native eval` reads a JSON array of `{ "fn": "<module>.<export>", "args": [...] }` and answers
`{ "ok": true, "value": ... }` or `{ "ok": false, "error": { "name", "message" } }` for each. The
parity script feeds the same calls to the Node modules and fails on any difference that is not in
its `KNOWN_DIFFERENCES` list.

## Layout

| Path | What |
| --- | --- |
| `src/common/js_regex.*` | JavaScript RegExp on Boost.Regex over UTF-16 units (see the header for what is translated and what is refused) |
| `src/common/node_process*`, `js_date.*`, `win32_text.*` | What differs per system (platform, pid, executable path, environment), Date texts, UTF-16 for Win32. `<name>_win.cpp` / `<name>_posix.cpp` pairs are chosen in `CMakeLists.txt` |
| `src/logic/*` | Ported pure functions; each file names the Node module it ports |
| `src/tools/eval.*` | The `eval` command |
| `src/tools/revisor_native_main.cpp` | `revisor-native` |
| `tests/<module>/test_<unit>.cpp` | Unit tests (Lapilli's test harness), registered with `revisor_add_test` under the label of their domain (`ctest -L review-gate`) |
| `tests/parity/*.mjs` | Node-vs-C++ checks |

## Domains

Every C++ file starts with `// Domain: <name>`, the domain of `spec/domains/*.domain.json` that owns it.
A ported file goes to the domain of the Node module it replaces. Two domains exist only for the port:
`node-semantics` (JavaScript and Node behaviour, `src/common/`) and `native-parity` (the runners and
scripts that compare both versions). A new file needs its path in exactly one domain's `membership`.
