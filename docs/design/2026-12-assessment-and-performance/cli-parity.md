# CLI parity: every computed result must be reachable from the CLI

Research and design follow-up for codebase-memory-cli 0.11.0, read-only at `origin/main` `b6a7ea102`. Repo-relative paths only.

**Principle under test (maintainer):** this is a CLI-first product. The graph UI is optional and may not be installed or running. Every health status, metric, assessment, diagnostic, performance measurement and benchmark result the product computes must be available from the CLI, easily discoverable, with human output and `--json`. The UI should be a consumer of the same operations, never the only home of a computation.

**Bottom line.** The CLI already exposes every *graph operation* (17 named operations in `src/operations/registry.c:5-34`) and the UI's `/api/tool` route is a thin adapter over them. But roughly two dozen *computed* results exist only behind dedicated UI routes: the Atlas metrics dashboard, 3D layout and regions, symbol bundles, history/ownership, flows, handout, repository map, bridges, scent, blast radius, impact analysis, process/memory stats, activity logs and the frontend log. A further set exists only as unstructured side effects: the `CBM_DIAGNOSTICS` snapshot, the memory-class report, system info and `--profile` timing lines. The fix is structural, not a pile of new flags: declare the route→operation mapping, move the computations out of `src/ui/`, and add one `assess` family plus small extensions to `doctor`, `status`, `architecture`, `trace`, `changes` and `config`.

## 1. Method and evidence

- Source read at `b6a7ea102` in this worktree. The UI dispatcher is `dispatch_request` (`src/ui/http_server.c:3308`); the route table below is every branch of it, plus the embedded-asset routes.
- The frontend's own route list is documented in `graph-ui/src/projects/projects-model.ts:14-23` and `graph-ui/src/traces/bug-paths.ts:23-35`; direct fetches confirm the same set (`/api/repository-map` at `graph-ui/src/architecture/repository-source.ts:67`, `/api/impact-analysis` at `graph-ui/src/impact/selection-impact.ts:248`, `/api/agent-events` at `graph-ui/src/agents/agent-source.ts:205`, `/api/tool` at `graph-ui/src/provider/rpc-transport.ts:212`). The dispatcher is the authority.
- The roadmap items referenced come from the main checkout's `BACKLOG.md` sections "Performance, timing and benchmarking roadmap" (`:299`) and "Assessing indexed codebases" (`:413`), items `0`, `1-6`, `A1-C4`.
- "Shared?" below means the computation is reachable outside `src/ui/`: a named operation in `src/operations/registry.c`, a shared module in `src/cli/`, `src/store/` or `src/foundation/`, or a daemon service. "UI-only" means the computation function is defined under `src/ui/`.
- No repository files were changed.

## 2. Inventory of HTTP routes and their computations

### 2.1 Route table

`H:` is a handler in `src/ui/http_server.c`; the computation column names the function it calls. All line numbers are at `b6a7ea102`.

