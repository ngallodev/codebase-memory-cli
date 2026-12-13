# Design: stop re-hashing the executable on every CLI invocation

Follow-up research for `<worktree>` (detached at `origin/main`).
Read-only, design only: no repository file was edited, no test was created or run, nothing was
pushed. Scratch benchmark code lives only in `/tmp/cbm-fp`.

BACKLOG reference: `BACKLOG.md` item "0. Stop re-hashing the executable" under "Performance,
timing and benchmarking roadmap" (`<repo>/BACKLOG.md:309-330`).

---

## Executive summary

- The build fingerprint is a **SHA-256 over the complete executable file**, exchanged as 64
  lowercase hex characters. It is the exact-build identity used for cohort isolation, HELLO
  admission, daemon startup self-check and index-worker executable verification.
- The hash implementation is **not software-only**: `cbm_sha256` has runtime-selected x86
  SHA-NI and ARMv8 SHA2 backends (`src/foundation/sha256.c:1-10`, `160-212`,
  `114-158`). This machine is an Intel Xeon E5-2680 v4 (Broadwell): AVX2 yes, SHA-NI no, so it
  falls back to the portable transform.
- Measured on this machine with the installed 322,816,752-byte dev binary:
  - `cbm_sha256` portable: **2.0 s** (~162 MB/s);
  - OpenSSL `sha256sum`: **1.17 s** (~276 MB/s);
  - `cat binary > /dev/null` (page-cached read): **0.084 s**;
  - `codebase-memory-cli status --json`: **2.7-3.0 s**; `search` 2.4 s; `snippet` 2.6 s;
    `trace` 2.6 s; `projects` 3.3 s; `--version` 0.006 s;
  - `strace -c`: 4,932 `pread64`, of which 4,926 x 64 KB on the executable fd = the whole
    image; total syscall time 4.8 ms, so this is **CPU hashing, not I/O**.
- A faster hash alone cannot fix it here: SHA-NI/ARM SHA2 are already used where present;
  on this CPU the best SHA-256 implementation is roughly 1.7x the current one (0.8 s saved),
  while a different fast hash (e.g. BLAKE3-class) could save ~1.9 s but changes the algorithm.
- **Recommended: a persisted, owner-only full-digest cache keyed by the same file identity the
  in-process fast path already trusts** (device, inode, size, mtime, ctime, plus nlink), stored
  under the per-account runtime directory, re-validated on the same fd, atomic and best-effort.
  It preserves the exact-bytes property on filesystems with trustworthy metadata, needs no wire
  change, and removes ~2.0 s from every command (expected `status` ~0.4-0.6 s).

---

## Part 1 - How the build fingerprint works today

### 1.1 Identity pipeline

For every one-shot CLI process that joins the index (`status`, `search`, `snippet`, `trace`,
`coverage`, `query`, `architecture`, `projects`, `doctor`, `index`, ...), `main()` builds a
`cbm_daemon_build_identity_t` before doing any work:

1. `main_build_identity()` (`src/main.c:1583-1641`) calls
   `cbm_index_supervisor_capture_build_fingerprint()` (`src/main.c:1587`).
2. That function (`src/operations/index_supervisor.c:176-207`) captures the fingerprint once
   per process into `g_build_fingerprint` by calling
   `cbm_daemon_runtime_process_build_fingerprint(getpid(), ...)`.
3. `cbm_daemon_runtime_process_build_fingerprint()` (`src/daemon/runtime.c:1335-1351`)
   acquires this process's mapped image and hashes it, returning 64 hex characters.
4. `main_build_identity()` then resolves and hardens the cache directory and computes a
   second, cheap fingerprint: `cbm_sha256_hex(canonical_cache, strlen(canonical_cache))`
   (`src/main.c:1637`) - the *cache* fingerprint, not the executable one.

Call sites of `main_build_identity()`: `src/main.c:1809` (`doctor`), `2318`
(`main_local_cli_daemon_execute`), `3445` (one-shot `LOCAL_CLI` role), `3613` (daemon /
hook / index-worker roles). The stateless role (`--version`, plain `--help`) never builds an
identity - measured 0.006 s.

### 1.2 Where the bytes are hashed

`cbm_daemon_build_fingerprint_native_file()` has one implementation per OS family:

- POSIX (`src/daemon/service.c:358-404`): `fstat` the fd, then loop
  `pread(fd, buffer, min(remaining, 64 KB), offset)` -> `cbm_sha256_update`, then `fstat`
  again and require device/inode/size unchanged and `offset == st_size`.
- Windows (`src/daemon/service.c:675-731`): `ReOpenFile` the image, `GetFileInformationByHandle`,
  `ReadFile` in 64 KB blocks -> `cbm_sha256_update`, then compare file identity and size again.

`DAEMON_SERVICE_IO_CAP` is 64 KB (`src/daemon/service.c:22`). The final digest is hex-encoded
by `digest_to_hex()`.

