# Benchmarking and timing inside codebase-memory-cli

Research report for `<worktree>` (detached at `origin/main`).
Read-only study: no repository file was edited, no test was created or run, nothing was pushed.

Scope: how to add benchmarking and timing **to the application itself** (user-facing and/or
developer-facing), so users and maintainers can see how long indexing, queries, daemon
round-trips and pipeline phases take, and compare runs over time.

Constraints the proposals keep:

- CLI-first; no MCP server or JSON-RPC surface is added. New surfaces are CLI flags/subcommands.
- GitHub Actions stay `workflow_dispatch`/`workflow_call`; Jenkins owns automatic CI.
- Version stays `0.11.0`; every surface below is additive and needs no version bump.
- Memory-core ratchet: new buffers go through `cbm_alloc`/`cbm_free`
  (`CBM_DYN_ARRAY` already does, via `cbm_realloc(CBM_MEM_CLASS_DYN_ARRAY, ...)` in
  `src/foundation/dyn_array.h:46`).
- `clang-format-20` and `cppcheck` clean; integration/E2E evidence preferred over unit tests.

---

## Step 1 - Inventory of what already exists

### 1.1 Portable time sources (strong foundation)

| Thing | Evidence | Notes |
|---|---|---|
| `cbm_now_ns()` / `cbm_now_ms()` | `src/foundation/platform.h:92-95` | Monotonic wall clock, already portable. |
| Windows | `src/foundation/platform.c:140-151` | `QueryPerformanceFrequency` + `QueryPerformanceCounter`. |
| macOS | `src/foundation/platform.c:279-283` | `mach_absolute_time` with cached `mach_timebase_info` (pthread_once at 269-277). |
| Linux | `src/foundation/platform.c:285-289` | `clock_gettime(CLOCK_MONOTONIC)`. |
| `cbm_clock_gettime()` shim | `src/foundation/compat.h:82-96`, `src/foundation/compat.c:326-333` | `timespec`-based twin used by older code. |
| Per-thread CPU time | `src/foundation/compat.h:105-106` | `cbm_thread_cpu_ns()`; wall time vs CPU time are explicitly distinguished. |

**Reusable:** everything. No new platform clock code is needed for any option below. The
project already has the correct answer to the "which clock on which OS" question.

### 1.2 Existing profiler (`CBM_PROFILE` / `--profile`)

- `src/foundation/profile.h` and `src/foundation/profile.c` implement an activatable profiler:
  `cbm_profile_init()` reads `CBM_PROFILE` (`profile.c:24-29`), `cbm_profile_enable()` is called
  by the `--profile` launch flag (`src/main.c:1425-1426`), and `CBM_PROF_START` /
  `CBM_PROF_END(_N)` are zero-cost when disabled (one load + branch, `profile.h:114-132`).
- Output is structured log lines `msg=prof phase=... sub=... ms=... us=... items=... rate_per_s=...`
  (`profile.c:39-68`), parsed by the progress sink (`src/cli/progress_sink.c:410`).
- The scaling probe (`cbm_scale_begin/tick/end`, `profile.h:82-98`, `profile.c:89-187`) detects
  superlinear passes and emits `scaling.superlinear` at WARN even in shipped builds.
- Used in ~98 `CBM_PROF_`/`cbm_profile_active` matches across `pipeline.c`,
  `pass_parallel.c`, `pass_similarity.c`, `pass_semantic_edges.c`, `graph_buffer.c`
  (grep for `CBM_PROF_`).
- Documented env var: `CBM_PROFILE` (`docs/CONFIGURATION.md`, "Profiling").

**Reusable:** the activation pattern, the macro shape, and the log format. **Missing:** it is
log-only (no JSON file, no per-run report), has no span nesting, and is not wired into the
operation/daemon layers - only pipeline passes.

### 1.3 Pipeline phase timings (`pass.timing`)

Every major pass is timed and logged as `msg=pass.timing pass=<name> elapsed_ms=<n>`:

- Sequential pipeline: `src/pipeline/pipeline.c:2811`, `2946`, `3031` (`parallel_extract`),
  `3054` (`registry_build`), `3083` (`site_scope`), `3185` (`lsp_cross_prepare`), `3192`
  (`doc_links_prepare`), `3200` (`parallel_resolve`), `3232` (`k8s`), `4290`
  (`dump_and_persist`), `4326`/`4335` (`githistory_compute`), `4360` (`tests`), `4413`
  (`structure`).
- Incremental pipeline: `src/pipeline/pipeline_incremental.c:2008`, `2021`, `2046`, `2186`,
  `2288`, `2295`, `2303`, `2311`, `2319`, `2331`, `2340`, `2360`, `4498`, `4506`.
- `site_scope` also timed in `src/pipeline/pass_definitions.c:1239`.
- Resolve sub-phases: `parallel.resolve.phase_ms_a/b`, `phase_summary` in
  `src/pipeline/pass_parallel.c:5189-5205`; extraction per-file timings at
  `pass_parallel.c:1065-1093`, `4837-4840`.

**Reusable:** the measurement points are already there - this is the natural span source.
**Missing:** these are free-text log lines only. There is no machine-readable per-run phase
report, no aggregation, and no nesting (a pass cannot say which sub-phase dominated).

### 1.4 Pipeline metrics struct and the index metrics artifact

- `cbm_pipeline_metrics_t` (`src/pipeline/pipeline.h:35-41`): `discovery_ms`, `index_ms`,
  `staging_ms`, `publish_ms`, `files`. Populated in `pipeline.c:4532` (discovery),
  `5257` (reset), `5289` (staging), `5409` (publish); the index span is set in
  `cbm_pipeline_run` around `cbm_pipeline_run_staged`. Read via
  `cbm_pipeline_get_metrics` (`pipeline.c:1873`).
- `index_write_metrics()` (`src/operations/index.c:86-151`) writes a versioned JSON artifact
  when the caller passes the `metrics_out` operation argument
  (`src/operations/tool_catalog.c:55`): `schema_version`, `source_revision`, `index_mode`,
  `outcome`, `wall_times{discovery_ms,index_ms,staging_ms,publish_ms}`,
  `waits{queue_ms:0,lock_ms:0}`, `memory{worker_peak_rss_bytes,worker_aggregate_rss_bytes}`,
  `counts{files,definitions,edges,database_bytes}`.