| # | Route | Handler | Computation (file:line) | Shared? | CLI today |
|---|---|---|---|---|---|
| 1 | `GET/POST /api/config` | `H:3317` | `cbm_runtime_settings_get_json` / `apply_json` (`src/cli/runtime_settings.c:693,745`) | Shared module (`src/cli`) | `config list/get/set/reset` — **partial**: CLI covers `CONFIG_KEYS` (`src/cli/cli.c:7813-7835`) plus UI prefs, not every runtime setting the route exposes |
| 2 | `GET /api/projects` | `H:3352` | `CBM_OPERATION_PROJECTS` via `cbm_operation_execute` | Operation | `projects` — ok |
| 3 | `GET /api/schema` | `H:3356` | `CBM_OPERATION_SCHEMA` | Operation | `schema` — ok |
| 4 | `GET /api/snippet` | `H:3360` | `CBM_OPERATION_SNIPPET` | Operation | `snippet` — ok |
| 5 | `POST /api/tool` | `H:3238` (tool map `H:3223-3236`) | 12 read operations via `cbm_operation_execute` | Operation | every named command — ok (the `cli <tool>` compat path also exists) |
| 6 | `GET /api/layout` | `H:2074` | `cbm_layout_compute` (`src/ui/layout3d.c`), region assignment (`src/ui/layout_regions.c:1053,1172`), missed-graph skeleton (`H:2025,2220`) | UI-only | **none** |
| 7 | `GET /api/tree` | `H:2413` | `cbm_atlas_tree_json` (`src/ui/atlas_api.c:168`) | UI-only | **none** (`architecture --aspects file_tree` is a different model) |
| 8 | `GET /api/symbol-history` | `H:2721` | `cbm_atlas_symbol_history_json` (`src/ui/atlas_metrics.c:937`, `git log -L`) | UI-only | **none** |
| 9 | `GET /api/who` | `H:2702` | `cbm_atlas_who_json` (`src/ui/atlas_metrics.c:824`) | UI-only | **none** |
| 10 | `GET /api/symbol` | `H:2426` | `cbm_atlas_symbol_json` (`src/ui/atlas_api.c:413`) | UI-only | **partial** (`snippet`, `search`, `outline`, `trace` cover pieces, not the bundle) |
| 11 | `GET /api/metrics` | `H:2491` | `cbm_atlas_metrics_json` (`src/ui/atlas_metrics.c:741`) + history sidecar (`:309-360`) | UI-only | **none** |
| 12 | `GET /api/why` | `H:2842` | `cbm_atlas_why_json` (`src/ui/atlas_why.c:306`) | UI-only | **partial** (`trace --direction both` has no A→B target) |
| 13 | `GET /api/handout` | `H:2866` | `cbm_atlas_handout_html` (`src/ui/atlas_handout.c:98`) | UI-only | **none** |
| 14 | `GET /api/blast` | `H:2882` | `cbm_atlas_blast_json` (`src/ui/atlas_api.c:894`) | UI-only | **partial** (`changes` module rollup) |
| 15 | `GET /api/bridges` | `H:2900` | `cbm_atlas_bridges_json` (`src/ui/atlas_api.c:768`) | UI-only | **partial** (`architecture --aspects boundaries`) |
| 16 | `GET /api/scent` | `H:2911` | `cbm_atlas_scent_json` (`src/ui/atlas_api.c:665`) | UI-only | **partial** (`search` / `source-search`) |
| 17 | `GET /api/trace` | `H:2576` | `cbm_atlas_trace_json` (`src/ui/atlas_flows.c:775`) | UI-only | **partial** (`trace` has no `--from/--to`) |
| 18 | `GET /api/repository-map` | `H:2454` | `cbm_atlas_repository_json` (`src/ui/atlas_repository.c:24`) | UI-only | **partial** (`architecture --aspects overview`) |
| 19 | `GET /api/impact-analysis` | `H:2475` | `cbm_atlas_impact_analysis_request/json` (`src/ui/atlas_impact.c:668,553`) | UI-only (retained worker thread) | **partial** (`changes`) |
| 20 | `GET /api/impact` | `H:2747` | `cbm_atlas_impact_json` (`src/ui/atlas_flows.c:909`) | UI-only | **partial** (`changes`, `trace --direction inbound`) |
| 21 | `GET /api/flows` | `H:2929` | `cbm_atlas_flows_json` (`src/ui/atlas_flows.c:631`) | UI-only | **none** |
| 22 | `GET /api/flow` | `H:2940` | `cbm_atlas_flow_json` (`src/ui/atlas_flows.c:672`) | UI-only | **none** |
| 23 | `GET /api/repo-info` | `H:356` | git context + origin remote + web base (`H:356-425`) | Shared foundation (`src/git/git_context.h`) | **partial** (`status --verbose` has branch/head, not remote/web base) |
| 24 | `POST /api/index` | `H:1667` | daemon index executor (`H:1643-1665`), admission/boundary checks | Daemon index machinery | `index` (and `--async/--status`) — ok |
| 25 | `GET /api/index-status` | `H:1798` | HTTP server's `index_jobs[]` table (`H:180-215`) | Separate implementation | `index --status` (daemon registry) — **partial**, different surfaces |
| 26 | `GET /api/ui-config` | `H:143` | `cbm_ui_config_load` (`src/ui/config.c:165`) | Shared with CLI (`src/cli/cli.c:7890-7917`) | `config get/set ui_enabled,ui_port,ui_lang` — ok |
| 27 | `DELETE /api/project` | `H:1846` | direct `unlink` of `.db`, `-wal`, `-shm` + watcher unwatch | Duplicated mutator | `delete-project` — ok in CLI, but the UI bypasses the operation |
| 28 | `GET /api/browse` | `H:1268` | directory listing for the file picker | UI-only | **none, and not needed**: the shell is the file picker; document as an exception |
| 29 | `GET /api/adr` | `H:1362` | `cbm_store_adr_get` + hand-rolled JSON escaping | Duplicated read | `manage-adr` — ok in CLI, UI bypasses the operation |
| 30 | `POST /api/adr` | `H:1421` | `cbm_store_adr_*` write | Duplicated mutator | `manage-adr` — same |
| 31 | `GET /api/project-health` | `H:1900` | store open, node/edge counts, size, indexed_at, watcher status (`H:1900-1965`) | Duplicated (`doctor` scans stores; `status` reports counts) | **partial** (`doctor` has no per-project selector; `status` has no integrity verdict) |
| 32 | `GET /api/processes` | `H:1080` | `getrusage`/`GetProcessMemoryInfo`, `ps`/Toolhelp process list (`H:1080-1210`) | UI-only | **partial** (`daemon status --json` reports only the daemon pid/clients/version) |
| 33 | `GET/POST /api/agent-events` | `H:680` | activity DB agent-event store (`src/ui/activity.c`) | UI-only module | **none** |
| 34 | `GET /api/logs` | `H:558` | `cbm_activity_logs_filtered` (`src/ui/activity.c:581`) + in-memory ring (`H:540-556`) | UI-only module | **none** |
| 35 | `POST /api/ui-log` | `H:887` | frontend console/error file | UI-only | **none** (frontend-only data) |
| 36 | `GET /api/ui-log` | `H:1047` | tail of that file | UI-only | **none** |
| 37 | `GET /__cbm/ui-readiness` | `H:3029` | HMAC challenge for `daemon start --open` | Internal handshake | not a user computation — exception |
| 38 | `GET /` | `H:3549` | embedded `index.html` | UI asset | not applicable |
| 39 | `GET /assets/*` | `serve_embedded` | embedded asset table | UI asset | not applicable |

### 2.2 What the counts say

Of the 39 entries: **9 are fully CLI-covered** (routes 2-5, 24, 26, 27, 29, 30), **14 are partial**, **12 have no CLI path** (6, 7, 8, 9, 11, 13, 21, 22, 33, 34, 35, 36), route 28 (the directory picker) needs none, and the remainder are 2 UI assets and 1 internal handshake.

The UI-only computation files are concentrated:

