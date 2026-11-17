# IMPLEMENTATION PLAN — C++20 Port

Companion to `PRD.md`. Work proceeds in phases. Each phase ends with a report
(files, commands, captured results, risks) and an explicit approval before the
next phase starts. Phases 0–7 are complete.

> Historical record. The C# tree and `tests/baseline-sha256.txt` were removed
> after the Phase 7 release gate at the owner's request. References to them below
> describe how each phase was executed, not files that exist today. The fixtures
> in `tests/golden/` are the remaining parity oracle.

Build target: Windows x64, CMake + MSVC (primary), MinGW (portable-core check).
Language: C++20. Dependencies: none beyond the standard library and Windows SDK.

---

## Phase 0 — Baseline, guardrails, skeleton

**Scope**

- Record SHA-256 hashes of all existing C#-tree files into
  `tests/baseline-sha256.txt` so the final gate can prove they are untouched.
- Approve `AGENTS.md`, `PRD.md`, this plan.
- Create the directory skeleton, root `CMakeLists.txt`, `CMakePresets.json`,
  warning flags, CTest wiring, test framework header, `README.md` stub,
  `config/Certification.json` sample with placeholder credentials (JSON since D-16).
- Add `replace::common::Logger`, `util/hex` (hex dump), and `current_function`
  helper (replacement for `Caller.GetMemberName`).
- Portable-only build (`SRO_BUILD_SERVER=OFF`) must configure, build, and run an
  empty smoke test.

**Deliverables**

```
CMakeLists.txt
CMakePresets.json
README.md
config/Certification.json
src/common/log.hpp|.cpp
src/common/util/hex.hpp|.cpp
tests/test_framework.hpp
tests/unit/test_smoke.cpp
tests/baseline-sha256.txt
```

**Acceptance**

- Configure + build succeeds with MSVC, no warnings emitted by the project sources.
- `ctest` runs the smoke test and passes.
- Hash manifest exists and matches the current C# tree.

**Risks:** CMake/Ninja environment mismatch. Mitigation: Visual Studio generator
as the documented primary; MinGW only for core/tests.

**Rollback:** delete the build directories and the added skeleton files.

---

## Phase 1 — C# golden fixtures

**Scope**