- `metrics_out` is validated for containment before use (`index_validate_metrics_out`,
  `src/operations/index.c:1131-1193`) and written atomically with `cbm_mkstemp` +
  `cbm_rename_replace` (`index.c:140-146`).

**Reusable:** the schema, the atomic writer, the path-containment check. **Missing:**
`queue_ms` and `lock_ms` are hardcoded `0` (`index.c:125-126`) even though the daemon knows
the mutation wait (`src/daemon/application.c:1476-1552`, `mutation.lock_wait` /
`mutation.lock_acquired` with `wait_ms`); the artifact is opt-in only and the normal `index`
JSON response carries no timing at all (`index_fill_run_response`,
`src/operations/index.c:876-979`).

### 1.5 Query-level timings (very uneven)

| Operation | Timing today | Evidence |
|---|---|---|
| `search_code` (`source-search`) | `elapsed_ms` always; `scope_ms`/`scan_ms`/`enrich_ms` when arg `debug: true` | `src/operations/source_search.c:296`, `967-972`, `1112-1117`, `2619`, `2797-3019` |
| `cross_repo` | `elapsed_ms` | `src/operations/cross_repo.c:267` |
| `architecture` projection | `elapsed_ms` | `src/store/architecture_projection.c:2027` |
| `search`, `snippet`, `trace`, `coverage`, `query`, `status`, `outline`, `changes`, `projects`, `schema` | no reported timing | greps over `src/operations`; `changes.c:1306` reads `cbm_now_ms()` only for a git command deadline, not for output |
| Index response | none (only optional `metrics_out`) | `index.c:876-979` |

- The daemon's per-query counters exist (`cbm_query_stats_t` with `count`, `errors`, `time_us`,
  `max_us` in `src/foundation/diagnostics.h:16-22`, recorder `cbm_diag_record_query` in
  `src/foundation/diagnostics.c:85-93`) but **the recorder has no caller anywhere in `src/`,
  `internal/` or `tests/`** (verified by grep). The counters are therefore always zero, and
  `snapshot.json` reports `query_count=0`, `query_total_us=0` (`diagnostics.c:560-563`,
  `597-630`).

**Reusable:** the diagnostics data model and the `debug`-gated phase-timing pattern.
**Missing:** timing for almost every canonical command, and any query counter that is
actually fed.

### 1.5b CLI-level elapsed time

- The progress line already measures whole-command time:
  `cbm_cli_progress_finish(stderr, tool, ok, cbm_now_ms() - progress_started_ms)` at
  `src/main.c:1120` and `1156` (start at `1034`), printed by
  `src/cli/progress_sink.c:147-154`.
- Central dispatch is `run_cli` (`src/main.c:867`), reached from `handle_subcommand`
  (`src/main.c:1419`).
- `--verbose`, `--quiet`, `--progress`, `--json` are parsed centrally by
  `cbm_cli_output_flags_parse` (`src/cli/progress_sink.c:53-98`) and documented in
  `src/cli/cli.h:31-36`.

**Reusable:** the exact place to add a `--timings` flag and the elapsed measurement.
**Missing:** the number is only printed on an interactive/progress run and is not available in
JSON.

### 1.6 Daemon / IPC timing

- IPC deadlines are absolute monotonic milliseconds (`src/daemon/ipc.c:754-807`,
  `poll_until` at `968-975`), so timeout accounting is already monotonic.
- Mutation waits are logged with elapsed ms (`src/daemon/application.c:1476-1552`).
- Request dispatch is `application_request_dispatch` (`application.c:3490`), wrapped by
  `application_request` (`application.c:3553` onward), which is a natural span boundary.
- **Missing:** no per-request latency, queue time, or server-side duration is recorded or
  returned to the client. The client-side round trip is not measured either
  (`main_local_cli_daemon_execute`, `src/main.c:722` declaration, `2307` definition).

### 1.7 Memory accounting

- Memory-core classes (`src/foundation/mem_core.h:47-74`) cover graph buffer, extract, arena,
  tree-sitter, semantic, store, hash table, dyn array, resolve, graph cache, etc.
  `cbm_mem_class_report_json()` (`mem_core.h:136-138`) already produces a JSON table, and
  `cbm_mem_class_log()` (`mem_core.h:140-142`) logs it at phase boundaries.
- RSS: `cbm_mem_rss()` / `cbm_mem_peak_rss()` (`src/foundation/mem.h:61-68`), implemented per OS
  (`src/foundation/mem.c:98-105` macOS `task_info`, `GetProcessMemoryInfo` on Windows,
  `/proc/self/statm` on Linux; documented at `mem.c:6-7`, peak reconciliation `521-567`).
- Phase attribution: `CBM_MEM_PHASES=1` enables `cbm_mem_phase_mark` (`mem.c:912-972`); marks
  bracket the pipeline at `pipeline_phase_mark` (`pipeline.c:2529-2545`), which also logs the
  class table per pass.
- The soak harness reads `rss_bytes`/`heap_committed`/`fd_count`/`query_count`/`query_max_us`
  from diagnostics (`scripts/soak-test.sh:173-177`, `512-514`).

**Reusable:** per-class JSON, per-OS RSS, phase marks. **Missing:** none of it is exposed in
normal user output (`status --verbose` shows freshness only, `src/operations/read.c:698-760`);
class tables appear only in logs under env flags.

### 1.8 Diagnostics writer

- `CBM_DIAGNOSTICS=1` starts a writer thread (`src/foundation/diagnostics.c:685`), produces an
  owner-private `snapshot.json` plus `trajectory.ndjson` every 5 s with RSS/peak/commit/fd and
  query counters (`diagnostics.c:522-630`). Paths are announced via the always-delivered
  `diagnostics.start` control record (`diagnostics.c:685`, documented in
  `docs/CONFIGURATION.md:201` and `docs/MEASURING_SAVINGS.md:172-201`).
- Also `CBM_MEM_STATS`, `CBM_MEM_PHASES`, `CBM_MEM_CENSUS`, `CBM_LOG_LEVEL`, `CBM_LOG_FORMAT`
  (`docs/CONFIGURATION.md`, `src/cli/runtime_settings.c`).

**Reusable:** the file-writer, atomic write and trajectory pattern for a timing history.
**Missing:** it is a daemon-lifetime sampler, not a per-command record; no history table or view.

### 1.9 Docs

