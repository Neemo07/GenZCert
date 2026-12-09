# GenZCert

**A C++20 certification server and cluster console for a Silkroad Online private
server.** Behaviour-compatible with the original C# implementation — same packet
bytes, wire strings, and SQL — with no third-party code.

![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white)
![Windows](https://img.shields.io/badge/platform-Windows-0078D4?logo=windows&logoColor=white)
![CMake](https://img.shields.io/badge/build-CMake%203.25%2B-064F8C?logo=cmake&logoColor=white)
![Tests](https://img.shields.io/badge/tests-196%20passing-brightgreen)
![Dependencies](https://img.shields.io/badge/dependencies-none-success)

![The cluster dashboard on a live certification graph](docs/screenshots/dashboard-dark.png)

## Overview

GenZCert runs the certification role of a Silkroad Online server cluster and the
console used to watch and drive it, in one process. It is a port of an existing
C# server, so the compatibility surfaces are fixed: packet framing, packet
ordering, wire strings, opcodes, and the SQL the server issues. The recorded
golden fixtures in `tests/golden/` are the parity oracle.

The port is complete through Phase 7 of 8; the release gate has passed. The
current build is version `1.2.0`, and both window titles show it.

| Binary | What it does |
| --- | --- |
| `GenZCert.exe` | Certification server, billing HTTP listener, and the Direct2D cluster dashboard |
| `GenZCertConfigEditor.exe` | Window editor for `Config/Certification.json` and a browser/editor for the certification database |

## Highlights

- **Byte-compatible port.** Framing, the security handshake, opcodes, and the
  acknowledge layout match the recorded C# output, quirks included.
- **No third-party code.** C++20 standard library plus the Windows SDK:
  Winsock2, ODBC, BCrypt, Direct2D, and DirectWrite.
- **Live topology.** The map is built from the graph the protocol handlers
  serve, so the two can never disagree and no second database connection opens.
- **One process, one window.** The server tick loop runs on its own thread while
  the window keeps painting; closing the window shuts both down cleanly.
- **Built-in tooling.** Edit configuration and browse or edit certification
  tables without leaving the product.
- **Pinned by tests.** 196 unit tests, golden fixtures recorded from the C#
  build, and an opt-in live SQL integration test.

## Screenshots

Screenshots use sample data.

### Cluster dashboard

<p align="center">
  <img src="docs/screenshots/dashboard-dark.png" alt="Cluster dashboard, dark theme" width="49%">
  <img src="docs/screenshots/dashboard-light.png" alt="Cluster dashboard, light theme" width="49%">
</p>

One node per certification body, labelled `<body id>-<module name>` and joined to
its certifier by a dotted link. Only bodies the database marks as serving are
shown, so a preallocated `Service = 0` slot never appears. A monitor lights while
its module runs. The strip above the map counts bodies and cords and charts one
sample per second, and the panel below mirrors every log line the process writes.

### Node actions and body list

<p align="center">
  <img src="docs/screenshots/dashboard-node-card.png" alt="Node card with Browse, Start, Stop and Hide" width="49%">
  <img src="docs/screenshots/dashboard-server-page.png" alt="Server bodies page" width="49%">
</p>

Click a node for its machine, module, shard, and division. The Certification
node's card shows only those facts; every other module's card also offers
`Browse`, `Start`, `Stop`, and `Hide` (which reads `Unhide` once its windows are
hidden). `Start` is greyed out while that module runs; `Stop` and `Hide` are
greyed out until it runs. A module opened outside the cluster is picked up on the
next tick: its monitor lights, the card reports `running outside cluster`, and
`Stop`/`Hide` control that process. `Browse` remembers the
executable per module in `Config/Modules.json`; `Start all` launches the cluster
in body-id order, one module every three seconds, and lays the windows out in a
grid. The map's action row also has `Open SMC.exe`, which opens an SMC card with
the same four actions: `Browse` remembers the chosen `SMC.exe` in
`Config/Modules.json`, `Start` falls back to the copy beside the binaries, and
`Hide`/`Unhide` toggles its windows. The `Server` page lists every body with its
certifier.

### Configuration editor

<p align="center">
  <img src="docs/screenshots/editor-configuration.png" alt="Configuration page" width="49%">
  <img src="docs/screenshots/editor-database.png" alt="Certification database browser" width="49%">
</p>

`GenZCertConfigEditor.exe` edits the same file the server reads and can start or
restart `GenZCert.exe`. The `Database` page connects with the values in its own
form, lists the nine certification tables, and shows them in a grid. Cells edit
in place behind a confirmation, and `Add row` / `Edit row` / `Delete row` open a
single modal form:

<p align="center">
  <img src="docs/screenshots/editor-row-form.png" alt="Add row form" width="70%">
</p>

## Quick start

Requirements: Windows 10/11 x64, Visual Studio 2022 (MSVC v143 with the Windows
SDK) or Visual Studio 2019 (MSVC v142; use the `msvc2019-*` presets), and CMake
3.25 or newer. The MinGW preset needs MinGW-w64 and Ninja.

```powershell
# Full matrix: MSVC Debug, MSVC Release, and the MinGW portable core
powershell -ExecutionPolicy Bypass -File build.ps1
```

One preset at a time:

```powershell
cmake --preset msvc-debug
cmake --build --preset msvc-debug
ctest --preset msvc-debug
```

Run the server, then edit `Config\Certification.json` next to the binary:

```powershell
build\msvc-debug\Debug\GenZCert.exe
```

### Copyable build

```powershell
cmake --build --preset msvc-release --target dist
```

`build/msvc-release/dist/` is the whole runnable tree:

```
dist/
  GenZCert.exe
  GenZCertConfigEditor.exe
  Config/Certification.json
```

The source document from `config/Certification.json` is copied in, never the
build tree's edited copy, and the folder is recreated on every run.

## Configuration

The server reads `Config/Certification.json` relative to the working directory.
Field names are unchanged from the C# configuration; only the encoding is JSON:

```json
{
  "CertificationConnectionString": "Data Source=...;Initial Catalog=...;User ID=...;Password=...",
  "OdbcDriver": "ODBC Driver 18 for SQL Server",
  "Billing": {
    "IP": "127.0.0.1",
    "Port": 8080,
    "ConnectionString": "Data Source=...;Initial Catalog=...;User ID=...;Password=...",
    "WhitelistHosts": ["localhost"],
    "WhitelistIPs": ["127.0.0.1"]
  }
}
```

- Both connection strings, `Billing.IP`, and `Billing.Port` are required. The editor
  builds each connection string from a server, a database, and a login type
  (`Windows login`, `SQL login`, or `Remote SQL` with encryption), so none has to be
  typed by hand (PRD D-54).
  `OdbcDriver` is optional at the root and under `Billing`; the whitelists are
  optional arrays.
- Unknown members are ignored. Duplicate members, wrong types, comments, and
  trailing content are rejected with a byte offset and a non-zero exit.
- Credentials are never logged. The connection strings, the billing IP, and each
  whitelist entry may be stored as `dpapi:` + base64 ciphertext (Windows DPAPI,
  current user and machine); plaintext is still accepted. The editor writes them
  encrypted, so the saved file holds no readable credential or host.
- A plain build leaves an existing `Config/Certification.json` alone, so edits
  survive rebuilds. Only the `dist` target recreates its own folder from the
  source document.

`GenZCertConfigEditor.exe` edits the same file and can browse the certification
database. Its shard-maintenance section calls `_UpdateAgentCount`,
`_UpdateShardMaxUser`, and `_UpdateShardName` with bound parameters after
validating the inputs.

## What the server serves

- **Certification protocol** over TCP on
  `CertificationMachine.PrivateIP:CertificationBody.BindPort`, with the original
  security handshake, opcode set, and acknowledge layout.
- **Billing HTTP** (plain HTTP, whitelisted by client address):
  - `GET /billing_serverstate.asp` → `1`
  - `GET /billing_silkdatacall.asp?JID=<int>` → `1:<own>,<gift>,<mileage>,<md5>`,
    or `-2` for a malformed JID. A database failure answers 500 and the
    listener keeps serving.
- **SQL** over ODBC. .NET connection strings are mapped to ODBC keywords
  (`Data Source`→`SERVER`, `Initial Catalog`→`DATABASE`, `User ID`→`UID`,
  `Password`→`PWD`, …); unknown keys are dropped with a warning that never
  prints the value. Without `OdbcDriver`, the first working name of `ODBC Driver
  18`, `17`, `11`, or `SQL Server` is used, and `Encrypt=No` is appended when the
  input names no encryption.

Close the window to stop: the tick loop ends, connections close, the billing
listener stops, and the process exits 0 within about a second. A bad
configuration, unreachable database, or bind conflict is logged into the window
while the demo map stays up.

## Dashboard controls

| Input | Action |
| --- | --- |
| Wheel / zoom pill | Zoom |
| Drag / arrow keys | Pan |
| `F` / pill centre | Re-centre |
| Click a node | Open its action card |
| `F5` | Reload configuration and database |
| `Esc` | Close the card, then the window |
| `Start all` / `Stop all` / `Hide all` | Drive the module processes |

`Reload` re-reads `Config/Certification.json` and the nine certification tables
and republishes the graph without a restart; the previous graph stays in service
if the reload fails. A banner over the map explains the wait and goes when the
server reports the result. The log panel has a search field, a type filter, and a
drawn scroll bar. Click or drag to select log lines; `Ctrl+A` selects all, `Ctrl+C`
or the `Copy` button copies them, and a right-click offers the same (PRD D-55).

`Start` and `Start all` look for each module's `<Module>.exe` next to the dashboard,
then in the folder above it, and use `Browse` only when it is not found; the path
found is remembered in `Config/Modules.json` (PRD D-56).

## Project layout

```
GenZCert/
  config/                    source configuration copied beside the binaries
  database/                  SRO_CERTIFICATION schema and maintenance procedures
  src/common/                portable core: graph, logging, redaction, secrets
  src/common/billing/        MD5, HTTP request parsing, HTTP listener, billing routes
  src/common/config/         JSON parser and the CertificationConfig loader
  src/common/crypto/         Blowfish and the security handshake tables
  src/common/db/             ODBC layer and the SQL graph loader (Windows only)
  src/common/models/         wire models serialized like the C# marshaller
  src/common/net/            packet/security framing (portable) and the TCP transport
  src/common/util/           endian helpers, hex dump, diagnostics
  src/certification/         server application: handlers, listener owner, main
  src/editor/                window config editor and certification-DB browser
  src/gui/                   dashboard layout, graph source, Direct2D window
  tests/                     framework, unit tests, golden fixtures
  docs/screenshots/          the images in this README
```

## Tests

`ctest` runs the unit suite. Golden fixtures in `tests/golden/` are data recorded
from the original C# implementation and are committed with the port; the fixture
generator was removed with the C# tree after the release gate, so the recorded
vectors are the parity oracle now.

The SQL integration test is opt-in: set `SRO_TEST_CONNECTION_STRING` to an
original .NET connection string and it loads a live certification database;
otherwise it reports `SKIPPED` and the rest of the suite runs without SQL Server.
Billing tests use a fake `ISilkDataProvider`, so they never need SQL Server
either. Run a subset with a test-name filter:

```powershell
build\msvc-debug\tests\Debug\GenZCert_tests.exe billing
```

## Compatibility

The compatibility surfaces are packet bytes, packet ordering, wire strings, the
configuration schema, the SQL queries, and the billing HTTP bodies. `PRD.md` §6
maps every used C# source file to its C++ component and phase, and §8 lists the
approved deviations.

## Limitations

- Windows only for the runnable server (Winsock2, ODBC) and for both windows.
  The packet, security, model, config, and billing parsing code is portable C++20
  and builds with the MinGW preset.
- Plain TCP and plain HTTP remain, matching the original trust model; there is
  no TLS, keep-alive, or chunked-body support.
- `Billing.IP` and `CertificationMachine.PrivateIP` must be literal IPv4
  addresses; `*` and `+` are written as `0.0.0.0`.
- Sending a packet before the handshake, other than the expected `0x9000`, is
  rejected, as in the original.
- No real SRO client or production traffic was available; those paths remain
  unverified (see `PRD.md` §9). Module start/stop/hide was exercised with
  stand-in executables.
- The shipped `database/SRO_CERTIFICATION.sql` names the tables its procedures
  use; a database created from an earlier copy fails with `Invalid object name`
  until the script is re-run against it.
- `config/Certification.json` is the tracked placeholder sample. Replace the
  `CHANGE_ME` values and keep database credentials out of source control.

## Rollback

Documentation changes are docs-only. Code rollback is per phase, using the phase
boundaries in `IMPLEMENTATION_PLAN.md`; earlier phases are additive libraries,
so a phase can be dropped without touching the ones before it. The golden
fixtures are committed data and stay valid across any rollback.

## Documentation

- [`PRD.md`](PRD.md) — behavioural contract, parity matrix, and approved deviations
- [`IMPLEMENTATION_PLAN.md`](IMPLEMENTATION_PLAN.md) — phase order and gates
- [`AGENTS.md`](AGENTS.md) — repository rules for contributors