- Add `tests/golden-cs/GoldenVectors.cs` + `GoldenVectors.csproj` that compile the
  original security/model sources by relative `Compile Include` (never edited),
  target .NET Framework 4.8, and are built with `dotnet build -c Release`
  (SDK-style `net48`; the legacy `Framework64\v4.0.30319\csc.exe` cannot parse
  the C# 6/7 sources).
- Emit fixtures into `tests/golden/`:
  - `blowfish.txt` — standard vectors plus C# encode/decode output.
  - `security_table.txt` — sample entries (first/last/middle) and a digest.
  - `primitives.txt` — `GenerateValue`, `SetupCountByte`/`GenerateCountByte`
    sequence, `GenerateCheckByte` over fixed buffers, `G_pow_X_mod_P`,
    `KeyTransformValue`.
  - `format_packet.txt` — plain, security-bytes-only, Blowfish-encrypted, and
    encrypted-with-security-bytes frame hex for fixed inputs.
  - `massive.txt` — assembled `0x600D` stream for a payload just below, at, and
    above the 4089-byte chunk boundary.
  - `marshal.txt` — `Marshal.SizeOf` for all nine models and populated record hex.
  - `acknowledge.txt` — full `WriteAcknowledge` bytes for a fixed graph, including
    certification-body-last ordering.
  - `ascii.txt` — `ReadAscii`/`WriteAscii` for ASCII, CP1252 `é`/`€`, empty, and
    long strings.
  - `hexdump.txt` — `HexDump` output for empty, 4-byte, 16-byte, 17-byte and
    offset-slice buffers, including the unflushed-tail quirk.
- Add a generator script `tests/golden-cs/build.ps1` that builds and runs the
  generator and fails on any missing fixture; `-DeterminismCheck` runs it twice
  and compares every SHA-256.
- Commit generated text fixtures; document regeneration in `README.md`.

**Acceptance**

- Generator builds and runs with Framework 4.8; all fixture files are produced.
- Fixtures are deterministic (run twice, compare hashes).
- `Marshal.SizeOf` confirms the sizes in PRD §FR-5 (65/65/291/290/6/559/71/40/17).
- C++ side not yet required to consume them.

**Risks:** private members and nested flag structs need reflection. Mitigation:
the harness may use `BindingFlags.NonPublic` and reflection field offsets; it does
not change the original sources. If a fixture cannot be produced deterministically,
mark that surface "inferred" in the report and replace it with a standard vector,
never a hand-written guess.

**Rollback:** delete `tests/golden-cs/` and `tests/golden/`.

---

## Phase 2 — Core primitives, security, and framing

**Scope**

- `common/crypto/blowfish.*`: P-array/S-boxes, initialize, encipher/decipher,
  encode/decode, output length.
- `common/net/packet.*`: owning byte buffer, write/read scalars (bool, u8/i8,
  u16/i16, u32/i32, u64/i64, float, double), ASCII/CP1252 strings, UTF-16
  strings, byte arrays, marshalled records, `lock`, `position`, `remaining`,
  `length`, `seek`.
- `common/net/transfer_buffer.*`: offset/size view over owned bytes.
- `common/net/security_manager.*`: flags, table generation, count/CRC,
  `G_pow_X_mod_P`, `KeyTransformValue`, both handshake roles, `GenerateSecurity`,
  `ChangeIdentity`, `AddEncryptedPacket`, `Send`, `Recv`, `TransferIncoming`,
  `TransferOutgoing`, `FormatPacket`, massive assembly.
- `common/rng.*`: `IRandomSource`, OS CSPRNG implementation, deterministic test
  source.
- `common/models/*`: packed field definitions, explicit serializer, fixed-string
  truncation, sizes, enums (`ServerBodyState`, `ServerCordState`,
  `ServerCordBindType`, `ServerUpdateType`).
- `common/util/endian.*`: explicit little-endian read/write.

**Tests**

- Blowfish standard vectors + golden.
- Security table samples/digest + golden.
- Primitives sequence + golden.
- `FormatPacket` all modes + golden.
- Massive assembly boundaries + golden.
- Model sizes/populated bytes + golden.
- Read/write scalar and string round trips; ASCII/CP1252 golden; locked-packet
  misuse throws; oversized payload rejected.
- Deterministic server-role handshake: queued `0x5000` flag `0x01`, `0x9000`
  accepted, pre-handshake packet rejected, duplicate `0x9000` rejected.
- Deterministic full-handshake (blowfish + security bytes) parity for both roles.
- Concurrent `Recv`/`TransferOutgoing` smoke under TSan unavailable on Windows:
  stress test with repeated handshakes and packets, assert no crash and stable
  streams.

**Acceptance**

- All phase tests pass under MSVC Debug and Release.
- Golden byte comparisons are exact.
- Portable core builds under MinGW with `SRO_BUILD_SERVER=OFF`.

**Risks:** the largest correctness risk. Gate: no other phase starts until all
golden comparisons pass. Any mismatch is investigated against C# first.

**Rollback:** delete the phase sources/tests; no other phase depends on them yet.

---

## Phase 3 — Models, ODBC, certification graph

**Scope**

- `common/db/connection_string.*`: .NET-to-ODBC mapping, quoting, rejection of
  unknown keys with a warning.
- `common/db/odbc.*`: environment/connection/statement RAII, driver fallback,
  `execute`, `query`, typed column accessors, last-error diagnostics
  (`SQLGetDiagRec`), no password logging.
- `common/certification_manager.*`: load all nine tables, apply runtime relations,
  resolve certification module/body/machine/cords, move body last, set `Blue`,
  expose immutable lists, shard update methods.
- Test seam: `CertificationData` record set applied by both the DB loader and
  tests, so graph logic is testable without SQL Server.
- Fake `IShardStore` for shard updates, plus the real ODBC implementation.

**Tests**

- Connection-string mapping table (each key, quoting, case-insensitivity,
  unknown key warning, integrated security).
- Graph assembly from fixed rows: relations, certification resolution, body-last
  ordering, cord filtering, `Blue` state.
- Missing/duplicate rows produce clear errors; empty list logs Fatal but proceeds.
- Shard update validation: missing shard, empty/whitespace, 32-byte accepted,
  33-byte rejected, max user 0/-1 rejected; memory updates only after store
  success.
- Optional env-gated SQL integration test: skipped and reported if
  `SRO_TEST_CONNECTION_STRING` is absent.

**Acceptance**

- All graph/update tests pass; portable build unaffected.
- No SQL is built by string interpolation for values.

**Risks:** ODBC type/driver variance. Mitigation: column accessors read through
`SQLGetData` with explicit C types and length checks; driver fallback list;
documented encryption default.

**Rollback:** delete DB/graph files; Phase 2 remains intact.

---

## Phase 4 — TCP server lifecycle

**Scope**

- `common/net/iasync_interface.hpp`, `async_context.*`, `async_server.*`.
- Accept thread, per-connection reader thread, writer thread with FIFO queue and
  condition variable, tick registration, shutdown coordination, 8 MiB backlog cap,
  remote endpoint formatting, random connection GUID.
- Loopback test interface implementation.

**Tests**

- Bind to `127.0.0.1:0` (ephemeral), accept two clients concurrently.
- Echo/receive/send ordering; large writes with partial sends; slow reader triggers
  backlog cap and disconnect.
- Client disconnect triggers exactly one `OnDisconnect`; no double cleanup.
- ESC-style shutdown stops accepts, closes clients, joins all threads within a
  bounded time, no crash under repeated start/stop.
- Malformed application callback that throws does not escape the thread.

**Acceptance**

- Stress test with 50 sequential connections and 10 concurrent connections passes
  in Debug and Release.
- Thread joins complete; no leaks reported by Debug CRT where available.

**Risks:** lifetime races. Mitigation: `shared_ptr` state ownership, single close
owner, condition-variable wakeups, stress tests.

**Rollback:** delete network layer; server main not yet wired.

---

## Phase 5 — Certification protocol and server application

**Scope**

- `certification/server_data.*`, `certification/server_interface.*`.
- All FR-8 handlers with exact byte layouts and ordering.
- `certification/main.cpp` wiring: config → logger → DB load → billing start →
  TCP bind → loop (tick, 1 ms sleep, ESC/Ctrl+C) → shutdown.
- Encrypted/massive ack flags preserved from requests where the original does.

**Tests**

- In-process pair of `SecurityManager` peers plus a fake certification graph:
  - `0x5000`/`0x9000`, then `0x2001` success and unknown-module rejection.
  - `0x6003` success with matching module/IP/certifier/bind type; failure when
    each predicate is violated.
  - `0x6005` body and cord request/response bytes, including unknown echo byte and
    entry flags.
  - `0x2005` body update applies; cord update logs only and does not change state.
  - `0x6008` destination mismatch ack; `0x6310` name/max-user success and
    validation failure; `0x631C` produces no reply; unknown embedded opcode still
    acks; unknown top-level only logs.
  - Pre-handshake business packet closes the connection.
- End-to-end loopback run of the actual server binary against a fake graph loaded
  through a test-only startup path, with a real client socket.
- Startup failure tests: bad config, missing config, bad DB, bind conflict.

**Acceptance**

- All protocol tests pass with exact byte comparisons against expected streams.
- Server binary starts with the sample config, fails clearly without a DB, and
  exits cleanly on ESC/Ctrl+C.

**Risks:** handler byte-order mistakes. Mitigation: golden acknowledge fixture,
byte-level assertions per handler, C# side-by-side review.

**Rollback:** delete application layer; core and network remain.

---

## Phase 6 — Billing subsystem

**Scope**

- `common/billing/md5.*` (RFC 1321 implementation).
- `common/billing/http_request.*`: bounded request parser, path, query decoding,
  `TryParse`-compatible integer parsing.
- `common/billing/http_server.*`: serial request loop, 403/500 paths, response
  framing, whitelist resolution.
- `common/billing/billing_manager.*`: account DB open, original silk batch query,
  `SilkData`, `ISilkDataProvider` test seam.
- Handlers: server state, silk data call; original key and checksum format.
- Wire the billing manager and HTTP listener into `certification/main.cpp`; Phase
  5 left that hook open because the subsystem did not exist yet.

**Tests**

- MD5 RFC vectors plus the exact billing checksum string.
- Integer parsing parity: `" 12 "`, `"+12"`, `"-12"`, `"12x"`, overflow, empty.
- Query/path decoding: percent escapes, `+`, missing `JID`, duplicate `JID`
  (joined with `,` like `NameValueCollection`, so `TryParse` fails),
  and uppercase path (case-insensitive match).
- HTTP integration: allow 127.0.0.1, deny other address, server state `1`, silk
  `1:...` with checksum, invalid `-2`, unknown path 500, provider exception 500
  and server still serves the next request.
- Whitelist host resolution failure is logged and does not crash startup.

**Acceptance**

- All billing tests pass over loopback with a fake provider.
- No secret or connection string appears in test logs.

**Rollback:** delete billing files; certification server unaffected.

---

## Phase 7 — Documentation, hardening, release gate

**Scope**

- Complete `README.md`: build, configure, run, endpoints, driver notes, parity
  matrix, deviations, test instructions, known limitations.
- Verify baseline hashes of the C# tree.
- Run full build/test matrix:
  - MSVC Debug + Release, `/W4 /permissive-`.
  - MinGW portable core.
- Optional live SQL test if `SRO_TEST_CONNECTION_STRING` is provided.
- Final 16-point production gate (`vibe-test-gate`): no fake tests, unhappy paths
  covered, no skipped assertions, rollback documented.
- Record what was **not** verified (live DB, real SRO client, production traffic).

**Acceptance**

- All gates pass, or the report explicitly blocks release with reasons.
- `PRD.md` deviation table matches the code.
- C# tree hashes unchanged.

**Rollback:** docs-only changes; code rollback per phase.

---

## Cross-phase rules

- One phase, one logical change set. No opportunistic refactors.
- Every phase report includes: changed files, exact commands, quoted results,
  known failures, remaining risks, next gate.
- If the same failure occurs three times, stop and report instead of looping.
- If a required live system (SQL Server, SRO client) is missing, the test is
  skipped **and reported**, never counted as a pass.
- Golden fixtures are the only source of truth for byte compatibility; do not
  adjust a fixture to match the C++ output.
