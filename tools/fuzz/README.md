# Out-of-tree fuzz harnesses

Tooling for the parsers in `src/`. Nothing here is product code: the harnesses
live outside `src/`, are not part of any CMake preset, and no product source
includes them. The product tree keeps its zero-dependency rule.

## Why this toolchain

The host has three compilers, and only one can build a sanitized binary:

| Toolchain | AddressSanitizer | libFuzzer | Result |
| --- | --- | --- | --- |
| MSVC 14.44 (`cl`) | yes (`/fsanitize=address`, `clang_rt.asan_dbg_dynamic-x86_64.dll`) | no | **used** |
| clang 21.1.8 | no — the install ships no `compiler-rt` (`clang_rt.asan_dynamic.lib` is missing) | no | unusable |
| MinGW gcc 16.2 | no — no `libasan` in the distribution | no | unusable |
| WSL | n/a | n/a | not installed |

So the harness is a self-contained mutational fuzzer on top of MSVC +
AddressSanitizer. There is no coverage feedback: `fuzz::mutate` applies one of
seven operations (bit flip, interesting byte, block insert, block delete, token
insert, splice with another seed, run overwrite) to a seed drawn from the
corpus. That is deliberate — it needs no extra dependency and it still explores
the decoder's branch space far past the recorded fixtures.

If `compiler-rt` is installed later, the same `exercise()` functions can be
wrapped in `LLVMFuzzerTestOneInput` and driven by libFuzzer; nothing else in the
harnesses depends on `main`.

## Targets

| Target | Binary | Surface |
| --- | --- | --- |
| `t1` | `fuzz_t1_security.exe` | `SecurityManager::recv` → `transfer_incoming` / `transfer_outgoing`, in four connection states: plaintext before the handshake, plaintext after it, Blowfish, Blowfish + security bytes |
| `t2` | `fuzz_t2_text.exe` | `parse_http_request`, `json::parse` (+ tree walk), `parse_config`, `map_connection_string` → `to_odbc_string` → `redact_connection_string` |

Seeds: `t1` uses every `key<TAB>hex` value in `tests/golden/` (230 recorded C#
frames). `t2` uses whole files in `tools/fuzz/seeds/text/` (real HTTP heads with
CRLF line endings, real JSON documents including `config/Certification.json`,
real .NET and ODBC connection strings).

## Usage

```powershell
# build only
.\tools\fuzz\run.ps1 -BuildOnly
.\tools\fuzz\run.ps1 -Target t2 -BuildOnly

# run every recorded seed once; any escaped exception is a finding
.\tools\fuzz\run.ps1 -Sweep
.\tools\fuzz\run.ps1 -Target t2 -Sweep

# bounded campaign (0 = until Ctrl+C)
.\tools\fuzz\run.ps1 -Iterations 200000
.\tools\fuzz\run.ps1 -Target t2 -Iterations 300000 -Rng 7

# reproduce a crash slot
.\tools\fuzz\run.ps1 -Replay build\fuzz\last_input.bin
```

`run.ps1` locates Visual Studio with `vswhere`, runs `vcvars64.bat`, compiles
with `/std:c++20 /W4 /permissive- /EHsc /fsanitize=address /Zi /Od`, and copies
the ASan runtime DLL beside the executable. Warnings are treated as defects:
the build must stay clean.

## Crash slot

Every iteration stores the input it is about to run in a file-backed mapping,
so a crash leaves the bytes behind without a write per iteration:

```
offset 0  : uint64 little-endian payload length
offset 8  : payload bytes (capacity 1 MiB)
```

Default slots: `build/fuzz/last_input.bin` (T1) and
`build/fuzz/last_text_input.bin` (T2). Extract the payload before replaying:

```powershell
$bytes = [System.IO.File]::ReadAllBytes("build/fuzz/last_input.bin")
$len = [BitConverter]::ToUInt64($bytes, 0)
[System.IO.File]::WriteAllBytes("build/fuzz/repro.bin", $bytes[8..(7+$len)])
```

## What counts as a finding

Both harnesses treat the documented rejections as clean input:
`SecurityException` and `PacketException` for T1, `HttpParseError`,
`JsonError`, and `ConfigError` for T2. Only these outcomes matter:

- an AddressSanitizer report (heap/stack overflow, use-after-free, OOB read);
- an exception type outside the documented set (printed as
  `escaped exception (...)`, first 20 dumped to `build/fuzz/*escape-*.bin`);
- a hang, or an uncaught exit such as `0xC0000409`.

## Findings so far

Campaigns run on 2026-11, before and after the fixes below: T1 300 000 + 200 000
+ 300 000 iterations across four connection states, T2 300 000 iterations; no
AddressSanitizer report. Final T1 state: `--sweep` `230 seeds, 0 escaped`, and
`done: 300000 iterations, 0 escapes in 209500ms`.

### Fixed: encrypted flag in a plaintext session (T1, LOW, D-33)

`--sweep` used to report two escapes, `format_packet.blowfish` and
`format_packet.encrypted_security_bytes` (both 26 recorded bytes):

- `std::out_of_range("Packet: constructor range exceeds the buffer")`.
- Cause: the size word is re-read at `src/common/net/security_manager.cpp:816`
  and only the Blowfish branch rewrites it to its plain length, so a plaintext
  session kept bit 15 set and passed an oversized length to `Packet(...)`.
- Fix: the frame is now rejected with `SecurityException("...Encrypted frame
  without Blowfish.")` at the same point. The connection is dropped either way,
  so the observable outcome is unchanged; the rejection just uses the decoder's
  documented exception type. `--sweep` now reports `230 seeds, 0 escaped`.

### Fixed: `0x600D` frame smaller than its own mode (T1, LOW, D-34)

A massive frame whose size word was too small for the mode byte it declares
raised `std::out_of_range` from `Packet::read_byte` / `read_ushort`:

- 6 bytes (size 0): `read_byte()` on an empty body.
- 7-10 bytes with mode 1: `read_ushort()` past the end.
- `part_size = packet_size - 1` underflows for size 0; the existing 8 MiB cap
  still rejected it, so there was no unbounded growth.

The decoder now checks the declared length before each read group and raises
`SecurityManager::Recv->Truncated 0x600D packet.`. Covered by
`Recv rejects a 0x600D frame shorter than its mode` in
`tests/unit/test_security_manager.cpp`.

### Fixed: `0x5000` frame shorter than its flags announce (T1, LOW, D-35)

A handshake frame whose flag byte promised fields it did not carry (for example
`0x08` with no key material) ran `read_ulong` / `read_uint` past the body and
raised `Packet: read past the end`. Both roles now check the body length against
the announced field set first and raise
`SecurityManager::Handshake->Truncated handshake packet.`. Covered by
`Recv rejects a 0x5000 frame shorter than its flags announce`.

## Not verified

- Coverage-guided fuzzing (needs `compiler-rt`).
- Multi-hour or multi-process campaigns; no corpus persistence beyond the seeds.
- Real SRO client traffic, live SQL Server, and the ODBC paths behind
  `connection_string`.
- Any sanitizer other than MSVC AddressSanitizer (no UBSan on this toolchain).