`cbm_daemon_build_fingerprint_file(path, out)` (`service.c:406-426` POSIX, `733-759`
Windows) opens a path and hashes it. It is used for install/update candidate verification
(`src/cli/cli.c:1434`, `1562`, `11878`, `13669`), not for the per-command identity.

### 1.3 Image acquisition and identity bracketing per OS

`runtime_process_image_reference_acquire(process_id, reference, fingerprint)`
(`src/daemon/runtime.c:1101-1289`) is the only acquire site:

**Windows (`runtime.c:1111-1161`)**
- `OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION)`, `QueryFullProcessImageNameW` snapshot before
  and after, extended-path `CreateFileW` with `FILE_SHARE_READ | FILE_SHARE_DELETE` and
  `FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN`.
- `runtime_windows_file_snapshot()` before/after; `runtime_windows_file_snapshot_same()`
  (`runtime.c:708-719`) compares volume serial, 64-bit file index, size and last-write time.
- The persisted key additionally uses `FILE_BASIC_INFO.ChangeTime` (`runtime.c:955-972`).

**macOS (`runtime.c:1162-1201`)**
- `proc_pidinfo(PROC_PIDTBSDINFO)` instance snapshot, `proc_pidpath`, then
  `open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)`.
- `runtime_mac_process_maps_file_executable()` walks `PROC_PIDREGIONPATHINFO` to prove the file is
  the executable mapped into the process (`runtime.c:760-788`).
- `runtime_mac_stat_same()` (`runtime.c:751-758`) compares device, inode, size, mtime, ctime.
- Process instance re-snapshotted after hashing.

**Linux (`runtime.c:1202-1242`)**
- Opens `/proc/<pid>` as a directory (`O_DIRECTORY | O_NOFOLLOW`), then `openat(..., "exe")`.
- `fstat` before; hash; `fstat` after; `runtime_posix_stat_same_image()`
  (`runtime.c:790-797`) compares device, inode, size, mtime, ctime.
- Re-opens `exe` a second time and requires the same identity (`verify_fd`), then closes both.

The FreeBSD/NetBSD branch (`runtime.c:1243-1280`) follows the same POSIX shape via `sysctl`.

### 1.4 The in-process cache

`runtime_fingerprint_cache_*` (`src/daemon/runtime.c:801-1095`) is a single-entry cache:

- key `runtime_fingerprint_key_t` = device, inode, size, mtime sec/ns, ctime sec/ns
  (`runtime.c:833-842`; on Windows the seconds fields carry FILETIME ticks and ns are zero);
- lookup/store under an `atomic_flag` spinlock (`runtime.c:863-896`);
- only this process's own image is cached; a peer's key is marked invalid
  (`runtime.c:922-931`);
- a freshly hashed digest is committed only after the acquire chain proves the identity after
  the hash equals the identity before it (`runtime.c:938-943`).

The design comment (`runtime.c:801-825`) states the reasoning: POSIX ctime moves on every
write and cannot be set back; Windows keeps a running image locked; therefore the metadata key
is sufficient *within one process lifetime*. It also explicitly notes: "The cache is
process-local: a fresh process (a hook, a CLI call) still hashes its own image once."

### 1.5 Consumers of the fingerprint

