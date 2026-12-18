# Backlog

## Five-slice upstream merge trial — 2026-10-03

- [x] Validate and integrate the first five upstream PR milestones through
  `4d8ac9e1cea0d645a02f876f47536c54a5bfa406`. Isolated merge source is reconciled:
  native trace representation, numeric daemon admission logging, EINTR-safe
  backoff, native help and registry selector filtering. Three branch-sync merges
  accompany five PR merges/five non-merges (13 ancestry commits total).
  Full Jenkins #54 passed at `d3e2ac40` (7,528 tests, zero failures; TSan 671
  passed). Main was fast-forwarded after validation. Final origin publication
  and branch receipts are recorded in run evidence `final-promotion.json`.
  The ancestry gap is 665, reduced by 13; the global semantic audit remains open.
  Canonical full-hash dispositions and acceptance are in the 308 audit's
  “Five-slice upstream ancestry trial” section; evidence is in the existing
  CBM-UPSTREAM-SOL-20261002-R2 run's `five-slice-merge-trial/` directory.


## Resolved

- [x] Installer fork defaults and AST/watcher/macro/COUNT integration landed via
  PR #12; Windows/macOS repairs via PR #13 (`bbabc073`). PR #14 is merged on
  current main; historical release claims below remain revision-specific.


- [x] Release-tooling implements deferred npm/PyPI/public publication,
  removes Claude automation, enables CodeRabbit, adds Linux-only prerelease
  selection. Package migration is deferred until exact fork assets and checksums
  exist; the previously merged package revisions are retained. PR #14 is merged; real artifact
  qualification remains open; these are implementation-complete tasks only.