| Doc | What it is | Timing relevance |
|---|---|---|
| `docs/BENCHMARK.md` | 63-language answer-quality benchmark (PASS/PARTIAL/FAIL, M3 Pro, 2026-03-01) | Quality, not latency; no timings |
| `docs/PERFORMANCE_BASELINE.md` | Agent-workflow baseline contract, reproducibility rules, comparative thresholds | The authoritative comparison methodology (5%/15% triage at lines 191-198); numeric baseline still pending (`CP59`) |
| `docs/LINUX_BENCHMARK_RUNBOOK.md` | Frozen-corpus runner for Linux | Describes `timings.tsv`/`summary.tsv` evidence layout |
| `docs/WINDOWS_BENCHMARK_PROTOCOL.md` | Authoritative release benchmark procedure (baseline vs candidate, frozen corpus) | Protocol only |
| `docs/WINDOWS_BENCHMARK_RUNBOOK.md` | Windows execution steps | Protocol only |
| `docs/MEASURING_SAVINGS.md` | How to measure quality, latency, savings separately; diagnostics and soak usage | Methodology |
| `docs/RUNTIME_TRACE_MODEL.md` | Architecture contract for runtime call-observation sidecar | Not performance spans; `ingest_traces` is a stub today (`src/operations/registry.c` entry, model doc §"Current surface") |
| `docs/EVALUATION_PLAN.md` | 159-language evaluation plan | Mentions `scripts/benchmark-index.sh` for scale runs |
| `docs/CONFIGURATION.md` | Env contract incl. `CBM_PROFILE`, `CBM_DIAGNOSTICS`, `CBM_MEM_PHASES` | Documents what exists |

### 1.10 Scripts and harnesses

- `scripts/benchmark-agent-workflows.sh` (+ `.ps1`): the canonical workload harness. Records
  `timings.tsv`, `summary.tsv`, `environment.txt`, raw per-case JSON; private `CBM_CACHE_DIR`
  and daemon rendezvous; warm-up before repeated reads (`repeat_case`, lines 77-90); daemon
  startup as its own case (95-101); index once (107); read cases (127-132); fail-closed
  per-operation run counts (200-218).
- `scripts/benchmark-index.sh`: single-repo index timing; explicitly uses a monotonic clock and
  explains why (`70-75`), separates setup/index/total time (`99-127`), extracts
  nodes/edges/project from the JSON response (`129-148`).
- `scripts/benchmark-search-graph.sh`: graph-search timing; uses `date +%s%3N` (wall clock
  milliseconds) around the CLI (`run_case`).
- `scripts/clone-bench-repos.sh`: benchmark corpus checkout.
- `scripts/test-runtime.sh`: private runtime/cache root for harnesses (used by the benchmark
  scripts).
- `scripts/soak-test.sh` / `scripts/soak-legs.sh`: endurance; `latency.csv` header
  `timestamp,tool,duration_ms,exit_code` and `metrics.csv` header
  `timestamp,uptime_s,rss_bytes,heap_committed,fd_count,query_count,query_max_us`
  (`soak-test.sh:173-177`); duration stamped with wall clock `date +%s` (`399`, `566-573`).
- `scripts/testsched/timing.py`: a **thread-safe persisted timing DB** for test durations with
  EMA (`ema = 0.7*ema + 0.3*last`), `max_ms`, `last_status`, atomic snapshot writes
  (`timing.py:10-120`). This is a proven in-repo pattern for Option D.
- `scripts/qualification/run-linux-benchmark-corpus.sh` and
  `run-windows-benchmark-corpus.ps1`: corpus orchestrators that produce per-repo result dirs
  plus `corpus-results.json` and a corpus `RESULT`.

**Reusable:** harness discipline (private cache, warm-up, fail-closed), TSV evidence layout,
the EMA history pattern. **Missing:** no percentiles, no JSON summary, no baseline diff, no
shared library; each harness re-implements its own clock and summarization; no `hyperfine`
anywhere (grep over `scripts/`, `docs/`, workflows, `.ps1`).

### 1.11 CI integration

- `Jenkinsfile`: no performance stage. The pipeline is Lint, Memory lint, Security, License,
  Build, Install, Test shards, Post-test gates, Focused shards, Package, TSan, archive.
- `Jenkinsfile.nightly`: runs LSP performance suites (`cs_lsp_bench`, `py_lsp_bench`,
  `py_lsp_scale`) at lines 22-24.
- `.github/workflows/release.yml`: `skip_perf` input (lines 25-29) forwarded at 143;
  `_test.yml` maps it to `CBM_SKIP_PERF` (lines 274, 717).
- `.github/workflows/windows-benchmark.yml`: manual `workflow_dispatch` only, runs the
  Windows corpus with `repeats`.
- `docs/qualification/BENCHMARK_CORPUS.json`: frozen corpus contract (5 repos, operations,
  workload).

**Reusable:** the corpus contract and the manual Windows benchmark job. **Missing:** an
automatic perf gate and a stored baseline to compare against.

### 1.12 Summary: reusable vs missing

**Reusable**

1. Portable monotonic clocks (`cbm_now_ns/ms`) and per-OS RSS (`cbm_mem_rss/peak`).
2. The `CBM_PROFILE` activation pattern and `CBM_PROF_*` macros.
3. Dozens of existing `pass.timing` measurement points.
4. `cbm_pipeline_metrics_t` + the versioned `metrics_out` writer.
5. `cbm_mem_class_report_json` and `CBM_MEM_PHASES` phase attribution.
6. Diagnostics snapshot/trajectory writer and query-stat data model.
7. Central CLI flag parser (`cbm_cli_output_flags_parse`) and progress elapsed time.
8. Harness discipline: private cache/rendezvous, warm-up, TSV evidence, fail-closed runs.
9. `scripts/testsched/timing.py` EMA history pattern.
10. The frozen corpus manifest and Windows benchmark protocol.

**Missing**

1. A user-facing timing surface: no `--timings`, no timing fields in most JSON responses.
2. Timing for `search`, `snippet`, `trace`, `coverage`, `query`, `architecture`, `status`,
   `outline`, `changes`; no daemon round-trip or queue time returned to clients.
3. `queue_ms`/`lock_ms` are hardcoded zero; `cbm_diag_record_query` is never called.
4. No in-binary repeatable benchmark runner or percentile computation.
5. No persisted timing history and no `stats`/`doctor` view or regression detection.
6. No machine-readable phase report from the pipeline (only log lines).
7. No span tree / trace export.
8. Scripts duplicate clocks and summaries; no percentile or baseline diff; no shared JSON schema.
9. No automatic perf gate in Jenkins and no stored baseline.
10. No path/query redaction for shareable reports (`environment.txt` already contains absolute
    repo paths).

