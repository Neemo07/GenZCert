# C++ Port — Repository Operating Rules

These rules apply to everything in this repository. They supplement, and do not replace,
the shared engineering rules in the user-level `AGENTS.md`.

## 1. Scope and source of truth

- This repository is the `GenZCert` C++20 port of the C# solution that lived here.
- The C# tree (`Replace.Common/`, `Replace.Certification/`, `Database/`,
  `Replace.Certification.sln`) was removed after the Phase 7 release gate and is no
  longer present. Do not recreate it, and do not expect it on disk. The recorded
  fixtures in `tests/golden/` are the parity oracle.
- `PRD.md` is the behavioral contract. `IMPLEMENTATION_PLAN.md` is the approved
  execution order. If code and PRD disagree, stop and resolve the PRD first.
- Protocol bytes, packet ordering, wire strings, and opcode behavior are
  compatibility surfaces. Preserve them exactly, including known quirks listed in
  the PRD. A deliberate deviation must be recorded in `PRD.md` before the code
  lands.

## 2. Dependency and platform policy

- Zero third-party libraries. Use the C++ standard library, the Windows SDK
  (Winsock2, ODBC, BCrypt), and code written in this tree.
- Windows-first. The packet, security, model, config, and MD5 core must stay
  portable C++20; OS-specific code sits behind narrow interfaces.
- Do not add a package manager, vendored dependency, or generated-code tool.

## 3. Build and test

Primary (MSVC):

```powershell
cmake --preset msvc-debug
cmake --build --preset msvc-debug
ctest --preset msvc-debug
```

Portable core check (MinGW):

```powershell
cmake --preset mingw
cmake --build --preset mingw
ctest --preset mingw
```

Or run the whole matrix with `.\build.ps1`. Presets write to `build/<preset>`;
the server binary is `GenZCert.exe` and the test binary is `GenZCert_tests.exe`.

- Warnings are defects. MSVC: `/W4 /permissive-`. GCC/Clang: `-Wall -Wextra -Wpedantic`.
- Every phase gate requires a clean configure, build, and test run with captured
  output. Never report a build or test as passing without running it.

## 4. Code standards

- C++20, RAII, no owning raw pointers, no naked `new`/`delete`.
- Fixed-width integers for anything serialized or read from SQL.
- `enum class` with explicit underlying types and explicit values.
- `nullptr`, `constexpr`, `const` correctness, `[[nodiscard]]` on value-returning
  query functions.
- Headers use `#pragma once`; use `.hpp` and `.cpp`.
- Namespaces: `replace::common`, `replace::certification`.
- Functions stay small and single-purpose. Comments explain *why*, not *what*.
- Strings on the wire and from `varchar` columns are byte strings (Windows-1252
  semantics). Do not reinterpret them as UTF-8.
- Serialize with explicit little-endian helpers. Do not `memcpy` a struct as a
  substitute for an explicit serializer.
- Threads: no exception may escape a thread entry point. Every socket and thread
  has one owner and one shutdown path.
- Logging goes through `replace::common::Logger`; do not use `std::cout` in
  library code.

## 5. Fidelity policy

- Port used behavior, not dead code. The omitted types are listed in `PRD.md`.
- Preserve observed bugs and asymmetries that clients depend on, unless the PRD
  explicitly classifies them as fixed. Never "clean up" a protocol quirk.
- The recorded fixtures in `tests/golden/` are the oracle. Compare bytes against
  them; the C# generator no longer exists, so no fixture may be invented by hand.

## 6. Testing rules

- Every requirement in `PRD.md` maps to a test or an explicit manual check.
- Golden fixtures in `tests/golden/` are recorded C# output, never hand-written.
- Tests use loopback sockets and fake data providers; they must not require a
  live SQL Server. A database integration test may exist but must skip cleanly and
  report why.
- Test failures are never silenced, skipped permanently, or fixed by weakening an
  assertion.

## 7. Definition of done

Before reporting a phase complete:

1. `cmake` configure and build succeeded with the reported compiler.
2. `ctest` ran; the output is quoted, including failures.
3. Golden/parity tests pass for the phase's surface.
4. The changed file list is reviewed; no C# file exists in the tree any more, so
   no C# source or build artifact outside this tree may be reintroduced.
5. `PRD.md` and `README.md` reflect any approved deviation.
6. The report states exactly what was **not** verified (for example: live SQL
   Server, a real SRO client, production traffic).