| Consumer | Where | What it enforces |
|---|---|---|
| Version cohort | `src/daemon/version_cohort.c:195-212` (record encode), `238-252` (decode), `746` (`cbm_version_cohort_acquire`) | One lifetime cohort per account: version, build, cache fingerprint and ABIs recorded in the owner-only runtime directory; a client with a different build gets a conflict (or a read-only lease when it cannot verify) |
| Stable rendezvous HELLO | `src/daemon/runtime.c:3266-3272` (encode), `503-515` (compare) | The 133-byte HELLO carries the claimed build; the daemon compares against its active identity. The endpoint key deliberately excludes build fingerprint (`src/daemon/service.h:1-8`, `src/daemon/runtime.h:26-40`) |
| Daemon-side peer verification | `runtime_peer_image_verify()` (`runtime.c:1378-1430`), `runtime_activation_peer_matches_claim()` (`runtime.c:2087-2102`) | The claimed build must match the *actual mapped image* of the kernel-identified peer. Metadata match against the active image skips hashing; a distinct copy is hashed once and then kept in `verified_peer_images` (#1955) |
| Daemon startup | `cbm_daemon_runtime_service_start_reserved()` (`runtime.c:2870-2890`) | The daemon hashes its own image and requires it to equal the identity it was launched with |
| Control request (status/stop/activation) | `runtime.c:3266-3272`, status decode `3343-3344` | The requester's claimed build is checked against its peer image; the response carries the daemon's build |
| Index worker | `src/operations/index_supervisor.c:176-207` (capture), `320-337` (child verify), `1114-1157` (argv handoff) | The child verifies its own image against the fingerprint the parent passed in argv before doing work |
| Install/update | `src/cli/cli.c:1434`, `1562`, `11878`, `13669` | Verify a downloaded/staged candidate's bytes before installation |

Note: `daemon_version` is a test-suite name (`tests/test_daemon_version.c`), not a CLI command;
the version/admission policy it tests lives in `daemon/service.c` and `daemon/runtime.c`.

### 1.6 The security property

**Exact-build cohort isolation**: only a process whose executable is byte-identical to the
running daemon's executable may share its cohort, cache, store and protocol session. Combined
with the kernel-authenticated peer identity on the socket, it also proves the *claim* ("I am
build X") matches the *mapped image*, not just an argv string.

It protects against:

- a stale daemon serving a freshly installed client (or vice versa) across protocol/ABI
  changes;
- mixed installs (`/usr/local/bin`, `~/.local/bin`, a worktree build, a package-manager copy)
  silently sharing state;
- a dev rebuild joining the release daemon's cohort;
- a partially completed upgrade (new binary, old daemon);
- an index worker running an image different from the one the parent verified;
- a client lying about its build to talk to a daemon it does not match.

It does **not** protect against a same-user attacker who can rewrite the binary, the runtime
directory or the cache. `src/main.c:1616-1617` states this explicitly for the cache path
("Replacement of this owner-only path by the same already-compromised OS account is outside
the v1 threat boundary"). It is an exact-build identity check, not an anti-malware integrity
check.

### 1.7 Attacks and mistakes the identity must keep preventing

| Scenario | Today's behavior | What the fix must preserve |
|---|---|---|
| Binary replaced at the same path (rename-over) | New inode -> rehash -> new digest -> cohort conflict / shutdown | Must not hit a cache keyed on the old identity |
| Binary rewritten in place | mtime/ctime roll (size may not change) -> rehash | ctime (POSIX) / ChangeTime (Windows) must be part of any persisted key |
| Rebuilt dev binary | New digest | Same |
| Two installs, identical bytes, different paths | Full hash once -> equal digest -> admitted (intended) | Byte identity, not path identity |
| Two installs, different bytes | Digest differs -> build conflict | Never share a cache entry |
| Hard links | Same inode and content; writes through either link roll ctime/mtime | Key on inode + ctime, not path |
| Overlay / NFS / SMB | Inode and timestamps may be unstable or attribute-cached | Must fail safe: skip the persisted cache where metadata is untrustworthy, or accept only same-host coherent metadata |
| Symlink swap | `/proc/pid/exe` is a magic link; POSIX path opens use `O_NOFOLLOW`; runtime dir uses dir-fd walks | Cache file must be opened `O_NOFOLLOW` under a verified dir fd |
| Image changed during the hash | before/after stat + verify fd; no cache commit | Persisted cache must apply the same bracket |
| Image deleted/replaced while running | `/proc/pid/exe` still names the mapped inode (`st_nlink == 0`) | Do not persist entries for unlinked images |
| Concurrent CLI processes | Process-local cache only | Persisted writes must be atomic; lost updates are harmless |
| Read-only runtime dir | Commands still work (slower) | Cache failures must never fail a command |

---

## Part 2 - Measurement of the hash cost

### 2.1 Implementation

`cbm_sha256` (`src/foundation/sha256.c`) is a FIPS 180-4 SHA-256 with three block
compression backends selected once at runtime:

- portable C transform (default fallback);
- ARMv8 SHA2 intrinsics on aarch64 (Apple/Linux/Windows), gated by `HWCAP_SHA2` /
  `hw.optional.arm.FEAT_SHA256` (`sha256.c:114-158`);
- x86 SHA-NI intrinsics, gated by CPUID (`sha256.c:160-212`, probe `214-278`).

So the answer to "software only?" is **no**: hardware acceleration exists and is used when the
CPU has it. On this machine it does not: `/proc/cpuinfo` has `avx2` but no `sha_ni` flag
(Intel Xeon E5-2680 v4, Broadwell), so the portable transform runs.

### 2.2 Throughput measured on this machine

Benchmark harness (scratch, `/tmp/cbm-fp/sha_bench.c`) links the repository's `sha256.c`
read-only and hashes the installed 322,816,752-byte binary:

```
cc -O2 -I<worktree>/src -o sha_bench sha_bench.c \
   <worktree>/src/foundation/sha256.c <worktree>/src/foundation/secure_random.c
./sha_bench ~/.local/bin/codebase-memory-cli 3
```

| Measurement | Time for 322.8 MB | Throughput |
|---|---|---|
| `cbm_sha256` (portable, this CPU) best of 3 | 1.995 s | 161.8 MB/s |
| `sha256sum` (OpenSSL, this CPU) | 1.171 s | 275.7 MB/s |
| `openssl speed -evp sha256` (16 KB blocks) | - | 244.9 MB/s |
| `cat binary > /dev/null` (page cache) | 0.084 s | ~3.8 GB/s |
| `codebase-memory-cli --version` | 0.006 s | no identity built |

CLI wall times (`time`, warm page cache, no daemon):

| Command | Wall |
|---|---|
| `status --json` | 2.7-3.0 s |
| `search ... --query benchmark --limit 5 --json` | 2.41 s |
| `snippet ... --qualified-name cbm_now_ns --json` | 2.64 s |
| `trace ... --function-name cbm_now_ns --json` | 2.59 s |
| `projects --json` | 3.28 s |
| `daemon status` (one run) | 5.43 s |
| `--version` | 0.006 s |

`strace -c -f` on `status`: 4,932 `pread64`, 4,926 of them 64 KB reads of the image fd
(322.8 MB total), 4.8 ms total syscall time. (The exact count scales with binary size and the
number of open SQLite handles; the BACKLOG's 5,191 is the same phenomenon on its build.)
CPU time of `status` is 2.3-2.6 s user,
matching the hash microbench (2.16 s user). **The hash is essentially the whole cost.**

### 2.3 What a faster hash or hardware acceleration alone would save

- **Hardware acceleration alone**: already implemented; zero benefit on a CPU without
  SHA-NI / ARM SHA2. On a CPU with it, SHA-256 typically runs at 1-2 GB/s, so the 322 MB hash
  becomes ~0.2 s - the problem largely disappears, but only on newer hardware.
- **Faster SHA-256 software**: OpenSSL-class ~276 MB/s here -> 1.17 s, saving ~0.8 s (30%).
  A hand-optimized AVX2/SIMD SHA-256 for a single stream might reach ~300-350 MB/s; realistic
  saving 0.9-1.1 s.
- **A different fast hash** (BLAKE3-class, AVX2): multiple GB/s, could save ~1.9 s - but it
  changes the identity algorithm, the documented meaning of the 64-hex field
  (`src/daemon/service.h:60-63`) and every stored/compared fingerprint. It needs a security
  review and a coordinated wire-compatible rollout (the field is opaque 65 bytes, so the wire
  size does not change).
- **Larger I/O buffer / mmap**: irrelevant; syscall time is 4.8 ms.

Conclusion: hash-only work is capped at roughly 2x on this class of CPU and does not address
the repeated full read. The persisted identity is what removes the cost.

---

## Part 3 - Options

Legend: "preserves" means the exact-bytes identity property is still what authorizes cohort
admission; "weakens" means a different property (metadata, linker identity, sampled content)
becomes authoritative.

### (a) Persisted digest cache in the owner-only runtime dir

**What it is.** Extend the existing single-entry in-process cache with a small, owner-only,
on-disk table storing `{key, digest}` entries, where `key = (st_dev, st_ino, st_size,
st_mtime_ns, st_ctime_ns)` (+ `st_nlink`, `st_uid` as hardening) read from the already-opened
image fd. A lookup happens only after the image fd is opened and `fstat`-ed; a hit is accepted
only if the after-hash/after-lookup `fstat` equals the before identity (and the platform's
mapped-image verification still passes). The cache is shared by all CBM processes of the
account; every process still proves its image identity, it just skips re-reading bytes whose
identity is unchanged.

**Where.** `src/daemon/runtime.c` (`runtime_fingerprint_cache_lookup/store`,
`runtime_build_fingerprint_resolve`, `runtime_fingerprint_cache_commit`,
`runtime_fingerprint_key_t`), a configure setter in `runtime.h`, and the runtime-dir path from
`src/main.c` / `src/daemon/ipc.c`.

**Security property.** **Preserves** exact-byte identity under the assumption that the OS file
identity uniquely identifies content changes - the exact assumption the in-process fast path
already makes (`runtime.c:801-825`) and the same fields `runtime_posix_stat_same_image` already
trusts (`runtime.c:790-797`). The stored value is a full SHA-256, not a shortcut. It does not
weaken under the "mistake" threat model (rebuild, replace, upgrade, two installs, hard link),
because all of those roll inode/ctime/size/mtime.

Threat model caveats:

- Same-user attacker: can forge the cache; **out of scope**, same as today's cache dir
  (`src/main.c:1616-1617`). A cross-user attacker cannot write the 0700 runtime dir.
- Network / overlay filesystems: NFS attribute caching can serve a stale `fstat` while the
  bytes on the server changed. The current full-hash path is still safe there because it reads
  the actual bytes; a persisted hit would not be. Mitigation: detect the image filesystem
  (`fstatfs` on Linux/macOS, `GetVolumeInformationW` on Windows) and skip the persisted cache
  on network/unknown filesystems.
- Coarse timestamps: FAT/exFAT (2 s) or a filesystem with second-granularity times could
  collide for a same-size rebuild. Mitigation: require non-zero nanosecond fields on POSIX, and
  skip on filesystems without ChangeTime semantics on Windows.
- Inode reuse: include `st_nlink` and refuse entries for unlinked images.

**Pros.** No wire/protocol change; one ~1 KB file; works for every command and every CPU;
reuses the existing key struct, lookup/store structure and commit rule; expected `status`
~0.4-0.6 s (2.0 s removed). Can also serve daemon startup (the daemon hashes its own image
once at start) and index workers.

**Cons / risks.** New on-disk state to validate; filesystem guard needed; test seams must
clear both layers; multi-install needs a small table instead of one entry; must never fail a
command when the runtime dir is read-only or corrupt.

**Effort: M.**

### (b) ELF build-id / Mach-O LC_UUID / PE debug GUID plus size+mtime

**What it is.** Derive identity from the platform linker identity embedded in the image:
ELF `NT_GNU_BUILD_ID`, Mach-O `LC_UUID`, PE CodeView `RSDS` GUID (or reproducible-build hash),
combined with size and mtime. Full hash only when the build-id is missing or differs.

**Security property.** **Weakens** it from "exact bytes" to "linker identity". Build-ids are
not tamper-evident: an in-place patch of `.text` leaves the note untouched, so a modified
binary keeps the same identity. It is strong against rebuilds/replacements (a relink almost
always changes it) and against mixed installs, i.e. against mistakes - but not against a
writer who knows what they are doing. Under a threat model of "cohort isolation between honest
builds", acceptable; under "the binary may have been modified", not.

**Pros.** First-run cost is milliseconds even with no cache; no runtime state; cross-platform
in principle.

**Cons / risks.** Three parsers to write and test; build-id may be absent (stripped, some
toolchains, macOS ad-hoc); PE GUIDs can be absent; mtime is attacker-settable (size+ID are not
content proofs); still needs the full hash on mismatch; does not accelerate the daemon's
self-check unless the daemon adopts the same scheme. Build-id equivalence for byte-identical
copies is fine (same file content -> same ID).

**Effort: M.**

### (c) Embed a build-time hash in the binary

**What it is.** A generated header carrying a hash of the source tree / object files / a
post-link digest, printed for diagnostics and possibly used as a fast identity.

**Security property.** **Weakens** unless the runtime re-verifies the bytes. The embedded value
is inside the thing it describes, so it cannot be a hash of the final image without a fixed
point. Variants:

- input/source hash: changes when source changes, but says nothing about the actual binary;
- "hash excluding this field", zeroed at runtime: still requires hashing the whole image to
  check - no win;
- linker build-id: that is option (b);
- release signature / fs-verity: real tamper-evidence, but verification also reads the bytes,
  and it is an install-time or kernel-enforced property, not a per-command one.

**Pros.** Zero runtime cost if trusted; useful as a `--version`-style label and for
reproducible-build checks.

**Cons / risks.** A binary can lie about itself; patching the embedded value is trivial for a
writer. Not usable as an admission authority.

**Effort: S-M** (but low value).

### (d) Let a running daemon of the same cohort vouch for the image

**What it is.** The client connects to the per-account daemon (the rendezvous key deliberately
does not depend on the build fingerprint, `service.h:1-8`) and asks "who am I?"; the daemon
opens the client's `/proc/<pid>/exe` (or platform equivalent) and either metadata-matches it
against its retained active image or hashes it once and remembers it in
`verified_peer_images` (the machinery already exists for HELLO, `runtime.c:1378-1430`). The
daemon returns its own build fingerprint; the client adopts it after the daemon proves the
client's image equals the daemon's.

**Security property.** **Preserves** (and arguably strengthens the trust story): the verifier is
the daemon, which checks the kernel-identified peer's *mapped image*, not the client's claim.
The client trusts the daemon, which it already does for all its data.

**Pros.** No client-side hashing at all on a warm daemon; leverages existing verified-image
caching; the daemon has already paid its own hash once.

**Cons / risks.** Chicken-and-egg with the version cohort: `main_build_identity()` must run
before `cbm_version_cohort_acquire()` (`src/main.c:3445` vs `3474`), so the flow must be
reordered (probe first, cohort second) or the cohort record must tolerate an unverified
identity. Requires a new control operation or HELLO variant (wire change), careful handling of
mismatched builds that must still be able to talk for diagnosis/activation, cold start with no
daemon still hashes, and read-only/no-daemon environments need a fallback. Larger concurrency
surface (cohort/activation ordering).

**Effort: L.**

### (e) Faster hash only

**What it is.** Improve `cbm_sha256` for CPUs without SHA extensions (better scalar transform,
or use another cryptographic hash).

**Security property.** **Preserves** it if the algorithm stays SHA-256 over exact bytes. A
different hash preserves the property in kind but changes every fingerprint and both ends must
agree; old/new builds would report a build conflict (which they already do across builds).

**Pros.** Small, local, benefits every full-hash path (daemon start, install verification,
worker verification). No new state.

**Cons / risks.** Capped at ~1.7x on this CPU (0.8 s saved); hardware acceleration cannot be
invented on a CPU that lacks it; a new algorithm is a compatibility/security-review event.
Does nothing for cold-cache I/O.

**Effort: S.**

### (f) Hash only a sampled/partial set of pages

**What it is.** Hash e.g. the first and last N MB plus size/mtime.

**Security property.** **Weakens severely.** A sample can only prove difference, never identity:
a same-size binary with a change in an unsampled region collides, and an attacker can pad to
match. Dev rebuilds that only change one function would regularly produce false identities,
which is exactly the cohort-isolation failure this is meant to prevent. It could only be used
as a fast *negative* filter, which does not help the common case (unchanged binary).

**Effort: S**, but **not acceptable** as an authority.

### Option comparison

| Option | Property | First-run cost | Steady-state cost | Wire change | Effort | Verdict |
|---|---|---|---|---|---|---|
| (a) persisted digest cache | Preserves (metadata assumption already used) | 0 | ~0 | no | M | **Recommend** |
| (b) build-id + size/mtime | Weakens to linker identity | ~0 | ~0 | no | M | Acceptable only for a mistake model |
| (c) embedded hash | Weakens unless re-verified | 0 | 0 | no | S-M | Label only |
| (d) daemon vouches | Preserves | full hash on cold start | ~0 | yes (new op/HELLO) | L | Later architecture |
| (e) faster hash | Preserves | ~1.2 s | ~1.2 s | no (same algo) | S | Complement only |
| (f) sampled pages | Weakens severely | ~0.1 s | ~0.1 s | no | S | Reject |

---

## Part 4 - Recommended design: (a) + keep (e) as a small follow-up

### 4.1 Design

Extend the existing own-image fingerprint cache with an L2 persisted table:

- **Location**: `<runtime_dir>/image-fingerprints`, where `runtime_dir` is the already
  per-account owner-only directory `<parent>/cbm-daemon-<euid>` produced by the endpoint
  construction (`src/daemon/ipc.c:1096-1108`). It is created and validated as owner-only
  (0700 on POSIX, owner ACL on Windows) by the existing code (`private_runtime_open`,
  `cbm_daemon_ipc_private_directory_secure`).
  Using the runtime dir (not the cache dir) matches the BACKLOG and keeps the identity cache
  independent of per-project cache configuration.
- **Contents** (fixed size, little-endian, versioned):

  ```
  magic "CBMFP1\0" | u32 version | u32 entry_count | u32 reserved | entries[8]
  entry: u32 valid | u64 device | u64 inode | u64 size | u64 nlink
         | i64 mtime_s | i64 mtime_ns | i64 ctime_s | i64 ctime_ns
         | char digest[65]
  ```

  8 entries cover the installed release, `~/.local/bin`, worktree/dev builds and a few
  upgrades. Invalid/zero entries are ignored. A file larger than the exact expected size is
  ignored (never partially parsed).
- **Read validation**:
  1. open `openat(runtime_dir_fd, "image-fingerprints", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)`
     (`O_NONBLOCK` so a FIFO planted at that name cannot block the open before `fstat` rejects it,
     as in the regular-file helper at `src/daemon/service.c:416`);
  2. `fstat`: regular file, `st_uid == geteuid()`, `(st_mode & 077) == 0`, exact size;
  3. read fully (read-only, no locks needed - rename gives atomic replacement);
  4. parse strictly; match the full key; copy the 65-byte digest.
- **Write**:
  1. read the current table (or start empty), replace the matching slot or the oldest;
  2. build the buffer with `cbm_alloc(CBM_MEM_CLASS_OTHER, ...)` and release with `cbm_free`
     (memory-core ratchet forbids new raw `malloc` in `runtime.c`, whose baseline is 45 sites in
     `scripts/memory-core-baseline.txt:33`);
  3. `openat(dir_fd, "image-fingerprints.tmp.<pid>", O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW, 0600)`,
     write fully, close;
  4. `renameat` over the final name; ignore every failure.
- **Re-validation bracket** (must mirror the existing one):
  - lookup only inside `runtime_build_fingerprint_resolve()` after the L1 miss, and only when
    `process_id == runtime_current_process_id()` and the key is valid;
  - on a hit, the caller's existing `fstat(after)` + `runtime_*_stat_same_image(before, after)` +
    Linux `verify_fd` checks still run; if they fail, the hit is discarded;
  - commit to L2 only from `runtime_fingerprint_cache_commit()` when `!cached` and
    `before == after` (the existing rule).
- **Filesystem guard**: before lookup/store, check the image fd's filesystem:
  - Linux: `fstatfs(fd)` - skip for `NFS_SUPER_MAGIC`, `CIFS/SMB`, `FUSE_SUPER_MAGIC`,
    `EXFAT_SUPER_MAGIC`, `OVERLAYFS` only if `st_ino` is unstable (overlay is usually fine; NFS/SMB/FUSE are the
    unsafe ones). exFAT is skipped on Linux too: its timestamps advance in 10 ms steps, so the
    nanosecond fields are usually nonzero and the non-zero check below does not exclude it, yet
    a same-size rewrite within one step can leave mtime and ctime unchanged;
  - macOS: `fstatfs` + `f_fstypename` ("nfs", "smbfs", "autofs", "webdav", ...);
  - Windows: `GetVolumeInformationW` for the volume of the image handle gives the filesystem
    name - skip FAT/exFAT (no reliable ChangeTime). That call does not identify network drives,
    so also run a remote-volume check (`GetDriveTypeW` on the volume root returning
    `DRIVE_REMOTE`, plus a UNC-path check on the final path) and skip network shares. If either
    check fails or returns an unknown result, treat it as a cache miss (skip the persisted
    layer).
  - Require nanosecond fields non-zero on POSIX; otherwise skip the persisted layer.
- **Fallback**: any error (missing dir, read-only FS, EACCES, corrupt file, wrong owner,
  symlink) means "miss" and the full hash runs. A command must never fail because the cache
  could not be used - this is the same best-effort rule as diagnostics.
- **Disable switch**: `CBM_FINGERPRINT_CACHE=0` (and a test seam). Useful for benchmarking and
  for the acceptance measurement itself.

### 4.2 Cross-platform details

| Platform | Identity fields | Extra guard | Cache file IO |
|---|---|---|---|
| Linux | `st_dev`, `st_ino`, `st_size`, `st_mtim`, `st_ctim`, `st_nlink` | `fstatfs` network-FS skip; ns timestamps; `/proc/<pid>/exe` fd | `openat` + `renameat` under runtime dir fd |
| macOS | `st_dev`, `st_ino`, `st_size`, `st_mtimespec`, `st_ctimespec`, `st_nlink` | `fstatfs` `f_fstypename` skip; `proc_pidpath` fd | same POSIX path |
| Windows | volume serial, file index, size, last-write, `ChangeTime`, `NumberOfLinks` | skip network/FAT/exFAT volumes | `CreateFileW`/`MoveFileExW` or `ReplaceFileW` on the runtime directory handle; ACL inherited from the owner-only runtime directory |

The key stays in `runtime_fingerprint_key_t`; Windows keeps FILETIME ticks in the seconds fields and zero nanoseconds (existing convention, `runtime.c:832-842`), so serialization is uniform.

### 4.3 Step-by-step implementation plan

1. **Path plumbing** (`src/daemon/runtime.h`, `src/daemon/runtime.c`, `src/main.c`)
   - Add `bool cbm_daemon_runtime_fingerprint_cache_configure(const char *runtime_dir);`
     and a `_reset_for_testing()` that clears both L1 and L2 (unlink or bypass).
   - In `main.c`, call it with `cbm_daemon_ipc_endpoint_runtime_dir(endpoint)` before each
     `main_build_identity()` call site (1809, 2318, 3445, and 3613 - reorder endpoint
     creation before identity on 3613 where it is safe, or accept "no L2" there in phase 1).
2. **Serialization and parse** (`src/daemon/runtime.c`)
   - `runtime_fingerprint_key_serialize/deserialize`, `runtime_fingerprint_table_read`,
     `runtime_fingerprint_table_write`. Use fixed-size stack buffers for the ~1 KB table; no
     allocation needed for read. For write, `cbm_alloc(CBM_MEM_CLASS_OTHER, size)` /
     `cbm_free`.
3. **File cache lookup/store**
   - `runtime_fingerprint_persisted_lookup(key, out)` and
     `runtime_fingerprint_persisted_store(key, digest)`; called from
     `runtime_build_fingerprint_resolve()` and `runtime_fingerprint_cache_commit()`.
4. **Filesystem guard**
   - `runtime_fingerprint_image_metadata_trusted(int native_file)` per platform.
5. **Logging**
   - `cbm_log_debug("fingerprint.cache", "layer", "persisted", "hit", "1"/"0")` only - no
     user-visible noise, no paths in the message.
6. **Test seams**
   - Keep the existing `cbm_daemon_runtime_fingerprint_cache_*_for_testing` semantics and make
     `reset` clear L2, so existing tests (`tests/test_daemon_runtime.c:5782-5909`) keep
     passing. Disable L2 while the hash stub is active so stub-based assertions observe the
     same call counts.
   - Add an explicit seam to point the L2 directory at a temp dir (integration fixture).
7. **Docs**
   - `docs/CONFIGURATION.md`: `CBM_FINGERPRINT_CACHE`.
   - `docs/PERFORMANCE_BASELINE.md`: record the before/after numbers and the measurement
     command.
   - BACKLOG item 0: note the design and acceptance.
8. **Formatting/lint**
   - `clang-format-20`, `cppcheck` through `scripts/lint.sh`; `scripts/lint-memory-core.py`
     must stay at baseline (no new raw sites).

### 4.4 Failure modes and expected behavior

| Failure | Behavior |
|---|---|
| Runtime dir read-only | Lookup may work; writes fail silently. Commands work, just slower |
| Cache file corrupt / truncated / wrong version | Ignore, rehash, optionally rewrite |
| Cache file wrong owner or mode | Ignore (never trust it) |
| Cache file is a symlink | `O_NOFOLLOW` -> ignore |
| Binary rebuilt/replaced/upgraded | Key rolls -> miss -> rehash -> new entry |
| Binary on NFS/SMB/FUSE | Persisted layer skipped; full hash every time (correct, slower) |
| Coarse timestamps | Persisted layer skipped |
| Unlinked running image (`st_nlink == 0`) | Not stored |
| Multiple installs | Up to 8 entries; LRU replacement |
| Concurrent processes | Atomic rename; last writer wins; a lost update costs one future rehash |
| Different `CBM_RUNTIME_DIR` | Separate caches; both correct |
| Hash changed under the read | Existing before/after bracket rejects; no commit |
| Same-user attacker | Can forge cache; out of scope (documented) |

Expected result on this machine: `status` 2.7 s -> ~0.5 s, `search`/`snippet`/`trace`
2.4-2.6 s -> ~0.3-0.5 s; `--version` unchanged; first run after a rebuild pays the full hash once.

### 4.5 Relevant existing test suites

| Suite | File | What it covers for this change |
|---|---|---|
| `daemon_version` | `tests/test_daemon_version.c` | Exact-bytes fingerprint of fixture files (`:218`), fail-closed HELLO without a fingerprint (`:389`), conflict formatting |
| `version_cohort` | `tests/test_version_cohort.c` | Cohort record encode/decode/compare, read-only lease, conflict semantics |
| `daemon_bootstrap` | `tests/test_daemon_bootstrap.c` | Startup identity, endpoint/runtime-dir validation, fingerprint cache reset seams (`:1182`, `1213`) |
| `daemon_runtime` | `tests/test_daemon_runtime.c` | In-process cache hit/miss/key-roll (`:5788-5849`), no-commit-on-change (`:5856-5882`), hashes once per process (`:5889-5910`), peer admission |
| `daemon_ipc` | `tests/test_daemon_ipc.c` | Runtime directory privacy/ownership, endpoint security |

Run: `scripts/test.sh --suites daemon_version,version_cohort,daemon_bootstrap,daemon_runtime,daemon_ipc`
(never the full gate for iteration; Jenkins full gate before delivery, per BACKLOG).

### 4.6 Integration/E2E acceptance checks (no unit tests)

These are end-to-end through the real CLI, in a private `CBM_RUNTIME_DIR`/`CBM_CACHE_DIR`
(the `scripts/test-runtime.sh` pattern), asserting behavior rather than internals:

1. **No re-hash across processes**: run `status --json` twice in the same private runtime
   dir. Count `pread64` on the image fd with `strace -f -e pread64` (or compare wall time):
   second run must perform no full-image read. Bound: second run well under 1 s on this repo
   (target 0.5 s).
2. **Rebuild rolls the key**: copy the binary to a fixture path, run once, replace it with a
   different build (or `touch` + append a byte), run again - a full hash must occur and the
   result must differ (cohort conflict if a daemon holds the old build).
3. **In-place change**: same size, rewrite one byte, restore mtime - ctime still rolls ->
   rehash.
4. **Two installs**: identical copies at two paths share the digest (admitted); different
   builds at two paths never share an entry.
5. **Corruption**: truncate/garble the cache file -> command still succeeds and rehashes.
6. **Hostile cache**: symlink, wrong owner, mode 0644 -> ignored, no crash.
7. **Unwritable runtime dir**: commands still succeed (slower) when cache writes fail. Do not
   use `chmod 500`: endpoint setup restores an owned runtime directory to 0700
   (`src/daemon/ipc.c:2227-2240`). Use a fixture that keeps directory access but fails the
   write, such as a read-only bind mount (or a full size-limited tmpfs) over the runtime dir.
   Also check that a FIFO at `image-fingerprints` falls back without hanging.
8. **Default output unchanged**: `--version`, `--help` and every command's stdout without
   new flags must be byte-identical to the pre-change outputs.
9. **Cohort isolation**: existing `daemon_version` / `version_cohort` scenarios still pass;
   a mismatched-build client is still refused.

### 4.7 Rollout

- Phase 1 (M): L2 cache on Linux with the FS guard and the disable switch; E2E checks 1-4,
  7-8.
- Phase 2 (S): macOS and Windows key/guards; E2E on those platforms through the existing
  Windows benchmark/validation workflows (manual `workflow_dispatch` only) and the Jenkins
  full gate.
- Phase 3 (optional, S): faster portable SHA-256 (option e) to cut cold first-run cost.
- Phase 4 (optional, L): daemon-vouched identity (option d) if the cohort ordering is
  redesigned - only worth it if cold-start hashing remains a pain point after phase 1.

### 4.8 Why not the others now

- (b) build-id: weaker property for a similar amount of platform code.
- (c) embedded hash: no verification without re-reading the bytes.
- (d) daemon vouching: best long-term architecture but needs a wire change and a cohort
  reordering; (a) already removes the cost with no protocol risk.
- (e) faster hash: complementary, capped at ~1.7x here.
- (f) sampling: cannot prove identity.