- [x] Reconciled completed upstream verticals: COUNT/status, persisted LSP
  decode (PR #4), Cypher semantics (PR #5), XML admission (PR #6), TypeScript
  await (PR #7), properties scanner cleanup, macro coverage, watcher backoff
  and all AST walker stacks are represented on main. See the canonical ledger
  for exact commits and remaining scheduler/allocation-failure evidence gaps.
- [x] Removed stale upstream candidates: `77a0c7d9` empty-graph sort and
  `04ba2fa3`/`98899ba5` Cypher capacity checks already exist in current source.
- [x] One-shot index metrics are implemented (`0f5a84bc`). Neutral operation/
  daemon test source lists supersede the historical MCP link-time blocker.

- [x] Resolve application-teardown ownership omission for neutral session
  state. `cbm_daemon_application_free()` now calls
  `cbm_operation_session_state_free()` before freeing each session. Valgrind
  identified the omission through `test_daemon_application_free_releases_live_watch_once`
  as 80 direct + 107 indirect lost bytes.
- [x] Validated local `release-tooling` through Jenkins job #34 (full gate
  passed at `37dd63ba`). PR #12 merged with installer fix `c9841610`
  (install.sh and install.ps1 default to `ngallodev/codebase-memory-cli`).
  Resolved thread `PRRT_kwDORjrg5c6n5KE9` 2026-10-01.
- [x] Validated complete AST slice `77ab4bea` / `7707c9d7` in shared
  release-tooling Jenkins job #34 (full gate passed at `37dd63ba`); all
  definition and auxiliary stacks ported to main.
- [x] Added opt-in, single-run index metrics for performance diagnosis via
  `index --metrics-out` flag (`0f5a84bc`). Coverage in src/operations/index.c
  and tests/test_index_resilience.c. Merged via PR #12.
- [x] Fixed the PR #12 Windows/macOS CI failures in `bbabc073` (PR #13).
  The Windows hook-lifecycle test now uses the fork's installed binary name
  (`tests/test_cli.c`), and the macOS connection-cap test gets a 30 s server
  hello deadline (`tests/test_daemon_runtime.c`). Jenkins #35 and full GitHub
  CI passed. The pre-commit hook also clang-formatted both files.

## Open

- [ ] `trace_path` `parameter_name` filter in data_flow mode. Upstream fixed it in
  the MCP server (0f9cc015c, 73c583dbc, 2c064f046, 0f3991bdd: per-hop parameter
  matching, keyword vs index vs expression matching, Python implicit receiver and
  keyword-only parameters). The fork's trace operation reads `parameter_name`
  (src/operations/trace.c) but only folds it into the cursor hash, so the
  argument is accepted and ignored. Port the final upstream state in one change
  (about 350 lines) with an integration test through the trace operation.
  Deferred from the 16A sync.

- [ ] Windows ARM64: every Windows PowerShell script that uses a cmdlet takes
  about 22 s before it runs on GitHub's windows-11-arm runners, while a bare
  `powershell -NoProfile -Command "exit 0"` takes about 0.2 s. Measured in dry
  run 49276252767 (PR #64): Get-ChildItem/Select-String 21.9-31.7 s and
  Start-Process 21.7-23.0 s, on the first and the second run alike. The same
  commands take under 0.5 s on the x64 Windows runners. The fixed delay suggests
  a timeout, for example a certificate revocation lookup while loading signed
  module files, but the cause is not established. Product impact if real
  Windows ARM64 machines behave the same way: every unscoped `search_code`
  scan (`cbm_search_code_build_grep_cmd`, `src/operations/source_search.c`)
  spends most of its 30 s budget before it starts. PR #64 raised two test
  deadlines so they no longer depend on it. Next: reproduce on a Windows ARM64
  machine, and consider an in-process scan for unscoped Windows roots (as the
  POSIX argv path does) so the scan does not depend on PowerShell.

- [ ] `node_creation_probe` hung once on windows-11-arm (dry run 49276252767,
  shard 1/2): `probe_c_inline_function` logged `pass=tests` done and then
  nothing for 3600 s. The next pass is `run_githistory`, which reads
  `git log` through `cbm_popen_git` with no timeout. Seen once in about six
  ARM runs; cause unknown. If it recurs, capture the process tree (is a git
  child still running?) before the suite is killed.

- [ ] Investigate read-only Codex worker query failure: on 2026-11-06,
  `/home/nate/.local/bin/codebase-memory-cli` (`dev`) exited 1 with
  `codebase-memory-mcp: could not load saved runtime settings` for `status
  --project consensus-phase1-network --json` and `search scan_username
  --project lump-apps-Consensus-OSINT --json` inside a `codex exec -s read-only`
  worker. The same indexes were ready and queries succeeded in the supervising
  session. Expected: query an existing index without needing inaccessible or
  writable runtime settings; cause is not established. Worker graph-first
  investigation was blocked; parent retained separately verified graph evidence.

  2026-12-11 diagnosis: reproduced with installed `dev` under
  `codex sandbox -P :workspace` and `-P :read-only`. Cause:
  `private_directory_tree_open()` (`src/daemon/ipc.c`) always called
  `fchmod(cache, 0700)`, which a read-only bind mount refuses, so
  `cbm_runtime_settings_init()` failed. Fixed in PR #42
  (`fix/sandbox-readonly-cache-20261211`): `:workspace` workers now query
  ready indexes. Remaining: `:read-only` / `codex exec -s read-only` workers
  running commands outside the local-read set stop at exact-build cohort admission
  (local-read commands are admitted through the read-only join, see below). Writable admission takes maintenance SH,
  admission EX and lifetime EX, may publish the cohort identity, and the
  startup transition takes startup-v2 EX, so all need write-capable opens
  (`src/daemon/version_cohort.c:445-576`,
  `src/foundation/private_file_lock.c:301-340`, `src/daemon/ipc.c:4069-4128`).
  When writable admission reports UNSAFE or IO, a local-read command falls back to
  `cbm_version_cohort_acquire_read_only()` and takes a read-only lifetime lease
  (`src/main.c:3478-3500`), so local-read commands are admitted through the read-only
  join. The remaining gap: commands outside the local-read set still require writable
  admission, and a CONFLICT still refuses the command. A shared-lock fallback for those
  would break activation exclusion; extending the read-only join to them is open design.
  Workaround until then: run workers with the `:workspace` profile or add
  `~/.cache/codebase-memory-cli` as a writable root.

- [ ] Complete semantic reconciliation of all frozen upstream merges and
  constituent commits. Sol R2 inventories all 923 merges / 2,429 non-merges;
  311 merges / 367 non-merges differ by ancestry. It reconciles the older 87
  canonical rows, but 356 non-merge whole-commit remainders and all 311 merge
  dispositions remain unresolved. Census, patch ID and titles are not coverage.
  See [the canonical source audit](docs/UPSTREAM_308_CANDIDATE_AUDIT_20260912.md).
- [ ] Finish independent reconciliation of the Luna team evidence. All R3
  handoffs were partial; all 40 declared checksums and exact 111/170/86 assignments
  were verified and archived. R4 successors continue interactively in managed terminal
  `managed terminal` / `managed terminal` / `managed terminal`. The 2026-10-02T23:53Z checkpoint contains 54
  non-unresolved worker claims and 313 unresolved claims; no whole-commit coverage
  or completion is inferred. Parent retains 356 whole non-merge / 311 merge
  remainders pending exact source/test review. Full hashes are in the canonical
  ledger; the [consolidated report](docs/UPSTREAM_RECONCILIATION_REPORT_20261002.md)
  records provenance, source corrections, scope and validation limits.
  Parallel split followup: `CBM-RECON-ADAPTER-LOW-20261003` ran Luna low in
  managed terminal on 16 explicitly released, previously unreviewed runtime hashes;
  all 16 were source-reviewed, 8 closing as adapter-only and 8 retaining
  shared-semantic remainders. The consolidation auditor verified the run's
  67-file manifest, confirmed every changed path is `src/mcp/**` or
  `tests/test_mcp.c` (that subtree exists upstream and is absent from
  production and both QA trees), and confirmed the 16 are upstream ancestors
  absent from those three CLI trees.
  After the Phase1 transfer, original runtime retains 39 hashes; all 367 hashes still have one
  effective primary owner. The transfer, acknowledgement, index and launch
  receipts are in the new run's evidence. Completed work was not reassigned.
  Phase1 successor plan now transfers 115 still-unreviewed runtime hashes to
  three prepared DeepSeek Flash assignments (39/26/50 disjoint groups), preserving the
  exact releases and completed work. Unstarted low2 was retired; corrected low1
  finished partial with detailed handoff and its pane closed. See the canonical
  Phase1 plan. Native assignment delivery failed: all three returned predecessor
  reports, including after persisted steering and direct follow-ups. Sessions
  were stopped; zero assigned comparisons or correlated worker acknowledgements
  were established by that failed attempt. Interactive recovery now runs Codex
  `--model deepseek-flash` in managed terminal / `managed terminal` / `managed terminal`, with correct
  worker-issued run/cwd/count launch acknowledgements and actual process Jev-token
  inheritance verified. The same 115 hashes remain the comparison scope; see the
  canonical interactive recovery section. No completion/acceptance is inferred.
- [ ] Review additional bounded missing behaviors: malformed confidence parsing
  `62b44519c68b403ea44d9a85ba8ee74cddee66e6` (first additional localized candidate),
  route handler position `592894a4387a50e1d128ff6a2695ff48f8cc32a5`, late annotation
  arguments `c36b4fbc446f9085704a6073b81ec743fd4180fc`, and client-registry selection
  `1e25d962d69999438229b0562d44ea60e97f5456`. Group route followups with slice 5;
  review full tests/dependencies before broadening implementation scope.
- [ ] Resolve daemon memory policy before selecting active-job division
  `21591d51168d26f931f64d62edc36013cd1f6249`. Fork uses fixed worker-capacity
  division; upstream active divisor is not represented. Review aggregate
  reservation invariants, separate Windows job-memory capability hunks from
  MCP adapter policy in merge `2b8bd0c065c1d2728994fddc1683a66f70745748`.
- [x] Daemon/cache/ReScript candidates and ADR alias/outline are integrated
  in local QA `559214af28ce2d6f5d6ec86662f6871316d28b45`, per acknowledged
  parent steering and source comparison. Candidate implementation is separate
  from runtime validation, acceptance and production-main integration.
- [ ] Finish parent review and shared Jenkins validation for that QA revision
  and its later repairs. No current Jenkins success or acceptance is established
  by Sol R2. The pre-commit candidate retains formatting-only behavior; candidate
  ancestry does not establish production Git-child environment isolation.
- [ ] NEW upstream slice 1: Cypher OPTIONAL relationship fallback growth,
  `2fabaa2b877986bdededb4f4f78e9a31014c6fdf`; existing append helper avoids
  the per-binding overflow. Jenkins `cypher`.
- [ ] NEW upstream slice 2: SQLite zero-cell trailing interior-page packing,
  `e7324bb6904c6d0a295b956e83c8585219198358`.
  Jenkins `sqlite_writer,graph_buffer,pipeline`.
- [ ] NEW upstream slice 3: Swift scanner shift widths, regression and integrity,
  `3f831936b5f3012d13175e7c97326165efecefad` ->
  `a2ea711c29560511eb8467bea7ad309ebf500d6e` ->
  `e8204092333ee1c38cd681a81abb36f125288894`.
  Jenkins `language,extraction,grammar_regression` and vendored integrity;
  preserve QA's ReScript manifest/checksum row.
- [ ] NEW upstream slice 4: ancestor ignore chain with correct anchoring,
  `c8184ed94887a6b5e130726885b44a07c63a47b7` ->
  `282fbfcdabfec79c19c36f5bec5f75c22eb36df5`.
  Jenkins `discover,gitignore,git_context,pipeline`.
- [ ] NEW upstream slice 5: deterministic route selection and >64 proto services,
  `6b48097471e8d1a3e5cf16447304899a21e12d7a`; adapt route hunks without
  importing upstream memory core or unrelated tests. Jenkins `pipeline,parallel`.
  Ranking is bounded by inspected source; unresolved work can change priorities.
- [ ] Evaluate GitHub ancestry reconciliation after semantic review. Adapted
  commits have different IDs; documentation cannot alter GitHub's behind count.
  An upstream ancestry merge requires explicit review of missing/excluded changes
  and merge-resolution behavior. Do not use an `ours` merge to conceal unresolved
  work, rewrite published history, or declare the fork globally caught up.
- [ ] Clarify CLI coverage array syntax and missing-path results. At dev CLI /
  project `tmp-cbm-upstream-sol-20261002`, generation `2026-10-02T17:30:32Z`,
  JSON/comma `--paths` values became literal nonexistent paths with
  `no_recorded_issue` / `freshness=missing`. Repeated `--paths` / `--scopes`
  flags work. Document this spelling and make missing paths prominent.
- [ ] Align trace truncation with documented pagination. `extract_func_def`
  both-direction trace at limit 100 returned 127 total callees and truncation
  without a next cursor; limit 300 returned all 127 callees / four callers.
  Emit a cursor or document the limit restriction. Exact receipts are in Sol R2
  evidence; these are observed CLI issues, with no source fix in this audit.
- [ ] Retain validation gaps: live watcher scheduler integration and AST
  allocation-failure injection are not established by completed helper tests.
- [ ] PR #14 at `1ce4e164` has failing GitHub diagnostic, macOS LSan,
  Unix/Windows test and shard-completeness checks (2026-10-02T04:14Z snapshot).
  Diagnose and pass required checks before merge/release; no release is qualified.

- [ ] Qualify native Windows/WSL and real fork package installations. Fork
  endpoints and a Linux-only prerelease route are implemented on release-tooling
  (`1ce4e164`), but implementation is not artifact qualification or publication.

- [ ] Selectively evaluate remaining upstream fixes from
  `../codebase-memory-mcp` before merging into the CLI fork. Do not
  cherry-pick MCP-only changes or overwrite CP89/release-tooling work; apply
  compatible patches into a temporary worktree, run focused suites, then
  review the resulting diff before integration.
  - `9846c3f1` and `c1b9c451` Windows daemon/session-root separator
    handling; port daemon-only hunks and omit MCP hunks.
  - `92725a5e` Windows stdio parent-death cleanup; verify relevance to the
    CLI-only process model before porting.
  - `e5c17de6` and `b04f5450` coverage correctness/performance; manually
    reconcile against the fork's changed coverage implementation.
  - Exclude direct MCP-only adapter imports at the source seam; shared neutral
    capability parity still requires source verification. Historical exclusions
    are superseded by the canonical audit where mixed hunks were found.

- [ ] Assess a lightweight path for store-only test execution. Run just the
  store test binaries after shared prerequisites are built, while keeping the
  existing incremental suite selection and full-suite gates intact. First
  inspect the runner's configuration and targets to determine whether this is
  already supported. The `cbm-upstream-count-20260929` focused run passed 96
  store tests, but a cold worktree spent several minutes compiling shared
  prerequisites including `lsp_all.c`.

- [ ] Classify residual Heaptrack allocations in the neutral daemon test path.
  - Baseline evidence: Heaptrack reported 91 leaked allocations across the
    daemon application and IPC suites. Valgrind reported 538 bytes from
    `cbm_daemon_ipc_endpoint_new()` in the forked crash-simulation child of
    `test_daemon_ipc_posix_current_generation_crash_cleanup_requires_startup_lock`
    (`src/daemon/ipc.c:889`, test at `tests/test_daemon_ipc.c:3735`).
  - Remediation applied: the child now frees its inherited endpoint object
    before `_exit()`; it still bypasses `listener_close`, so kernel-released
    descriptors/locks and crash artifacts remain part of the test.
  - Current evidence: fresh `scripts/analyze-memory.sh` reports no static
    findings and Valgrind reports 0 definite, 0 indirect, and 0 possible lost
    bytes. Heaptrack reports 87 leaked allocations, which require attribution
    as still-reachable allocator/process-lifetime state before any further
    cleanup is attempted.
  - Next path: inspect the saved Heaptrack allocation call trees; only add
    teardown code for allocations proven to be owned by the neutral daemon
    rather than allocator or test-process lifetime state.

- [ ] Finish exact-revision Jenkins evaluation and independent review of the
  2026-10-02 daemon/cache/ReScript integration candidate. Parent corrected the
  premature maintenance signal and ReScript child assertion; runtime claims,
  remote push and main integration remain pending. See the canonical 308 ledger.
- [ ] Reconcile the GPT-6.1-Sol full upstream merge/constituent audit
  `CBM-UPSTREAM-SOL-20261002-R2`, including ungrouped verticals and the next
  five recommended slices. Do not count running audit work as coverage.

- [ ] Complete DeepSeek Phase1 independent source review. All115 assignments and
 342 evidence-manifest entries pass integrity checks; six bounded semantic
 questions were reviewed in three batched Jev requests. Documentary result is
 changes requested: narrow runtime `9724d903046626df0640ced218259cb58070e4e8`
 committed-counter/budget claim, preserve operations
 `b04f54506ab42eddcbd89232a0d47d8355edd596` mechanism remainder and
 `f6afd6138e605365a76d065d04521ec2037bed3d` title-policy question, and classify
 integration `00411ce7bc41995783bfb16aada673515585446d` changed Linux alias
 behavior as missing. Other109 hashes remain independently unreviewed; integration
29 partial rows plus1 unresolved row require function-level work. Exact hashes,
requests, full distributions and source corrections are in the canonical308 review
section and consolidated report; machine crosswalk stays handoff evidence. No
completion/acceptance or semantic-closure counter advanced.

- [x] Gather Luna low pilot and successor source evidence; independent review is
 recorded in canonical308. Remaining16 full-hash whole-commit reviews are tracked
 below; former launch-only20-unverified snapshot is superseded.

- [ ] Complete Luna medium runtime20 whole-commit source review: documentary
 changes requested; manifest31 passes, two bounded source dispositions verified,
18 exact full-hash remainders in parent evidence/medium20-independent-review/review.json.
 Group262ab012 telemetry with3507d955 Windows OS hard cap; no runtime/acceptance credit.
 Canonical308 finished-batch review owns corrections.
- [ ] Diagnose generic full-index pipeline failure for clean frozen worktree
 `local run evidence`; logs preserved in medium20 staging.
 Worker safely uses verified existing runtime graph; no daemon changes made.

- [x] Review resumed DeepSeek pilot20 submission; four bounded source dispositions
 verified and16 retained unresolved (see following task). Worker completion is not acceptance.

- [ ] Resolve prior DeepSeek pilot20 independent review changes:16 exact full-hash
 whole-commit remainders in parent evidence/pilot20-independent-review/review.json.
 Correct false absent-alias/YAML/fd-guard/Codex claims, map missing CLI regressions,
 and preserve stale worker checksum failure; four source reviews credited, no
 runtime/acceptance claims. Canonical308 verification section owns corrections.
- [ ] Complete remaining17 DeepSeek ops20 whole-commit source reviews, exact hashes
 in parent evidence/ops20-followup-v4-review/review.json. Three source dispositions
 verified, including missing Scala route composition d4931241. Preserve56516eff
 recursive-grep fallback correction,26650255/f339aa62 dependencies, separate
 e5c17de6 unchanged cap context and canonical SQL/stale refusal policy obligations.
- [x] Review followup-v2/v3 evidence and record their semantic limits; v3 hunk
 inventory is discovery only. Followup-v4 corrects wrong-function/test exclusion
 for d4931241; other17 full-hash semantic mappings remain pending above.
- [x] Independently verify d4931241adaef732066afb5ebf1cb225e2474403 source comparison:
 all3 hunks missing across production and both frozen QA refs. Applicable shared
 Scala regression/harness verified; prerequisite041eb99c11692b93d43ea72c884cc50c51285db5
 present. Future implementation/Jenkins/acceptance remain unperformed.

- [x] Confirm ten historical merged/adapted tasks against current release-tooling
327dccc0 source and regression contracts: Go selector binding; daemon UI/Unicode;
Cypher scope/star; registry receiver chains; cohort retry; Windows YAML guards;
cache-root cohort handoff; complexity determinism; Razor; embedded sibling hosts.
10/10 source confirmed, selected remainder0. Canonical308 owns evidence/limits;
no subtraction from678 ancestry or separate35 ops/runtime pending reviews.
Native Windows qualification and fresh Jenkins51 result remain separate.

## Performance, timing and benchmarking roadmap — 2026-12-13

Source: opencode research report `docs/design/2026-12-assessment-and-performance/timing-and-benchmarking-options.md` (2026-12-12,
read-only study at `origin/main` 09cfdc2d7), checked against the source and
measured by the main session. Do these in order. Item 0 is a bug fix and comes
first because it dominates every read command's latency; items 1-2 are the
product spine; item 3 can run in parallel with 1-2; items 4-6 follow.
A second study (`docs/design/2026-12-assessment-and-performance/indexed-codebase-assessment.md`, assessing indexed codebases) adds the
section "Assessing indexed codebases" below.

- [ ] 0. Stop re-hashing the executable on every CLI invocation. Measured on
  2026-12-12 with a 322 MB dev build (320 MB `.text`, mostly grammars):
  `status` 3.7 s, `snippet` 3.4 s, `trace` 2.4 s, `search` 4.1-5.0 s, against
  `--version` 0.007 s. strace shows 5,191 x 64 KB `pread64` of `/proc/<pid>/exe`
  and a 3.87 s gap before the daemon round trip, which itself takes ~0.25 s.
  Cause: `runtime_build_fingerprint_resolve_posix()` in
  `src/daemon/runtime.c` (Linux branch ~1202-1235) SHA-256 hashes the whole
  image, and the fingerprint cache (`runtime_fingerprint_cache_*`,
  `runtime.c:845-1021`) is process-local static memory, so every new process
  pays again. The capture is triggered from
  `cbm_index_supervisor_capture_build_fingerprint()` at `src/main.c:1587`,
  before `run_cli`. Options: (a) persist the digest across processes in the
  owner-only runtime directory, keyed by st_dev, st_ino, st_size,
  st_mtime_ns and st_ctime_ns of the opened image, re-validated with fstat on
  the same fd; (b) derive identity from the ELF/Mach-O/PE build ID plus size
  and mtime, with a full hash only on mismatch; (c) hash once at build time
  and embed. Security review required: the fingerprint decides exact-build
  cohort admission (`src/daemon/version_cohort.c`), so a cache must not let
  a different binary at the same path join a cohort. Acceptance: read
  commands on a warm daemon complete in under 0.5 s on this repo; cohort
  isolation tests (`daemon_version`, `version_cohort`, `daemon_bootstrap`)
  still pass; Jenkins full gate green.

  2026-12-13 design: `docs/design/2026-12-assessment-and-performance/build-fingerprint-cache-design.md` (opencode, verified by
  the main session). Facts: the digest is SHA-256 over the whole image;
  `cbm_sha256` (`src/foundation/sha256.c`) already picks SHA-NI or ARMv8 SHA2
  at runtime, but this host (Xeon E5-2680 v4) has no SHA-NI, so the portable
  transform runs at ~162 MB/s (2.0 s for 322.8 MB; OpenSSL 1.17 s; cached
  read 0.08 s). It is CPU, not I/O. A faster SHA-256 saves at most ~0.8 s
  here. Recommended design (option a): a persisted owner-only table
  `<runtime_dir>/image-fingerprints` (fixed-size, versioned, 8 entries) keyed
  by device, inode, size, nlink, mtime_ns and ctime_ns, read with
  `O_NOFOLLOW` under the verified runtime dir fd, written via tmp file +
  `renameat` with `cbm_alloc` buffers; used only after the L1 miss for the
  current process, with the existing before/after fstat and Linux verify-fd
  bracket still applied; committed only when the image did not change during
  the hash; never for unlinked images (nlink 0); skipped on NFS/SMB/FUSE
  (Linux `fstatfs`), network/autofs (macOS `f_fstypename`) and network or
  FAT/exFAT volumes (Windows); every failure falls back to the full hash;
  `CBM_FINGERPRINT_CACHE=0` disables it. Rejected: build-id identity (weakens
  to linker identity), embedded hash (label only), sampled pages (weakens
  severely). Deferred: daemon vouching (needs a protocol change). Threat
  model unchanged: same-account tampering is already out of scope
  (`src/main.c:1616-1617`). Expected: `status` drops to ~0.4-0.6 s.

- [ ] 1. Finish the existing timing plumbing (report option F, effort S).
  Facts verified 2026-12-13: `cbm_diag_record_query()`
  (`src/foundation/diagnostics.c:85-93`) has no caller anywhere in `src/`,
  `internal/` or `tests/`, so `CBM_DIAGNOSTICS` snapshots always report
  `query_count=0`; `waits.queue_ms` and `waits.lock_ms` are hard-coded 0 in
  `src/operations/index.c:125-126`. Work: call `cbm_diag_record_query` once
  per operation at `cbm_operation_execute` (`src/operations/execute.c:33`),
  in microseconds from `cbm_now_ns()`; fill `queue_ms`/`lock_ms` from the
  daemon mutation wait (`src/daemon/application.c:1476-1552`); expose the
  pipeline `wall_times`/`memory` already gathered by
  `cbm_pipeline_get_metrics` (`src/pipeline/pipeline.c:1873`) in `index
  --json`, only when timings are requested, so default JSON stays
  byte-identical. Optional: `cbm_mem_class_report_json` in `doctor --deep`.
  Acceptance: a diagnostics snapshot shows non-zero query counters; default
  output of every command unchanged (integration assertion).

- [ ] 2. Add a global `--timings` flag (option A, effort M). Parse it in
  `cbm_cli_output_flags_parse` (`src/cli/progress_sink.c:53-98`) next to
  `--quiet`/`--progress`. Change from the report: start the clock at the top
  of `main()` (`src/main.c:3300`), not in `run_cli`, and report a separate
  `startup_ms` (cohort join, build fingerprint, runtime settings) so item 0's
  class of cost is visible. Phases: `startup_ms`, `daemon_connect_ms`,
  `daemon_roundtrip_ms` (client side, `main_local_cli_daemon_execute`,
  `src/main.c:2307`), `operation_ms` (server side, returned in the reply),
  `render_ms`, `total_ms`. Human form is one stderr line, for example
  `timings: total=412ms startup=12ms daemon=201ms operation=180ms render=2ms`;
  `--json` gets an additive `timings` object. Numbers and static labels only,
  no paths or query text. Acceptance: `search`, `snippet`, `trace`,
  `coverage`, `query`, `architecture`, `status` and `index` all report the
  phases; output without the flag is byte-identical; integration test checks
  key presence, never values.

- [ ] 3. Harden the external benchmark harness and add a Jenkins perf stage
  (option E, effort S/M, parallel with 1-2). Shared `scripts/bench/`
  summarize/compare helpers emitting one JSON summary per corpus run with
  5 %/15 % regression classes; switch `scripts/benchmark-search-graph.sh` from
  `date +%s%3N` to a monotonic clock; emit `summary.json` from
  `benchmark-agent-workflows.sh` and its `.ps1` twin; add `--redact-paths`
  for shareable artifacts; remove stale "MCP session" wording in
  `scripts/benchmark-index.sh`. Jenkins nightly stage compares against an
  archived baseline. GitHub Actions stay workflow_dispatch/workflow_call.

- [ ] 4. Persisted timing history with `stats` and a `doctor` section
  (option D, effort M/L, after 2). Best-effort NDJSON in the cache, mode
  0600, rotated, never failing a command (read-only cache included);
  numbers and static labels only. `stats` shows p50/p95 per command and phase
  and flags regressions (EMA 0.7/0.3, n >= 5, > 1.5x), reusing the pattern in
  `scripts/testsched/timing.py`. `--no-timings`/`CBM_TIMINGS=0` and
  `stats --purge`. Document thresholds in `docs/PERFORMANCE_BASELINE.md`.

- [ ] 5. `bench` subcommand (option B, effort L, after 4). Repeatable
  read-only workload against an indexed project, percentiles from item 4's
  stats code, `--save`/`--baseline` with containment checks, optional
  `--via-daemon`. Integration test validates the JSON schema on a fixture.

- [ ] 6. Optional span tracing with Chrome trace-event export (option C).
  Deferred: `pass.timing` logs and `--profile` already cover most developer
  needs. Revisit only if items 2 and 4 cannot explain a regression.

## Assessing indexed codebases — roadmap — 2026-12-13

Sources: opencode reports `docs/design/2026-12-assessment-and-performance/indexed-codebase-assessment.md` (inventory and
proposals) and `docs/design/2026-12-assessment-and-performance/assessment-bugs-leaks-efficiency.md` (bugs, leaks, inefficiency,
profiling, with hand-checked precision), both read-only at `origin/main`
09cfdc2d7 and spot-checked by the main session. Correction: the deep report's
claim that the source holds 412 `strcpy(`/656 `sprintf(`/60 `gets(` calls
missing from the graph is a substring-count error: whole-word counts at the indexed commit
`f2b5428a` are `strcpy` 0, `sprintf` 2, `gets` 0, `scanf` 0, so there is no
resolution gap there.

What the index already supports (verified): per-function cyclomatic and
cognitive complexity, loop count/depth, `alloc_in_loop`,
`linear_scan_in_loop`, `recursive`, `importance`, MinHash `fp` and AST
profile `sp`; edges CALLS, USAGE, TESTS, SIMILAR_TO and FILE_CHANGES_WITH
(full mode), CONFIGURES, HTTP_CALLS, RAISES; `observed_calls`/`observed_paths`
from `ingest-traces`. `src/ui/atlas_metrics.c` (1,029 lines) already computes
a health snapshot (dead-code candidates, tested symbols, duplication,
complexity histograms, bounded git churn, churn x complexity, JSONL history)
but only the HTTP UI (`handle_atlas_metrics`, `src/ui/http_server.c:2491`)
uses it.

Limits (measured): the graph has no value flow, aliasing or per-expression
types, so it cannot find unchecked returns, null dereferences, use-after-free,
overflows or races. An alloc/free pairing heuristic had 0/15 confirmed leaks
(ownership transfer is invisible). Caller-level loop patterns had high shape
precision but low actionable precision: string calls 2/15, store/DB calls
1/15 (13 of 15 were tests), file I/O 0/15. `transitive_loop_depth` saturates
(top 20 all 37-39) because it assumes every call is in a loop. Executing
indexed repositories inside the product is rejected (arbitrary code
execution, no sandbox).

Open design questions to settle before item A1: `assess <aspect>` umbrella
or flat commands; sub-scores only or also a composite score; where history
may live (opt-in `--history-file` proposed); `--json` schema_version and
compatibility rule; evidence tables in the graph DB (outside hashed tables,
like `observed_*`) or a sidecar DB.

- [ ] A1. Shared read-only metrics module plus `assess health` (effort M).
  Move the SQL in `src/ui/atlas_metrics.c` into one module under
  `src/operations/` (or `src/analysis/`) used by both the UI and the CLI so
  they cannot drift. Report sub-scores with weights, explicit `unavailable`
  states (for example duplication on a fast index) and a mandatory `caveats`
  array (index mode, coverage-gap counts, dead-code semantics, churn
  availability). History only with `--history-file`. Integration test on a
  fixture repo: schema, a few known counts, deterministic order.
- [ ] A2. `assess hotspots --by complexity|cognitive|fan-in|fan-out|loops|risk`
  (S/M). Exclude synthetic `__file__` nodes and test code by default, show
  the call-certainty mix. Loop view reports own `loop_depth` and inherited
  `transitive_loop_depth - loop_depth` separately (works today), and ranks
  `alloc_in_loop`/`linear_scan_in_loop`, the most trustworthy loop facts.
- [ ] A3. Risk ranking: complexity x churn x fan-in x no direct TESTS link
  (S, works today). Label it "where bugs are likely", never "bugs". Include
  the recursion report (`recursive` + high complexity; unguarded recursion
  is a candidate list, at least one hit is guarded by a depth cap).
- [ ] A4. `assess impact` change review on top of `changes`/`test-impact`
  (S/M, works today).
- [ ] B1. Store per-call `loop_depth` and `branch_depth` on CALLS edges and
  recalibrate `pass_complexity` (S/M, small pipeline change). Append the
  fields from the existing `CBMCall` in `cbm_pipeline_close_call_props`
  (`src/pipeline/pass_parallel.c:2030-2052`) and `calls_emit_edge`
  (`src/pipeline/pass_calls.c:775-787`); carry one int per edge in
  `tld_graph_t` (`pass_complexity.c:195-207`); recurrence
  `tld(f) = max(loop_depth(f), max over CALLS e of e.loop_depth + tld(callee))`.
  Edge payloads change, so graph-content digests and test-impact receipt
  baselines must be regenerated; bump `CBM_SEMANTIC_INDEX_VERSION` if
  required; document the properties near `src/cli/cli.c:1927-1929`.
  Then rerun the inefficiency prototypes with `is_test` filtering and
  per-call loop membership and report the new precision.
- [ ] B2. Architecture: cycles, layers and optional forbidden-edge rules;
  coupling, instability and distance metrics (M, works today plus a rules
  config). Test-effectiveness map from TESTS edges (M).
- [ ] B3. Duplication families from stored MinHash `fp` without reindexing;
  reachability-aware dead code; documentation coverage; index-quality report
  (each S/M, works today).
- [ ] C1. Evidence ingestion core plus SARIF 2.1 and `assess findings`
  (M/L). Generalize `ingest-traces` (`src/operations/trace_ingest.c`) to a
  normalized evidence record bound to the indexed source SHA, mapped to
  nodes by file:line and symbol name (mismatches reported, not guessed),
  with blast radius (callers), test links and churn attached. SARIF first:
  cppcheck, clang-tidy, semgrep, CodeQL and gcc `-fanalyzer` all emit it.
  Retention by run count and explicit purge; no absolute paths in shared
  output.
- [ ] C2. Sanitizer and valgrind ingestion (LSan/ASan stacks mapped to
  nodes), then runtime-vs-static reconciliation from observed traces (M).
- [ ] C3. Profile and benchmark ingestion (perf script/folded stacks, pprof,
  py-spy, OTLP spans; Google Benchmark, pytest-benchmark, go test -bench)
  and `assess hot`: actually hot x complex x untested (M/L).
- [ ] C4. Property-level snapshot/API drift (`compare` extension; today
  `compare` across store generations fails with `query_failed`) and the
  cross-repo portfolio view (M/L).

## CLI parity — every computed result reachable from the CLI — 2026-12-13

Principle (maintainer, 2026-12-13): CLI first. The graph UI is optional and
may not be installed. Every health status, metric, assessment, diagnostic,
timing and benchmark result must be available from the CLI with human output
and `--json`; the UI is a consumer of the same operations. This applies to
every item in the two roadmap sections above. Design:
`docs/design/2026-12-assessment-and-performance/cli-parity.md` (opencode,
read-only at b6a7ea102, spot-checked by the main session).

Verified gaps: about two dozen computations live only in `src/ui/`
(atlas_*.c, layout3d.c, layout_regions.c, activity.c); of 39 route entries 9
are CLI-covered, 14 partial, 12 none. The diagnostics snapshot, system info
and memory-class report have no structured surface; `--profile` is text only.
The UI bypasses `delete-project` (direct `unlink()` in
`handle_delete_project`, `src/ui/http_server.c`) and `manage-adr` (direct
`cbm_store_adr_*`).

- [ ] P0. Guardrail before any new assessment code (S, parallel with item 0).
  `scripts/lint-ui-computations.py` plus `scripts/ui-computation-baseline.txt`
  ratchet: new SQLite/store/graph-walk access or `cbm_atlas_*`/`cbm_layout_*`
  definitions in `src/ui/*.c` fail; transport and asset files exempt.
  Registry-to-CLI reachability integration test (every operation has a
  command and a `--json` path; every `/api/*` route maps to an operation or
  a documented exception). Contributing rule: new metrics, diagnostics,
  timings and benchmarks land as operation + CLI + JSON schema first.
  Route the UI's project delete and ADR handlers through their operations.
- [ ] P1. Runtime visibility (S/M, after item 1). `doctor --processes
  --memory --system --diagnostics [FILE] --project NAME`; `status
  --index-jobs --repo-info`; top-level `logs` (activity, agent events, UI
  log; level, query, paging, follow); `config --all --schema` covering every
  runtime setting. Shared `process_report` and `diagnostics_read` modules
  used by both the CLI and the UI.
- [ ] P2. Assessment core (M; this is A1). Move the `atlas_metrics.c`
  engine to `src/operations/assess_health.c`, register `assess-health`, add
  `assess health` and `explain SYMBOL --aspects
  node,callers,callees,tests,clones,cochange,history,owners,region`; the UI
  metrics handler becomes an adapter. Acceptance: CLI JSON equals
  `/api/metrics` after envelope stripping; `schema_version` present.
- [ ] P3. Structural reports (M; covers A2-A4, B1-B3). `architecture`
  aspects `tree,layout,regions,bridges,repository-map,coupling,flows`;
  `trace --from A --to B` and `--flows`; `changes --files` and
  `--analysis`; `search --by-region`; remaining `assess` aspects including
  `onboarding --format md|html`.
- [ ] P4. Timing history and bench (M/L; items 2, 4, 5) and P5 evidence
  ingestion (M/L; C1-C4) follow the same rule: no measurement counts until a
  CLI command emits it with a versioned JSON shape.
- Open decisions (add to those above): `explain` name and whether it absorbs
  `snippet`; `logs` top-level or under `daemon`; declarative route table or
  if-chain plus test; how much of `atlas_*.c` moves at once; who writes the
  metrics history sidecar; `schema_version` only on new surfaces (proposed);
  process/memory/diagnostics in `doctor` flags or a separate `diagnostics`
  command; where `activity.c` moves.

## External Luna worker CLI cache resolution — 2026-10-05

- [ ] Investigate `codebase-memory-cli: secure CLI coordination could not be created (cache-resolve)` in prepared external managed terminal workers. Observed on `cbm status --project ttm-jenkins-repair-20261005 --json` / exact-project status/projects probes in Tax Machine runs `ttm-jenkins-repair-20261005` and `ttm-jenkins-verify-20261005`; installed parent CLI reports `dev`. Both exact worktrees under `local run evidence` were fully indexed with persistence false, ready at 2026-10-05T14:27:42/43Z, source `efa9b0a1971ec6d9a33457401ddeb337c1eeea3b`, and unchanged empty Git porcelain. Parent status/projects succeed; worker calls fail before graph query despite launch args approval never / danger-full-access. Expected workers to access those ready graphs. Runtime/environment cause remains unproven. Workers preserve unchanged porcelain and use exact source/config fallback; issue remains open. Durable evidence: `local run evidence` and both runs' `evidence/launch-preflight/`. Do not reset the shared daemon or widen allow-roots as a workaround. Reproduced 2026-11-01 in AW-owned headless Luna runs `cbm-sync-{security,ci,13a}-20261101` on clean isolated CLI worktrees at `ff8b8906`; all full persistence-disabled parent preflights were ready, with 63,168 nodes, 142 parse-partial files and no porcelain changes. Parent projects/status succeed; workers fail projects/status before query, despite danger-full-access in recorded launch. Exact runtime cause remains unproven. Receipts: each run owns `evidence/launch-preflight/`; worker failures are in `output.log` and `executor-events.jsonl`. Source fallback used; no shared daemon reset, cache-root switch or widened authorization.

  Reproduced on 2026-11-30 in the headless OSINT Suite branch audit (`osint-local-audit-20261130-{consensus,maintenance,simplification}`). Parent `cbm` (`dev`) fully indexed the exact worktrees with persistence disabled, verified ready status and unchanged Git porcelain, and queried the graphs. Workers reported `cache-resolve` before querying, including exact-project status. Worktree receipts are in `/lump/worktrees/osint-branch-audit-20261130/`; worker diagnostics are in the corresponding Agent Run logs. Parent graph queries and worker source reads covered the review. The runtime cause remains open. In the 2026-12-05 OSINT Suite run `cli-hierarchy-first`, the headless Codex worker reported the same failure after the parent verified a ready full nonpersistent linked-worktree index at `b880cc7` (18,667 nodes, 56,383 edges, unchanged clean porcelain). The worker used source fallback. See the run log and `launch-staging/cli-hierarchy-first` preflight.

  2026-12-11 diagnosis: `env -u HOME -u CBM_CACHE_DIR codebase-memory-cli status --json` reproduces the exact `cache-resolve` message. `cbm_get_home_dir()` read only `HOME`/`USERPROFILE`, so `cbm_resolve_cache_dir()` returned NULL in `main_build_identity()` (`src/main.c`). Fixed in PR #43 (`fix/home-dir-passwd-fallback-20261211`) by falling back to `getpwuid_r(geteuid())->pw_dir`. That is the historical fix. Current behavior differs on Linux: `cbm_posix_home_dir()` reads only the local `/etc/passwd` (`cbm_linux_account_field`, `src/foundation/platform.c:626-645`) and does not call `getpwuid_r` (other POSIX hosts still do). An NSS-only account (no local passwd entry) without `HOME`, `USERPROFILE` or `CBM_CACHE_DIR` can therefore still fail cache resolution. Re-verify in a managed-terminal worker with a local passwd entry, and treat an NSS-only account as an open case; a worker with a read-only cache view then also needs PR #42 (or the `:workspace` profile).

  Reproduced in the 2026-12-05 Bifrost Luna runs (`bifrost-10709-explore-20261205`, `bifrost-virtual-traffic-20261205`, `bifrost-10710-profiles-20261205`). CLI `dev` indexed `/lump/apps/bifrost` at `7cb678c4189c9818b733baa545cb3d5d8e9006ba` in full mode with persistence off and unchanged Git porcelain. Parent `status --json` reported the exact root ready (235,952 nodes, 928,540 edges); the workers observed `secure CLI coordination could not be created (cache-resolve)` before their queries and used direct source reads. No change to daemon, cache root or allow-roots. Evidence is in the Agent Run logs.

- [ ] Isolate diff-scoped clang-tidy diagnostics outside selected hunks. In
  `cbm-sync-13a-20261101`, `make -f Makefile.cbm lint-tidy-diff` with clang-tidy-22
  checked 26 staged production C files and failed with diagnostics including
  extract_defs.c:6518 outside the worker-reported staged ranges. Source checkpoint
  is upstream 5dc83ac9 over fork ff8b8906. Worker suspects relative line-filter
  paths versus absolute diagnostic paths; this cause is unverified and needs a
  minimal isolated reproduction. Do not reinterpret the failed command as green
  or suppress source findings. Raw evidence remains in that run's executor events.