- `src/ui/atlas_api.c`, `atlas_flows.c`, `atlas_handout.c`, `atlas_impact.c`, `atlas_metrics.c`, `atlas_repository.c`, `atlas_why.c` — pure JSON producers over an open store (their own headers say so, e.g. `src/ui/atlas.h:1-8`).
- `src/ui/layout3d.c`, `layout_regions.c` — layout and region assignment.
- `src/ui/activity.c` — the activity/log database.
- `src/ui/config.c` — UI preferences (already read by the CLI).
- `src/ui/http_server.c`, `httpd.c`, `embedded_assets.h`/`embedded_stub.c` — transport and assets, correctly UI.

That split is the whole problem: the first four groups are computations living in the UI directory; the last is genuinely UI.

### 2.3 Runtime, diagnostic and performance surfaces outside HTTP

These are computed but not route-served, and several are not reachable from the CLI in structured form:

| Computation | Where | CLI reachability today |
|---|---|---|
| Diagnostics snapshot (`snapshot.json`) and trajectory (`trajectory.ndjson`): uptime, RSS/peak, heap committed/peak, page faults, fd count, query count/errors/total/avg/max, memory map, residual, buckets, phases, pid | `src/foundation/diagnostics.c:560-628`; written only when `CBM_DIAGNOSTICS` is enabled (`:659-666`, `src/foundation/diagnostics.h:4-6`) | **None.** No CLI command reads the snapshot; it is only a file in an owner-private directory. |
| Process list with CPU/RSS/elapsed (self + all CLI processes) | `src/ui/http_server.c:1080-1210` | **Partial.** `daemon status --json` gives the daemon pid/clients/version (`src/main.c:2553-2598`), not RSS/CPU per process. |
| System info (CPU cores, RAM) | `src/foundation/system_info.c:302` | **None** as output; used internally (`src/main.c:1250,1448-1468`). |
| Memory-class report JSON (live/peak bytes per class) | `src/foundation/mem_core.c:420` | **None.** Its only caller is `cbm_mem_class_log` (`mem_core.c:473-478`), which writes a log line. |
| `--profile` timing output | flag parsed at `src/main.c:1427`; output is key=value text via `cbm_profile_log_elapsed` (`src/foundation/profile.c:39-71`) | **Partial.** Human log lines only; no `--json`, no summary. |
| Index metrics (discovery/index/staging/publish ms, peak/aggregate RSS, files, definitions, edges, DB bytes) | `src/operations/index.c:95-135`; `src/pipeline/pipeline.h:36-41` | **Yes** with `index --metrics-out FILE` (`index --help`), and `index --json` carries counts; timing is opt-in. |
| Daemon status JSON | `src/main.c:2553-2598` | **Yes**: `daemon status --json`. |
| `doctor --json` | `src/main.c:1771-1900`: build identity, cache, daemon, store counts/integrity, config, reliability events | **Yes**, but no processes, memory classes, system info or diagnostics. |
| `status --json [--verbose]` | `src/operations/read.c:690-790`: counts, root, indexed_at, git branch/head, index freshness (checkout SHA, worktree status), coverage, cross-repo, doc links, watch state | **Yes**; the richest structured project state in the CLI. |

## 3. Gap table

Severity: **UI-only** = the computation is implemented only under `src/ui/` (or only served over HTTP); **CLI partial** = a CLI command exists but does not return the same computation; **CLI ok** = the CLI already covers it. "No CLI" is used where the computation is not even served by the UI (diagnostics files).