---

## Step 2 - Options

Notation for all options: durations come from `cbm_now_ns()`/`cbm_now_ms()`
(`src/foundation/platform.h:92-95`) unless stated otherwise. "Disabled overhead" is measured
against the existing pattern (`if (cbm_profile_active)`).

---

### Option A - `--timings` per-command flag

**What it is.** A process-level output flag (like `--quiet`/`--progress`) that adds phase
timings to a command's result: human summary on stderr, additive `timings` object in `--json`.

**User-visible surface.**

```
codebase-memory-cli index . --timings
codebase-memory-cli search --project P --query daemon --timings --json
codebase-memory-cli trace --project P --function-name main --timings
```

Human (stderr, so stdout stays pipe-clean):

```
timings: total=412ms operation=389ms daemon=201ms render=2ms
```

JSON (top-level, additive, only when the flag is present):

```json
"timings": {
  "total_ms": 412,
  "operation_ms": 389,
  "daemon_roundtrip_ms": 201,
  "client_ms": 210,
  "render_ms": 2
}
```

For `index`, the object carries the already-computed pipeline breakdown plus the daemon wait:

```json
"timings": {
  "queue_ms": 0,
  "lock_ms": 37,
  "discovery_ms": 1204,
  "index_ms": 380112,
  "staging_ms": 9120,
  "publish_ms": 1830,
  "total_ms": 392303
}
```

**Where it hooks (real names/files).**

- Flag parsing: extend `cbm_cli_output_flags_t` (`src/cli/progress_sink.h:18-25`) with
  `timings_requested` and handle it in `cbm_cli_output_flags_parse`
  (`src/cli/progress_sink.c:53-98`). It is stripped wherever it appears, like `--quiet` /
  `--progress` (lines 63-85). Call site: `run_cli` (`src/main.c:869-877`).
- Measurement: in `run_cli`, record `t0` after parsing, `t_op0/t_op1` around
  `cbm_operation_execute` (`src/main.c:1098`) and around
  `main_local_cli_daemon_execute` (`src/main.c:1082`; definition `2307`), and `t_render`
  around the payload print (main.c:1146-1157). Use the conditional-clock idiom already used in
  `source_search.c:2797` (`t = enabled ? cbm_now_ms() : 0`).
- Rendering: a new `cli/timings.c` + `cli/timings.h` (or functions in `progress_sink.c`) called
  from `run_cli`; JSON insertion into the decoded payload with yyjson, or - cleaner - pass
  `timings: true` into the operation args and let each operation add it. To avoid touching
  every operation, wrap at the CLI: parse the payload with yyjson, add the object, re-encode.
- Index pipeline fields: `cbm_pipeline_get_metrics` (`src/pipeline/pipeline.c:1873`) is already
  called by `index_write_metrics` (`src/operations/index.c:90-91`); reuse the same call in
  `index_fill_run_response` (`index.c:876`) when the new `timings` arg is true.
- Queue/lock: `application_mutation_begin_internal` (`src/daemon/application.c:1476-1552`)
  today takes one `wait_started_ms` stamp that spans both the in-process conflict wait and the
  file-lock wait, and logs the combined duration only after an in-process conflict. That cannot
  supply both `queue_ms` and `lock_ms`. Measure them separately: stamp the in-process conflict
  wait (queue) and the file-lock acquisition (lock) with their own start and end times, and
  carry both values into the index operation result, replacing the hardcoded zeros at
  `index.c:125-126`.

**Cross-platform.** Fully covered by `cbm_now_ns()` (QPC / mach / CLOCK_MONOTONIC). No new
platform code.

**Overhead when disabled.** One bool in the flags struct and one branch per output path; zero
clock reads unless requested (must be guarded exactly like `source_search.c:2797`).

**Determinism/golden output.** Only emitted under the flag, so default output is unchanged.
Risks: integration tests that compare JSON key sets (`tests/test_cli.c`,
`tests/test_cli_toon_output.sh`) and benchmark scripts that parse JSON - all additive-safe if
the flag is off by default. The human line goes to stderr, never stdout.

**Maintenance burden.** Low. One flag, one renderer, one struct. The daemon fields reuse an
existing schema.

**Security/privacy.** No paths, query text, or environment values - only numbers and static
labels. Safe to paste into issues.

**Daemon and read-only sandbox.** Read commands run in the one-shot process
(`main_canonical_cli_tool_is_local_read`, `src/main.c:732-748`), so timings are purely local.
`index` keeps its existing daemon path; only the wait numbers are added. No sandbox change.

**Effort: M** (S if limited to read commands and pipeline fields).

**Pros:** primary user-facing answer; consistent across commands; tiny determinism risk;
reuses existing clock and metrics; immediately useful for issue reports.
**Cons:** client/server numbers can confuse (need clear labels); touches central dispatch;
duplicates `metrics_out` for index.

---

### Option B - `bench` subcommand

**What it is.** A CLI-local subcommand (like `doctor`/`test-impact`) that runs a fixed,
repeatable read workload against one project, computes percentiles, and emits a stable JSON
report that can be saved and compared with a baseline.

**User-visible surface.**

```
codebase-memory-cli bench --project P \
  [--ops search,snippet,trace,coverage,query,architecture] \
  [--repeats 20] [--warmup 3] \
  [--query daemon] [--symbol main] [--file src/main.c] [--paths src] \
  [--query-cypher 'MATCH ...'] \
  [--json] [--save PATH] [--baseline PATH] [--threshold-pct 15]
```

JSON (stdout, stable key order):

```json
{
  "schema": "cbm-bench/v1",
  "binary": {"version": "0.11.0", "sha256": "…", "kind": "dev"},
  "environment": {"os": "linux", "arch": "x86_64", "nproc": 16, "clock": "CLOCK_MONOTONIC"},
  "project": "…",
  "repository": {"commit": "…", "dirty": false},
  "workload": {"ops": ["search", "snippet"], "repeats": 20, "warmup": 3, "query_sha256": "…",
               "symbol": "…", "file": "…"},
  "memory": {"rss_before_bytes": 0, "rss_after_bytes": 0, "peak_rss_bytes": 0},
  "results": {
    "search":  {"n": 20, "min_ms": 12, "p50_ms": 14, "p90_ms": 19, "p99_ms": 22, "max_ms": 23, "mean_ms": 15.2, "stddev_ms": 2.1},
    "snippet": {"n": 20, "min_ms": 3,  "p50_ms": 4,  "p90_ms": 5,  "p99_ms": 6,  "max_ms": 6,  "mean_ms": 4.1, "stddev_ms": 0.6}
  },
  "verdict": {
    "baseline": "cbm-bench-baseline.json",
    "regressions": [
      {"op": "search", "metric": "p50_ms", "baseline": 12.0, "latest": 14.0,
       "delta_pct": 16.7, "class": "release-blocking"}
    ]
  }
}
```

