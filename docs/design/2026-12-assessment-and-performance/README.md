# Assessment, performance and CLI-parity research — December 2026

This folder records a research round on three questions:

1. How should codebase-memory-cli measure and report its own performance?
2. What can the index tell people about the code it indexes (health, risk,
   bugs, leaks, inefficiency, benchmarks)?
3. How do we keep everything the product computes reachable from the CLI,
   given that the graph UI is optional and may not be installed?

Opencode agents did the research in read-only worktrees at `origin/main`
(09cfdc2d7, then b6a7ea102). The main session checked each report's key
claims against the source and its own measurements before anything here was
accepted. Corrections are marked in the reports themselves. The ordered work
items are in `BACKLOG.md`, in the sections "Performance, timing and
benchmarking roadmap", "Assessing indexed codebases" and "CLI parity".

| Document | Question |
|---|---|
| [timing-and-benchmarking-options.md](timing-and-benchmarking-options.md) | Options for timing and benchmarking inside the CLI |
| [build-fingerprint-cache-design.md](build-fingerprint-cache-design.md) | Design for the per-command startup cost (backlog item 0) |
| [indexed-codebase-assessment.md](indexed-codebase-assessment.md) | What the index stores and which assessments it supports |
| [assessment-bugs-leaks-efficiency.md](assessment-bugs-leaks-efficiency.md) | Bugs, leaks, inefficiency and profiling, with hand-checked precision |
| [cli-parity.md](cli-parity.md) | UI-only computations and how to expose them from the CLI |

## Principle: CLI first

Every health status, metric, assessment, diagnostic, timing and benchmark
result the product computes must be available from the CLI, with human output
and `--json`, without the UI. A computation lives in a shared operation; the
UI and the CLI are both adapters over it. New performance and benchmarking
features follow the same rule.

## Reconciled findings

### Startup cost (measured, highest priority)

- Every command that joins the index (`status`, `search`, `snippet`, `trace`,
  `projects`) took 2.4-5.0 s on a 322 MB dev build, against 0.006 s for
  `--version`. strace showed the whole executable being read and hashed
  before any work; the daemon round trip itself is about 0.25 s.
- Cause: the exact-build fingerprint is a SHA-256 of the whole image, and
  its cache (`src/daemon/runtime.c`) lives only inside one process. The hash
  code already uses SHA-NI or ARMv8 SHA2 when present; the test host has
  neither, so the portable transform runs at about 162 MB/s (2.0 s). The
  cost is CPU, not I/O. A faster SHA-256 alone saves at most about 0.8 s.
- Chosen design: a persisted owner-only digest cache in the runtime
  directory keyed by device, inode, size, link count and nanosecond
  mtime/ctime, with the existing before/after identity checks, skipped on
  network filesystems, and falling back to the full hash on any error. It
  keeps the exact-build isolation property and the current threat model.

### Timing inside the CLI

- Portable monotonic clocks, an indexing profiler (`--profile`,
  `CBM_PROFILE`), about 40 `pass.timing` log points and a per-OS RSS reader
  already exist.
- Gaps (verified): `cbm_diag_record_query()` has no caller, so diagnostics
  always report zero queries; `waits.queue_ms` and `waits.lock_ms` are
  hard-coded 0 in `src/operations/index.c`; `search`, `snippet`, `trace`,
  `coverage`, `query` and `status` report no timing; `--profile` covers
  indexing only.
- Order: fix the startup cost, finish the existing plumbing, add a global
  `--timings` flag whose clock starts at the top of `main()` with a separate
  startup phase, harden the external benchmark scripts and add a Jenkins
  perf stage, then timing history with `stats`, then a `bench` command.
  Span export is deferred.

### Assessing indexed code

- Works today from stored data: complexity and cognitive hotspots, fan-in
  and fan-out, churn x complexity risk ranking, recursion risk, cycles and
  layers, duplication from stored MinHash fingerprints, test linkage,
  documentation coverage, change impact.
- `src/ui/atlas_metrics.c` already computes a health snapshot (dead code,
  tested symbols, duplication, complexity histograms, git churn, churn x
  complexity, JSONL history), but only the HTTP UI can reach it.