| Computation | Where it lives | CLI today | Gap severity |
|---|---|---|---|
| Runtime settings snapshot/edit (all settings, source, editability, revision) | `src/cli/runtime_settings.c:693,745` | `config list/get/set/reset`, but only `CONFIG_KEYS` + UI prefs (`src/cli/cli.c:7813-7835`) | **CLI partial** |
| Project list, schema, snippet, read-tool surface | `src/operations/*` via `registry.c:5-34` | `projects`, `schema`, `snippet`, named commands | **CLI ok** |
| 3D layout + region assignment + missed skeleton | `src/ui/layout3d.c`, `layout_regions.c:1053,1172` | none | **UI-only** |
| Folder aggregate tree | `src/ui/atlas_api.c:168` | none | **UI-only** |
| Symbol bundle (node, callers/callees, tests, co-change, clones, region) | `src/ui/atlas_api.c:413` | `snippet`/`search`/`outline`/`trace` pieces | **CLI partial** |
| File ownership (`who`) | `src/ui/atlas_metrics.c:824` | none | **UI-only** |
| Per-symbol rationale history (`git log -L`) | `src/ui/atlas_metrics.c:937` | none | **UI-only** |
| Metrics dashboard + JSONL trend history | `src/ui/atlas_metrics.c:741,309-360` | none | **UI-only** |
| A→B reachability (`why`) | `src/ui/atlas_why.c:306` | `trace` has no target | **CLI partial** |
| Newcomer handout (HTML) | `src/ui/atlas_handout.c:98` | none | **UI-only** |
| Blast radius for a file set | `src/ui/atlas_api.c:894` | `changes` module rollup | **CLI partial** |
| Boundary spanners (`bridges`) | `src/ui/atlas_api.c:768` | `architecture --aspects boundaries` | **CLI partial** |
| Per-region search counts (`scent`) | `src/ui/atlas_api.c:665` | `search`/`source-search` | **CLI partial** |
| A→B path over CALLS/DATA_FLOWS | `src/ui/atlas_flows.c:775` | `trace --direction both` | **CLI partial** |
| Semantic repository map | `src/ui/atlas_repository.c:24` | `architecture --aspects overview` | **CLI partial** |
| Selection impact analysis (reverse paths + git co-change, retained worker) | `src/ui/atlas_impact.c:668,553` | `changes` | **CLI partial** |
| Reverse reachability from a symbol | `src/ui/atlas_flows.c:909` | `changes`, `trace --direction inbound` | **CLI partial** |
| Entry→terminal flows and one flow's steps | `src/ui/atlas_flows.c:631,672` | none | **UI-only** |
| Git remote / branch / web base for deep links | `src/ui/http_server.c:356-425` | `status --verbose` has branch/head only | **CLI partial** |
| Index trigger / index job status | `src/ui/http_server.c:1643-1845` | `index`, `index --async/--status` | **CLI ok** (HTTP job table is a parallel implementation) |
| UI preferences | `src/ui/config.c:165` | `config get/set ui_enabled,ui_port,ui_lang` | **CLI ok** |
| Delete project | `src/ui/http_server.c:1846` (direct unlink) | `delete-project` operation | **CLI ok**, but the UI bypasses the operation |
| ADR read/write | `src/ui/http_server.c:1362,1421` (direct store) | `manage-adr` operation | **CLI ok**, but the UI bypasses the operation |
| Project health (counts, size, integrity, watch) | `src/ui/http_server.c:1900` | `status`, `doctor` (no per-project selector) | **CLI partial** |
| Process CPU/RSS/elapsed list (self + all CLI processes) | `src/ui/http_server.c:1080-1210` | `daemon status --json` (daemon only) | **CLI partial** |
| Agent audit events | `src/ui/activity.c` | none | **UI-only** |
| Activity logs (project/daemon/unattributed, level, query, paging) | `src/ui/activity.c:581` | none | **UI-only** |
| Frontend console/error log (write and tail) | `src/ui/http_server.c:887,1047` | none | **UI-only** (frontend-only data; a `logs --ui` reader is enough) |
| Directory browse | `src/ui/http_server.c:1268` | none, and not needed | **Exception** (shell is the picker) |
| UI readiness HMAC | `src/ui/http_server.c:3029` | none, internal | **Exception** |
| Diagnostics snapshot/trajectory (RSS, heap, fds, query stats, mem buckets/phases) | `src/foundation/diagnostics.c:560-628` | none; file only | **No CLI at all** |
| System info (cores, RAM) | `src/foundation/system_info.c:302` | none | **No CLI at all** |
| Memory-class report | `src/foundation/mem_core.c:420` | none (log line only) | **No CLI at all** |
| `--profile` timings | `src/main.c:1427`, `src/foundation/profile.c:39-71` | `--profile` text logs | **CLI partial** |
| Index metrics artifact | `src/operations/index.c:95-135` | `index --metrics-out FILE` | **CLI ok** |
| Daemon status JSON | `src/main.c:2553-2598` | `daemon status --json` | **CLI ok** |
| Doctor JSON (build/cache/daemon/store/config/reliability) | `src/main.c:1771-1900` | `doctor --json` | **CLI ok** for what it covers; missing the runtime rows above |

Summary at route level: 9 computations are fully covered, 14 are partial, and 12 have no CLI path (10 real UI computations plus the two frontend-log routes). Separately, 3 runtime computations (diagnostics snapshot, system info, memory-class report) have no structured surface anywhere, and `--profile` is text-only.

## 4. Design

### 4.1 Invariants

1. **One owner per computation.** Every result-bearing computation is implemented in a module outside `src/ui/` (`src/operations/` for project-scoped graph reads and mutations, `src/foundation/` for process/runtime facts, `src/cli/` for settings).
2. **Transports are adapters.** CLI, HTTP UI, daemon and hooks parse their own input and render their own output, but all call the same owner. A UI handler may not contain SQL, a graph walk or an aggregation of its own.
3. **Every operation has a CLI surface.** A new registry entry without a command (or a documented aspect of one) is a review failure. The UI may use a subset.
4. **Every CLI command has human and `--json` output**, with pagination or `--max-output-tokens` when the result is unbounded, and a versioned JSON schema for new surfaces.
5. **Read-only computations run locally without the daemon.** Only live state (index jobs, watch registration, active clients) and mutations require it; when the daemon is absent the output says so instead of silently degrading.
6. **Evidence travels with the result.** Mode, generation, checkout SHA, coverage gaps and heuristic caveats are fields, not footnotes.
7. **No feature may be testable only through HTTP.** The UI is optional.

### 4.2 Command surface

Existing commands absorb what fits their scope; two new families cover the rest.

```text
Existing, extended
  status      --index-jobs | --repo-info        (live job table, remote/web base)
  doctor      --project NAME | --processes | --memory | --system | --diagnostics [FILE]
  architecture --aspects tree,layout,regions,bridges,repository-map,coupling,flows
  trace       --from A --to B | --flows [--flow-id N]
  changes     --files a,b,c | --analysis
  search      --by-region
  config      --all | --schema                  (match every runtime setting, not a subset)

New
  explain SYMBOL [--aspects node,callers,callees,tests,clones,cochange,history,owners,region]
  logs [--project P | --scope daemon|unattributed] [--kind activity|agent|ui]
       [--level info|warn|error] [--after ID] [--lines N] [--query TEXT] [--follow]
  assess health|hotspots|risk|impact|tests|docs|architecture|coupling|drift|
         findings|hot|onboarding
  stats [--command C] [--phase P] [--since T] [--purge]
  bench [--workload reads|architecture|search|snippet] [--save FILE | --baseline FILE]
```

Mapping of the previously UI-only routes:

