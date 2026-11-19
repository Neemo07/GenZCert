# GenZCert — C++20 certification server

Behavior-compatible C++20 rewrite of the C# certification server. Zero
third-party dependencies: standard library plus the Windows SDK.

Status: Phase 7 of 8 complete — release gate passed. Blowfish, packet, transfer
buffer, models, RNG,
the full security/framing layer (`security_manager`), the .NET-to-ODBC connection
string mapping, the ODBC connection/cursor layer, the certification graph
(`certification_manager`) with golden acknowledge parity, the TCP transport
(`async_server`: accept loop, per-connection reader/writer threads, tick
dispatch, bounded send/receive backlogs), the configuration loader
(`common/config`), every certification protocol handler (`server_interface`),
the billing subsystem (`common/billing`: MD5, HTTP request parser, serial HTTP
listener, whitelist, `billing_serverstate.asp` and `billing_silkdatacall.asp`),
and the runnable `GenZCert` binary. `GenZCertConfigEditor.exe` adds a window
editor for the configuration and an overview of the certification database that
can also update a single cell. See
`PRD.md` for the behavioral contract and `IMPLEMENTATION_PLAN.md` for phase order
and gates.

## Build

One script runs the whole matrix (Debug, Release, MinGW) and stops at the first
failure:

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
powershell -ExecutionPolicy Bypass -File build.ps1 -Target debug -SkipTests
powershell -ExecutionPolicy Bypass -File build.ps1 -Target release
```

Manual equivalent for one target:

```powershell
cmake --preset msvc-debug
cmake --build --preset msvc-debug
ctest --preset msvc-debug
```

Presets write to `build/<preset>` (for example `build/msvc-debug`). The folder
holding the binaries holds the two executables and `Config/` and nothing else:
static libraries and symbol files go to `build/<preset>/obj/<config>/`, because
they are link-time intermediates and nothing at run time reads them (PRD D-38).

### Copyable output

```powershell
cmake --build --preset msvc-release --target dist
```

stages `build/msvc-release/dist/`:

```
dist/
  GenZCert.exe
  GenZCertConfigEditor.exe
  Config/Certification.json
```

That is the whole runnable tree. The step copies the sample document from
`config/Certification.json`, not the build tree's copy, so an operator's edited
file with DPAPI blobs and its `.bak-*` siblings never travel with a build. The
folder is deleted and recreated on every run, so nothing from an older build
survives.

Portable core only (no Winsock/ODBC):

```powershell
cmake --preset mingw
cmake --build --preset mingw
ctest --preset mingw
```

## Layout

```
GenZCert/
  config/Certification.json  sample configuration (replace CHANGE_ME)
  src/common/                portable core: packet, security, models, graph, config
  src/common/billing/        MD5, HTTP request parsing, HTTP listener, billing routes
  src/common/config/         JSON parser and the CertificationConfig loader
  src/common/db/             ODBC layer and the SQL graph loader (Windows only)
  src/common/net/            packet/security framing (portable) and the TCP
                             transport (`async_server`, Windows only)
  src/certification/         server application: handlers, listener owner, main
  src/editor/                window config editor and certification-DB browser
  src/gui/                   cluster dashboard layout, graph source, Direct2D window
  tests/                     test framework, unit tests, golden fixtures