- Inefficiency: loop facts are real but the current signals are weak.
  `transitive_loop_depth` saturates (top 20 all 37-39) because it assumes
  every call is in a loop. Per-call loop depth is extracted but not stored
  on CALLS edges. Hand-checked actionable precision of caller-level loop
  patterns: string calls 2/15, store/DB calls 1/15, file I/O 0/15.
  `alloc_in_loop` and `linear_scan_in_loop` are the most reliable stored
  signals. Storing per-call loop depth is a small pipeline change.
- Bugs: the graph supports risk ranking, not bug detection. It has no value
  flow, aliasing or per-expression types, so unchecked returns, null
  dereferences, use-after-free, overflows and races are out of reach.
- Leaks: an alloc/free pairing heuristic found 0 real leaks in 15 candidates
  because ownership transfer is invisible. Real leak detection needs LSan,
  ASan, valgrind or the clang static analyzer.
- Benchmarking indexed code: executing indexed repositories inside the
  product is rejected (arbitrary code execution, no sandbox). The practical
  route is ingesting external evidence (SARIF from cppcheck, clang-tidy,
  semgrep, CodeQL and gcc `-fanalyzer`; sanitizer and valgrind reports;
  perf, pprof, py-spy and OTLP profiles; benchmark JSON), mapped to graph
  nodes and enriched with callers, tests and churn. This generalizes
  `ingest-traces`.

### CLI parity

- All 17 named graph operations (`src/operations/registry.c`) already have
  CLI commands, and the UI's `/api/tool` route is a thin adapter over them.
- About two dozen computed results exist only behind dedicated UI routes,
  implemented under `src/ui/` (`atlas_api.c`, `atlas_flows.c`,
  `atlas_handout.c`, `atlas_impact.c`, `atlas_metrics.c`,
  `atlas_repository.c`, `atlas_why.c`, `layout3d.c`, `layout_regions.c`,
  `activity.c`), including the metrics dashboard and trend history, file ownership,
  per-symbol history, A-to-B reachability, flows, blast radius, impact
  analysis, repository map, bridges, region search counts, layout, the
  newcomer handout, the process CPU/RSS list and activity logs. Of 39 route entries, 9 are fully covered by the CLI, 14 partially and 12 not
  at all; the other 4 (two asset routes, the directory picker and an internal
  readiness handshake) need no CLI surface.
- Three runtime results have no structured surface anywhere: the
  `CBM_DIAGNOSTICS` snapshot (file only), system info, and the memory-class
  report (`cbm_mem_class_report_json` has no caller outside `mem_core.c`).
  `--profile` is text only.
- The UI skips shared operations in two places (verified): project deletion
  calls `unlink()` directly instead of `delete-project`, and the ADR
  handlers call `cbm_store_adr_*` instead of `manage-adr`.
- Design: computations move out of `src/ui/` into shared modules
  (`src/operations/`, `src/foundation/`) and the HTTP handlers become
  adapters. Runtime facts go into `doctor` (`--processes`, `--memory`,
  `--system`, `--diagnostics`, `--project`); `status` gains `--index-jobs`
  and `--repo-info`; `architecture`, `trace`, `changes`, `search` and
  `config` gain the aspects and flags that match the remaining routes; new
  `assess`, `explain`, `logs`, `stats` and `bench` commands cover the rest.
  Read-only computations run locally without the daemon.
- Guardrail first: a ratchet lint (`scripts/lint-ui-computations.py` with a
  baseline, like the memory-core gate) that fails on new store or SQL access
  in `src/ui/`, a registry-to-CLI reachability integration test, and a
  contributing rule that a new metric, diagnostic, timing or benchmark lands
  as operation plus CLI plus JSON schema first.

## Open decisions for the maintainer

- `assess <aspect>` umbrella or flat top-level commands.
- Sub-scores only, or also a composite health score.
- Where history lives (opt-in `--history-file` proposed).
- `--json` stability: `schema_version` and a compatibility rule.
- Evidence tables in the graph database (outside hashed tables, like
  `observed_*`) or a sidecar database.
- Whether storing per-call loop depth on CALLS edges is acceptable, given
  that graph-content digests and test-impact baselines change.