| Route(s) | CLI home |
|---|---|
| `/api/metrics` + history | `assess health` |
| `/api/tree` | `architecture --aspects tree` |
| `/api/layout` | `architecture --aspects layout,regions` |
| `/api/repository-map` | `architecture --aspects repository-map` |
| `/api/bridges` | `architecture --aspects bridges` |
| `/api/flows`, `/api/flow` | `architecture --aspects flows` / `trace --flows --flow-id N` |
| `/api/why` | `trace --tree SYMBOL [--dir up\|down]` (directional trigger tree for one node, including call-site guards) |
| `/api/trace` | `trace --from A --to B [--mode calls\|data_flow]` (A-to-B path) |
| `/api/symbol`, `/api/symbol-history` | `explain SYMBOL --aspects ...` |
| `/api/who` | `explain SYMBOL --aspects owners` or `explain --file PATH --aspects owners` (the route takes a file path, including a file with no indexed symbols, so a file selector is required) |
| `/api/handout` | `assess onboarding --format html\|md` |
| `/api/scent` | `search --by-region` |
| `/api/blast` | `changes --files ...` |
| `/api/impact`, `/api/impact-analysis` | `changes [--analysis]` / `assess impact` |
| `/api/processes` | `doctor --processes` |
| `/api/logs`, `/api/agent-events`, `/api/ui-log` (GET) | `logs` |
| `/api/project-health` | `doctor --project NAME` |
| `/api/index-status` | `status --index-jobs` or existing `index --status` |
| `/api/repo-info` | `status --repo-info` (adds to `status --verbose`) |
| `/api/config` | `config --all` plus `config get/set KEY` for every editable setting |
| `/api/browse` | none by design: the shell is the file picker |
| `/__cbm/ui-readiness` | none: internal daemon-start handshake |

**Why `assess` as an umbrella.** The backlog already treats A1-C4 as one family, and the aspects share filters (`--path`, `--since`, `--json`, `--limit`, `--evidence`), an evidence/caveat block and a versioned envelope. Flat commands would add a dozen top-level verbs and crowd the help; the `architecture --aspects` precedent is the project's own pattern. Each aspect is still individually listed in help and has its own `--help`.

**Why `explain` instead of separate `symbol`, `who` and `history` commands.** They are three views of one subject and one store read. One command with aspects and a single paginated envelope avoids three overlapping commands, and the UI routes remain thin adapters. `snippet` stays separate because it returns source, not a bundle; `explain --source` may include it.

**Why `logs` is top-level.** Logs are useful with no project selected (daemon and UI logs), and they span activity, agent events and the frontend log. `daemon logs` would hide the project-scoped ones.

**Why metrics do not go into `status`.** `status` is a small, fast, per-project state operation used at session start and by hooks; assessment reports are larger, paginated, computed and versioned. Merging them would change `status`'s latency and its stable output for every consumer.

**Why process/system/memory go into `doctor`.** `doctor` is already the runtime/environment health command (build identity, cache, daemon, store integrity, config, reliability events). `status` stays graph/project state. That split is clean and matches user intent: "is this installation healthy?" versus "is this project indexed and current?".

### 4.3 Code structure

**Target layout.**

```text
src/operations/
  registry.c                 + descriptors for assess_* / bundle / layout / logs
  read.c                     dispatch to the new operations (or include assess.c)
  assess_health.c            moved from src/ui/atlas_metrics.c (SQL + churn + history)
  explain_symbol.c           moved from src/ui/atlas_api.c (symbol bundle)
  assess_tree.c              moved from src/ui/atlas_api.c
  assess_regions.c           moved from src/ui/layout_regions.c
  layout.c                   moved from src/ui/layout3d.c
  flows.c                    moved from src/ui/atlas_flows.c
  why.c                      moved from src/ui/atlas_why.c
  handout.c                  moved from src/ui/atlas_handout.c
  impact_analysis.c          moved from src/ui/atlas_impact.c
  repository_map.c           moved from src/ui/atlas_repository.c
  activity_log.c             moved from src/ui/activity.c (read path)
src/foundation/
  process_report.c           getrusage/GetProcessMemoryInfo + process enumeration
  diagnostics_read.c         read snapshot.json / trajectory.ndjson as JSON
  system_info.c              already there; add a JSON projection
src/cli/
  ui_config.c                moved from src/ui/config.c
src/ui/
  http_server.c              handlers only: parse query -> operation -> reply
  httpd.c, embedded_assets.*  transport and assets
```

This is a phased move, not one commit. The first move (metrics) proves the pattern; the rest follow the roadmap.

**Registry and dispatch.** `cbm_operation_descriptor_t` already carries `requires_project` and `read_only` (`src/operations/operation.h:36-42`). New read operations set both true. `cbm_read_operation_supported` (`src/operations/read.c:791-800`) and its dispatch gain the new ids; the CLI alias table (`src/main.c:594-612`) and the `main.c` dispatch gain matching commands. `handle_tool_call`'s hand-maintained tool table (`src/ui/http_server.c:3223-3236`) can then be derived from the registry instead of duplicated.

**Route adapters.** Replace the if-chain in `dispatch_request` (`http_server.c:3308`) with a declarative table:

```c
typedef struct {
    const char *path;            /* exact or prefix */
    const char *method;
    cbm_operation_id_t operation;
    bool project_param;
    /* exceptions */
    enum { ROUTE_OPERATION, ROUTE_SHARED_MODULE, ROUTE_INTERNAL } kind;
} ui_route_t;
```

Every `ROUTE_OPERATION` entry calls `cbm_operation_execute` with the server's existing runtime; the handler only parses the query/body and wraps the reply. `ROUTE_SHARED_MODULE` is for logs/processes/diagnostics/browse/readiness. A test walks the table and asserts each route is either operation-backed or listed as an exception with a reason.

**Non-project computations.** Logs, process stats and diagnostics are not graph operations; forcing them through the operation registry would add project-free special cases. They get shared modules + CLI commands instead. The invariant is "computation outside `src/ui/`", not "everything is an operation".