Comparison validity: the verdict compares only runs with the same `repository.commit` and
the same workload identity (`ops`, `repeats`, `query_sha256`, `symbol`, `file`), as
`docs/PERFORMANCE_BASELINE.md` requires (same repository commit; same harness parameters; reject
or rerun on mismatch). A baseline whose revision or workload differs is rejected with an explicit
error instead of producing a `release-blocking` verdict.

Percentiles: nearest-rank on the sorted samples, documented in the schema. Classes follow
`docs/PERFORMANCE_BASELINE.md:191-198` (`noise` < 5 %, `investigate` 5-15 %, `blocking` > 15 %).

**Where it hooks.**

- Dispatch: `handle_subcommand` (`src/main.c:1419`), next to `test-impact` (`main.c:1464`) and
  `doctor` (`main.c:1441`). Deliberately **not** a registry operation, so no MCP tool surface is
  added (constraint).
- Implementation: new `src/operations/bench.c/.h` (or `src/cli/bench.c`). It builds args with
  yyjson and calls `cbm_operation_execute` (`src/operations/execute.c:33`) or
  `cbm_read_operation_execute` (`src/operations/read.c`) directly.
- Store access: `cbm_store_host_open_query` (`src/operations/store_host.c`) as other reads do.
- Samples: `CBM_DYN_ARRAY(uint64_t)` (`src/foundation/dyn_array.h:34`), which allocates via
  `cbm_realloc(CBM_MEM_CLASS_DYN_ARRAY, ...)` - no ratchet impact.
- Sorting/statistics: a new `src/foundation/perf_stats.h/.c` (shared with Option D), pure
  functions, testable through an integration CLI case.
- Report write: `cbm_mkstemp` + `cbm_rename_replace` as in `index_write_metrics`
  (`src/operations/index.c:140-146`); path containment like `index_validate_metrics_out`
  (`index.c:1131-1193`).
- Warm-up: one unrecorded run per op, mirroring `repeat_case`
  (`scripts/benchmark-agent-workflows.sh:77-90`).
- RSS: `cbm_mem_rss()` / `cbm_mem_peak_rss()` (`src/foundation/mem.h:61-68`).

**Cross-platform.** Clock and RSS are already portable. Percentiles are plain integer/double
math in C (no Python dependency - an improvement over the scripts). File writes use
`compat_fs`. On Windows the same code path runs; no `exec` of shell tools.

**Overhead when disabled.** None - nothing runs unless the subcommand is invoked. The binary
grows by the code size only.

**Determinism/golden output.** The report is intentionally non-deterministic, so it must never
enter golden tests. Integration/E2E test (preferred by policy): run on a tiny fixture with
`--repeats 1 --json` and assert schema keys, types, and that all requested ops appear - not the
numbers. Also assert the exit status is 0 and the human/JSON modes agree.

**Maintenance burden.** Medium-high: workload argument names track the CLI; the report schema is
a compatibility surface; baselines are environment-specific. Keep `schema` versioned and keep
the op table in one place.

**Security/privacy.** Default report must not contain the query text, file paths, or env
values. Proposal: store `query_sha256` (foundation `sha256.h` exists) rather than the query;
`--include-workload` to opt in. `--save` path is user-controlled and containment-checked.
Binary sha256 is already published in `environment.txt` by harnesses.

**Daemon and read-only sandbox.** Read ops run in the one-shot process; `bench` should default
to that and offer `--via-daemon` if daemon round-trip is the thing being measured. It respects
the allowed-root admission enforced by the store host. No mutation unless an explicit
`bench index` mode is added, which would go through the normal daemon path.

**Effort: L.**

**Pros:** repeatable, in-binary, no Python; percentiles and memory; stable JSON; ideal for CI and
issue reports; baseline comparison built in.
**Cons:** largest new surface; risks drifting from the real workload; baseline lifecycle is
non-trivial; overlaps with the existing scripts.

---

### Option C - In-process span tracing with Chrome trace-event export

**What it is.** A lightweight span recorder inside the binary: nested begin/end records with
timestamps, thread ids and static phase names, exported as Chrome trace-event JSON
(`ph:"X"`), optionally as OTLP-style JSON. Developer-facing, deeper than `pass.timing`.

**User-visible surface.**

```
codebase-memory-cli index . --spans-out /tmp/cbm-index-trace.json
CBM_SPANS=1 codebase-memory-cli search ... --spans-out -     # stdout
codebase-memory-cli index . --spans-out t.json --spans-format otlp-json
```

Chrome trace-event file:

```json
[
  {"name": "pipeline.parallel_extract", "cat": "pipeline", "ph": "X",
   "ts": 123456789, "dur": 89012345, "pid": 0, "tid": 7},
  {"name": "op.execute", "cat": "operation", "ph": "X",
   "ts": 123400000, "dur": 91000000, "pid": 0, "tid": 0}
]
```

OTLP-style:

```json
{"resourceSpans": [{
  "resource": {"attributes": [{"key": "service.name", "value": {"stringValue": "codebase-memory-cli"}}]},
  "scopeSpans": [{"spans": [{"name": "pipeline.parallel_extract",
                             "startTimeUnixNano": 123456789, "endTimeUnixNano": 212469134}]}]
}]}
```

**Where it hooks.**

- New `src/foundation/spans.h/.c` (foundation is the correct layer; it may use the memory core).
  API: `cbm_span_begin(cbm_span_id_t)`, `cbm_span_end(cbm_span_id_t)`,
  `cbm_spans_enabled()`, `cbm_spans_export(FILE *, format)`, macros `CBM_SPAN(id)` scope blocks.
- Storage: a fixed-capacity record ring (e.g. 4096), allocated lazily on first enable with
  `cbm_alloc(CBM_MEM_CLASS_OTHER, ...)` (or reuse `CBM_MEM_CLASS_OPERATION_ARG`), slot claimed
  by relaxed `atomic_fetch_add`. Never use raw `malloc`.
