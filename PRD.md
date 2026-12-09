# PRD — GenZCert (C++20 port of Replace.Certification)

Status: Draft for approval
Lifecycle class: **Production** (server used by game servers/clients; strict gates)
Owner: repository owner
Reference implementation: C# tree that lived at the repository root, commit state
of 2026-11-16. Removed from the working tree after the Phase 7 release gate; the
recorded golden fixtures under `tests/golden/` remain the parity oracle.
Target tree: this repository, CMake project `GenZCert`

---

## 1. Problem and goal

The repository contains a C#/.NET Framework 4.5 implementation of a Silkroad Online
certification server (`Replace.Certification`) and its shared library
(`Replace.Common`). The goal is a behavior-compatible C++20 implementation that
builds with CMake/MSVC, uses only the standard library and the Windows SDK, and
can replace the C# binaries in the same deployment topology:

- Game server modules connect to the certification TCP server.
- The certification server authenticates/certifies modules, serves the
  configuration graph, tracks server body/cord state, and accepts forwarded
  shard updates.
- A small plain-HTTP billing endpoint serves server state and silk/mileage data
  from the account database.

"Compatible" means byte-compatible protocol behavior and the same operational
contract (config file, database schema, endpoints), not source-level similarity.

## 2. Users and operational context

| User | Need |
| --- | --- |
| Server operator | Same configuration field names (now JSON), same DB schema, same ports, predictable logs. |
| Game server modules (GlobalManager, MachineManager, ShardManager, etc.) | Unchanged handshake, certification payload, update and forward semantics. |
| Billing consumer (game server HTTP client) | Unchanged `billing_serverstate.asp` and `billing_silkdatacall.asp` responses. |
| Maintainer | Testable C++ code with a documented parity matrix and deviation list. |

Deployment target: Windows x64, SQL Server reachable over the network, plain TCP
and plain HTTP on a trusted LAN (same trust model as the original).

## 3. Scope

### 3.1 In scope

1. `Replace.Common` security stack: Blowfish, packet buffer, security table,
   count byte, CRC byte, handshake state machine, packet framing, massive packets.
2. Certification models and their packed wire layout.
3. SQL Server loading of the certification graph via ODBC, including runtime
   relations and the certification-body ordering hotfix.
4. Shard name and max-user updates.
5. Asynchronous-style TCP server lifecycle: accept, receive, queue, tick, send,
   disconnect, error.
6. Certification protocol handlers: opcodes `0x2001`, `0x6003`, `0x2005`,
   `0x6005`, `0x6008`, embedded `0x6310`, ignored `0x5000`/`0x9000`, unknown-opcode
   dump.
7. Billing manager: account DB silk query, whitelist filtering, MD5 checksum,
   `billing_serverstate.asp`, `billing_silkdatacall.asp`.
8. JSON configuration loading, logging, window lifecycle (close the window to exit).
9. Tests proving parity with the C# implementation where deterministic.
10. A certification cluster dashboard built into `GenZCert.exe` (MSVC only) that
    renders the same certifier tree the loader builds (FR-10, D-17).

### 3.2 Out of scope

- Changing the database schema or connection string syntax consumed by operators.
- TLS, authentication, or authorization beyond the original whitelist.
- Multi-process deployment, service installation, containerization.
- Fixing protocol design flaws, dead code, or unused features.
- A graphical UI inside `GenZCert.exe`, a metrics endpoint, or hot reload. The
  dashboard in FR-10 draws the graph the server already loaded and never queries
  the certification database itself.
- Porting the unused C# types listed in §7.

## 4. Functional requirements

### FR-1 Configuration

- Read `Config/Certification.json` relative to the process working directory.
- Required root object containing:
  - `CertificationConnectionString` (string, required)
  - `Billing` (object, required) with members `IP` (string, required) and `Port`
    (unsigned 16-bit integer literal, required), plus:
    - `ConnectionString` (string, required)
    - `WhitelistHosts` → array of strings
    - `WhitelistIPs` → array of strings
- Optional extension `OdbcDriver` (string) may appear under the root or under
  `Billing`; it overrides ODBC driver selection for that connection only.
- Accept a UTF-8 BOM, whitespace, and the standard JSON escapes. Reject comments,
  trailing commas, duplicate member names, wrong value types, lone surrogates,
  nesting beyond 32 levels, documents over 1 MiB, and trailing content, with a
  clear byte offset and non-zero exit.
- String values are trimmed of surrounding ASCII whitespace before validation.
  Unknown members are ignored, matching `XmlSerializer`'s unknown-element policy.
- The build installs the sample `config/Certification.json` as
  `Config/Certification.json` next to the executable when that file is absent; an
  operator-edited copy is never overwritten.
- Original `.NET` connection strings are accepted unchanged. Mapping to ODBC:
  `Data Source`→`SERVER`, `Initial Catalog`→`DATABASE`, `User ID`→`UID`,
  `Password`→`PWD`, `Integrated Security`/`Trusted_Connection`→
  `Trusted_Connection=Yes`; unknown keys are rejected with a warning and not
  forwarded. `Encrypt=no` is added unless the config specifies encryption, to
  match SqlClient's default behavior against legacy servers.
- Keyword matching is case-insensitive and ignores spaces and underscores, as
  `SqlConnectionStringBuilder` does; a repeated key keeps its first position and
  takes its last value. A `Driver` key is accepted as an inline driver override
  and is emitted as a braced `DRIVER={...}` clause. Warnings name only the
  rejected key, never its value.
- Every string member may be stored as a DPAPI blob: the value is the prefix
  `dpapi:` followed by base64 of the ciphertext produced by `CryptProtectData`
  for the current user and machine. This covers `CertificationConnectionString`,
  `Billing.IP`, `Billing.ConnectionString`, and each `WhitelistHosts` or
  `WhitelistIPs` entry. The loader reveals such a value before validation and
  mapping; a plaintext value is still accepted unchanged (D-24). `Billing.Port`
  stays a JSON number because the schema types it as an integer; a port alone
  names no host. Driver names are not secret and stay readable. A blob written on
  another machine or by another user fails to reveal and is reported like any
  other invalid value, without printing it.

### FR-2 Logging

- Levels: Trace, Debug, Info, Warn, Error, Fatal.
- Console line: `HH:mm:ss` + three spaces + logger left-aligned/truncated to 16
  + two spaces + level left-aligned to 5 + three spaces + message, then the
  exception message if present. The console sink is off in `GenZCert.exe` because
  the process is a GUI application with no console; the format still applies to the
  log panel, which shows `<logger>: <message>` (FR-10).
- File log for Warn and above, one file per logger per day:
  `logs/<logger>_<yyyy-MM-dd>.log`, tab-separated `time`, `level`, `message`
  (exception details appended on a new line). Append, do not truncate.
- Thread-safe. Never log credentials, the billing key, or full connection
  strings. Logging failure must not crash the server.
- Credential redaction is applied once, before every sink (console, file, window
  log panel): the values of `Password`, `PWD`, `User ID`, `UID`, `User`,
  `Data Source`, `Server`, `Initial Catalog`, `Database` and `DSN` are replaced by
  `***`, as is every `dpapi:` blob, so no sink can bypass it (D-24).
- An optional `LogSink` receives every line outside the logging lock, which is how
  the window mirrors the server log (D-17).

### FR-3 Database access

- ODBC only, ANSI (`SQLDriverConnectA`), one connection for certification data
  and one for billing data.
- Driver selection: configured driver, else `ODBC Driver 18 for SQL Server`,
  `ODBC Driver 17 for SQL Server`, `ODBC Driver 11 for SQL Server`, `SQL Server`.
- Startup fails with a clear error if the certification database cannot be opened
  or a required query fails. The original logged and crashed later; a clean
  non-zero exit is the approved deviation (§8, D-6).