### 4.4 Worked example: `atlas_metrics.c` becomes `assess health`

Today `handle_atlas_metrics` (`http_server.c:2491`) opens the project store itself and calls `cbm_atlas_metrics_json` (`atlas_metrics.c:741`), which runs the callable scan, certainty mix, dead-code SQL, TESTS/SIMILAR_TO counts, missed files, bounded git churn, churn × complexity and the JSONL history append (`atlas_metrics.c:377-625`).

1. **Move the engine** into `src/operations/assess_health.c`, with the public entry
   `cbm_operation_result_t cbm_assess_health_execute(const char *args_json, const cbm_operation_runtime_t *runtime)`.
   The existing JSON stays byte-identical at first; the history path becomes an argument (`--history-file`, default off for the CLI, the current sidecar for the UI if it wants one). Read and write are separate: the UI includes prior sidecar entries in `history`, so the phase 2 equality test must give both sides the same history setting (the same sidecar path, or no sidecar). CLI writes to the sidecar stay opt-in (`--history-file` plus an explicit append flag); a CLI run with no history file returns an empty `history`, which is compared only against a UI run over an empty or absent sidecar.
2. **Register** `CBM_OPERATION_ASSESS_HEALTH` (`"assess-health"`, read-only, requires project) in `operation.h`/`registry.c`, dispatch it from `read.c`, and add `assess health` to the CLI.
3. **Rewrite the UI handler** to build an args JSON (`{"project":..., "history":...}`) and call `cbm_operation_execute`; no SQL remains in `http_server.c`.
4. **Add the contract**: `schema_version: 1`, `--top`, `--path`, `--no-churn`, `--history-file`, `--json`; human tree output mirrors the sections; `--max-output-tokens` caps the drill-down lists.
5. **Test the equivalence** as an integration test: index a fixture, call the CLI and the HTTP route, compare the payloads after stripping the transport envelope; assert `duplication: unavailable` on a fast index, non-zero on full, and deterministic ordering.

### 4.5 Daemon or local?

Most of the parity surface can and should compute locally, read-only, against the project's SQLite store:

| Data | Local source | Without the daemon |
|---|---|---|
| Graph reads (metrics, bundles, flows, layout, tree, architecture, findings) | project DB via query-only store / read scope | **works fully** |
| ADR | per-project ADR sidecar (`src/store/store.c:187-194`) | works |
| Config | local config DB | works |
| Activity logs | cache activity DB (`src/ui/activity.c`) | works read-only |
| Process list / memory | OS (`getrusage`, `/proc`, `ps`, Toolhelp) | works (no daemon needed) |
| Diagnostics snapshot | runtime directory file | works if `CBM_DIAGNOSTICS` was enabled |
| Watch registration | daemon watcher | `watched:false` + reason (already the `status` pattern) |
| Index job status | daemon job registry | explicit "daemon not running" |
| Index/mutation | daemon lease when running; local lock otherwise | existing behavior |

Recommendation: keep the read-only assessment surface **daemon-free** and use the existing query-only/read-scope APIs so reports see one consistent snapshot and never create schema. Add `"source": "local"|"daemon"` and `"degraded_reason"` where live state is missing, the way `status` already reports watch state (`src/operations/read.c:784`, `cbm_op_add_watch_status_json`). This also means the UI's optionality is real: the CLI works when the UI and daemon are not installed.

### 4.6 Output stability

- **New surfaces** (`assess`, `explain`, `logs`, `stats`, `bench`, and the extended `architecture` aspects) start at `"schema_version": 1`. Within a major version: additive fields only; renames/removals bump the version. Document every field in `docs/CLI_OUTPUT_SCHEMA.md`.
- **Existing surfaces** stay byte-identical by default. New `status` fields appear only under `--verbose` (already established) or a new flag (`--index-jobs`, `--repo-info`); `doctor` gains sections only when the corresponding flag is passed. This matches the backlog's acceptance rule for items 1-2 ("default output unchanged").
- **Tree output is human, JSON is stable.** Say so in every command's help.
- **Pagination:** `limit/offset` with exact `total` and `has_more` for small ranked lists; the existing cursor pattern (`changes`) where the snapshot can move under the reader. Echo `total_relation: eq|gte` when truncated.
- **Budget:** `--max-output-tokens` on any unbounded report, with explicit `truncated` and a hint.
- **Errors:** keep the existing `{error, code}` shape; never print an absolute path in a shared artifact.
- **Evidence block:** `index_mode`, `generation`, `checkout_sha`, `coverage` summary and `caveats[]` travel with every assessment.

### 4.7 Discoverability

- **Group top-level help** (currently one flat list in `src/cli/cli.h` `CBM_CLI_USAGE` / `main.c print_help`):
  ```text
  Core:      index status projects schema search source-search snippet outline query trace
  Assess:    assess explain logs stats bench
  Structure: architecture changes compare coverage
  Runtime:   doctor daemon config
  Manage:    delete-project manage-adr ingest-traces install install-hooks uninstall update
             allow-root test-impact hook-augment
  ```
- Every command's `--help` gets one example in human form and one with `--json`, plus a "Caveats" line where relevant (for example, `assess health` says duplication needs a full index).
- Update the agent skill text in `src/cli/cli.c` (the released skill body around `:1717-1825`) with the new commands and one sentence of the parity principle: *the graph UI is optional; every result is available from the CLI with `--json`.*
- README: a short "Assessing a repository" section that shows `assess health --json`, `explain`, `logs` and `doctor --processes`.
- `docs/CLI_PARITY.md` states the invariant and the exception list; `docs/ASSESS.md` documents each metric, its model, and its evidence tier.