- `tid`: a small per-thread atomic counter, not the OS thread id - portable and stable.
- Enable: `CBM_SPANS` env read once (same shape as `cbm_profile_init`, `profile.c:24-29`) and
  `--spans-out` implies enable.
- Hooks: pipeline pass loop (`src/pipeline/pipeline.c:2809-2811`, `2939-2946`, `3026-3096`),
  incremental (`pipeline_incremental.c:2003-2360`), store open/publish,
  `cbm_operation_execute` (`src/operations/execute.c:33`),
  `application_request_dispatch` (`src/daemon/application.c:3490`), and
  `cbm_daemon_ipc_*` send/receive (`src/daemon/ipc.c`). Existing `pass.timing` sites can be
  converted to spans so nothing is double-instrumented.
- Export: on process exit from `main` (`src/main.c:3346` area), write the file with
  `cbm_fopen`/`compat_fs`; the daemon writes its own file under
  `${CBM_CACHE_DIR}/logs/spans-<pid>.json` when enabled.
- Reuse `cbm_log_info` for an inline text summary (`msg=spans summary ...`).

**Cross-platform.** Clocks already portable. `CLOCK_MONOTONIC`, `mach_absolute_time` and
`QueryPerformanceCounter` are all system-wide on the supported versions, so client and daemon
timestamps are comparable on one host - document that and do not compare across hosts.

**Overhead when disabled.** One relaxed atomic load + branch per span site (same as
`cbm_profile_active`). With many sites this is still negligible (< 1 ns each).

**Overhead enabled.** Two clock reads + one atomic increment per span; bounded ring means no allocation per span.

**Determinism/golden output.** Spans are never part of normal output; only written when asked.
Test via integration: JSON parses, spans nest correctly per thread, `ts+dur` monotonic, and
running without `--spans-out` produces byte-identical normal output.

**Maintenance burden.** Medium: a span-id enum grows, and Chrome trace-event format is stable
but OTLP mapping adds churn. Recommendation: ship Chrome trace-event only in v1; OTLP later.

**Security/privacy.** Span names are static allowlisted identifiers and integers only - no file
paths, query text, SQL, or arguments. Export file permissions should be owner-only (0600) by
default. Document that the trace reveals code structure timing (pass names) but no user data.

**Daemon and read-only sandbox.** Reads happen in the one-shot process. Daemon-side spans are
written inside the daemon's own private cache, never in the client's directory. No sandbox
change.

**Effort: M** for Chrome trace-event, **+S** for OTLP.

**Pros:** deepest developer view; nested phases; machine-consumable by Perfetto/Chrome; low
overhead; complements the existing profiler.
**Cons:** more instrumentation surface; consumers need clock-domain docs; span-name sprawl; no
comparison/history on its own.

---

### Option D - Persisted timing history with `stats`/`doctor` and regression detection

**What it is.** Append one compact record per command (and per index phase) to a local timing
history, then offer aggregates and regression flags through a new `stats` command and a
`doctor` section.

**User-visible surface.**

```
codebase-memory-cli stats [--json] [--since 7d] [--project P] [--command index,search]
codebase-memory-cli doctor --json        # gains a "timings" section
```

JSON:

```json
{
  "schema": "cbm-timing/v1",
  "entries": [
    {"ts": "2026-12-11T18:22:31Z", "command": "index", "project": "…", "mode": "full",
     "total_ms": 412000,
     "phases": {"discovery_ms": 1200, "index_ms": 380000, "staging_ms": 9000, "publish_ms": 1800},
     "counts": {"files": 1023, "nodes": 72000, "edges": 360000},
     "rss_peak_bytes": 2147483648}
  ],
  "aggregates": {
    "index":  {"n": 12, "p50_ms": 401000, "p95_ms": 430000},
    "search": {"n": 340, "p50_ms": 14, "p95_ms": 40}
  },
  "regressions": [
    {"command": "search", "metric": "p50_ms", "baseline_ms": 12, "latest_ms": 19,
     "delta_pct": 58.3, "class": "release-blocking"}
  ]
}
```

Human `stats` output is a small table (command, n, p50, p95, last, regression marker).
`doctor` prints a "Timings" block with the last index phases and any flagged command.

**Where it hooks.**

- Recording: `run_cli` after dispatch (`src/main.c:1155-1157`, where elapsed is already
  computed for progress) and the index metrics path (`src/operations/index.c:1105`) for phases.
- New `src/foundation/timing_history.h/.c`: append/read/rotate NDJSON under
  `${CBM_CACHE_DIR}/timings/history.ndjson` (cache dir resolved by `cbm_resolve_cache_dir()`,
  already used by `main_run_doctor`, `src/main.c:1789`). Use `cbm_alloc`/`cbm_free`,
  `compat_fs` atomic rename, and `cbm_private_file_lock` for cross-process appends.
- Aggregation: `src/foundation/perf_stats.h/.c` (shared with Option B).
- Views: `main_run_doctor` (`src/main.c:1769`) and a new CLI-local `stats` command in
  `handle_subcommand` (`src/main.c:1419`).
- EMA baseline: mirror `scripts/testsched/timing.py:93-104` (`ema = 0.7*ema + 0.3*last`,
  `max_ms`, `last_status`). Flag a regression when `n >= 5` and
  `latest > 1.5 * ema` (or p95 above a configured factor).

**Cross-platform.** `compat_fs` handles file operations; the cache path logic is already
portable; clocks as above. No platform-specific code.

**Overhead when disabled.** The feature is on by default (that is the point), but a record is one
short append per command - microseconds. Provide `--no-timings` / `CBM_TIMINGS=0` so benchmark
harnesses can exclude it; the harnesses already use a private `CBM_CACHE_DIR`
(`scripts/benchmark-agent-workflows.sh:35`), so their history is isolated anyway. Recording must
be best-effort: a read-only cache or full disk must never fail the command.

**Determinism/golden output.** `stats`/`doctor` output is timing-derived and not golden-testable;
integration tests should assert schema/shape only. Risk: `doctor` human output is asserted
somewhere in the test suite - the new block should be appended and gated so existing lines stay
byte-identical.

**Maintenance burden.** Medium: history schema, rotation/retention, percentile math, regression
thresholds, privacy policy.