```

## Configuration

The server reads `Config/Certification.json` relative to the working directory.
The field names are unchanged from the C# configuration; only the encoding is
JSON:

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

- `CertificationConnectionString` and `Billing.ConnectionString` are required.
- `Billing.IP`, `Billing.Port` (integer 0-65535) are required.
- `OdbcDriver` is optional at the root and under `Billing`.
- `WhitelistHosts` and `WhitelistIPs` are optional arrays of strings.
- Unknown members are ignored. Duplicate members, wrong types, comments, and
  trailing content are rejected with a byte offset and a non-zero exit.
- Credentials are never logged.
- A connection string, the billing IP, its connection string, and each whitelist
  entry may be stored encrypted as `dpapi:` + base64 ciphertext (Windows DPAPI,
  current user and machine); the loader reveals them before use and plaintext is
  still accepted (PRD D-24). The editor writes them that way, so the saved file
  has no readable credentials, billing host, or whitelist. `Billing.Port` and the
  ODBC driver names stay readable. A blob copied to another machine or user
  account cannot be revealed, so re-enter the value there.

The build installs `config/Certification.json` as `Config/Certification.json`
next to `GenZCert.exe` when that file is absent. An existing copy is never
overwritten, so your edits survive rebuilds.

`GenZCertConfigEditor.exe` edits the same file and can browse the certification
database. See [Configuration editor](#configuration-editor).

## Run

```powershell
build\msvc-debug\Debug\GenZCert.exe
# the build already placed Config\Certification.json next to it; edit it there
# or delete it and rebuild to restore the sample
```

`GenZCert.exe` is one Win32 GUI application: the certification server and its
cluster dashboard. It loads the certification graph, loads the billing database,
binds `Billing.IP:Billing.Port`, binds
`CertificationMachine.PrivateIP:CertificationBody.BindPort`, and shows the window.
The server's tick loop runs on its own thread while the window pumps messages, so
the listeners keep serving while the map is on screen.

Close the window to stop: the tick loop ends, connections close, the billing
listener stops, the certification body state is set to `Exit` in memory, and the
process exits 0 within about a second. A missing configuration file, a document the
loader rejects, an unreachable database, or a bind conflict is logged into the
window's log panel while the demo map is drawn (PRD D-6).

Billing endpoints (plain HTTP, whitelisted by client address):

- `GET /billing_serverstate.asp` → `1`
- `GET /billing_silkdatacall.asp?JID=<int>` → `1:<own>,<gift>,<mileage>,<md5>`,
  or `-2` for a malformed JID. A database failure answers 500 and the listener
  keeps serving (PRD D-7).

## Cluster dashboard

The dashboard is the window of `GenZCert.exe`; the server has no separate console
binary:

```powershell
cmake --preset msvc-debug
cmake --build --preset msvc-debug
build\msvc-debug\Debug\GenZCert.exe
```

- Builds only with MSVC (Direct2D/DirectWrite). The MinGW preset builds the
  portable core with `-DSRO_BUILD_SERVER=OFF` and no GUI sources.
- Reads the graph the server already loaded, so the map and the protocol handlers
  cannot disagree and no second database connection is opened.
- One node per `ServerBody` row, drawn as a monitor glyph labelled
  `<body id>-<module name>` and joined to its certifier by a dotted right-angle
  link. `SR_Client`, `ServiceManager`, `JmxMsgSvr`, `JmxMessenger`, and `SMC` are
  hidden. A row with `Service = 0` is an empty slot the schema preallocates, not a
  server: it is dropped when the graph loads, so it is absent from the map, from
  the handlers, and from the acknowledge a client receives (PRD D-25, D-45).
  `_ServerCord` is start order only and is not drawn. Missing certifiers and cycles
  are drawn at depth 0 instead of being dropped.
- The window opens on the live topology; if startup fails the demo map stays and
  the log panel shows the reason.
- Layout: tab strip (`Application`, `Server`, `Setting`,
  `CERTIFICATION / CLUSTER CONTROL`, `Reload`, theme switch), sampling strip (body and cord
  counters, one sample per second on a fixed 120 ceiling), dotted map, zoom pill, and
  a log panel that mirrors every log line the process writes. All six tabs are the
  same flat text entry, with the active one highlighted. `Setting` opens
  `GenZCertConfigEditor.exe` from the binary's folder, or brings the editor that is
  already running to the front instead of starting a second copy (PRD D-26).
  `Reload` (or `F5`) re-reads `Config/Certification.json` and the nine certification
  tables and republishes the graph without restarting the process; the previous
  graph stays in service if the reload fails (PRD D-28). A banner over the map says
  to wait a few seconds while the reload runs, and it goes when the server reports
  the result; a reload that fails says so the same way (PRD D-46).
- The window opens dark. The last tab entry switches the whole palette and the window
  frame to the light theme and back, and its label names the theme it switches to
  (`Light` while dark). The choice lasts for the session and is not written to the
  configuration file (PRD D-37).
- Per-monitor DPI aware: the window size, strips, and map are scaled from logical
  units, so the layout stays crisp and clickable when Windows scales the display
  (PRD D-26).
- The map opens at 80 %. Controls: wheel or the zoom pill = zoom, drag or the arrow
  keys = pan, `F` or the pill centre = re-centre, F5 = reload, click = select a node.
- Clicking a node opens a card with its machine, module, shard and division plus
  `Browse`, `Start`, `Stop`, and `Hide`. `Browse` picks the executable that module
  starts and remembers it per module name in `Config/Modules.json` next to the
  binary, so every instance of that module uses it and the choice survives a
  restart (PRD D-18). A malformed file is reported in the log and re-read on the
  next Start, so fixing it needs no restart. `Start` launches the browsed
  executable, otherwise `<module>.exe` from the binary's folder, and warns when
  neither exists; the child runs in the executable's own folder. `Stop` only ends a
  process this window started. `Hide` hides that module's own windows, not its map
  node, so the tree stays complete. A monitor is lit only while its module runs,
  except the certification body's own monitor, which is lit from the first frame
  because this process is that module (PRD D-20).
- The map's left edge carries `Start all`, `Stop all`, and `Hide all`. `Start all`
  launches every node whose executable exists in ascending body-id order (the number
  shown before the module name), one module every three seconds, then lays the
  launched windows out in a grid on the work area and logs how many started and how
  many were skipped (PRD D-21). A banner over the map states the rule when the chain
  starts — `Only 3 seconds between every module` — and goes when the last module has
  been launched (PRD D-46). `Stop all` ends every process this window
  started and cancels a pending `Start all` chain. `Hide all` hides every running
  module's windows and a second click restores exactly those windows; the map keeps
  every node and link either way. A usable pill lifts to a light accent tint under
  the pointer; a disabled one keeps its disabled colours (PRD D-22). Every button
  label is centred in its pill, here and in the node card.
- The log panel has a search field and a type filter (`All types`,
  `Notifications`, `Warnings`), and the header counts the entries it shows. Its
  rows scroll in a band below the column header, with a drawn scroll bar: the
  wheel scrolls the list while the pointer is over the panel (and still zooms the
  map elsewhere), a press on the track jumps, and the thumb can be dragged. The
  bar hides when every visible entry fits (PRD D-31).
- Read-only with respect to the database: it never writes one.

## Configuration editor

`GenZCertConfigEditor.exe` is a window companion. It edits the same
`Config/Certification.json` the server reads, browses the certification
database, and can start or restart the server; it never binds a port itself.

```powershell
build\msvc-debug\Debug\GenZCertConfigEditor.exe
```

- Two pages in the left rail: `Configuration` and `Database`.
- A header button starts or restarts `GenZCert.exe`. It reads `Start GenZCert.exe`
  when no server runs from the editor's folder and `Restart GenZCert.exe` when one
  does. Start launches the dashboard beside the editor with that folder as its
  working directory; Restart asks first, then closes the running server (a clean
  `WM_CLOSE`, ending the process only if it does not exit within three seconds) and
  launches it again. Only this folder's `GenZCert.exe` is touched, so another copy
  elsewhere is left alone (PRD D-32).
- Left of it, a `Light theme` / `Dark theme` button switches the editor's palette and
  its window frame; it reads `Dark theme` while dark and opens dark, and the choice
  lasts for the session only (PRD D-37).
- Resolves `Config/Certification.json` against the working directory, the same rule
  `GenZCert.exe` uses, and prints the resolved path under the page title.
- The form holds all nine fields: certification connection string and its ODBC
  driver, billing IP and port, billing connection string and its ODBC driver, and
  the whitelist host and IP lists. Click a field to edit it, Tab / Shift+Tab to move
  between fields, `Esc` to leave the field. The lists are comma-separated text.
- `Save` (or Ctrl+S) writes the file. Validation mirrors the server's parser: a
  missing connection string or a port outside 1-65535 marks the field and refuses to
  save, so the editor cannot produce a document the server rejects. An empty ODBC
  driver field removes the key so auto-detection applies.
- The write goes to a temporary file and is swapped in, so a failed write cannot
  leave a truncated config. The connection strings, billing IP, and every whitelist
  entry are stored as DPAPI blobs, so the file on disk has no readable credential
  or address and the form still shows the revealed value on reload (PRD D-24). The
  footer reads `Saved` or `Unsaved changes`, and `Reload` (enabled only when there
  are unsaved edits) re-reads the file.
- Text fields support the usual editing keys: click to place the caret, drag to
  select, Shift+arrow / Shift+Home / Shift+End to extend, Ctrl+A, Ctrl+C, Ctrl+V.
- The `Database` page's connection inputs are the same kind of control: click to
  place the caret, drag or Shift+arrow to select, Ctrl+A, Ctrl+C, Ctrl+V, and
  Backspace/Delete. A double click selects the whole value, and dragging out of it
  extends the selection. The password field copies and pastes as text even though
  it paints dots.
- `Database` → `Connect` opens the certification database with the values currently
  in the form, so a corrected connection string can be tried before saving. The
  button turns into `Disconnect`. The header reports the module, body and cord
  counts, then a table list opens `Module`, `Content`, `Division`, `Farm`,
  `FarmContent`, `Shard`, `ServerMachine`, `ServerBody`, or `ServerCord` as a grid
  (`SELECT TOP 200 *`, `NULL` shown greyed).
- Click an editable cell to change it: Enter commits, Escape cancels. Every cell
  edits like a text box — the click places the caret where it landed, a drag
  selects, a double click selects the whole value, and Ctrl+A, Ctrl+C, Ctrl+V,
  Backspace, Delete, and Shift+arrow/Home/End work — so a paste or a keystroke
  replaces the selection instead of appending. A confirmation dialog names the
  table, column, old value,
  and new value, and the update is a parameterised `UPDATE`. A primary-key cell
  opens in a read-only box: it takes the caret, drag, and double-click selection
  like any other cell, and Ctrl+A/Ctrl+C copy the id, while typing and pasting
  are ignored
  and Enter or Escape just closes it (PRD D-42). An emptied
  cell becomes `NULL`, and a row that changed after it was read is refused rather
  than overwritten (PRD D-24). The footer reports the result, including a foreign-key
  violation.
- `Add row`, `Edit row`, and `Delete row` sit in the band under the table list and
  open one modal form: a box for every column, a `NULL` tick on each, and
  `Cancel`/`Insert row`/`Save row` in its footer. A box left empty is left out of the
  statement, so an identity column or a default keeps the server's value, and a
  ticked box writes real SQL `NULL` instead of the four characters. `Edit row` and
  `Delete row` act on the row you last pressed in the grid; a whole-row edit is one
  parameterised `UPDATE` naming only the columns that changed, and a delete refuses
  unless the key matches exactly one row — the same rule a single-cell write uses. A
  key box is read-only while editing but can be selected and copied, and an add must
  fill the key, because the schema's keys are plain `NOT NULL` integers with no
  identity. Both actions ask first and name what they will do
  (PRD D-27, D-44).
- `Shard maintenance` holds the three supported procedures, with the values checked
  before the call: `_UpdateAgentCount` (1–8 agents), `_UpdateShardMaxUser`
  (shard id 0–32767, 1–32767 users), and `_UpdateShardName` (shard id, 1–32
  characters). Each is sent as `{call [dbo].[_Update…] (?)}` with bound parameters,
  so nothing typed is spliced into SQL, and the footer names the action and the
  procedure that ran — `Agent count set to 3. _UpdateAgentCount ran.` — or the same
  action with the error the server returned (PRD D-27, D-40).
- The table list and the grid both have a drawn scroll bar: the wheel goes to
  whichever band the pointer is over, a click on the track jumps, and the thumb can
  be dragged. Both bars hide when the content fits (PRD D-29). The grid also has a
  horizontal bar along its bottom: drag it, click its track, tilt the wheel, or hold
  Shift and turn the wheel to reach columns wider than the card, and the row band
  stops above it so no row hides under the bar (PRD D-43).
- `Shard maintenance` is a sub-section under the browser, behind its own divider, and
  the Shard ID box shared by both shard actions starts at `64` (PRD D-29).
- MSVC only, like the server; the MinGW preset builds the portable core and the
  form logic tests but not the window.

## Tests

`ctest` runs the unit suite. Golden fixtures in `tests/golden/` are data recorded
from the original C# implementation (never hand-written) and are committed with
the port; the fixture generator was removed together with the C# tree after the
release gate, so the recorded vectors are the parity oracle now.

The SQL integration test is opt-in: set `SRO_TEST_CONNECTION_STRING` to an
original .NET connection string and it loads a live certification database,
otherwise it reports `SKIPPED` and the rest of the suite runs without SQL Server.
The billing tests use a fake `ISilkDataProvider`, so they never need SQL Server
either.

Run a subset with the test-name filter:

```powershell
build\msvc-debug\tests\Debug\GenZCert_tests.exe billing
```

## ODBC drivers and connection strings

Connection strings stay in the original .NET spelling
(`Data Source=...;Initial Catalog=...;User ID=...;Password=...`). They are mapped
to ODBC keywords at startup (`Data Source`→`SERVER`, `Initial Catalog`→`DATABASE`,
`User ID`→`UID`, `Password`→`PWD`, ...). Unknown keys are dropped with a warning
that never prints the value.

- Without `OdbcDriver`, the driver is taken from the input `Driver` key, or the
  first working name of: `ODBC Driver 18 for SQL Server`,
  `ODBC Driver 17 for SQL Server`, `ODBC Driver 11 for SQL Server`, `SQL Server`.
- `OdbcDriver` may be set at the document root (certification database) and under
  `Billing` (account database).
- `Encrypt=No` is appended when the input names no encryption, matching the
  `SqlClient` default against legacy servers. For an encrypted server set
  `Encrypt=Yes`; add `TrustServerCertificate=Yes` only when the certificate is
  not trusted by the machine.
- The connection string is never logged. Startup failures report driver
  diagnostics only and exit non-zero (PRD D-6).

## Parity matrix

`PRD.md` §6 maps every used C# source file to its C++ component and phase. The
compatibility surfaces are packet bytes, packet ordering, wire strings, the
configuration schema, the SQL queries, and the billing HTTP bodies. The recorded
golden fixtures and the tests pin those surfaces; the C# tree itself was removed
after the release gate.

## Known limitations

- Windows only for the runnable server (Winsock2, ODBC). The packet, security,
  model, config, and billing parsing code is portable C++20.
- `Billing.IP` must be a literal IPv4 address; `HttpListener` wildcards (`*`, `+`)
  are written as `0.0.0.0`. `CertificationMachine.PrivateIP` must also be IPv4.
- Plain TCP and plain HTTP remain, matching the original trust model; there is no
  TLS.
- The billing HTTP server implements the subset the clients use (request line,
  decoded path and query, `Content-Length`, close after response). It does not
  implement keep-alive, chunked bodies, or TLS.
- Sending a packet before the handshake, other than the expected `0x9000`, is
  rejected, as in the original.
- No real SRO client, production traffic, or real module executables were available
  in the development environment; those remain unverified (see `PRD.md` §9). Module
  start/stop/hide was exercised with `notepad`, `mspaint`, and `calc` as stand-ins.
- The configuration editor's database browser, a single-cell write, a row insert, and
  the three shard-maintenance procedures were verified against a live
  `SRO_CERTIFICATION` database; the dashboard's live-topology path was verified with
  that database's graph as well as the demo fallback and the driver failure path.
  DPAPI round-trips (connection strings, billing IP, whitelist) and the
  no-readable-secret-on-disk claim are covered by unit tests, and redaction is
  covered by the logger test. Not verified: a `GenZCert.exe` certification bind on a
  machine whose `ServerMachine.szPrivateIP` matches its own address, a real SRO
  client, production traffic, and scaled-DPI rendering on a non-100 % display.
- The shipped `database/SRO_CERTIFICATION.sql` disagreed with itself until D-40: it
  created `ServerBody`, `ServerCord`, `Shard`, and six other unprefixed tables, while
  all twelve of its procedures referenced the underscore-prefixed forms that only
  exist in `SILKROAD_CERTIFICATION`. The procedure bodies now name the tables the
  script creates. Corrected bodies were applied to a live `SRO_CERTIFICATION` inside
  a transaction that was then rolled back, and all three `_Update.` procedures
  executed without error. A database still holding the earlier copies keeps failing
  with `Invalid object name` until the script is re-run against it.
- The dashboard is the MSVC-only window of `GenZCert.exe` and shares its process;
  there is no separate dashboard binary. `GenZCertConfigEditor.exe` is a separate
  MSVC-only window application (PRD D-19, D-23); it starts and restarts `GenZCert.exe`
  through the header button but never binds a port itself.

## Rollback

Documentation changes are docs-only. Code rollback is per phase, using the phase
boundaries in `IMPLEMENTATION_PLAN.md`: Phase 6 is the billing files plus the
wiring in `certification/main.cpp`; Phase 5 is the server, handlers, and
configuration; earlier phases are additive libraries. The golden fixtures are
committed data, so they stay valid across any rollback.

## Deviations

Approved differences from the C# implementation are listed in `PRD.md` §8.
Protocol bytes, packet ordering, and wire strings are not deviating surfaces.