### 4.8 Guardrail: lint and review check for UI-only computations

**A ratchet, in the style of the memory-core gate** (`scripts/lint-memory-core.py`):

- New script `scripts/lint-ui-computations.py`, scan `src/ui/*.c` for:
  - direct SQLite access (`sqlite3_prepare`, `sqlite3_exec`), `cbm_store_open*`, `cbm_store_find/count/bfs*`, or graph-walk calls;
  - definitions of the functions declared in `src/ui/atlas.h` or the layout headers;
  - any `char *cbm_atlas_*` / `cbm_layout_*` definition.
- Baseline file `scripts/ui-computation-baseline.txt` records today's offenders per file/function. A file may only go down; a new offender fails. `--strict` fails when a file is below baseline so the baseline cannot rot, exactly like `lint-memory-core.py --strict`.
- Exempt transport files: `httpd.c`, `embedded_assets.h`, `embedded_stub.c`. `http_server.c` is not exempt as a whole: it already holds handler-side SQL (for example the `edges` query in the trace handler, `src/ui/http_server.c:2783-2804`), so its existing offenders are recorded in the baseline per function and a new SQL query in any handler fails the lint. The acceptance test adds a handler-side fixture (a handler containing a new `sqlite3_prepare`) that the lint must reject, next to the route-mapping test.

**A registry reachability integration test.** Enumerate `cbm_operation_at(i)` and assert every operation has a CLI surface (alias table or subcommand) and a `--json` path. The inverse: the declarative route table (§4.3) must map every `/api/*` route to an operation or to an exception with a reason.

**A review rule in `CONTRIBUTING.md`:** a new metric, diagnostic, timing or benchmark must land as *operation + CLI + JSON schema* first (or in the same change); a UI panel is a consumer and may follow.

### 4.9 How future timing/benchmark work must follow the same rule

The "Performance, timing and benchmarking roadmap" items map to CLI-first surfaces as follows:

| Backlog item | Required CLI surface | UI role |
|---|---|---|
| 0. Startup hash cost | `--timings` reports `startup_ms`; `stats` shows its distribution | may display it |
| 1. Timing plumbing | `doctor --diagnostics` reads the snapshot (query stats, memory phases); `index --json` with timings only when requested | none needed |
| 2. Global `--timings` | the flag itself, plus `timings` in `--json` | may render |
| 3. Benchmark harness | `scripts/bench/*` emit `summary.json`; `assess index` / `bench` read it | may chart |
| 4. Persisted timing history | `stats` owns read/purge/regression flags; `doctor` has a read-only section | may render |
| 5. `bench` subcommand | `bench --json --baseline FILE` | may render |
| 6. Span tracing | `--timings` or `--trace-events FILE` if ever shipped | may visualize |

The rule: **a measurement that is not emitted by a CLI-reachable command with a versioned JSON shape does not exist for parity purposes.** Log lines and UI panels are consumers, never the record.

## 5. Phased plan

Effort: S ≈ days, M ≈ 1-2 weeks, L ≈ multi-week. Phases are ordered by dependency, with the backlog items they overlap.

| Phase | Work | Effort | Ordering vs backlog | Acceptance (integration/E2E only) |
|---|---|---|---|---|
| **0. Guardrail** | `docs/CLI_PARITY.md`; `scripts/lint-ui-computations.py` + baseline; declarative route table skeleton; registry↔CLI reachability test | **S** | Before A1; parallel with item 0 | Lint fails on a fixture UI file with a new `sqlite3_prepare` and passes with the baseline; the reachability test fails if a registry entry has no CLI surface; the route test fails if an `/api/*` route is neither operation-backed nor an exception with a reason. |
| **1. Runtime visibility** | `doctor --project/--processes/--memory/--system/--diagnostics`; `status --index-jobs/--repo-info`; top-level `logs`; `config --all/--schema`; shared `process_report` and `diagnostics_read` modules | **S/M** | After item 1 (timing plumbing); parallel with item 2 | `doctor --json --processes --memory --system --diagnostics` has the documented keys and repo-relative paths; `logs --json` matches a fixture activity DB and paginates; `status --index-jobs --json` reports unavailable without a daemon and the job table with one; `config --all --json` equals `/api/config` after envelope stripping. |
| **2. Assessment core** | Move metrics engine to `src/operations/assess_health.c`; register `assess-health`; `assess health`; `explain SYMBOL`; UI metrics handler becomes an adapter | **M** | Is A1; start immediately after Phase 0 | Index a fixture; `assess health --json` equals `/api/metrics` (modulo envelope); `schema_version` present; duplication is `unavailable` on fast and numeric on full; `explain SYMBOL --aspects all --json` has node/callers/callees/tests/clones/cochange/history/owners/region and deterministic ordering. |
| **3. Structural reports** | `architecture` aspects `tree`, `layout`, `regions`, `bridges`, `repository-map`, `coupling`, `flows`; `trace --from/--to` and `--flows`; `changes --files/--analysis`; `search --by-region`; remaining `assess` aspects (`hotspots`, `risk`, `impact`, `tests`, `docs`, `architecture`, `coupling`, `drift`, `onboarding`) | **M** | Covers A2-A4 and B1-B3 | Each aspect's CLI JSON equals its HTTP route's computation after envelope stripping; `trace --from A --to B` equals `/api/trace` and `trace --tree SYMBOL` equals `/api/why`, each tested separately; `explain --file PATH --aspects owners` equals `/api/who` including a file with no indexed symbols; `changes --files` equals `/api/blast`; `search --by-region` equals `/api/scent`; `assess hotspots --json` excludes synthetic nodes and test code by default. |
| **4. Timing history and bench** | Global `--timings` consumer; `stats` (read, p50/p95, regression flags, purge); `bench` (repeatable read workloads, baseline save/compare) | **M/L** | After item 2; item 3 runs in parallel; items 4-5 are this phase | `--timings` adds a `timings` object and leaves default bytes unchanged; `stats --json` computes p50/p95 from a seeded NDJSON; `bench --json` validates a versioned schema; `bench --baseline` classifies a regression. |
| **5. Evidence ingestion** | `ingest --format sarif\|lsan\|asan\|valgrind\|pprof\|perf-folded\|pyspy\|otlp\|gbench\|pytest-benchmark\|go-bench`; `assess findings`; `assess hot`; retention/purge | **M/L** | C1-C4 | A SARIF fixture maps to expected symbols and counts; a stale-index fixture yields `resolution:"stale"`, not a wrong symbol; `assess findings --with-impact` reports callers/tests/churn; `assess hot` joins a profile run with findings; eviction keeps whole runs. |