**Security/privacy.** Store the project name (already derived from the path and used by CBM) but
never the repo path, query text, or file paths. History file lives in the owner-private cache
directory; create it 0600. `stats --json` is shareable by design. Provide `CBM_TIMINGS=0` and a
`stats --purge` command.

**Daemon and read-only sandbox.** The daemon writes index records into the shared cache; the
one-shot CLI writes read records. Both are best-effort. On a read-only filesystem nothing is
recorded and the command still succeeds. No graph-DB schema change (deliberately not a SQLite
table, so the static semantic index version and read-only query path stay untouched).

**Effort: M/L** (L with the full regression engine).

**Pros:** longitudinal view and regression detection; makes `doctor` genuinely diagnostic;
reuses the in-repo EMA pattern; no DB migration.
**Cons:** storage lifecycle; machine-specific noise; privacy judgment; more code paths around
every command.

---

### Option E - Keep it outside the binary: harden scripts and add a Jenkins perf gate

**What it is.** No product change. Unify the existing harnesses on a shared library that emits
percentiles and JSON, add baseline comparison with the documented thresholds, add optional
`hyperfine` when available, and make Jenkins run a nightly perf comparison with archived
evidence.

**User-visible surface (developer/CI).**

```
scripts/bench/summarize.py timings.tsv > summary.json
scripts/bench/compare.py --reference ref.json --candidate new.json --threshold-pct 15
scripts/bench/run-hyperfine.sh --binary B --repo R --query Q --repeats 20
```

`summary.json`:

```json
{"schema": "cbm-harness/v1",
 "cases": {"search": {"n": 35, "min_ms": 11, "p50_ms": 14, "p90_ms": 20, "p99_ms": 24, "max_ms": 26}}}
```

Jenkins: a new stage in `Jenkinsfile.nightly` (after the LSP perf suites, lines 22-24) running
`scripts/bench/compare.sh` on a dedicated agent and archiving `summary.json` + diff report.

**Where it hooks.**

- `scripts/benchmark-agent-workflows.sh:158-169` (summary generation) and
  `scripts/benchmark-agent-workflows.ps1` (the PowerShell twin).
- `scripts/qualification/run-linux-benchmark-corpus.sh:182-188` (corpus aggregation) and
  `run-windows-benchmark-corpus.ps1`.
- `scripts/benchmark-index.sh:112-127` and `scripts/benchmark-search-graph.sh` (`run_case`,
  currently `date +%s%3N` - should move to a monotonic clock like the other harness).
- `docs/PERFORMANCE_BASELINE.md` gets the JSON schema and the baseline storage location.

**Cross-platform.** Python stdlib works everywhere the harnesses already run; PowerShell uses
`[Diagnostics.Stopwatch]` (`benchmark-agent-workflows.ps1:39-46`). `hyperfine` is optional and
POSIX-only; the fallback is the existing loop.

**Overhead when disabled.** None in the binary.

**Determinism/golden output.** Harness outputs only; no golden tests affected.

**Maintenance burden.** Low-medium: Python scripts, but two platform twins and a moving corpus.

**Security/privacy.** Shared result dirs already contain absolute paths (`repo=...` in
`environment.txt`). Add `--redact-paths` replacing them with basename + sha256 before artifacts
are shared. No query text in summaries.

**Daemon and read-only sandbox.** Harnesses already use private runtime/cache dirs
(`scripts/test-runtime.sh`, `benchmark-agent-workflows.sh:35-36`). No change.

**Effort: S/M.**

**Pros:** zero product risk; immediate percentiles and baseline diff; no new CLI surface; works
with the existing corpus; can land first.
**Cons:** doesn't help ordinary users; shell clocks and process-boundary blind spots remain;
logic is duplicated per platform; the binary itself stays opaque.

---

### Option F - Complete the existing timing plumbing (small, highest leverage)

**What it is.** Expose and correctly feed what already exists rather than adding new machinery:
wire the dormant query counters, fill the zeroed wait fields, and surface the already-computed
pipeline metrics in the normal index response.

**User-visible surface.**

- `index --json` success response gains (exact fields already in `metrics_out`):

```json
"wall_times": {"discovery_ms": 1200, "index_ms": 380000, "staging_ms": 9000, "publish_ms": 1800},
"memory": {"peak_rss_bytes": 2147483648},
"waits": {"queue_ms": 0, "lock_ms": 37}
```

- `status --verbose` (or `doctor --json`) gains a memory-class table:

```json
"memory_classes": [{"class": "gbuf_index", "live_bytes": 1, "live_blocks": 1, "peak_bytes": 1}]
```

- `CBM_DIAGNOSTICS=1` snapshots finally report non-zero `query_count`, `query_total_us`,
  `query_avg_us`, `query_max_us`.

**Where it hooks.**

- Wire `cbm_diag_record_query` (`src/foundation/diagnostics.c:85-93`) at the operation boundary
  `cbm_operation_execute` (`src/operations/execute.c:33`) or in the daemon's
  `application_request_dispatch` (`src/daemon/application.c:3490`), using
  `cbm_now_ns()` around the call. This is currently dead code - no caller exists.
- Add `wall_times`/`memory` to `index_fill_run_response` (`src/operations/index.c:876-979`)
  from `cbm_pipeline_get_metrics` (`src/pipeline/pipeline.c:1873`) and `cbm_mem_peak_rss()`
  (`src/foundation/mem.h:61-68`).
- Fill `waits.queue_ms`/`lock_ms` at `src/operations/index.c:125-126` from the daemon mutation
  wait (`src/daemon/application.c:1476-1552`).
- Add `cbm_mem_class_report_json` (`src/foundation/mem_core.h:136-138`) to `main_run_doctor`
  (`src/main.c:1769`) behind `--deep` (it already walks stores there).

**Cross-platform.** No new code; all helpers are already portable.

**Overhead when disabled.** Query stats are atomics incremented once per operation (nanoseconds).
The memory class report is only built in `doctor --deep`.

**Determinism/golden output.** This is the option with real golden-output risk: it changes
canonical JSON. Mitigation: ship the index fields only under `--timings` (Option A) until the
test suite is audited, or assert in an integration test that consumers ignore unknown keys. The
diagnostics and class-table changes are behind env/deep flags.

**Maintenance burden.** Very low - it removes dead code and zero placeholders instead of adding
surface.

**Security/privacy.** Numbers only; class names are static. The project name already appears in
normal output.

**Daemon and read-only sandbox.** The query counters live in the daemon; `index` remains
daemon-side. `doctor --deep` is read-only. No sandbox change.