- Query results map by column position. SQL `NULL` leaves the field at its default
  (matching `Helper.Load`'s `DBNull` skip). Strings keep their bytes; no
  Unicode normalization.
- Shard updates use bound parameters (`SQL_VARCHAR`, `SQL_SSMALLINT`), not string
  interpolation.
- The editor's database page opens its own connection from the form's values and
  browses the nine tables without loading them, so it works on a database whose
  tables the server would refuse. It edits one cell at a time (D-24), appends rows
  by naming only the columns the operator filled in, and changes the agent count and
  a shard's limits or name through the schema's own stored procedures rather than by
  rewriting rows (D-27). The browser sits in the middle of the page and the shard
  maintenance sub-section is anchored below it, under its own divider and caption;
  both the table list and the grid have a drawn vertical scroll bar that the wheel,
  a click on the track, and a thumb drag move. The Shard ID box, shared by both shard
  actions, starts at `64` (D-29).

### FR-4 Certification graph

Load, in this order, using the exact SELECT column order of the original:

| Table | Columns (C# contract) | Columns (deployed `SRO_CERTIFICATION`) |
| --- | --- | --- |
| `Module` | `ID, Name` | `nID, szName` |
| `Content` | `ID, Name` | `nID, szName` |
| `Division` | `ID, Name, DBConfig` | `nID, szName, szDBConfig` |
| `Farm` | `ID, DivisionID, Name, DBConfig` | `nID, nDivisionID, szName, szDBConfig` |
| `FarmContent` | `FarmID, ContentID` | `nFarmID, nContentID` |
| `Shard` | `ID, FarmID, ContentID, Name, DBConfig, LogDBConfig, MaxUser, ShardManagerID` | `nID, nFarmID, nContentID, szName, szDBConfig, szLogDBConfig, nMaxUser, nShardManagerID` |
| `ServerMachine` | `ID, DivisionID, Name, PublicIP, PrivateIP` | `nID, nDivisionID, szName, szPublicIP, szPrivateIP` |
| `ServerBody` | `ID, DivisionID, FarmID, ShardID, MachineID, ModuleID, ModuleType, CertifierID, BindPort` | `nID, nDivisionID, nFarmID, nShardID, nMachineID, nModuleID, nModuleType, nCertifierID, nListenerPort, Service` |
| `ServerCord` | `ID, ChildID, ParentID, BindType` | `nID, nOutletID, nInletID, nBindType` |

The right-hand column is what the loader runs, because the database the owner deploys
spells every identifier `n…`/`sz…` (D-25). Column *order* and meaning are unchanged, so
the position readers in `certification_loader.cpp` are the original ones. `Shard`'s
`nShardManagerID` column is selected last and read into the field it backs (D-53). `nListenerPort` is
the port the body listens on, which is `BindPort` in the C# model, and `Service` marks
the bodies that are in service, so a row with `Service = 0` is never part of the graph
(D-45). `nOutletID` is the child end of a cord and `nInletID` the parent, matching the
direction the maintenance procedures use.

After loading:

1. For every `ServerBody` whose `ModuleID` belongs to module `GlobalManager`, set
   the matching division's `GlobalManagerID` to that body's `ID`.
2. For every `ServerBody` whose `ModuleID` belongs to module `MachineManager`, set
   the matching machine's `MachineManagerID` to that body's `ID`.
3. Resolve the module named `Certification`, its single body, its machine, and its
   cords (`ServerCord.ParentID == body.ID`).
4. Move the certification body to the end of the server-body list, preserving the
   original hotfix intent.
5. Set the certification body state to `Blue` (5).
6. Empty tables log Fatal but do not abort loading; a failed single-row lookup
   aborts startup with a clear error.

### FR-5 Models and wire layout

Packed, little-endian, fixed-size records. Sizes are `Marshal.SizeOf` equivalents:

| Model | Size | Fields (wire order) |
| --- | --- | --- |
| `Module` | 65 | id u8; name char[64] |
| `Content` | 65 | id u8; name char[64] |
| `Division` | 291 | id u8; name char[32]; dbConfig char[256]; globalManagerID u16 |
| `Farm` | 290 | id u8; divisionID u8; name char[32]; dbConfig char[256] |
| `FarmContent` | 6 | farmID u8; contentID u8; unk u8[4] |
| `Shard` | 559 | id u16; farmID u8; contentID u8; name char[32]; dbConfig char[256]; logDBConfig char[256]; maxUser u16; shardManagerID u16; unk u8[7] |
| `ServerMachine` | 71 | id u32; divisionID u8; name char[32]; publicIP char[16]; privateIP char[16]; machineManagerID u16 |
| `ServerBody` | 40 | id u16; divisionID u8; farmID u8; shardID u16; machineID u32; moduleID u8; moduleType u8; certifierID u16; bindPort u16; state u32; unk u8[20] |
| `ServerCord` | 17 | id u32; childID u16; parentID u16; bindType u8; state u32; unk u32 |

- Fixed strings serialize at most `N-1` bytes followed by zero padding (the .NET
  `ByValTStr` behavior). Model accessors keep the full database string.
- List serialization: `0x00`, then per entry `0x01` + record, then `0x02`.
- Acknowledge payload: the nine lists in load order (server bodies with the
  certification body last), then one `0x00` byte (the commented-out security
  description flag).

### FR-6 Security and framing

- Blowfish: standard P-array/S-boxes, `Initialize`, `Encode`, `Decode`,
  `GetOutputLength`, little-endian block handling, zero padding on encode.
- Security table: generated at startup from the 1024-byte base table exactly as
  the C# code does (65536 entries).
- Security flags byte: bit0 none, bit1 blowfish, bit2 security bytes, bit3
  handshake, bit4 handshake response, bits5–7 reserved.
- Count byte: seed setup and rolling update identical to C#.
- CRC byte: table-driven, seed shifted left 8, sum of the four checksum bytes.
- Framing: `u16 size`, `u16 opcode`, `u8 count`, `u8 crc`, payload. Encrypted
  packets set bit 15 in the size field. Blowfish encrypts bytes from offset 2
  onward. Security bytes are stamped only in server-security mode.
- Massive packets: data parts `0x600D` with flag `0`, payload chunks of at most
  4089 bytes, preceded by a `0x600D` header with flag `1`, part count u16, and the
  original opcode.
- Handshake state machine: implement both original roles and all flag
  combinations. **Operational fact:** the certification server constructs its
  `SecurityManager` with `GenerateSecurity(false,false,false)`, which sets
  `client_security = true`, queues `0x5000` with flag `0x01`, and expects the peer
  to answer `0x9000`. Preserve this inverted role.
- Packets must not be sent before the handshake is accepted (except pending
  `0x5000`/`0x9000`). Non-handshake input before acceptance is a fatal connection
  error.
- Packet payload of 0x8000 bytes or more is rejected.
- Randomness: an injectable random source for tests; the default uses the OS
  CSPRNG (`BCryptGenRandom`, fallback `std::random_device`). This is a security
  improvement over `System.Random` with no protocol impact (§8, D-8).

### FR-7 TCP server

- Bind IPv4 to `CertificationMachine.PrivateIP` and
  `CertificationBody.BindPort`; listen backlog 5.
- Per accepted connection: create application context, run `OnConnect`, start
  receive and send pumping, register for tick.
- Receive: blocking reads on a dedicated thread; each read is queued and handed to
  the application on the tick thread, which passes it to `SecurityManager::Recv`
  and dispatches the ready packets (§8, D-14).
- Send: application/tick queues buffers; a dedicated writer thread preserves FIFO
  order and handles partial sends.
- Tick: main loop ticks every 1 ms; each registered connection runs `OnReceive`
  for queued input, then `OnTick`, which drains `TransferOutgoing` and queues the
  bytes.
- Disconnect/error: stop pumping, notify the application once, remove from the
  tick list, close the socket exactly once.
- Startup failure (bind) is fatal with a clear message. A non-IPv4 `PrivateIP` is a
  configuration error, not a DNS lookup (§8, D-6).
- Shutdown: closing the window stops the tick loop, stops accepting, closes
  connections, stops the billing server, logs, exits 0. Certification body state is
  set to `Exit` (7) in memory; the original does not persist it and neither will the
  port.

### FR-8 Certification protocol

Application-level opcodes (payload after the 6-byte header):

| Opcode | Direction | Behavior |
| --- | --- | --- |
| `0x5000`, `0x9000` | both | Handled by the security layer; application ignores them. |
| `0x2001` | in | Read ascii module name, u8 flag. Only `GlobalManager` is accepted. Reply `0x2001`: ascii certification module name, same flag. Any other name throws and closes the connection. |
| `0x6003` | in | Read ascii requested module name, ascii IP. Find module by name, then a cord under the certification body whose child body matches the module, whose certifier is the certification body, and whose machine IP for the cord bind type equals the requested IP. Reply `0xA003` massive: u8 `1` + acknowledge lists on success; u8 `2` on failure. |
| `0x2005` | in | Read u8 flags (`Body=1`, `Cord=2`). Body: read u8, then entries (`u8` flag, stop at `2`) of `u16 bodyID`, `u32 state`; update body state and log. Cord: read u8, then entries of `u32 cordID`, `u32 state`; **log only, do not store** (preserve original bug). |
| `0x6005` | in | Read u8 flags. Reply one `0x2005` massive packet per requested section, echoing the u8 unknown byte and entry flags, replacing body/cord IDs with current states. |
| `0x6008` | in | Read `u32 forwardID`, `u16 destinationBodyID`, `u16 forwardedOpcode`. Reply `0xA008` with the request's encrypted/massive flags. Destination == certification body: u8 `1`, u32 forwardID, then embedded opcode handling. Otherwise u8 `2`, u32 forwardID, u16 `0`. |
| `0x6310` (embedded) | in | `u16 0xA310`, `i16 shardID`, `u8 updateType`. Type `0`: ascii name + DB update. Type `1`: i16 maxUser + DB update. Then u8 result (`1`/`2`), i16 shardID, u8 type, and the echoed name or maxUser. |
| `0x631C` (embedded) | in | No reply (original returns before sending; "lost the sample"). Log at debug. |
| unknown embedded | in | Warn with hex opcode; still send the outer ack. |
| unknown top-level | in | Print `[guid][opcode][bytes][Encrypted][Massive]`, newline, hex dump, newline. No reply. |

Shard update validation:

- Name: shard must exist; reject empty/whitespace-only names and names longer than
  32 bytes; update DB first, then memory.
- Max user: shard must exist; reject values `<= 0`; update DB first, then memory.

### FR-9 Billing HTTP

- Bind a plain HTTP/1.1 server to `Billing.IP:Billing.Port`.
- Requests handled serially (original listener used one worker thread).
- Whitelist: resolve every `WhitelistHosts` entry to all addresses, add parsed
  `WhitelistIPs`, compare the client address. Empty whitelist denies everyone.
  An entry that cannot be resolved or parsed is logged and skipped; it never takes
  the listener down (D-7 robustness).
  Denied requests get HTTP 403 with body `<HTML><BODY>Access denied</BODY></HTML>`.
- Unknown path: HTTP 500 with body `<HTML><BODY>Unhandled Request</BODY></HTML>`.
- `GET /billing_serverstate.asp` → body `1`.
- `GET /billing_silkdatacall.asp?JID=<int>`:
  - Parse `JID` with .NET `int.TryParse` semantics (trim, optional sign, range).
    Repeated `JID` keys join with `,`, as `NameValueCollection` did, so they are
    rejected by `TryParse`.
  - Invalid: body `-2`, Warn log.
  - Valid: call `_GetSilkDataForGameServer` through the original batch query
    (`DECLARE ...; EXEC @ReturnValue = ...; SELECT @ReturnValue, @SilkOwn,
    @SilkGift, @Mileage`), require return value `0`.
  - Response: `1:<SilkOwn>,<SilkGift>,<Mileage>,<md5>` where md5 is lowercase hex of
    ASCII `<JID>.<SilkOwn>.<SilkGift>.<Mileage>.<KEY>` with the original key.
- Status line `200 OK`; `Content-Length` set; connection closed after the response.
- Handler exceptions other than access denied log Error and return 500; the server
  keeps running (§8, D-7).

### FR-10 Cluster dashboard

- Built into `GenZCert.exe` as its window: the process is a single Win32 GUI
  application (`WIN32` subsystem, MSVC only), and the server's tick loop runs on
  its own thread while the main thread pumps window messages (D-17).
- The map is built from the graph the server already loaded, so it cannot disagree
  with what the protocol handlers serve and no second database connection is
  opened. `_ServerCord` defines start order only and is never drawn. The tree edge
  is `ServerBody.certifier_id`; a row whose certifier is missing or hidden becomes
  a root at depth 0, and a cycle is drawn at depth 0 rather than dropped.
- One node per `ServerBody` row, drawn as a monitor glyph labelled
  `<body id>-<module name>` and joined to its certifier by a dotted right-angle
  link. Rows with no body or module id, an unknown module, or a hidden module are
  skipped. A row with `Service = 0` never reaches the graph, so the map shows the
  agents the database reports as serving rather than every spare row the schema
  preallocates (D-25, D-45). Modules `SR_Client`, `ServiceManager`, `JmxMsgSvr`,
  `JmxMessenger`, and `SMC` are hidden by default, compared case-insensitively.
  Siblings are ordered by module name then body id.
- The window opens in the dark theme: a six-entry tab strip (`Application`,
  `Server`, `Setting`, `CERTIFICATION / CLUSTER CONTROL`, `Reload`, and a theme
  switch), a sampling strip
  with the body and cord counters plus a one-sample-per-second trace on a fixed 120
  ceiling, the dotted map, a zoom pill, and a resizable log panel at the bottom that
  mirrors every log line the process writes. Every colour comes from the active
  palette (D-36), and the last strip entry switches that palette and the title bar
  between dark and light at runtime (D-37). All six strip entries are flat text tabs
  in
  one style: the active one is filled with a raised surface and its text in the accent
  blue, a hovered one takes a lighter tint, and none carries an icon or an accent
  cap (D-26). `Setting` is an action, not a page: it opens
  `GenZCertConfigEditor.exe` from this binary's folder and brings the running editor
  forward instead of starting a second copy, so pressing it twice never leaves two
  editors to edit the same file (D-26). `Reload` is likewise an action: it re-reads
  `Config/Certification.json` and the nine certification tables over a new
  connection and republishes the graph, and `F5` is its shortcut (D-28).
- The window is per-monitor DPI aware, and its strips, glyphs, and hit targets are
  laid out in logical units scaled by the monitor's DPI, so the map stays crisp and
  clickable on a scaled display (D-26).
- The map opens at a fixed 80 % scale, and the operator zooms with the wheel or
  the pill, pans by dragging or with the arrow keys, and re-centres with `F` or the
  pill centre.
- A module's screen is lit only while this window has its process running; the lit
  screen is the brighter state and a stopped module stays dim, as in the reference
  map. The exception is the certification body itself: its monitor is lit from the
  first frame, because this process is that module (D-20). Clicking a node selects it and opens
  a card with the machine, module, shard and division. The certification body's
  card has no buttons at all: this process is that module, so there is no child
  executable to browse, start, stop, or hide (D-47). Every other node's card
  offers `Browse`, `Start`, `Stop`, and `Hide`; `Hide` reads `Unhide` while that
  node's windows are hidden, and a second press restores them. `Start` is drawn
  disabled and ignores clicks while this window has the module running, then
  becomes clickable again when `Stop` ends it or the process exits on its own —
  the existing process poll clears the same state the button reads. `Stop` and
  `Hide`/`Unhide` take the opposite gate: they stay disabled until that module is
  running and become clickable once it is, while `Browse` is always available
  (D-49). `Browse` opens the system file picker for the
  executable this module starts, remembers the choice per module name, and writes
  it to `Config/Modules.json` beside the binary, so every instance of that module
  uses it and the choice survives a restart (D-18). A malformed file is reported in
  the log and re-read on the next Start, so fixing it needs no restart. `Start`
  launches the browsed executable when one was chosen, otherwise `<module>.exe`
  from this binary's folder, reports a warning when neither exists instead of
  inventing a process, and runs the child with the executable's own folder as its
  working directory; `Stop` only ends a process this window started; `Hide` hides
  that module's own windows and never the map node, so the tree stays complete. A
  `Start all` pill launches every node whose executable exists, in ascending
  body-id order (the number the map shows before the module name) and one module
  every three seconds through a one-shot timer so the window stays responsive, then
  arranges the launched windows in a grid on the work area and reports how many
  started and how many were skipped (D-21). A `Stop all` pill ends every process
  this window started and cancels any pending `Start all` chain. A
  `Hide all` pill hides every running module's windows, and a second click restores
  exactly the windows it hid, matching the reference window; the map keeps every
  node and link throughout, so hiding never changes the tree. A fourth pill,
  `Open SMC.exe`, toggles an SMC card beside the row rather than launching the
  file directly. That card is built from the same four buttons and the same state
  as a monitor card: `Browse` picks `SMC.exe` and remembers the path under the
  `SMC` key of `Config/Modules.json`, `Start` falls back to `SMC.exe` beside this
  binary and is greyed out while it runs, `Stop` ends only a process this window
  started, and `Hide` becomes `Unhide` while its windows are hidden (D-47). A pill
  the pointer hovers but cannot use stays in its disabled colours; a usable one
  lifts to a light accent tint so the row answers the pointer (D-22).
- The `Application` tab states the version, process id, uptime, executable, config
  file and endpoints; the `Server` tab lists every certification body as a table.
  The window title carries the same version, so a screenshot names its build (D-51).
- The log panel has a clickable search field and a type filter that cycles
  `All types` / `Notifications` / `Warnings`, and its header shows how many of the
  captured entries the filter shows.
- The log panel receives the server's own log through the `LogSink` hook, so
  startup failures appear in the window instead of a console that no longer
  exists. Console and file sinks are unaffected by the window.
- F5 asks the tick thread to republish the graph, then re-reads the topology at
  once and records the refresh in the log, so a manual refresh is visible even when
  the graph has not changed.
- A failed startup never blanks the window: the built-in demo topology is drawn and
  the log panel carries the driver diagnostic. The certification connection's login
  timeout is capped at 5 seconds.
- The log panel resizes from the grip on its top edge, and its rows run oldest at
  the top with the latest line in the bottom row; scrolling up reveals older lines
  and offset zero follows the newest line (D-48).
- Closing the window is the only shutdown path: it stops the tick loop, sets the
  certification body state to `exit`, then stops the certification and billing
  listeners, and returns 0.

## 5. Non-functional requirements

- **Fidelity:** byte-identical output for the fixtures in §9; identical list order
  and response ordering.
- **Performance:** no busy waiting; 1 ms tick; one reader and one writer thread per
  connection; no unbounded queue growth (drop the connection if a send or receive
  backlog exceeds 8 MiB). Original had no cap; the caps are a safety deviation
  (§8, D-10).
- **Reliability:** one connection failure cannot crash the process; one bad packet
  closes only that connection; malformed input is bounded.
- **Security:** no DTD/XXE; no format-string logging of untrusted bytes; parameterized
  shard updates; no secrets in logs; no `strcpy`/`sprintf`; explicit size checks.
  Plain HTTP and plain TCP remain, matching the original trust model.
- **Portability:** `replace::common` core builds without Winsock/ODBC. Windows-only
  pieces: ODBC, TCP server, HTTP server, console.
- **Maintainability:** no dead code; every deviation documented; tests readable.

## 6. Parity matrix

| C# source | C++ component | Phase |
| --- | --- | --- |
| `Security/Blowfish.cs` | `common/crypto/blowfish.*` | 2 |
| `Security/Packet.cs`, `PacketReader/Writer`, exceptions | `common/net/packet.*` | 2 |
| `Security/SecurityManager.cs`, `TransferBuffer.cs` | `common/net/security_manager.*`, `transfer_buffer.*` | 2 |
| `Certification/*.cs` models and enums | `common/models/*` | 3 |
| `Database/SqlDatabase.cs` | `common/db/odbc.*`, `connection_string.*` | 3 |
| `Helper.cs` (DB load only), `Caller.cs` | explicit loaders, `current_function` helper | 3 |
| `AsyncNetwork/*.cs` (server side) | `common/net/async_server.*`, `async_context.*`, `iasync_interface.*` | 4 |
| `CertificationManager.cs` | `common/certification_manager.*` | 3 |
| `ServerInterface.cs`, `ServerData.cs` | `certification/server_interface.*`, `server_data.*` | 5 |
| `Billing/*.cs` (except the empty stub) | `common/billing/*` | 6 |
| `Program.cs`, `Config/*` | `certification/main.cpp`, `common/config/*` | 5 |
| NLog config/logging calls | `common/log.*` | 1 |
| `ByteArrayExtensions.HexDump` | `common/util/hex.*` | 1 |
| `EnumExtensions.HasFlags` | explicit bit tests | 2 |
| `Unmanaged.cs` | explicit serializers (no runtime marshalling) | 2 |
| `AsyncClient.cs` | omitted (no caller) | — |
| `PaddedString/*` | omitted (no caller) | — |
| `SecurityDesc/*` | omitted (only referenced by commented code) | — |
| `Billing/Handlers/SilkConsumeHandler.cs` | omitted (empty class) | — |
| `NLog.config`, `NLog.xsd`, `packages.config`, `App.config`, `app.manifest`, `AssemblyInfo.cs` | not applicable | — |

## 7. Explicitly omitted C# surface

`PaddedString16..2048`, `IPaddedString`, `SecurityDescription`,
`SecurityDescriptionGroup`, `SecurityDescriptionGroupAssign`, `AsyncClient`,
`AsyncToken`, `AsyncOperation`, `SilkConsumeHandler`, and the unused array/string
overload matrix on `Packet`. None has a reachable caller in
`Replace.Certification` or in the used billing paths. Packet functionality needed
by the port is limited to scalars, byte arrays, marshalled models, position,
remaining, lock, and framing.

## 8. Approved deviations and decisions

| ID | Decision | Reason and impact |
| --- | --- | --- |
| D-1 | Thread-per-connection blocking sockets instead of `SocketAsyncEventArgs` | Same lifecycle and ordering with far less platform code. No wire change. |
| D-2 | Hand-written HTTP/1.1 server instead of `HttpListener` | Removes the URL-ACL/administrator dependency. Supports only what the billing clients use: the request line (method read but not restricted), decoded path and query, `Content-Length`, close after response. No keep-alive, chunked bodies, or TLS. |
| D-3 | Built-in logger instead of NLog | Zero dependencies; console and file formats reproduce the configured NLog behavior. Console output is uncolored, and `HexDump` text keeps the original formatting quirks. `NLog.config` is not read. |
| D-4 | ODBC instead of `System.Data.SqlClient` | No managed runtime. Connection strings are mapped; driver auto-detection; encryption defaults to off for legacy parity. ODBC exposes the batch's row-count results, so the cursor skips column-less results and stops at the first columned set, matching `SqlDataReader`'s result-set boundary. |
| D-5 | Minimal JSON parser instead of `XmlSerializer` | Zero dependencies; strict RFC 8259 subset with no comments, duplicate names, or trailing content. Adds optional `OdbcDriver`. |
| D-6 | Startup exits non-zero on DB/config/load failure | Original logged and later crashed. Same outcome, clearer diagnostics. |
| D-7 | Billing handler failure returns 500 and keeps serving | Original unhandled exception killed the listener thread/process. Intended operational improvement; response contract for valid requests is unchanged. |
| D-8 | OS CSPRNG for handshake material | Replaces `System.Random`. Protocol-invisible; stronger randomness. Injectable for tests. |
| D-9 | CP1252 byte-string semantics | `varchar` and packet strings stay byte strings. `WriteAscii` reproduces the .NET Framework CP1252→UTF-7→ANSI path exactly as measured: bytes 0x00–0x7F pass through, 0xA0–0xFF survive as themselves, `+`/`+-` follow the UTF-7 rules (`A+B`→`A`, `+-`→`+`), and the 0x80–0x9F range does not round trip byte-for-byte (0x80→`?`, 0xE9→0xE9). One residual difference: .NET best-fit mappings for characters outside CP1252 (reachable only through a valid UTF-7 `+…-` escape) are not reproduced and encode as `?`. Verified against `tests/golden/ascii.txt`. |
| D-10 | 8 MiB per-connection send backlog cap and 8 MiB receive backlog cap | Prevents unbounded memory growth. Original had no cap; no legitimate flow approaches it. The receive cap exists because received chunks queue until the tick thread delivers them (D-14). |
| D-11 | Ctrl+C behaves like closing the window | Clean shutdown; no protocol impact. The window close is the primary path (D-17). |
| D-12 | Fix: body state update on `0x2005` is applied; cord state update is not | C# updates bodies but only logs cords. Port preserves that asymmetry exactly. Not a fix; listed for clarity. |
| D-13 | `SecurityManager` and `TransferBuffer` carry no internal lock | C# guarded every entry point with a private per-object lock. The port assigns one owner thread per connection (reader and writer both drain through the connection's tick), so the lock would only add contention. No wire change. |
| D-14 | All application callbacks (`OnConnect`, `OnReceive`, `OnDisconnect`, `OnTick`) run on the thread that calls `AsyncServer::tick` | C# ran them on I/O completion threads and the main thread, relying on the app to lock. The port gives each connection one owner thread, which is what makes D-13 safe and removes app-level locking. Ordering per connection is unchanged: connect, then receives in arrival order, then tick. |
| D-15 | 100 ms socket send/receive timeouts on accepted sockets instead of relying on `shutdown()` to break a blocked call in another thread | Winsock does not guarantee that `shutdown()` from another thread wakes a blocked `recv`/`send`, and closing the handle under a blocked call races. Timeouts make shutdown bounded and deterministic; no wire change, and idle connections only re-check a flag. |
| D-16 | Configuration file is JSON instead of XML, and the build installs it next to the executable | Owner request. Field names and semantics are unchanged; `Billing.Port` is an integer literal rather than an attribute string. The POST_BUILD step copies `config/Certification.json` to `Config/Certification.json` beside the binary only when the destination is absent, so operator edits survive rebuilds. |
| D-17 | `GenZCert.exe` is a single Win32 GUI application that hosts both the certification server and the cluster dashboard | Owner request: one file, no separate console binary. The server's tick loop runs on a dedicated thread and the main thread pumps the window; the dashboard reads the graph the server already loaded rather than opening a second ODBC connection, so the map and the handlers cannot disagree. Protocol bytes, ordering, and database writes are unchanged: the handlers still run only on the tick thread. Consequences: MSVC-only (Direct2D/DirectWrite), the console lifecycle (ESC, Ctrl+C) is replaced by closing the window, and the MinGW preset builds the portable core with `SRO_BUILD_SERVER=OFF`. |
| D-18 | Dashboard `Browse` writes per-module executable overrides to `Config/Modules.json` beside the binary instead of a `Cluster:Modules:<Module>:Executable` setting in the reference loader's own config file | The port has no loader config; one small JSON object mapping module name to absolute path keeps the choice next to `Config/Certification.json`, so a deployment moves as one folder. The dashboard is the only writer, a malformed or missing file degrades to "start from this binary's folder", and no database row or wire byte changes. |
| D-19 | A second binary, `GenZCertConfigEditor.exe`, edits `Config/Certification.json` and browses the certification database | Owner request. It is a window application, not part of the server: `GenZCert.exe` still hosts the server and the dashboard alone (D-17). The editor links the same portable model, configuration parser, JSON writer, and ODBC layer, so the document it writes is the document the server reads; the writer is covered by round-trip tests. Saving writes a temporary file and swaps it in, so a failed write cannot truncate a working config. Database browsing is read-only (`SELECT TOP 200 *`, un-prefixed table names). MSVC-only, like the server; the MinGW preset still builds only the portable core. |
| D-23 | The editor is a Direct2D/DirectWrite window rather than a console menu, and it offers typed text fields instead of prompts | Owner request: modern GUI. It reuses the dashboard's rendering approach and palette, so the two binaries look like one product, and it resolves `Config/Certification.json` against the working directory exactly as the server does. Every field is edited in place with a caret, Tab/Shift+Tab move between fields, Ctrl+S and the `Save` button both write, and the footer says `Saved` or `Unsaved changes`. Validation mirrors `parse_config`: a missing required string or a port outside 1-65535 marks the offending field and refuses the save, so the editor cannot produce a document the server rejects. Form logic lives in `editor_model.cpp`, which is tested without a window. The database page connects on demand with the form's current values, so a corrected connection string can be tried before it is saved. |
| D-20 | The certification body's monitor is lit from the first frame | Owner request. The reference map lights a body only while its process runs, and this process is the certification module, so its own node would otherwise read as stopped. No other node lights without a process this window started, so the distinction between "running elsewhere" and "running here" survives; D-50 later lets the dashboard adopt an external module process while keeping that distinction in the card text. |
| D-21 | `Start all` launches one module every three seconds instead of all at once | Owner request. The chain runs on a one-shot timer on the window thread, so the window stays responsive while the modules come up in ascending body-id order — Certification, GlobalManager, MachineManager, DownloadServer, GatewayServer, FarmManager, SR_ShardManager, AgentServer, SR_GameServer. That leading number is the body id the map prints, not the module table's id, so the launch order is the certificate chain's order even where the module ids differ; `Stop all` and window close cancel any pending launch. Arrangement of the started windows happens after the last launch, as in the reference window. |
| D-22 | Action pills lift to a light accent tint under the pointer | Owner request. Hover is cosmetic only: it never enables a pill the click path would refuse, and a disabled pill keeps its disabled colours so the pointer cannot promise an action. |
| D-24 | Connection strings, the billing endpoint and its whitelist are stored as DPAPI blobs, output is redacted at the logger, and the editor can update database cells with a confirmation step | Owner request: encrypt the configuration and hide process output from a reader of the files. (a) `CertificationConnectionString`, `Billing.IP`, `Billing.ConnectionString`, and each `WhitelistHosts`/`WhitelistIPs` entry are written as `dpapi:` + base64 of `CryptProtectData` output (current user, current machine); the loader reveals them before validation and mapping and still accepts plaintext, so an existing file keeps working and a hand-edited one is not locked out. `Billing.Port` stays a JSON number because the schema types it as an integer, and driver names stay readable because they are not secret, so an operator can still correct a port or driver by hand. (b) Redaction happens once in `Logger::write` before the console, file, and dashboard sinks, and again wherever the dashboard prints a connection string or path, so masking cannot be skipped by adding a sink. Packet bytes, ordering, and wire strings are untouched: encrypting the wire would break third-party SRO clients. (c) The editor's database grid writes one cell at a time through a parameterised `UPDATE`, refuses primary-key columns, treats an emptied cell as SQL `NULL`, re-reads the row to detect a concurrent change, and requires an explicit confirmation dialog naming the table, column, old value, and new value; a rejection from the server (for example a foreign-key or `NOT NULL` violation) is shown in the footer and leaves the grid reloadable. This supersedes the "read-only" clause of D-19. |
| D-25 | The certification loader selects the deployed `SRO_CERTIFICATION` column names (`nID`, `szName`, `nFarmID`, …) and reads `ServerBody.Service` | Compatibility with the database the owner actually runs. The C# solution's `SELECT ID, Name, …` batch fails on that schema with `Invalid column name 'ID'`, so the server could not start its monitor at all. The port therefore selects the `n…`/`sz…` spellings in the original column *order*; the position readers, the model layout, the load order, and every wire byte are unchanged, because the names are read-only SQL and never travel on the wire. Two consequences: `Shard` has no `ShardManagerID` column, so that field keeps its default, and `nListenerPort` supplies `ServerBody.BindPort`. `Service` (absent from the C# model) is read into a non-serialized `ServerBody::service` flag: the dashboard draws only bodies with `Service = 1`, which is exactly what `_UpdateAgentCount` switches. The shard writes that live in the same file also take the deployed spellings (`UPDATE Shard SET szName = ? WHERE nID = ?`). Databases still named the C# way are not supported; that schema is no longer deployed and the recorded fixtures remain the parity oracle. |
| D-26 | The dashboard's `Setting` entry and its DPI handling | Owner request: the strip shows flat text tabs and the window must stay crisp when Windows scales it. `Setting` starts `GenZCertConfigEditor.exe` from this binary's folder and, when an editor this window started is still running or a `GenZCertConfigEditorWindow` already exists, brings that window to the foreground and logs `the configuration editor is already open.` instead of starting a second copy, so two editors can never interleave saves of the same file. The process handle is closed when the editor exits and at shutdown. All five strip entries (four pages plus `Setting` and `Reload`) draw through one routine: flat text, no icon, no cap, accent-blue text on a light grey fill when active, a lighter tint on hover. DPI awareness is per-monitor-v2, set before the window is created, with `SetProcessDPIAware` as the fallback; the initial size, the minimum size, the strips, and the map are scaled from logical units by the monitor's DPI, so hit targets match what is drawn. |
| D-27 | The editor appends rows and changes the agent count and shard settings through the schema's stored procedures | Owner request: the database page must add rows, not only edit them, and the shard knobs must go through the supported path. (a) `Add row` appends an empty draft row that is edited locally; only the cells the operator filled in are named in the `INSERT`, so an identity column or a default keeps the server's value, and an empty or `NULL` cell is omitted rather than written as an empty string. Key columns are editable on the pending row only (an existing row's key is still refused), Escape discards the draft, and a successful insert re-reads the table. (b) The three maintenance buttons issue the schema's own procedures through the ODBC call escape (`{call [dbo].[_UpdateAgentCount] (?)}`, `{call [dbo].[_UpdateShardMaxUser] (?, ?)}`, `{call [dbo].[_UpdateShardName] (?, ?)}`), with the values bound as parameters and validated first: agent count 1–8, shard id 0–32767, max users 1–32767, shard name 1–32 bytes. The same ranges the server's columns can hold, so a rejected value never reaches SQL Server. (c) The editor's table list scrolls, so all nine tables stay reachable in a short window, and the wheel goes to whichever of the list or the grid the pointer is over. |
| D-28 | The dashboard's `Reload` entry and `F5` re-read the configuration and the certification database in place, and the map opens at 80 % | Owner request. (a) `Reload` is a fifth flat strip entry and `F5` is its shortcut; both raise a flag that the server's tick thread consumes, because that thread is the only one that touches the graph the packet handlers serve from. The tick thread re-reads `Config/Certification.json` (so a corrected file is picked up, not only a corrected database row), opens a fresh ODBC connection, reads the nine tables, and replaces the rows of the existing `CertificationManager` rather than the manager itself: `CertificationManager::reload` resolves the new graph in a temporary manager first and adopts its storage, so a failed reload throws before anything is swapped and the previous graph stays in service. `CertificationDatabase::reload` likewise only replaces its connection after the load succeeds. A changed bind endpoint is logged as a warning because the listener stays bound to the endpoint it opened with; the process has to restart to move it. If the server never started, `Reload` logs that it is unavailable instead of pretending to work. (b) The default and reset zoom is 80 % instead of 90 %, applied by `fit_view` and by the `F` shortcut. No packet, wire string, or opcode changes. |
| D-29 | The editor's database page puts the shard-maintenance sub-section under the browser, gives both bands a drawn scroll bar, and defaults Shard ID to `64` | Owner request. (a) Geometry only: the four connection inputs stay under the title, the table list and grid take the middle of the page, and the maintenance divider, caption, four inputs, and three buttons are measured up from the bottom edge, so they read as a sub-section of the database page rather than a separate block above the browser. Paint order is unchanged. (b) The table list and the grid each draw a 6 px vertical scroll bar in a reserved strip on their right edge: the thumb is proportional with a 24 px floor, hidden when the content fits, and moved by the wheel, a press anywhere on the track, or a thumb drag with mouse capture. The old `scroll for more` grid hint is gone because the thumb now carries that information. (c) The Shard ID box shared by `Set shard max users` and `Set shard name` starts at `64`, the shard id the deployed database uses; it stays editable. |
| D-30 | 8 MiB cap on the accumulated `0x600D` massive payload | Prevents unbounded memory growth from a peer sending endless continuation frames. The C# original accumulated without limit; no legitimate massive message approaches the cap, and the recorded fixtures are far below it. A peer exceeding the cap raises `SecurityException`, the same path as a malformed `0x600D` packet. |
| D-31 | The dashboard's log panel scrolls: a drawn scroll bar, a wheel that scrolls the list, and a thumb drag | Owner request. The panel keeps one entry per row in a band below its column header and clips its rows to that band, so a filtered or untrimmed list cannot paint over the map or the status strip. A 6 px bar sits in the strip the rows leave free on the right edge; its thumb is proportional with a 24 px floor and is hidden when every visible entry fits. The wheel scrolls the list while the pointer is over the panel and keeps zooming the map everywhere else, so reading an old line no longer costs the operator their zoom position. A press anywhere on the track jumps to that offset, and a drag keeps the thumb under the pointer with mouse capture. Zero is the newest entry, which is the state the panel opens in; since D-48 that entry sits in the bottom row and the thumb starts at the bottom of the track. No packet, database, or configuration behavior changes. |
| D-32 | The configuration editor's header gains a `Start GenZCert.exe` / `Restart GenZCert.exe` button | Owner request: the editor must be able to open the server, and to restart it after a configuration change. The button sits in the content header on both pages, left of `Reload`/`Save` and of `Connect`, and is labelled from the process state: `Start` when no server runs from this editor's folder, `Restart` when one does (a one-second timer refreshes that state, so a server closed from its own window flips the label back). Start launches `GenZCert.exe` beside the editor with that folder as its working directory, exactly as the shell would. Restart first asks for confirmation, because every connected client is dropped: it posts `WM_CLOSE` to the server's main window and waits up to three seconds for a clean shutdown, terminating the process only if it does not exit, then launches it again. Only processes whose image path is this folder's `GenZCert.exe` are touched, so another copy elsewhere on the machine is never closed. The button changes no wire, database, or configuration behavior. |
| D-33 | A frame that sets the encrypted flag in a session without Blowfish is rejected with `SecurityException` | Found by the out-of-tree fuzz harness `tools/fuzz` (T1). The size word is re-read after framing, and only the Blowfish branch rewrites it to its plain length, so a plaintext session kept bit 15 set and handed an oversized length to `Packet(...)`. That escaped as `std::out_of_range` and was caught by `ServerInterface::OnReceive`, which logged the error and dropped the connection; the observable outcome is unchanged, but the rejection now lives in the decoder's documented exception type. No wire byte, opcode, or accepted frame changes. |
| D-34 | A `0x600D` frame shorter than the mode header it declares is rejected with `SecurityException` | Found by the same harness. A declared body of zero bytes made the mode read run off an empty packet, and mode 1 with fewer than five body bytes made the two following `read_ushort` calls run off the end; both surfaced as the packet layer's `std::out_of_range`. The decoder now checks the declared length before each read group and raises `SecurityManager::Recv->Truncated 0x600D packet.`. Frames a peer could meaningfully send are unchanged, and the connection was dropped in every case before and after. |
| D-35 | A `0x5000` frame shorter than the fields its flag byte announces is rejected with `SecurityException` | Found by the same harness. A flag byte of `0x02` (Blowfish), `0x04` (security bytes), or `0x08` (handshake) without the bytes behind it made `read_ulong`/`read_uint` run past the body and raise `std::out_of_range`; the client-role response frame had the same gap. Both roles now check the body length against the announced field set first and raise `SecurityManager::Handshake->Truncated handshake packet.`. A complete handshake is unchanged, and the connection was dropped in every case before and after. |
| D-36 | The dashboard and the configuration editor share one palette, and the dashboard's log panel resizes | Owner request. Every colour the two windows draw comes from a named `palette` namespace in each source file, so changing the theme is changing values and no drawing code names a literal. The dashboard's map gradient, dot grid, node monitors, tab strip, metric strip, popover card, action pills, and log panel all read from that palette, and the title bar switches to the dark caption colours (DWM attribute 20, with 19 for Windows 10 1809, plus the Windows 11 caption, text, and border attributes). The log panel gains an 8 px grip band on its top edge: dragging it changes the panel's height, a double click toggles between the collapsed height (the previous 158 px plus the grip) and 460 px, and the pointer shows a vertical resize cursor over it. The height is clamped whenever it is read so the map always keeps at least 160 px, and every rectangle that lays out against the panel (map, search field, filter, column header, rows, scroll bar, grip) is computed from that current height, so nothing can overlap. The log is stored newest-first: `push_log` inserts at the front and trimming drops the oldest entries from the back; since D-48 the panel walks that storage backwards, so the oldest kept line is the top row and the newest line is the bottom row. The editor's Database success dialogs all read `The database modifications have been successfully applied.`. No packet, database, or configuration behavior changes. |
| D-37 | Both windows switch between the dark and a light theme at runtime | Owner request. D-36 made dark the only theme; this adds the light one without removing dark. Each source file keeps one `Palette` struct with two `constexpr` sets, `kDarkPalette` and `kLightPalette`, and a `palette(app)` accessor returns the active one, so every drawing site reads `palette(app).…` and no colour is a literal. `App::dark_theme` starts `true` in both binaries in D-37, so dark was the look the process opened in and the light theme was opt-in for the session only; D-48 flips that default to light; neither the theme nor the switch state is written to `Config/Certification.json`, because the theme is a view preference and not server configuration. The dashboard's switch is a sixth strip entry after `Reload`, drawn by the same routine as the other five, and its label names the theme it switches *to* (`Light` in dark, `Dark` in light). The editor's switch is a button in the content header, left of the `Start`/`Restart` button, whose width is fixed at 104 logical px so that toggling its label does not reflow the buttons beside it or the page title's clip rectangle. Both switches also restyle the window frame through `apply_title_bar_theme(HWND, bool)`, which replaces the dark-only helper: DWM attribute 20, attribute 19 for Windows 10 1809, and the Windows 11 caption, text, and border attributes are all derived from the active palette, so the caption follows the page instead of staying dark over a light body. The dashboard resets its cached map gradient brush and size on a switch because the gradient holds its stop colours. Light palette: page `0xF4F6F9`, white surfaces, `0x1B2029` text, accent `0x2F6FDB`; the editor's light danger red is `0xB03A28` and its accent hover `0x1F5FC8`, so both stay legible on white. No packet, database, or configuration behavior changes. |
| D-38 | The folder holding the binaries holds only the two executables and `Config/`, and a `dist` target stages exactly that tree | Owner request: the build output must contain the apps and the configuration and nothing else. (a) Under the Visual Studio generator every static library and symbol file landed beside the executables, so the runnable folder also held four `.lib` and nine `.pdb` files. `CMAKE_ARCHIVE_OUTPUT_DIRECTORY` and both PDB directory variables now point at `build/<preset>/obj/<config>/`, which is where they belong: the linker reaches them through the target graph and no process reads them at run time. The `Release` and `Debug` folders therefore hold `GenZCert.exe`, `GenZCertConfigEditor.exe`, and the runtime `Config/` tree. (b) `cmake --build --preset <preset> --target dist` runs `cmake/stage_dist.cmake`, which deletes and recreates `build/<preset>/dist` and copies in only the two executables and `Config/Certification.json`. It ships the source sample document rather than the build tree's copy, so an operator's edited file with DPAPI blobs and the `.bak-*` sibling an editor save leaves behind never travel with a build (D-24). `dist` is not part of the default build, so a plain `cmake --build` remains a build, and it depends on both executables so it cannot stage a stale or missing binary. No packet, database, or configuration behavior changes. |
| D-39 | The editor's `Database` page connection inputs support caret placement, selection, and the clipboard | Reported defect: the connection fields could not be selected and Ctrl+C/Ctrl+V did nothing, while the same-looking fields on the `Configuration` page worked. Three causes, all fixed. (a) The shortcuts were tested in `WM_CHAR` against `wparam == 'A'`, but Windows delivers `0x01`, `0x03`, and `0x16` there, so `Ctrl+A`, `Ctrl+C`, and `Ctrl+V` never fired on either page; they are now handled in `WM_KEYDOWN`, where `wparam` is the virtual key. (b) `WM_KEYDOWN` returned early for every key while a connection input was focused, which included the shortcuts; the per-page block now handles the keys a single-line input needs and lets the clipboard shortcuts run first. (c) The inputs had no selection model: a press put the caret at the end of the text, the mouse never started a drag, and the field painted no highlight. They now keep their own `db_caret` and `db_anchor`, so a press places the caret under the pointer, a drag or Shift+Left/Right/Home/End extends the selection, a plain arrow collapses it, and Shift+Tab/Tab move between the eight inputs with the caret at the end of the one that gains focus. Typing, `Ctrl+V`, `Backspace`, and `Delete` replace the selection instead of appending, `Ctrl+A` selects the whole value, and `Ctrl+C` copies it; the password field copies its real text even though it paints bullets. The selected run is painted with the same accent fill the configuration fields use, measured after the bullet mask is applied so the highlight lines up with the dots. Caret placement reuses one measured-prefix helper shared with the configuration fields. Nothing about the connection strings, the DPAPI round-trip, or what `Connect` sends to the server changes. |
| D-40 | The editor's `Database` page grid cells edit like a text box, a scrolled grid row cannot paint over the column header, and each maintenance action reports itself | Reported defects, three causes, all fixed. (a) Pasting with a cell being edited wrote into an *Agent count* box instead. `app.db_field` was only cleared when a press landed inside another input, and a click on a grid cell is not an input, so the connection-field branch of the `Ctrl+A/C/V` block still matched and ran first. `begin_cell_edit` now clears `db_field`, `chrome_click` clears it on any press that misses every input, and the clipboard block tests `grid_row >= 0` before `db_field >= 0`. The cell draft also gains the selection model D-39 gave the connection fields — its own `grid_anchor` beside `grid_caret`, with `Ctrl+A` selecting all, `Ctrl+C` copying, `Ctrl+V` replacing the selection, Shift+Left/Right/Home/End extending from the anchor, a plain arrow or Home/End collapsing it, and `Backspace`/`Delete` removing the selected run — and the selected run is painted with the accent fill. (b) A partly scrolled top row painted over the column headers, because the grid's only clip spanned `area`, which includes the header band. The row loop now has its own `PushAxisAlignedClip` over `area.top + kGridHeaderHeight .. area.bottom`, so a row is cut at the header's lower edge. (c) All three shard-maintenance buttons and the two write paths reported one generic sentence. `maintenance_action_name` names the procedure, and the status bar reads `Agent count set to 3. _UpdateAgentCount ran.` (or `… failed. <driver message>`), `Wrote the new value to <table>.`, and `Inserted <n> value(s) into <table>.` instead. The shipped `database/SRO_CERTIFICATION.sql` also disagreed with its own schema: it creates `ServerBody`, `ServerCord`, `Shard`, `Module`, `Content`, `Division`, `Farm`, `FarmContent`, and `ServerMachine`, but all twelve of its procedures referenced the underscore-prefixed `_`-forms that only exist in the separate `SILKROAD_CERTIFICATION` schema, so `_UpdateAgentCount` failed with `Invalid object name '_ServerBody'` on a database built from this script. The procedure bodies now name the tables the script creates. No wire, opcode, or packet behavior changes. |
| D-41 | A double click selects the whole value of a `Database` page input | Reported defect: double-clicking a connection input placed a caret and left nothing selected, so the fastest way to replace a value was `Ctrl+A`. Cause: the editor's window class was registered without `CS_DBLCLKS`, so Windows never synthesised `WM_LBUTTONDBLCLK`; the second press arrived as another `WM_LBUTTONDOWN` and collapsed the word selection the first press had started. The class `style` now includes `CS_DBLCLKS`, which diverts every second press from `WM_LBUTTONDOWN` to `WM_LBUTTONDBLCLK`, so the press body moved into `handle_press(App&, HWND, D2D1_POINT_2F)` and the new handler calls it for any press that misses a `Database` input, leaving every other control's behaviour byte-identical. Inside a `Database` input the double click commits an open grid-cell draft, focuses the field, anchors at offset 0 through `place_db_caret(0)`, runs `select_all_db`, arms the drag state, and captures the mouse, so dragging straight out of the double click extends from the start of the value instead of moving the caret. A double click in the grid still opens the cell editor. No packet, database, or configuration behavior changes. |
| D-42 | A `Database` page key cell is read-only but still selectable, so its value can be read and copied | Reported defect: the primary-key cell of every grid could not be selected, so the id of a row could be read from the row but never copied out of it, and the read-only rule was invisible. Cause: `table_spec` named the key `ID` while the shipped `database/SRO_CERTIFICATION.sql` declares `nID` as the primary key of every table but the composite `FarmContent`. No cell therefore matched `key_columns`, so every cell was treated as editable, and a write on one of those tables would have run `UPDATE … WHERE [ID] = ?` against a column that does not exist. The spec now names `nID`, and a unit test checks the key of every table the editor opens against the shipped schema. The key cell then opens in a read-only mode instead of refusing the press: `App::grid_read_only` switches the cell paint to the grid-header fill with a muted border instead of the white box and accent border, and keeps the cell's caret and selection live. Every cell opens like a text box: a press places the caret under the pointer and arms a drag, whether or not the cell is writable, a drag extends the selection, and a double click selects the whole value on the same `select_all_grid` path D-41 gave the inputs. `Ctrl+A` and `Ctrl+C` work on both kinds of cell, and typing after a selection replaces it. On a key cell, typing, `Backspace`, `Delete`, and `Ctrl+V` are ignored. `Enter` and `Escape` close the cell without a write dialog and report `Read-only key cell closed.`, and opening one reports `The nID key is read-only; select it to copy its value.` (`nID` is the column's real name, or `Key columns` for the composite table). The cell geometry moved into `grid_cell_rect`, the single source for the paint, the hit test, and the drag extent, and `caret_for_text` gained the `IDWriteTextFormat` and inset the caller measures with, because a grid cell draws in `fmt_grid` with a 4 px inset while the inputs draw in `fmt_field` with 10. No cell value, update statement, or packet changes. |
| D-43 | The `Database` page grid scrolls sideways with a horizontal scroll bar | Owner request: the wide certification tables (`Shard`, `ServerBody`, `ServerMachine`, `ServerCord`) cut off every column past the card's right edge, and `App::grid_scroll` already existed in the cell geometry but nothing moved it. The grid now draws a horizontal bar along the bottom of its card, the twin of the vertical bar: a faint track and a muted thumb, hidden when the columns already fit. A press on the track jumps the columns to that position, the thumb can be dragged past the track's ends like a native bar, and `WM_MOUSEMOVE` keeps it under the pointer until release. The wheel still moves rows; `Shift`+wheel and `WM_MOUSEHWHEEL` (a tilt wheel or a touchpad gesture) move the columns; and a window resize clamps the offset so a narrower card cannot leave an empty strip on the right. `grid_hscroll_limit` measures the summed `grid_column_widths` against the card, `grid_bar_height` reserves `kScrollbarWidth + 4` from the row band only while the bar is drawn, and `grid_rows_rect` is now the one rectangle the row clip, the row loop, the vertical bar, and the vertical scroll limit measure from, so no row paints under the bar and the last row stays reachable. The scroll-bar math became a length/offset core with vertical and horizontal thumb and pointer helpers, and `draw_scrollbar` takes the axis. No packet, database, or configuration behavior changes. |
| D-44 | The `Database` page adds, edits, and deletes a whole row through a modal form, replacing D-27's pending draft row | Owner request: the row workflow from the original `src/tools/config_editor.cpp` had to reach this editor, with the Direct2D page kept as it was. (a) The band under the table list holds `Add row`, `Edit row`, and `Delete row`; the first two open one form card that covers everything below the connection inputs, so the table list, the grid, and the shard-maintenance block take no clicks while it is open. The form shows every column of the loaded table, one box each, with a `NULL` tick on every box; the ticks and boxes scroll inside the card, and `Cancel`/`Save row` (`Insert row` when adding) sit in its footer. A box left empty is left out of the statement rather than written as an empty string, and a ticked box binds SQL `NULL`, never the four characters `NULL`. `Edit row` and `Delete row` act on `App::grid_selected_row`, which a press on a grid row sets and which is painted with the accent border. (b) `Save row` sends one parameterised `UPDATE` naming every changed non-key column, so a row cannot be half-applied: the box that changed is compared with the value the grid loaded, unchanged columns are not named, and nothing happens when nothing changed. `Delete row` refuses unless a key probe matches exactly one row, the same rule the cell write uses, so a scrolled or reloaded grid cannot delete the wrong row. Both ask for confirmation and name the work: the update lists each column with its old and new value, the delete names the key, and the insert lists the columns it will write. (c) A key column is read-only in an edit — shown, selectable, and copyable, but a press reports `A key column is not changed here: delete the row and add a new one instead.` — while an add must name it: every key in `database/SRO_CERTIFICATION.sql` except `FarmContent.nID` is a plain `NOT NULL` integer with no identity and no default, so refusing it, as the first cut did, made `Division`, `Farm`, and the rest impossible to insert into. `row_form_locked_column` is the one predicate for both, so the paint, the hit test, the character handler, `Delete`, `Ctrl+V`, and the focus choice agree. (d) The key validation, the stale-row probe, the parameter list, and the report text moved into shared helpers in `editor_db_edit.cpp` (`key_refusal`, `key_predicate`, `probe_statement`, `probe_changed`, `update_parameters`, `write_outcome`), so the single-cell write, the whole-row update, and the delete cannot drift apart. The pending draft row, its `insert_hot` flag, its button, and the `add_pending_row`/`insert_pending_row`/`discard_pending_row` functions are gone. Verified on screen against `localhost\SQLEXPRESS`: an edit of `Module` row 4 wrote `szName`, an insert into `Division` wrote `nID = 201` with `szDBConfig` bound `NULL`, and that row was then deleted. No packet, configuration, or wire behavior changes. |
| D-45 | A `ServerBody` row with `Service = 0` is not part of the certification graph | Reported defect: opening `GlobalManager` showed every agent and game server as active, including the slots the database marks `Service = 0`. Cause: the loader read all rows and set a non-serialized `ServerBody::service` flag that only the dashboard map consulted, while `write_acknowledge_lists` serialised `data_.bodies` as-is and the protocol handlers searched it as-is. So the spare rows reached every client in the `0xA003` acknowledge and could be matched by `0x6003`, and only the map hid them. `CertificationManager::drop_bodies_out_of_service` now runs first in the constructor, before `validate_lists`, `apply_runtime_relations`, and `resolve_certification`, and erases every body with `service == false` plus every cord that named one, because an edge to a dropped slot could not be resolved by a peer. One place filters, so the acknowledge bytes, the handler lookups, and the map cannot disagree, and a reload re-applies it through the same constructor. The `snapshot_from_graph` check stays as a guard for a graph a test builds by hand. Verified against `localhost\SQLEXPRESS` with 23 `ServerBody` rows (14 of them `Service = 0`): the dashboard now reports `Topology loaded: 9 bodies, 8 cords`, down from 23 and 63. No wire format, opcode, or configuration changes. |
| D-46 | Dashboard buttons centre their labels, and `Reload` and `Start all` explain their wait in a map banner | Reported defects, three causes. (a) Every button drew its label with `fmt_log_text`, which is leading-aligned, so a label sat left of centre inside its pill; the node card's four buttons had the same defect. A dedicated `fmt_button` format (`Segoe UI` 11, `DWRITE_TEXT_ALIGNMENT_CENTER`) is now used by `draw_action_pill`, the node card, and — since D-47 — the log panel's type-filter pill, and the inner padding shrank from 8 to 4 logical units because the alignment, not the padding, now places the text. (b) `Reload` gave no sign that the wait is expected. `show_notice` draws a bordered banner at the top centre of the map, and `clear_notice` removes it. The clear is driven by the server's own `certification graph reloaded:` / `reload failed;` log line, not by the next topology snapshot: the tick thread republishes every 500 ms, so a periodic publish can arrive while the reload still runs and would retire the banner early. (c) `Start all` spaced its launches three seconds apart silently. It now raises `Only 3 seconds between every module` when the chain starts, and the banner comes down when the last module has been launched. Both banners have a 30 s backstop deadline cleared by the existing one-second clock tick, so a task that never answers cannot leave a message on screen, plus a 1.2 s minimum visible time because a reload against a small database finishes inside a single tick and would otherwise flash unreadably. The banner is drawn last on the cluster page so a node card cannot cover it, and it is only drawn on that page: it describes a map action. |
| D-47 | Node-card actions follow the module's state, the certification card has none, and the map row gains an SMC card | Owner request. (a) The card for the Certification body now shows only its machine, module, shard, division, and run state; its four buttons are gone and the card is 44 logical px shorter, because that body is this process and none of those actions can apply to it. Cards for every other module keep the four actions, and hit testing uses the same "has actions" flag as painting, so a click can never land on a button that was not drawn. (b) A card's `Hide` label becomes `Unhide` while windows this window hid for that body still exist, reusing the same `node_windows_hidden` state the click already toggled; the map action row keeps its existing `Hide all` / `Unhide all` behaviour. (c) `Start` is painted in the disabled colours and ignored by both hover and click while `ModuleState::running` is set; `Stop` and the existing exit poll clear that flag, which makes the button clickable again without a reload. D-49 adds the mirror gate for `Stop` and `Hide`, so they are no longer always available; `Browse` stays unchanged. (d) A fourth action pill under `Hide all` toggles a card anchored beside the row instead of launching a file. SMC is not a certification body, so it uses a reserved negative key in the module-state map and in the deferred `Browse` message; the shared `browse_module`, `start_module`, `stop_module`, `hide_module_windows`, and `unhide_module_windows` paths then work for it unchanged. The card shows the selected path (or the default `SMC.exe` beside this binary), its run state, and the same four buttons, with `Browse` persisting under the `SMC` key of `Config/Modules.json` — the file the other module overrides already use. A second press of the pill, a press outside either card, a page change, or Escape closes the card. (e) The pill's label is centred with the same `fmt_button` as the other pills, which also fixes the type filter's remaining leading-aligned label. No packet, opcode, database, or configuration behaviour changes. |
| D-48 | Both windows open in the light theme, and the dashboard log reads oldest above newest | Owner request. (a) `App::dark_theme` now starts `false` in `dashboard.cpp` and `editor_window.cpp`, so both processes open in the light palette and retain their runtime switches: the sixth dashboard strip entry and the editor header button now offer `Dark`. The palette sets, the DWM title-bar styling, and the saved configuration are untouched; the theme remains a session-only view preference. This supersedes the dark default recorded in D-37. (b) `push_log` still inserts the newest entry at the front and trims the oldest from the back, but `draw_log_panel` now walks that vector in reverse, puts the oldest kept row at the top of the band and the newest in the bottom row, and starts each frame from the bottom so the newest line stays visible. Scroll offset zero therefore means "bottom of the list"; the wheel's positive delta moves up towards older lines, track presses map the bottom of the track to zero, and the scroll-bar thumb starts at the bottom and moves up as older lines are revealed. Filtering, the row count, and the 200-entry cap are unchanged. No packet, opcode, database, or configuration behavior changes. |
| D-49 | `Stop` and `Hide` on every module card are disabled until that module is running | Owner request: the mirror of the `Start` gate in D-47. `card_button_enabled` now owns all four actions for a body id — `Browse` is always enabled, `Start` requires a stopped module, and `Stop`/`Hide` (including the `Unhide` label for hidden windows) require `ModuleState::running`. The SMC card uses the same rule through its reserved key. Because paint, hover, and click all call that one predicate, a disabled button is greyed, never lights on hover, and posts no action; stopping a module or having it exit on its own greys `Stop`/`Hide` and re-enables `Start` in the same frame. The map's `Start all`/`Stop all`/`Hide all` pills and the action handlers are untouched. No packet, opcode, database, or configuration behavior changes. |
| D-50 | A module opened outside the cluster is detected and its node card becomes controllable | Owner request. The one-second clock tick now samples the process list with `CreateToolhelp32Snapshot`. For every serving body (and SMC) that has no live process tracked yet, the dashboard matches the process image name against `<module>.exe` and against the basename of any `Config/Modules.json` override, confirming the latter by full image path so an unrelated process with the same name is not adopted. When several copies share an image name the newest pid wins, so the process the operator just opened is the one adopted. A match creates a `ModuleState` with `owned = false` and no process handle: the monitor lights, `Start` greys out, and `Stop`/`Hide` follow the same enable rule as dashboard-launched modules. `Stop` opens a short-lived `PROCESS_TERMINATE` handle only for the clicked external pid; `Hide` already works from the pid alone. The next ticks clear the state when that pid disappears, and shutdown never terminates adopted processes because no owned handle exists. The card text reads `running outside cluster, pid N` for an adopted process, so the distinction from `running, pid N` survives (D-20). A per-process name lookup and a `SYNCHRONIZE` probe on each tick keep the display honest when an external module exits. No packet, opcode, database, or configuration behavior changes. |
| D-51 | The product version is `1.2.0`, taken from one constant, and both window titles print it | Owner request: the dashboard title read `GenZCert — Certification cluster` and named no version, so a screenshot could not say which build it came from. The product version was also stated three times (`project(... VERSION 0.1.0 ...)`, `kVersion` in `main.cpp`, and a literal in the editor's entry point) and nothing bound the copies together. `src/common/version.hpp` now holds `replace::common::kVersion = "1.2.0"`, and the server entry point, the editor entry point, and both window titles read it. The dashboard title is `GenZCert 1.2.0`; the editor's is `GenZCert 1.2.0 — Configuration`, matching the `—` separator the old titles used. CMake's project version is raised to `1.2.0` for the build metadata, and the comment on the header says the two must stay in step. The `Application` tab's `Version` row and the editor sidebar print the same string, so they can no longer disagree with the title. No packet, opcode, database, or configuration behavior changes. |
| D-53 | `ShardManagerID` support and the VS2026 presets from PR #1, on the deployed schema | PR #1 (Wegs96): the loader selects and reads the shard manager body id, and the build moves to Visual Studio 2026 (`cmake_minimum_required` 4.2, `Visual Studio 18 2026` generator, README requirements MSVC v145/CMake 4.2). After the reference-schema rebuild was rolled back, `main` again uses the deployed `nID`/`szName` spellings (D-25), so the support lands on that schema: the shipped script's `Shard` gains a nullable `nShardManagerID` column seeded with 7 (the `SR_ShardManager` body), and the loader selects it last, in the original column order, reading it into `Shard::shard_manager_id` — the field the acknowledge already serialized, previously left at its default. The column is nullable, matching the reference schema, so editor row inserts that omit it still work; the PR's original `NOT NULL` column without an insert value would have rejected the seed insert. This supersedes the D-25 clause that the field keeps its default. No wire layout changes: the serialized field existed and was zero; it now carries the seeded body id. |
| D-54 | The editor describes each SQL connection by login type instead of a raw connection string | The `Certification` and `Billing` rows each show Server, Database, a login-type selector (`Windows login`, `SQL login`, `Remote SQL`), User, Password (masked) and Extra options, in place of the two free-text connection-string boxes. `Windows login` writes `Integrated Security=True` and switches the user and password boxes off; `SQL login` writes `User ID`/`Password`; `Remote SQL` is a SQL login that also writes `Encrypt=True;TrustServerCertificate=True`, for a `host,port` server across the network. The JSON document is unchanged: the form is built from the stored .NET connection string with `parse_sql_connection` and written back with `build_sql_connection` (`connection_string.cpp`), so the server reads exactly the same keys as before. Keys the form has no box for (`Application Name`, a custom `Driver`, `Encrypt` outside the remote mode) are kept verbatim in Extra options, so editing a field never drops them. A user is required unless the login is Windows. No packet, opcode, database, or server behavior changes. |
| D-55 | Log lines in the dashboard can be selected and copied | Owner request, to read and report an error without retyping it. A press on a log row selects it, a drag or shift-click extends the selection, and dragging past the top or bottom edge scrolls. `Ctrl+A` selects every visible line, `Ctrl+C` copies, `Esc` clears the selection, the `Copy all` / `Copy selected` button in the filter row copies, and a right-click menu offers copy selected, copy all visible lines, select all, and clear. A line is copied whole as `[time] type: text` with CR LF endings, not as the clipped text the row shows. The selection is a range of line ids, so it survives new lines arriving and old ones being trimmed. Display only: nothing is sent to a module and no log content changes. |
| D-56 | `Start` and `Start all` find a module's executable by name before asking for `Browse` | Owner request. The order is: the path chosen with `Browse` (`Config/Modules.json`); then `<Module>.exe` in the dashboard's folder and up to four folders below it; then the same in the folder above it, which is where a server tree with one folder per module keeps the siblings. A path found this way is saved to `Config/Modules.json` and logged, so the next start needs no search. The search stops after 20,000 entries, so a root that is a whole drive cannot freeze the window. When nothing is found, a single `Start` logs the file name and opens `Browse` (the operator then presses `Start` again); `Start all` never opens a dialog, so it logs each missing module, tells the operator to press `Browse` on its card, and counts it as skipped. The Certification body is this process, so it is logged as `this is the running server` and not searched for. The post-build step that copied a sample `Config/Certification.json` next to `GenZCert.exe` is removed: the source file is not in the repository, so the step failed every build. |
| D-57 | The MSVC presets target VS2022 by default and VS2019 by name, not VS2026 only | Owner request: the machines this builds on run Visual Studio 2019 and 2022, so the VS2026-only builder from PR #1 (D-53) could not configure there. `cmake_minimum_required` and the presets file return to CMake 3.25, the `msvc` base preset generates with `Visual Studio 17 2022` (so `msvc-debug`/`msvc-release` keep their names and `build/<preset>` folders), and new `msvc2019-debug`/`msvc2019-release` presets generate with `Visual Studio 16 2019` in `build/msvc2019-*`. Both compilers build the tree clean today (MSVC 14.29 and 14.44, full test suites pass); a VS2026 install can still be used by overriding the generator. No source, packet, database, or configuration behavior changes. |
| D-58 | The editor shows the I-beam only over text that takes text, decided from the pointer's real position | Reported defect: hovering the editor's buttons showed the text (I-beam) cursor. Cause: `WM_SETCURSOR` decided from `last_cursor`, the position saved by the last `WM_MOUSEMOVE`, but the message carries no coordinates and can be handled before that move is processed — so after leaving a field for a button the shape was computed for the field and stuck until the next move. It now asks the system for the current pointer position (`GetCursorPos`/`ScreenToClient`, scaled like `mouse_point`) and refreshes `last_cursor` from it. The same pass stops offering the I-beam over button areas inside field boxes: the login-type segments, a switched-off user/password box, and the row form's `NULL` tick. Display only: no packet, database, or configuration behavior changes. |
Bug compatibility is intentional: `0x631C` produces no reply; `0x6003` does not
compare the requested IP with the socket peer (TODO in the original); the
certification body is moved last; empty tables only log Fatal.

## 9. Acceptance criteria

1. MSVC x64 CMake configure/build succeeds with `/W4 /permissive-` and no warnings
   in ported code. MinGW portable-core build succeeds with `-Wall -Wextra`.
2. `ctest` passes all unit, golden, and loopback integration tests.
3. Golden parity for:
   - Blowfish standard vectors plus C#-generated samples;
   - security table digest and samples;
   - count/CRC/`GenerateValue`/`G_pow_X_mod_P`/`KeyTransformValue` sequences;
   - `FormatPacket` byte streams for plain, security-bytes, and Blowfish modes;
   - massive-packet assembly;
   - model sizes and populated model bytes;
   - full acknowledge list bytes;
   - ASCII/CP1252 read/write edge cases.
4. Protocol integration test with two real `SecurityManager` peers over loopback:
   `0x5000`/`0x9000` handshake, `0x2001`, successful and failed `0x6003`,
   `0x6005`, `0x2005`, `0x6008` with `0x6310` (fake DB), `0x631C` no reply, unknown
   opcode logging path.
5. Billing integration test: whitelist allow/deny, server-state body, silk body and
   checksum, invalid `JID`, 500 path, serial handling.
6. Dashboard: `GenZCert.exe` builds under MSVC with no warnings as a single Win32
   GUI binary, opens with the live topology (or the demo map when the database is
   unreachable), and the layout and graph-source unit tests pass; a card click fills
   the detail panel. Closing the window exits the process within a second and
   releases the certification and billing ports. The MinGW matrix builds only the
   portable core and contains no GUI sources.
7. `GenZCertConfigEditor.exe` builds under MSVC with no warnings (D-19); its saved
   document parses back through `parse_config` with every field intact, which the
   configuration writer tests assert. A saved connection string, billing IP, and
   whitelist entry are `dpapi:` blobs that read back through `reveal`, the file
   contains no readable password, host, or IP, and a plaintext document still
   loads. A database cell write is parameterised, refuses key columns, and refuses
   a row that changed after it was read (D-24).
8. No C# file modified during the port (verified by hashes at the time; the C#
   tree has since been removed from the repository).
9. Live checks not possible in this environment are named in the final report:
   minimal live SQL Server coverage, real SRO modules, production traffic.

## 10. Risks and mitigations

| Risk | Mitigation |
| --- | --- |
| .NET Framework marshalling/serialization edge cases (ByValTStr truncation, CP1252/UTF-7, packed sizes) | C# golden generator using .NET Framework 4.8 `csc`; fixture tests before porting dependent code. |
| Security handshake role inversion is easy to get wrong | Encode as an explicit mode and golden-test the `0x5000`/`0x9000` flow; integration test asserts pre-handshake rejection. |
| ODBC driver differences (18 defaults to encryption) | Driver fallback list; explicit `Encrypt=no` default; connection mapping tests; document operator override. |
| Threading regressions (use-after-free, deadlock, ordering) | Shared ownership, single shutdown path, FIFO writer queue, loopback stress test with concurrent connects. |
| Protocol bug "fixes" by well-meaning cleanup | PRD deviation table; reviewers compare against C#; golden bytes. |
| No live SQL Server in the dev environment | Fake row/provider tests; optional env-gated integration test; explicit "not verified" report. |

## 11. Open questions for approval

1. Is the approved deviation set in §8 acceptable, especially D-6/D-7 (fail fast,
   keep serving on billing errors) and D-10 (backlog cap)?
2. Is omitting the unreachable C# types in §7 acceptable under "full parity"?
3. Is Windows x64 with MSVC the required release build, with MinGW only as a
   portable-core check?