**Why this order.** The guardrail must exist before the first new assessment code, or the very PR that adds `assess health` can also add a new UI-only computation. Runtime visibility is cheap and unlocks the diagnostics that items 1-6 need. The assessment core is the backlog's A1 and sets the JSON/caveat conventions. Structural reports then fill the remaining UI-only routes. Timing history waits for `--timings` (item 2), and ingestion waits for the assessment envelope it reports into. Item 0 (startup hash) can run in parallel, but every read command stays ~3 s until it lands, so the parity work should not depend on its outcome.

## 6. Open questions for the maintainer

1. `assess` umbrella or flat commands (`health`, `hotspots`, …)? Same question as A1, now with the full route list behind it.
2. Is `explain` the right name for the symbol/file bundle, and should it include `--source` (absorbing `snippet`)?
3. `logs` as a top-level command, or `daemon logs` with project filters?
4. Should the UI dispatcher become a declarative route table, or keep the if-chain with a test that enforces the mapping?
5. How much of `src/ui/atlas_*.c` moves in Phase 2 versus registering thin operations that call the existing functions temporarily? The lint baseline makes temporariness explicit either way.
6. Who owns the metrics history sidecar when both the CLI and the UI can append? One writer, an injectable path, or a lock?
7. Add `schema_version` to existing commands now (breaking byte-identity) or only to new surfaces? This design says new surfaces only.
8. Do process/memory/diagnostics belong in `doctor` flags, or in a new `diagnostics` command?
9. Should `src/ui/activity.c` move to `src/operations/` or `src/foundation/`?
10. Which files are permanently exempt from the UI-computation lint (transport, assets, config until moved)?
11. What `bench` workloads are in scope, and may they run through the daemon?
12. After parity, do the dedicated UI routes stay as adapters (recommended) or get removed in favor of `/api/tool`?
13. Does everything ship within 0.11.0 as additive flags/commands (the stated constraint), or is a version bump allowed for the new families?

---

## Appendix A — CLI command list at `b6a7ea102`

From `src/main.c:594-612` and the top-level dispatch: `index`, `status`, `search`, `trace`, `snippet`, `coverage`, `projects`, `schema`, `query`, `architecture`, `changes`, `source-search`, `outline`, `delete-project`, `manage-adr`, `compare`, `ingest-traces`, `allow-root`, `install`, `install-hooks`, `uninstall`, `update`, `config`, `daemon`, `doctor`, `test-impact`, `hook-augment`, plus the temporary `cli <tool>` compatibility path.

Registry operations (`src/operations/registry.c:5-34`): projects, status, coverage, search, snippet, trace, schema, query, architecture, changes, source-search, outline, compare, delete-project, index, ingest-traces, manage-adr.

## Appendix B — Evidence index

| Claim | Evidence |
|---|---|
| Dispatcher and route set | `src/ui/http_server.c:3308-3565` |
| Dedicated UI computation handlers | `src/ui/http_server.c:143,356,558,680,887,1047,1080,1268,1362,1421,1667,1798,1846,1900,2074,2413-2940` |
| Atlas JSON producers | `src/ui/atlas_api.c:168,413,665,768,894`; `atlas_flows.c:631,672,775,909`; `atlas_metrics.c:670,741,824,937`; `atlas_repository.c:24`; `atlas_why.c:306`; `atlas_handout.c:98`; `atlas_impact.c:553,668` |
| Layout and regions | `src/ui/layout3d.c:849`; `src/ui/layout_regions.c:1053,1172` |
| Operation registry and descriptor | `src/operations/registry.c:5-34`; `src/operations/operation.h:15-42` |
| Read dispatch | `src/operations/read.c:690-900` |
| UI tool adapter | `src/ui/http_server.c:3207-3290` |
| Runtime settings shared | `src/cli/runtime_settings.c:693,745`; `src/cli/cli.c:7813-7935` |
| UI config | `src/ui/config.c:165,406` |
| Activity logs | `src/ui/activity.c:581` |
| Process/memory route | `src/ui/http_server.c:1080-1210` |
| Diagnostics snapshot | `src/foundation/diagnostics.c:55-57,560-628,659-666` |
| Memory-class report | `src/foundation/mem_core.c:420,473-478` |
| System info | `src/foundation/system_info.c:302` |
| `--profile` | `src/main.c:1427`; `src/foundation/profile.c:39-71` |
| Index metrics | `src/operations/index.c:95-135`; `src/pipeline/pipeline.h:36-41` |
| Daemon status JSON | `src/main.c:2553-2598` |
| Doctor JSON | `src/main.c:1771-1900` |
| Backlog roadmaps | `<repo>/BACKLOG.md` in the main checkout, sections at `:299` and `:413` |