**Effort: S.**

**Pros:** best value per line; makes existing machinery honest; prerequisite for trustworthy A/D;
no new concepts.
**Cons:** no new capability by itself; changes canonical output (needs the flag or a test audit);
`query_count` semantics must be defined (per tool call vs per internal query).

---

## Step 3 - Ranking and recommended combination

### Ranking

| Rank | Option | Effort | Why |
|---:|---|---|---|
| 1 | **F** - complete existing plumbing | S | Fixes dead counters and zero placeholders; no new concepts; enables A and D. |
| 2 | **A** - `--timings` | M | The main user-facing surface; low risk; reuses everything. |
| 3 | **D** - timing history + `stats`/`doctor` | M/L | Turns one-off numbers into regression detection; reuses the in-repo EMA pattern. |
| 4 | **E** - external harness hardening | S/M | Zero product risk, can land in parallel, improves CI evidence immediately. |
| 5 | **B** - `bench` subcommand | L | Valuable but the largest surface; best built after D's percentile code exists. |
| 6 | **C** - span tracer | M | Deepest developer view, but existing `pass.timing` + `CBM_PROFILE` cover much of it; do it only if A/D/B prove insufficient. |

### Recommended combination

**F + A + D as the product spine, E in parallel, B next, C optional.**

Rationale: the codebase already measures most phases but throws the results into log lines and
leaves several counters dead. F and A convert that into a user-visible, machine-readable
surface with minimal risk. D gives the "compare runs over time" half of the brief. E provides
immediate CI evidence without touching the binary. B becomes cheap once D's statistics and
baseline format exist. C is a specialist tool that should not be built before the simpler
surfaces prove insufficient.

### Phased plan

**Phase 0 - Plumbing (S)**
1. Wire `cbm_diag_record_query` at `cbm_operation_execute` (`execute.c:33`); define it as one
   record per tool call, in microseconds. Scope: daemon operations only. Local-read commands run
   in the CLI process (`src/main.c:1057-1058`, `src/main.c:1100`) while the diagnostics writer
   runs in the daemon (`src/daemon/host.c:1203`), so recording there updates the CLI process's
   own counters, not the daemon snapshot. Local-read measurements are not part of the daemon
   counters unless a later step defines a sink for them (for example a CLI-side diagnostics
   write); until then, state this limit wherever the counters are reported.
2. Fill `queue_ms`/`lock_ms` from `application_mutation_begin_internal`
   (`application.c:1476-1552`).
3. Add `wall_times`/`memory` to the index response behind `timings: true` (safe default).

Exit evidence: diagnostics snapshot shows non-zero query counters; `index --timings --json`
contains the fields; default output byte-identical.

**Phase 1 - `--timings` (M)**
1. Extend `cbm_cli_output_flags_t`/`cbm_cli_output_flags_parse` (`progress_sink.h:18-25`,
   `progress_sink.c:53-98`) with `timings_requested`.
2. Add `cli/timings.c/.h`; measure in `run_cli` (`main.c:869-1157`).
3. Emit `timings` in JSON for all canonical commands; human line to stderr.
4. Integration test: with and without the flag; assert key presence and default-output identity.

Exit evidence: `search/snippet/trace/coverage/query/architecture/index --timings` all report
phase numbers; no default output change.

**Phase 2 - History and `stats` (M/L)**
1. `src/foundation/timing_history.c/.h` + `src/foundation/perf_stats.c/.h`.
2. Record from `run_cli` and `index_write_metrics`; NDJSON with rotation, 0600, best-effort.
3. `stats` CLI-local command (`main.c:1419`) and `doctor` section (`main.c:1769`).
4. EMA regression flag (`0.7/0.3`, `n >= 5`, `> 1.5x`), thresholds documented in
   `docs/PERFORMANCE_BASELINE.md`.
5. `--no-timings` / `CBM_TIMINGS=0`; `stats --purge`.

Exit evidence: repeated runs show p50/p95 and a flagged regression; read-only cache still works.

**Phase 3 - Harness hardening (S/M, parallel)**
1. `scripts/bench/summarize.py` + `compare.py` with the 5/15 % classes.
2. Make `benchmark-search-graph.sh` monotonic (it uses `date +%s%3N` today).
3. Emit `summary.json` from `benchmark-agent-workflows.sh:158-169` and the `.ps1` twin.
4. `--redact-paths` for shareable artifacts.
5. Jenkins nightly perf stage comparing against an archived baseline (GitHub Actions untouched).

Exit evidence: one JSON summary per corpus run and a Jenkins diff report.

**Phase 4 - `bench` (L)**
1. CLI-local `bench` in `handle_subcommand` (`main.c:1419`), using `perf_stats` from Phase 2.
2. Read-only ops first; `--save`/`--baseline` with containment checks.
3. Optional `--via-daemon` for round-trip measurement.
4. Schema-validating integration test on a tiny fixture.

Exit evidence: `bench --json` twice + `--baseline` produces a verdict; schema stable.

**Phase 5 - Spans (M, optional)**
1. `src/foundation/spans.c/.h`, Chrome trace-event export, static span-name allowlist.
2. Convert `pass.timing` sites to spans when enabled; keep the log lines.
3. OTLP only if a consumer appears.

Exit evidence: a trace file that opens in Perfetto/Chrome, with zero change to normal output.

### Cross-cutting rules for every option

1. **Clock discipline:** monotonic clock for durations; wall clock only for a `ts` label.
   Never mix them (the comment in `scripts/benchmark-index.sh:70-75` is the in-repo precedent).
2. **Determinism gate:** any new timing text is opt-in or goes to stderr/files; default JSON
   stays byte-identical. Add one integration assertion per surface.
3. **Memory:** new buffers through `cbm_alloc`/`cbm_free` or `CBM_DYN_ARRAY`; no new
   `scripts/memory-core-baseline.txt` entries.
4. **Privacy:** static labels and numbers only; no paths, query text, SQL, or env values in
   shared reports; owner-only file modes for local history and traces.
5. **Best effort:** timing writes never fail a command (read-only FS, full disk, permissions).
6. **Version:** every proposed surface is additive; `0.11.0` stays.
7. **CI policy:** Jenkins gets automatic perf stages; GitHub workflows remain
   `workflow_dispatch`/`workflow_call`.
8. **Tests:** integration/E2E contract tests (schema and invariants), never golden timing values.
