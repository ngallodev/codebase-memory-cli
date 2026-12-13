# Beyond agents: what codebase-memory-cli can tell humans about the repositories it indexes

**Scope:** research brief on benchmarking, evaluating and assessing indexed codebases.
**Repository:** codebase-memory-cli 0.11.0 (C11, CLI-first).
**Index used for the proof:** a `fast`-mode index of this worktree: 72,123 nodes, 361,813 edges, 1,667 File nodes, 10 languages (C, TypeScript, Bash, YAML, Python, CSS, Go, JavaScript, HTML, C++), 22 node labels and 25 edge types. The project identifier is elided from shared output; file paths below are repository-relative.

---

## 0. Executive summary

The index is already much more than a call graph. Every callable carries cyclomatic and cognitive complexity, loop nesting, access depth, line counts, parameter/return types, a signature, a docstring, entry-point/export/test flags and an `importance` score; functions also carry a 64-permutation MinHash fingerprint and a 25-dimensional AST profile. The graph carries call edges with confidence and strategy, test-to-code edges, doc-comment and document references, config-to-code links, infrastructure resources, container images, CI jobs, environment variables, routes, channels, git branch identity, and (in `full` mode) clone and semantic-similarity edges. The store additionally keeps file hashes, LSP surfaces, coverage gaps with typed ranges, runtime-observed call pairs and paths, an ADR sidecar, and the checkout SHA an index was built from.

Most of the assessment machinery a human would want already exists somewhere in the product, but it is fragmented:

- **Atlas metrics** (`src/ui/atlas_metrics.c`) already computes a dashboard-shaped health snapshot: callables, dead-code candidates, tested symbols, duplication edge count, missed files, exported/documented ratio, average complexity, complexity and length histograms, top complexity/cognitive/longest lists, bounded git churn, churn × complexity, and a JSONL history sidecar for trends. It is only reachable through the local HTTP UI, not the CLI.
- **`architecture`** already projects components, groups, dependency connections, cycles (Tarjan SCC over `CALLS`), hotspots, cross-package boundaries, heuristic layers and cohesive clusters.
- **`changes`** already maps a git diff to seed symbols, a fixpoint impact set, a module rollup and (via `test-impact`) the tests a change needs.
- **`compare`** is a snapshot differ, but only over node/edge identity: it cannot see a changed signature, return type or export flag on the same qualified name.
- **`coverage`**, **`ingest-traces`**, **`test-impact`**, **`source-search`**, **`outline`** and the Atlas API cover coverage gaps, runtime observation, test selection, search and per-file symbol views.

The highest-value untapped capability is therefore a **first-class CLI assessment surface** that composes the facts already stored into a small number of explainable reports, with explicit evidence tiers. The recommended first slice is a `health` report (scorecard + hotspots + coverage caveats) that needs no new tables, followed by architecture-quality metrics, test effectiveness, API/architecture drift, and finally portfolio and indexer-benchmark views.

---

## 1. Method and evidence standard

- I indexed this worktree read-only with the CLI (`index . --mode fast`) and used `schema`, `architecture`, `changes`, `coverage`, `status`, `query`, `search` and `compare`, plus direct source reading.
- The index is `fast` mode. Per `src/pipeline/pipeline.h:48-54`, fast mode skips `SIMILAR_TO`/`SEMANTICALLY_RELATED` edges, and per `src/pipeline/pipeline.c:4318-4330` it skips the git-history coupling pass. Findings that depend on those edge families are marked **full mode required**.
- Three evidence classes are distinguished throughout:
  - **Stored fact** — a row or property written by an index pass (for example a complexity number or a `TESTS` edge).
  - **Derived heuristic** — computed from stored facts with a documented model (for example `importance` = weighted degree, layers from fan-in, dead-code candidates from missing inbound edges).
  - **Best-effort signal** — explicitly incomplete (coverage gaps, unresolved doc links, runtime observations). Absence in this class is never proof of absence.
- Every material claim below cites the source location that implements or stores it. No repository files were changed.

## 2. Step 1 — Inventory: what the index already stores and computes

### 2.1 The store

The graph database is a plain SQLite file. The core schema is created in `src/store/store.c:363-527`:

| Table | Columns (abridged) | Evidence | Assessment signal it supports |
|---|---|---|---|
| `projects` | name, indexed_at, root_path | `store.c:365-369` | Snapshot identity and freshness. |
| `file_hashes` | project, rel_path, sha256, mtime_ns, size | `store.c:370-377` | Exact file-level change detection, incremental drift, reproducibility. |
| `nodes` | id, project, label, name, qualified_name, file_path, start/end line, `properties` JSON | `store.c:378-389` | All symbol-level metrics live here. |
| `edges` | project, source_id, target_id, type, `properties`, generated `url_path`, `local_name_gen` | `store.c:398-409` | All structural metrics live here; uniqueness is `(source,target,type,local_name_gen)`. |
| `project_summaries` | project, summary, source_hash, created/updated | `store.c:410-416` | The ADR (Architecture Decision Record) sidecar; see `store.c:187-194`. |
| `lsp_surface` | rel_path, surface_sha, defs_json, ref_bloom, config_ctx, included_files | `store.c:424-433` | Per-file resolution input; could measure LSP coverage and config context. |
| `index_coverage` | rel_path, kind, detail | `store.c:456-464` | Index quality: parse-partial, parse-unusable, and skip phases with reasons. |
| `index_unresolved_candidates` | candidate, rel_path, kind | `store.c:468-476` | Where call resolution failed; a direct measure of graph recall gaps. |
| `observed_calls` | caller_qn, callee_qn, label, count, first/last seen | `store.c:483-492` | Runtime-observed call pairs, reindex-proof (keyed by qualified name). |
| `observed_paths` | label, path_json, count, first/last seen | `store.c:496-504` | Whole observed journeys for flow validation. |
| `index_coverage_meta` | generation, index_mode, recorded_at, recording_status, ignored counts, coverage_version, hash/unresolved completeness | `store.c:508-519` | Whether coverage evidence is trustworthy and complete. |
| `index_checkout` | indexed_checkout_sha | `store.c:524-527` | Pins the commit an index describes; the anchor for drift/comparison. |
| `nodes_fts` (FTS5) | name, qualified_name, label, file_path, body | `store.c:574-600` | BM25 human search over symbols and docstrings. |

Indexes on `nodes(label/name/file)` and on edge source/target/type (`store.c:714-722`) mean fan-in, fan-out, per-file and per-type aggregations are already cheap. Two content digests are exposed for reproducibility: a full graph-content digest and a topology-only digest used by test selection (`src/store/store.h:489-497`, implemented in `src/store/store_content_digest.c`).

### 2.2 What the nodes and edges carry

The live schema (from `codebase-memory-cli schema --diagnostics full`) is richer than any document's hard-coded list. For this index:

**Node labels (22):** Function 33,926; Variable 16,290; Field 13,971; Class 2,383; File 1,667; Module 1,475; Interface 640; Type 575; Enum 326; Method 323; Section 154; Folder 118; EnvVar 98; Route 91; Process 53; Resource 19; Struct 6; Image 3; Channel 2; Branch 1; Decorator 1; Project 1.

**Edge types (25):** USAGE 145,478; CALLS 115,172; DEFINES 70,659; WRITES 15,538; IMPORTS 7,235; TESTS 2,788; CONTAINS_FILE 1,667; CALL_REFERENCE 1,334; CONFIGURES 789; DEFINES_METHOD 318; SPAWNS 183; HTTP_CALLS 178; MENTIONS 139; CONTAINS_FOLDER 104; REFERENCES_FILE 92; THROWS 56; IMPLEMENTS 26; DEPENDS_ON 25; RAISES 20; GRAPHQL_CALLS 5; EMITS 2; TESTS_FILE 2; DECORATES 1; HAS_BRANCH 1; INHERITS 1.

Function properties include `complexity`, `cognitive`, `lines`, `loop_count`, `loop_depth`, `max_access_depth`, `alloc_in_loop`, `linear_scan_in_loop`, `recursion_in_loop`, `unguarded_recursion`, `recursive`, `self_recursive`, `transitive_loop_depth`, `importance`, `param_count`, `param_names`, `param_types`, `return_type`, `signature`, `docstring`, `is_entry_point`, `is_exported`, `is_test`, `test_role`, `variants` and `variant_key`; Method nodes carry the same metric fields (plus `decorators` and `parent_class`) without `variants`. Class/Interface nodes carry `base_classes`; Fields carry `parent_class` and `return_type`; Files carry `extension`; EnvVars carry `env_key`, `scope`, `source`, `container`; Routes carry `method`, `host`, `external`, `source`; Branch nodes carry git identity (`branch`, `head_sha`, `base_sha`, `is_detached`, `is_worktree`, …).

Edge properties matter for assessment honesty: `CALLS` carries `confidence`, `strategy`, `candidates`, `callee`, `args` and `line`; `IMPORTS` carries `local_name`; `CONFIGURES` carries `strategy`, `confidence`, `key` and `scope`; `HTTP_CALLS` carries `method`, `url_path`, `host` and `via`; `MENTIONS` carries `count`, `line`, `tier` and `via`; `REFERENCES_FILE` carries `strategy`, `confidence` and `count`; `DEPENDS_ON` carries `image`, `stage`, `tool` and `via`.

A notable gap: the documented canonical edge list (for example `docs/EVALUATION_PLAN.md:328-335`) is already behind the live schema. Types present here such as `WRITES`, `THROWS`, `RAISES`, `EMITS`, `REFERENCES_FILE`, `CALL_REFERENCE`, `HAS_BRANCH` and `SPAWNS` are not in that list. Reports should enumerate the live schema, never a hard-coded list, or they will silently miss new signals.

### 2.3 Facts computed during extraction

These are computed once per file in the AST walk and stamped on nodes:

- **Cyclomatic complexity, cognitive complexity, loop count, maximum loop depth, maximum access depth.** One traversal computes all of them (`internal/cbm/helpers.c:1029-1104`); they are stamped on definitions at `internal/cbm/extract_defs.c:6670-6673`. `max_access_depth` approximates how deeply a function dereferences/indexes, and cognitive complexity uses the Campbell nesting penalty (`helpers.c:1080`).
- **In-loop hazards:** `linear_scan_in_loop` (a hidden O(n²) pattern) and `alloc_in_loop` are counted while walking loop bodies (`internal/cbm/cbm.c:4855-4875`).
- **MinHash fingerprint** (`"fp"`): 64 hashes over AST-node-type trigrams of the function body, with LSH parameters for near-clone detection (`src/simhash/minhash.h:2-13,32-48`). Functions below 30 leaf tokens are skipped.
- **AST structural profile** (`"sp"`): 25 dimensions covering control-flow counts, nesting, expression/literal mix, approximate data flow and Halstead-lite metrics (`src/semantic/ast_profile.h:2-13,17-25`).
- **Classification flags:** `is_test`, `test_role` (case/suite), `is_exported`, `is_entry_point` (`internal/cbm/extract_defs.c:8668-8669,8811,9041-9074`; `internal/cbm/cbm.h:314`).

### 2.4 Pipeline passes

| Pass | What it writes | Evidence | Assessment use |
|---|---|---|---|
| `pass_calls` | `CALLS` edges with confidence/strategy; `CALL_REFERENCE` where a call cannot be resolved | `src/pipeline/pass_calls.c:1-10` | Reachability, impact, fan-in/out, dead code — with certainty tiers. |
| `pass_usages` | `USAGE` edges | live schema | Symbol use independent of a call edge; lowers false "dead" positives. |
| `pass_importance` | `importance` on Function/Method/Class | `src/pipeline/pass_importance.c:10-27` | Ranking for review, tests and onboarding. Formula is `sqrt(incoming CALLS+USAGE) × private × generic × distinct-name × test penalty` (`pass_importance.c:12-23,313`). |
| `pass_complexity` | `transitive_loop_depth`, `recursive` | `src/pipeline/pass_complexity.c:1-13` | Worst-case polynomial-degree candidates along call chains. |
| `pass_similarity` | `SIMILAR_TO` from MinHash + LSH (Jaccard ≥ 0.95, max 10/node) | `src/pipeline/pass_similarity.c:1-8`; `minhash.h:32-48` | Duplication and clone families. **Not in fast mode.** |
| `pass_semantic_edges` | `SEMANTICALLY_RELATED` from 11 signals (TF-IDF, random indexing, MinHash, API/type/decorator vectors, module proximity, AST profile, data flow, graph diffusion, Halstead-lite) | `src/pipeline/pass_semantic_edges.c:1-9`; `src/semantic/semantic.h:4-21` | Semantic clusters, "find similar code", concept discovery. **Not in fast mode.** |
| `pass_tests` | `TESTS` (test function → production function) and `TESTS_FILE` (by naming convention) | `src/pipeline/pass_tests.c:1-8,260-331` | Test-to-code mapping and untested-code reports. |
| `pass_githistory` | `FILE_CHANGES_WITH` with `co_changes`, `coupling_score`, `last_co_change` | `src/pipeline/pass_githistory.c:1-11,499-502` | Change coupling, hidden dependencies, review routing. **Not in fast mode** (`pipeline.c:4318-4330`). |
| `pass_doclinks` | `REFERENCES_FILE` from Markdown inline links, backtick paths and bare mentions | `src/pipeline/pass_doclinks.c:1-23` | Documentation coverage and doc-to-code fan-in. |
| `doc_links` layer | `MENTIONS` (doc comment → code) plus unresolved rows by reason | `src/pipeline/doc_links.h:2-22` | Docstring quality and broken-reference reporting. |
| `pass_configlink` | `CONFIGURES` from key→symbol, dependency→import and file→reference strategies | `src/pipeline/pass_configlink.c:1-9` | Config-to-code coupling and unused-config detection. |
| `pass_semantic` | `INHERITS`, `DECORATES`, `IMPLEMENTS` | `src/pipeline/pass_semantic.c:1-12` | OO structure, framework patterns, API surface. |
| `pass_route_nodes` | `Route` nodes, `HANDLES`, canonical route paths (`cbm_route_canon_path` at `pass_route_nodes.c:122,409,437,495`) | `src/pipeline/pass_route_nodes.c` | API surface, service boundaries, cross-repo matching. |
| `pass_k8s`, `pass_docker`, `pass_terraform`, `pass_ansible`, `pass_helm_template` | `Resource`, `Image`, `Process`, `EnvVar`, `Channel`; `DEPENDS_ON`, `CONFIGURES`, `REFERENCES_FILE`, `IMPORTS`, `EMITS` | headers of `src/pipeline/pass_k8s.c`, `pass_docker.c`, `pass_terraform.c`, `pass_ansible.c` | Deployment/security surface, infra dependency graph. |
| `pass_spawns` | `SPAWNS` (call → `Process` node) | `src/pipeline/pass_spawns.c:1-7` | What code starts what program; CI/deploy reach. |
| `pass_ci` + `pass_shell` | CI command lines linked to what they deploy/start | `src/pipeline/pass_ci.c:1-9` | Build/deploy topology. |
| `pass_envjoin` | EnvVar setter → reader joins | `src/pipeline/pass_envjoin.c:1-10` | Config exposure: which program reads which variable. |
| `pass_operator` | K8s operator `HANDLES`, `REFERENCES_FILE` | `src/pipeline/pass_operator.c:1-15` | Controller-to-resource ownership. |
| `pass_cross_repo` | Bidirectional `CROSS_HTTP_CALLS`, `CROSS_ASYNC_CALLS`, `CROSS_CHANNEL`, `CROSS_GRPC_CALLS`, `CROSS_GRAPHQL_CALLS`, `CROSS_TRPC_CALLS` | `src/pipeline/pass_cross_repo.c:1-11,262-290` | Service topology across repositories, portfolio links. |
| `pass_diagrams` | `Diagram`, `DiagramElement`, `DIAGRAM_ARROW` | `src/pipeline/pass_diagrams.c:1-6` | Design-intent vs code comparison. |
| `pass_enrichment` | Decorator tags auto-discovered from the corpus | `src/pipeline/pass_enrichment.c:1-5` | Framework/style clustering. |
| `pass_compile_commands` | Per-file include paths, defines, C/C++ standard flags | `src/pipeline/pass_compile_commands.c:1-5` | Build-context fidelity for C/C++ resolution. |

### 2.5 Operations and human-facing surfaces

| Operation | What it already does | Evidence | Assessment use |
|---|---|---|---|
| `architecture` | 15 aspects: overview, structure, dependencies, routes, languages, packages, entry points, hotspots, boundaries, layers, file tree, clusters, cycles, system structure | `src/operations/architecture.c:59-62` | Nearly a repo-quality report already. Cycles are opt-in Tarjan SCCs over `CALLS` (`architecture.c:64-257`); components/groups/boundaries/clusters come from `src/store/architecture_projection.c` (components `471-630`, groups `689-760`, cycles `1069-1175`, totals `1487-1490`); cross-repo links are appended at `architecture.c:319`. |
| `changes` | Git diff → changed files, hunk-scoped seed symbols, transitive impact set, module rollup, snapshot cursors; `scope tests` runs test selection | `src/operations/changes.c:382-436,465-512,1049-1082,1277-1340`; `src/store/store_impact.h:1-15` | Review routing, blast radius, release risk, test planning. The impact walk is a true fixpoint with deterministic ordering. |
| `compare` | Added/removed nodes and edges between two indexed snapshots | `src/operations/compare.c:347-374` | Commit-to-commit and repo-to-repo drift. **Limitation:** identity only (`qualified_name,label,file_path` for nodes; endpoints+type+local_name for edges), so a signature or property change on the same identity is invisible. |
| `coverage` | Per path/scope coverage entries and metadata with typed parse ranges | `src/operations/coverage.c`; `src/store/store.c:434-464` | Quantifying how much of a repo the index actually understood; must accompany any "no results" claim. |
| `test-impact` | `select` tests for a change (static reach + changed tests + recorded coverage) with a receipt; `publish` a per-commit artifact bundle | `src/operations/test_impact_engine.h:1-15`; `src/operations/test_impact_result.h:185-245` | Test effectiveness, CI cost reduction, coverage-aware selection. Doubtful evidence produces a named run-all answer rather than a false narrowing. |
| `trace` | Callers/callees in `calls`, `data_flow`, `cross_service`, `topology`, `deploy`, `run` modes; risk labels; per-hop evidence strategy/confidence | `src/operations/trace.c:361-375`; `trace --help` | Human risk narratives, dependency audits, cross-service impact. |
| `ingest-traces` | Durable runtime-observed call pairs and whole paths, labeled by run | `src/operations/trace_ingest.c:45`; `src/store/store.c:477-504` | Compares what actually ran with what the static graph claims. |
| `search`, `source-search`, `outline`, `snippet` | BM25 symbol search; grep with graph enrichment; per-file symbol list; exact source | `src/store/store.c:574-600`; `src/operations/search.c:26-31`; `src/operations/source_search.c`; `src/operations/file_outline.c` | Human exploration and report drill-down. |
| `status` | Index counts, coverage summary, doc-link status, cross-repo status, watch state | `codebase-memory-cli status --json` | One-stop index-quality header for every report. |
| `reliability_events` | Stable event vocabulary for mutation, SQLite, store integrity, quarantine, rebuild, WAL, checkpoint, worker crash and publish | `src/operations/reliability_events.h:8-30` | Indexer operational health (meta-benchmark), not repository quality. |

### 2.6 Git, watcher and runtime state

- `src/git/git_context.h` resolves branch, HEAD, base, worktree/detached state and canonical roots without subprocesses on the session-start path, and provides a bounded, fail-closed worktree status snapshot (tracked/untracked counts and samples). These are the primitives for "which snapshot is this?" and "is the working tree clean enough to trust the report?".
- The watcher (`src/watcher/watcher.c:1-26`) tracks git HEAD and a dirty-state signature (porcelain entries plus per-file size/mtime), reindexes incrementally after a successful run, and adapts its poll interval (5 s base + 1 s per 500 files, capped at 60 s). That is the drift-over-time mechanism already in the product.
- The `index_checkout` table (`src/store/store.c:524-527`) records the checkout SHA, and the artifact subsystem (`src/pipeline/artifact.h:1-10`) can persist a compressed graph snapshot in `.codebase-memory/` for teammates. Together they make commit-pinned comparison feasible.

### 2.7 The UI and documentation

The embedded Atlas UI (`src/ui/atlas.h`) is the most complete human-facing layer:

- **Metrics dashboard** (`src/ui/atlas_metrics.c:1-11,377-625`): callables, dead-code candidates, tested symbols, similarity edges, missed files, exported/documented counts, average complexity, complexity and length histograms, top complexity/cognitive/long functions, bounded git churn, churn × complexity, and a per-index JSONL history sidecar (up to 60 snapshots served).
- **Onboarding handout** (`src/ui/atlas_handout.c:1-6,98-105`): a self-contained HTML document built solely from the graph, with region map, boundary spanners, main journeys and churn × complexity. It deliberately omits empty sections and leaks no host paths.
- **Other Atlas services** (`src/ui/atlas.h`): symbol bundles with callers/callees/tests/co-change/near-clones, entry→terminal flows, file history and ownership (`who`), rationale history (`git log -L`), A→B reachability (`why`), callsite guards, blast radius, bridges, scent, impact reverse-reachability, observed-runtime overlay and the architecture projection.

The documentation already separates three evaluation questions: language/index quality (`docs/BENCHMARK.md`), agent answer quality versus plain exploration (`docs/EVALUATION_PLAN.md`), and token/time savings (`docs/MEASURING_SAVINGS.md`). `docs/PERFORMANCE_BASELINE.md` and `docs/INDEX_RESOURCE_LIMITS.md` cover indexer performance and resource bounds, and `docs/RUNTIME_TRACE_MODEL.md` specifies the runtime observation contract.

### 2.8 The gap in one paragraph

The product can already *answer questions* and already computes a *metrics dashboard*, but it has no **coherent assessment command**: there is no CLI that returns a scorecard, no stable JSON schema for repo-health consumers, no trend/history access outside the UI sidecar, no coupling or layering metrics beyond the heuristic architecture overview, no property-level snapshot diff, no reachability-aware dead-code report, no duplication report (only per-symbol near-clones in the UI and edges in full mode), no test-effectiveness report (only CI selection), no runtime-vs-static reconciliation report, and no portfolio or indexer-quality report. Everything needed for a credible first version is already stored.

## 3. Step 2 — Proposed capabilities

All proposals share one CLI shape: an `assess` umbrella with an aspect argument, mirroring the existing `architecture --aspects` pattern, plus `--project`, `--path`, `--json`, `--format tree|json`, `--limit`, `--max-output-tokens`, and where relevant `--since REF`, `--base-project`, `--aspects`, `--rules FILE`. Nothing here requires an MCP/JSON-RPC surface, a version bump, or a new raw allocation: any new C code can use `cbm_alloc`/`cbm_free` and integration tests in the existing style.

```text
codebase-memory-cli assess <health|hotspots|dead|duplicates|architecture|coupling|
                            drift|tests|impact|runtime|security|docs|index|portfolio>
                            [--project NAME] [--path PREFIX] [--json] [--limit N]
```

The aspect list is deliberately broader than an MVP; the ranking in §5 sequences it. All output sketches below are illustrative schema sketches; only the values in §4 are measured.

### Theme A — Code health and risk

#### A1. Repository health scorecard with trend history

**Measures / why it matters.** A single, explainable snapshot of a repository's static health: size and language mix; callable count; complexity distribution and average; dead-code candidates; test-linked symbols; duplication; documentation coverage; index-coverage gaps; cycle count; hotspot count. Each sub-score is reported separately and a composite is shown only with its weights and version. Why care: a one-command answer to "is this repo getting better or worse, and where?", usable at review time, in CI, and as context for an agent.

**Who.** Tech lead, reviewer, developer onboarding, CI gate, agent (as a compact context block).

**Data needed.** Everything exists: callable properties (`complexity`, `cognitive`, `lines`, `is_test`, `is_exported`, `docstring`), edge counts (`CALLS`, `CALL_REFERENCE`, `USAGE`, `TESTS`, `SIMILAR_TO`), `index_coverage`, `index_coverage_meta`, `index_checkout`, and the cycle count from the architecture projection. The only new thing is persistence for trends: the Atlas JSONL sidecar (`atlas_metrics.c:309-360`) proves the pattern, but the CLI needs a documented, stable location or an explicit `--history-file`.

**CLI.**
```text
codebase-memory-cli assess health [--project P] [--path src/] [--since HEAD~20]
                                 [--json] [--history] [--top 10]
```
Human output sketch:
```text
project: <name>   checkout: <sha>   indexed: <timestamp>
index: <nodes> nodes / <edges> edges    coverage gaps: <partial>, <skipped>, <not indexed>
callables: <n>  avg complexity: <x>  p95: <y>
dead candidates: <n>   test-linked: <n>   documented exported: <pct>
cycles: <n>   duplication: unavailable (fast index)
top risk: <symbol> (<metric>=<value>)
score: <s>  (weights v1: complexity .25, dead .15, tests .20, docs .10, cycles .15, coverage .15)
```
`--json` sketch:
```json
{"schema_version":1,"project":"...","checkout_sha":"...","index_mode":"fast",
 "subscores":{"complexity":0.62,"dead_code":0.55,"test_linkage":0.48,"docs":0.41,
              "cycles":0.70,"coverage":0.68},
 "score":{"value":0.61,"weights_version":"v1","weights":{...}},
 "signals":{"duplication":{"status":"unavailable","reason":"fast_index"}},
 "top_risks":[{"qualified_name":"...","file":"...","metric":"complexity","value":149}],
 "caveats":["dead code is a candidate set, not proof","coverage is best-effort"]}
```

**Cost and scaling.** One callable scan plus a handful of grouped edge queries: O(N+E), seconds on this index. Churn adds a bounded `git log` (1 year, ≤10k commits) and should be cached by `(project, commit)`. History append is O(1). Memory is one pass over rows, not the graph.

**Accuracy limits and false positives.** Every sub-score is a heuristic and must say so. The composite must never be presented as a grade without the sub-scores and weights. Dead code is a candidate set; test linkage means "a `TESTS` edge exists", not "covered"; duplication is unavailable in fast mode and must be reported as unavailable, not zero; cycles are SCCs of an approximate `CALLS` graph; coverage gaps are best effort. The existing `coverage` response's `signal`/`caveat` fields (`coverage --help`; `store.c:434-455`) are the right precedent: attach evidence tier and known gaps to each sub-score. Fast-mode indexes should automatically downgrade claims.

**Effort.** M (the metric math is mostly already in `atlas_metrics.c`; the work is a CLI operation, a stable JSON schema, history storage and integration tests).

**Pros / cons.** Pros: highest value per unit of work; reuses proven SQL; gives every later report a home; trend history makes regressions visible. Cons: a composite score invites over-trust; needs weight governance and a versioned schema; history introduces a state file; some metrics are noisy on generated/vendored code.

#### A2. Complexity, size and fan-in/fan-out hotspots

**Measures / why it matters.** Ranked lists of symbols and files by risk-relevant signals: cyclomatic complexity, cognitive complexity, length, fan-in, fan-out, transitive loop depth, in-loop linear scans/allocations, and (when git is available) churn × complexity. Why care: this is the "where should a reviewer or refactorer look first?" report, and it is already computable.

**Who.** Developer, reviewer, tech lead, security reviewer.

**Data needed.** All stored: `complexity`, `cognitive`, `lines`, `loop_depth`, `transitive_loop_depth`, `linear_scan_in_loop`, `alloc_in_loop` (`extract_defs.c:6670-6673`, `cbm.c:4855-4875`, `pass_complexity.c:1-13`), `importance` (`pass_importance.c:10-27`), and `CALLS` degrees. Churn exists only in the Atlas UI code (`atlas_metrics.c:159-306`) and would be shared or reimplemented in an operation module.

**CLI.**
```text
codebase-memory-cli assess hotspots [--by complexity|cognitive|fan-in|fan-out|loops|churn|risk]
                                   [--path src/] [--limit 20] [--include-tests] [--json]
```
Human output: one table per requested ranking with columns `rank metric value symbol file`. JSON: `{"by":"risk","rows":[{"qn":...,"file":...,"complexity":149,"fan_in":12,"churn":7,"risk":1043}]}`.

**Cost and scaling.** O(E) for degree aggregation using existing edge indexes, O(N log N) for ranking, plus the bounded churn scan. On multi-million-edge graphs the grouped queries still use `idx_edges_target_type`/`idx_edges_source_type` (`store.c:714-722`); cap rows with `--limit`.

**Accuracy limits and false positives.** Fan-in is dominated by utility functions and synthetic nodes: the proof in §4 shows `strcmp`, `strlen`, `cbm_free` and even `test_pipeline.c.__file__` at the top. The report must exclude or label pseudo-nodes (`__file__`, libc overrides), separate test from production edges, and show the edge type/certainty mix behind each degree. Complexity is syntactic and inflates on generated code and macros. Churn is file-level and bounded to one year.

**Effort.** S/M.

**Pros / cons.** Pros: immediate value, no new index data, aligns with existing Atlas tops. Cons: ranking heuristics need curation; without filtering it is noisy; churn is git-only.

#### A3. Reachability-aware dead and unreachable code report

**Measures / why it matters.** For each callable, distinguish: (a) no inbound reference at all; (b) referenced only by tests; (c) referenced only by documentation; (d) unreachable from every entry point, route, exported API or test; (e) reached only through an unresolved/dynamic call. Why care: deletion candidates, API cleanup, and a measure of how much code is actually live.

**Who.** Developer, maintainer, reviewer.

**Data needed.** Existing `CALLS`, `CALL_REFERENCE`, `USAGE`, `TESTS`, `HTTP_CALLS`, `HANDLES`, `is_entry_point`, `is_exported`, `is_test`, Route nodes, plus `index_unresolved_candidates` and `observed_calls`. The reachability computation is new, but it can reuse the existing fixpoint walk (`store_impact.h:1-15`), but that walk runs callee-to-caller, so it must be run in the opposite, caller-to-callee direction starting at the entry set (for `main -> A -> B`, reach `A` and `B`). Running it unchanged from `main` would return only callers of `main` and report reachable functions as unreachable.

**CLI.**
```text
codebase-memory-cli assess dead [--path src/] [--kinds function,method,class]
                               [--include-tests] [--min-importance 0] [--json]
```
Human: grouped by reason (`unreferenced`, `test-only`, `doc-only`, `unreachable-from-entry`, `dynamic-only`) with counts and samples. JSON: `{"groups":[{"reason":"unreachable-from-entry","count":123,"samples":[...]}],"totals":{...}}`.

**Cost and scaling.** One caller-to-callee BFS/fixpoint from the entry set (the reverse of the existing impact walk's callee-to-caller direction): O(V+E) time, O(V) memory. On this index the impact walk over 115k `CALLS` edges is seconds. For very large graphs, seed by directory or use the bounded `max_hops` policy.

**Accuracy limits and false positives.** Static analysis cannot see reflection, function pointers, plugin loading, external consumers of an exported API, or calls the resolver missed. The report must phrase results as candidates, show which evidence tier applies, cross-check `index_unresolved_candidates` and observed calls, and include coverage gaps. "No inbound edge" is not "safe to delete".

**Effort.** M.

**Pros / cons.** Pros: directly actionable; uses deterministic fixpoint semantics; can be validated against runtime observations. Cons: false positives are inherent; needs careful entry-point policy; may be a lot of rows on large repos.

#### A4. Duplication and near-clone families

**Measures / why it matters.** Connected clusters of near-duplicate functions from MinHash Jaccard, with cluster size, file spread, per-edge Jaccard, same-file versus cross-file, and a repo-level duplication ratio (callables in a clone family / all callables). Also semantic near-neighbor clusters when `SEMANTICALLY_RELATED` edges exist. Why care: copy-paste is the main driver of divergent bug fixes and inflated maintenance cost.

**Who.** Developer, reviewer, tech lead.

**Data needed.** Stored MinHash fingerprints (`"fp"` on Function/Method nodes; `minhash.h:2-13,32-48`) and, in full/moderate mode, `SIMILAR_TO` edges with `jaccard`/`same_file` properties (`pass_similarity.c:280-282`). Key insight: the fingerprints are stored even in fast mode (verified by query in §4), so a report can rebuild the LSH index and compute clone families on demand without reindexing; the semantic clusters still require full mode. A per-file AST profile (`"sp"`, `ast_profile.h:2-13`) is also stored for structural grouping.

**CLI.**
```text
codebase-memory-cli assess duplicates [--path src/] [--threshold 0.95] [--min-lines 30]
                                    [--include-semantic] [--json]
```
Human: `dup ratio <pct> (<cloned>/<callables> callables)`, then the largest families with members and shared file spread. JSON: `{"threshold":0.95,"families":[{"id":1,"members":[...],"size":7,"files":3,"min_jaccard":0.97}],"ratio":0.041}`.

**Cost and scaling.** LSH over fingerprints is near-linear in the number of functions with the same b×r layout (32 bands × 2 rows; `minhash.h:44-47`), plus the per-node edge cap. It is a read-only post-pass; no new index data. Cost is comparable to `pass_similarity` without the pipeline.

**Accuracy limits and false positives.** MinHash is an estimate (±0.12 standard error at K=64); threshold 0.95 is conservative; boilerplate, generated code and test scaffolding dominate families and should be filterable; functions below 30 leaf tokens have no fingerprint. Semantic edges are model-free heuristics and should be labeled separately.

**Effort.** M.

**Pros / cons.** Pros: data already stored; works in fast mode for exact near-clones; clusters are more useful than raw edge counts. Cons: needs filtering to be useful; no Type-3 clone detection; semantic clustering is expensive and heuristic.

### Theme B — Architecture quality

#### B1. Cycles, layering violations and architecture-quality report

**Measures / why it matters.** Strongly connected components of the call/dependency graph (already implemented), their size and membership; dependency direction between inferred layers (already assigned heuristically); explicit forbidden edges (for example `tests → src`, `ui → store`, `pipeline → operations`); fan-in/fan-out per layer; and a ranked "architecture smells" list. Why care: cycles and layering violations are the main structural causes of hard-to-change code, and they are cheap to detect.

**Who.** Tech lead, architect, reviewer.

**Data needed.** Existing: architecture components/groups (`architecture_projection.c:471-630`), cycles (Tarjan at `architecture.c:64-257`; group and symbol SCCs at `architecture_projection.c:1069-1175,1497-1580`), layers (`architecture.c:59-62`, overview output), dependency connections (`architecture_projection.c:1445-1490`). New: an optional rules file mapping path globs to layer names and allowed directions (natural home: `.codebase-memory.json`, next to the existing `test_impact` config).

**CLI.**
```text
codebase-memory-cli assess architecture [--aspects cycles,layers,violations]
                                      [--path src/] [--rules .codebase-memory.json]
                                      [--min-cycle-size 2] [--json]
```
Human: `cycles: 68 (largest 6)`, top cycles with members, `layers: 13`, and `violations: 3` each with `from → to` and the offending edge count. JSON: `{"cycles":{"total":68,"largest":6,"items":[...]},"layers":[...],"violations":[{"rule":"ui-not-to-store","from":"graph-ui","to":"internal","edges":12}]}`.

**Cost and scaling.** Tarjan is O(V+E) but currently materializes the whole `CALLS` edge set (108,612 edges scanned here; `architecture --aspects cycles` completed in seconds). On very large graphs, scope by path or stream edges in order. Rules matching is O(E).

**Accuracy limits and false positives.** SCCs are exact on the graph but the graph is approximate: a heuristic call edge can create a false cycle, and a missing edge can hide a real one. Test edges should be excluded or reported separately. The existing "layers" are inferred from fan-in/out and route presence, not declared by the project, so they must not be treated as ground truth; violations against *declared* rules are meaningful, violations against inferred layers are hints. Report cycle evidence (edge strategies) and coverage gaps.

**Effort.** S for the cycles/violations report over existing data; M with a rules schema and per-rule tests.

**Pros / cons.** Pros: cycles already computed and fast; high signal for architecture reviews; rules make it actionable in CI. Cons: cycle output is large and needs ranking; the layer heuristic is weak without rules; graph errors propagate.

#### B2. Module coupling, cohesion and instability metrics

**Measures / why it matters.** Per folder/package/module: afferent coupling `Ca` (other modules depending on it), efferent coupling `Ce` (modules it depends on), instability `I = Ce/(Ca+Ce)`, abstractness `A` (interfaces/abstract types over all types), distance from the main sequence `D = |A + I − 1|`, internal cohesion (already computed for clusters), boundary-crossing edges, and module-level cycles. Why care: these are standard, explainable architecture metrics that expose "stable core", "unstable periphery", and "uselessly abstract" or "over-stable concrete" packages.

**Who.** Architect, tech lead, reviewer.

**Data needed.** Existing: `IMPORTS`, `CALLS`, `INHERITS`, `IMPLEMENTS` edges, `Folder`/`File`/`Module`/`Class`/`Interface` nodes, path ownership, and cluster cohesion (`architecture_projection.c:689-760`). New: the aggregation only.

**CLI.**
```text
codebase-memory-cli assess coupling [--level folder|package|module] [--path src/]
                                  [--sort instability|distance|coupling]
                                  [--min-edges 5] [--json]
```
Human table: `module Ca Ce I A D cohesion edges`. JSON: `{"level":"folder","rows":[{"name":"src/store","ca":14,"ce":6,"instability":0.3,"abstractness":0.12,"distance":0.58,"cohesion":0.83}]}`.

**Cost and scaling.** Group edges by source/target owning folder with a hash map: O(E) time and O(modules) memory. On this index this is well under a second. No graph materialization.

**Accuracy limits and false positives.** Boundaries are inferred from paths, so monorepos with unusual layouts can mis-group. Test edges inflate `Ca`/`Ce` and should be filterable. Vendored/generated code distorts abstractness. Metrics are per-language partially (interfaces exist only in some languages). Report the edge-type mix and any coverage gaps.

**Effort.** M.

**Pros / cons.** Pros: standard metrics, cheap, complements cycles; actionable "distance" ranking. Cons: package boundaries are a modeling choice; metrics are easy to over-interpret; needs calibration against known-good repos.

#### B3. Snapshot drift and API-surface/breaking-change diff

**Measures / why it matters.** Between two indexed snapshots (two commits of one repo or two repos): added/removed nodes and edges (already possible), plus property-level changes that identity diff cannot see — signature, return type, parameter types/count, export flag, base classes, route method/path, file ownership; architecture drift (components/groups/cycles/coupling deltas); and a conservative "breaking candidate" list (removed or changed exported symbol, removed route, changed HTTP method/path, removed interface implementation). Why care: this is the review and release gate question, and the current `compare` cannot answer it.

**Who.** Reviewer, release manager, tech lead, API owner.

**Data needed.** Existing: two indexed project snapshots and `compare` (`compare.c:347-374`), `index_checkout` for commit identity (`store.c:524-527`), architecture projections on both sides, and property fields already stored on nodes/edges. New: property-aware comparison (a new compare mode or aspect), optional pairing heuristics for renames, and architecture/coupling deltas computed on both DBs. No new table is strictly required if two snapshots are retained as projects; an artifact (`artifact.h:1-10`) can carry the base snapshot.

**CLI.**
```text
codebase-memory-cli assess drift --base-project A --target-project B
                                [--aspects api,architecture,coupling,edges]
                                [--breaking-only] [--include-unexported]
                                [--json] [--limit 200]
```
Human: sections `breaking candidates`, `API additions`, `signature changes`, `architecture drift` (`+2 components`, `new cycle: ...`, `coupling Δ: store +0.12 instability`), `renamed?` suggestions. JSON: `{"base":{"project":"A","checkout":"..."},"target":{...},"api":{"breaking":[{"qn":...,"change":"return_type","from":"int","to":"bool"}],"added":[...],"removed":[...]},"architecture":{"components_delta":2,"new_cycles":[...]}}`.

**Cost and scaling.** Two ordered scans merged by qualified name: O((N₁+N₂) log) if sorted in SQL, O(N) memory for one page or streaming. `compare` already bounds scans at 2M rows by default (`compare.c:29-31`). Architecture deltas cost two projections (seconds each on this size).

**Accuracy and limits.** Qualified names change on rename, so a rename looks like remove+add; pairing by `(name, file)` can only suggest, never assert. The store's `UNIQUE(project, qualified_name)` (`store.c:388`) means overloads collapse, so signature changes on overloaded functions may be misattributed. Signature strings are extractor-dependent and can change for cosmetic reasons; breaking-change rules must be conservative and say "candidate". Cross-project drift requires compatible schema versions: in the proof, comparing an older indexed worktree to this one failed with `query_failed`, which is itself the compatibility caveat. Report generation mismatch, coverage gaps and "cannot compare" explicitly.

**Effort.** M/L.

**Pros / cons.** Pros: fills a real hole; direct reviewer value; reuses compare/architecture. Cons: needs two indexes; schema compatibility and rename ambiguity; property semantics are extractor-defined; larger test matrix.

### Theme C — Tests, change safety and runtime reality

#### C1. Test-effectiveness map

**Measures / why it matters.** For production callables: is there a `TESTS` edge, how many distinct tests reach it, what is its `importance`/complexity, and is it a route handler, exported API or entry point? Inverse view for tests: how many production symbols each test reaches, and which tests reach nothing (orphan or mis-resolved tests). With runtime observations: which test-linked symbols were never observed in a run. Why care: "tests exist" and "tests exercise the risky code" are different questions; this makes the second one visible.

**Who.** Developer, test owner, reviewer, tech lead.

**Data needed.** Existing: `TESTS`/`TESTS_FILE` (`pass_tests.c:1-8,260-331`), `test_role` (`cbm.h:314`), `is_test`, `importance`, complexity properties, `observed_calls`, and test-impact receipts (`test_impact_result.h:185-245`). New: the aggregation and a policy for what counts as "exercised".

**CLI.**
```text
codebase-memory-cli assess tests [--path src/] [--observed LABEL] [--min-importance 5]
                                [--json]
```
Human: summary `test functions 1,204`, `production symbols reached 1,930`, `high-importance unreached 87`, then top unreached symbols and top "does nothing" tests. JSON: `{"totals":{"tests":1204,"reached":1930,"unreached_high_importance":87},"unreached":[...],"orphan_tests":[...],"observed":{"label":"...","unobserved_reached":123}}`.

**Cost and scaling.** Join `TESTS` edges with callable properties: O(E). Observed overlay joins ≤200k observed pairs per project (`trace_ingest.c:14`) by qualified name: O(P log E). Fast.

**Accuracy limits and false positives.** `TESTS` edges come from static `CALLS` from test functions plus file-naming conventions; integration tests, table-driven tests, reflection and subprocess tests may reach code without an edge. "Unreached" must be phrased as "not linked" and cross-checked with `TESTS_FILE` and observed calls. Test-file classification itself is heuristic. Report coverage gaps and edge certainty.

**Effort.** M.

**Pros / cons.** Pros: fills a key quality dimension; uses stored edges; runtime overlay makes it distinctive. Cons: linkage is incomplete by nature; can create false alarm on integration-heavy repos; "orphan test" detection needs care.

#### C2. Change-impact review report

**Measures / why it matters.** For a ref range (or working tree): changed files, changed hunks mapped to seeds, impacted symbols with hop distance and via-edge, module rollup, suggested tests, risk score per impacted symbol (importance × hop proximity × complexity × cycle membership), owners from git history, and a review checklist. Why care: it turns a diff into a prioritized review plan and a release-risk statement.

**Who.** Reviewer, release manager, developer, security reviewer.

**Data needed.** Existing: `changes` seeds/impact/module rollup/cursors (`changes.c:382-436,465-512,1049-1082`), the fixpoint walk (`store_impact.h:1-15`), test selection (`test_impact_engine.h:1-15`), importance/complexity, and the bounded git log used by Atlas for ownership (`atlas.h` `who`). New: risk scoring and the report layout.

**CLI.**
```text
codebase-memory-cli assess impact [--since HEAD~5] [--direction inbound|both]
                                 [--depth 2] [--with-tests] [--owners] [--json]
```
Human: `changed 28 files → 50 seeds → 93 impacted (11 modules)`, top impacted by risk, suggested tests, owners. JSON: `{"base":"HEAD~3","merge_base":"...","changed":28,"seeds":50,"impacted":93,"modules":11,"tests":{"selected":[...],"run_all_reason":null},"top_risk":[{"qn":...,"hop":1,"via":"CALLS","risk":0.87}]}`.

**Cost and scaling.** Diff is O(changed lines); seed mapping is indexed lookups; the impact walk is O(reached nodes + probed edges), bounded by depth or fixpoint; test selection is the expensive part because it pins a HEAD snapshot and builds a graph (artifact reuse exists for this). The report itself is cheap; the recommendation is `--with-tests` only when asked.

**Accuracy limits and false positives.** Static reachability misses indirect consumers (reflection, dynamic dispatch, external callers); hunk-to-seed mapping falls back to whole-file seeding when definitions do not overlap a hunk (`changes.c:400-420`); risk scores are heuristics. Ownership from bounded git history is evidence, not authority (`atlas.h`: "Evidence framing only"). Always show base/merge-base and whether the working tree was included.

**Effort.** S/M.

**Pros / cons.** Pros: `changes` already does the hard part; immediately useful in review and CI; natural JSON output. Cons: risk weights need calibration; test selection cost; ownership needs git history.

#### C3. Runtime-versus-static reconciliation

**Measures / why it matters.** Join ingested runtime observations (`observed_calls`, `observed_paths`) against the static graph: (a) observed pairs that exist as static `CALLS` (confirmed); (b) observed pairs with no static edge (resolution gap or dynamic call); (c) static `CALLS` never observed (cold/unreachable in that run); (d) observed journeys versus derived flows; (e) per-label/per-service coverage of the observations. Why care: it measures the *accuracy of the graph itself* and separates "not called" from "not resolved".

**Who.** Developer, tech lead, QA, agent (as trust calibration).

**Data needed.** Existing: `observed_calls`/`observed_paths` (`store.c:483-504`), `CALLS`/`CALL_REFERENCE`/`USAGE` edges, Route nodes, and the Atlas observed overlay (`atlas.h` `cbm_atlas_attach_observed`). `ingest-traces` is the input. New: the reconciliation queries and report.

**CLI.**
```text
codebase-memory-cli assess runtime --label "pytest 2026-..." [--path src/]
                                  [--direction missing|unobserved|both] [--json]
```
Human: `observed pairs 12,340: matched 9,870 (80%), missing-static 2,470 (20%)`, top missing callees, `static edges never observed 41,002` with an explicit "not proof of dead code" note. JSON: `{"label":"...","observed":12340,"matched":9870,"missing_static":2470,"static_unobserved":41002,"samples":{...}}`.

**Cost and scaling.** One indexed join over qualified names per observed pair: O(P log E) with P capped at 200k per project; plus one grouped scan of static edges for the unobserved side O(E). Fine on large repos.

**Accuracy limits and false positives.** One run is a sample, not the program's behavior: never label unobserved code dead on one trace. Labels must match exactly; multi-service runs need consistent qualified names. External libraries and dynamically dispatched calls legitimately appear as "missing static". Report per label, per direction, and with counts/relation (`eq`/`gte`) so truncation is visible.

**Effort.** M.

**Pros / cons.** Pros: unique feedback loop that improves graph quality; directly measures resolution precision/recall; useful for agents choosing when to trust the graph. Cons: needs trace data that many users will not have; sampling caveats; label hygiene.

### Theme D — Security, configuration and documentation

#### D1. Security and configuration exposure inventory

**Measures / why it matters.** What the repo deploys and how it is configured: container images and build stages, Kubernetes resources and the workloads they select, environment variables set versus read (per container/program), external-facing routes, outbound HTTP hosts, config keys linked to code, CI jobs and the programs they spawn, and secret-adjacent keys (names only; values are already filtered). Why care: it is a reviewable inventory of attack surface and configuration drift, not a scanner.

**Who.** Security reviewer, platform engineer, developer.

**Data needed.** Existing: `Resource`, `Image`, `EnvVar`, `Process`, `Route`, `Channel` nodes; `DEPENDS_ON`, `CONFIGURES`, `REFERENCES_FILE`, `SPAWNS`, `HTTP_CALLS`, `EMITS` edges from `pass_k8s`, `pass_docker`, `pass_terraform`, `pass_ansible`, `pass_envjoin`, `pass_spawns`, `pass_ci`; and the secret-value filter in `pass_infrascan.c:107-175`. New: report grouping and "set but never read" / "read but never set" joins (the env-join pass already provides the primitives at `pass_envjoin.c:1-10`).

**CLI.**
```text
codebase-memory-cli assess security [--aspects env,images,routes,deps,secrets]
                                  [--path .] [--json]
```
Human: sections `images (3)`, `workload env: 98 vars, 12 set-only, 4 read-only`, `external routes (N)`, `outbound hosts`, `secret-adjacent keys (names only)`. JSON: `{"env":{"set":...,"read":...,"set_only":[...],"read_only":[...]},"images":[...],"routes":{"external":[...]},"secret_adjacent_keys":[...]}`.

**Cost and scaling.** The infra slice is small relative to the code graph; O(N_infra + E_infra), milliseconds to seconds. No scaling concern.

**Accuracy limits and false positives.** This is not a vulnerability scanner and must not claim safety or exploitability. Secret detection is pattern-based and values are deliberately not stored, so the report lists *keys*, never values. Env joins depend on Dockerfile/K8s modeling and may miss runtime injection. Route `external` and HTTP host fields are heuristic. Absence of a finding is not absence of risk. Attach coverage gaps and confidence/source properties.

**Effort.** M.

**Pros / cons.** Pros: distinctive, data already there, strong reviewer value; safe by construction (no secret values). Cons: easy to over-claim; many languages/frameworks only partially modeled; needs careful wording.

#### D2. Documentation coverage and link integrity

**Measures / why it matters.** Exported callables with a docstring, by module and label; documentation files that reference code (and code files referenced by docs); unresolved doc references grouped by reason (ambiguous, below bar, graph gap, missing); references to files that no longer exist; ADR presence and freshness. Why care: docs rot silently, and "which public API has no docstring?" is directly actionable.

**Who.** Developer, maintainer, reviewer.

**Data needed.** Existing: `docstring` node property, `MENTIONS` and `REFERENCES_FILE` edges, `doc_link_unresolved`, `project_summaries` ADR (`store.c:410-416`), and `doc_links` status output (`doc_links_report.c:1-20`). New: aggregation.

**CLI.**
```text
codebase-memory-cli assess docs [--path src/] [--unresolved] [--json]
```
Human: `exported documented 41% (1,203/2,934)`, per-module table, `doc → code refs 139`, `unresolved: 36 missing, 14 ambiguous, 32 below bar, 1 graph gap`. JSON: `{"exported":2934,"documented":1203,"ratio":0.41,"by_module":[...],"references":{"mentions":139,"file_refs":92},"unresolved":{"missing":36,"ambiguous":14,"below_bar_tier":32,"graph_gap":1}}`.

**Cost and scaling.** O(N + doc edges), trivial.

**Accuracy limits and false positives.** A docstring is not documentation quality; some languages/comment styles are not extracted; unresolved reasons include tier thresholds rather than true absence; generated docs and READMEs may reference code outside the index. Report reasons separately and never collapse them into one "broken links" number.

**Effort.** S.

**Pros / cons.** Pros: cheap, clear, complements the existing doc-link layer. Cons: shallow quality signal; language coverage varies.

### Theme E — Portfolio and indexer quality

#### E1. Indexer benchmark and index-quality report

**Measures / why it matters.** Per repository and run: wall time by phase (discovery, index, staging, publish), worker peak and aggregate RSS, file count, node/edge totals, per-label and per-edge-type histograms with zeros kept, languages detected, parse-partial/unusable/skipped/not-indexed counts, unresolved call candidates, coverage version and completeness flags, cross-repo status and doc-link status. With a baseline file: deltas and regression flags. Why care: it benchmarks the tool itself and exposes extraction gaps that no external benchmark would attribute correctly.

**Who.** Maintainer, CI, performance engineer.

**Data needed.** Existing: the index metrics JSON with `discovery_ms`, `index_ms`, `staging_ms`, `publish_ms`, `worker_peak_rss_bytes`, `worker_aggregate_rss_bytes`, files, definitions, edges, database bytes (`index.c:95-135`; `pipeline.h:36-41`), `status --json`, `coverage`, `schema`, and the per-run coverage log (`index.c:775-800`). Timing and RSS are written only when an index run is given `metrics_out` (`index_write_metrics`, `src/operations/index.c:86-91`); a normal index does not persist them, and the daemon last-job record holds only state, timestamps and error (`src/daemon/application.c:180-189`). A project-only `assess index` therefore cannot recover phase timing or RSS from an existing index. It must either accept a saved metrics artifact (`--metrics FILE`, the `metrics_out` output) or the index path must first persist those values; when neither exists, report the timing and RSS fields as `unavailable`, and compute only the fields that come from the index itself (counts, histograms, coverage). `docs/PERFORMANCE_BASELINE.md` already specifies the reproducibility contract (binary hash, commit, machine, cache state).

**CLI.**
```text
codebase-memory-cli assess index [--project P] [--json] [--metrics FILE] [--baseline FILE] [--compare]
```
Human: a compact table `phase ms`, `memory MB`, `counts`, `languages`, `coverage`, `zero edge types` (for example `SIMILAR_TO 0 (fast mode)`), `delta vs baseline`. JSON: the metrics object plus `{"schema":{"labels":22,"edge_types":25},"zero_edge_types":[...],"coverage":{...},"baseline_delta":{...}}`.

**Cost and scaling.** Reading an existing index is O(1) metadata plus a few grouped queries; no reindex. The benchmark itself is the indexing run.

**Accuracy limits and false positives.** Timings are machine- and cache-dependent and must carry the environment fingerprint or they are meaningless (`PERFORMANCE_BASELINE.md`). Zero-count edge types are informative only when the index mode is considered (`fast` legitimately has zero `SIMILAR_TO`). Index quality is not repository quality. Report exact mode, generation and coverage completeness flags.

**Effort.** S.

**Pros / cons.** Pros: nearly free; uses existing metrics and schema; helps maintainers and evaluators; zero rows become findings. Cons: not user-facing; needs baseline discipline to avoid noise.

#### E2. Cross-repository portfolio view

**Measures / why it matters.** A roll-up across all indexed projects: per-project health cards, language mix, cross-repo service links (`CROSS_*`), shared library/package usage, duplicated near-clone families across repos, and a portfolio risk ranking. Why care: organizations increasingly have many repos and need "which service is riskiest / most coupled / least tested?" rather than one repo at a time.

**Who.** Engineering leadership, platform team, architect.

**Data needed.** Partly exists: `projects` (`store.c:365-369`), per-project DBs, and cross-repo edges from `pass_cross_repo.c:1-11,262-290`. New: a cross-project reader that opens each DB read-only, computes the A1 scorecard per project, and aggregates; cross-repo edges must have been produced by a cross-repo pass (status currently reports `never_run` here).

**CLI.**
```text
codebase-memory-cli assess portfolio [--projects all|glob] [--root DIR]
                                   [--aspects health,cross-repo,duplicates]
                                   [--json]
```
Human: one row per project (`project health tests docs cycles coverage`) plus a cross-repo section listing caller → callee service edges. JSON: `{"projects":[{"name":...,"score":...,"subscores":{...}}],"cross_repo":{"edges":N,"services":[...]}}`.

**Cost and scaling.** O(sum of projects) if every project is assessed; open one DB at a time to bound memory; the cross-repo edge read is a single indexed query per project. Optionally cache per-project cards by `(project, generation)`.

**Accuracy limits and false positives.** Projects can be at different commits, index modes and generations, so the cards must show generation/checkout and refuse to compare stale ones. Cross-repo links cover only route/channel-matching protocols. Duplicated names across repos produce false matches. Project naming is path-derived and unstable.

**Effort.** L.

**Pros / cons.** Pros: large organizational value; builds directly on the per-project work; cross-repo pass already exists. Cons: needs many projects indexed; stale-generation handling; the most infrastructure of any proposal; better after A1/B3 exist.

## 4. Step 3 — Proof on this repository

All commands below are read-only. Qualified names had the project prefix elided to `<project>.`; file paths are repository-relative.

### 4.1 The index is substantial and well-typed

```text
$ codebase-memory-cli architecture --project <p> --aspects overview
project: <name>
total_nodes: 72123
total_edges: 361813
node_labels: 22
edge_types: 25
languages: 10  (C 995, TypeScript 310, Bash 89, YAML 32, Python 31, CSS 29, Go 6, JavaScript 5, HTML 2, C++ 1)
```

The live schema already carries the per-symbol metrics: `Function` properties include `complexity`, `cognitive`, `lines`, `loop_depth`, `max_access_depth`, `alloc_in_loop`, `linear_scan_in_loop`, `importance`, `param_types`, `return_type`, `signature`, `docstring`, `is_test`, `test_role`, `recursive`, `transitive_loop_depth`.

### 4.2 Hotspots: fan-in, fan-out, size and complexity are queryable today

Top fan-in over `CALLS` (utility functions and pseudo-nodes dominate, exactly the false-positive caveat A2 predicts):

```text
$ codebase-memory-cli query --project <p> --query \
  "MATCH (n)-[r:CALLS]->(m) RETURN m.qualified_name, count(r) ORDER BY count(r) DESC LIMIT 10"
<project>.src.foundation.mem_override_libc.strcmp       4292
<project>.internal.cbm.cbm.cbm_free_result               3753
<project>.src.foundation.mem_override_libc.strlen        2992
<project>.src.foundation.mem_override_libc.memset        1438
<project>.src.foundation.mem_override_libc.memcpy        1165
<project>.src.store.store.cbm_store_close                1162
<project>.src.foundation.compat.cbm_mkdtemp               919
<project>.src.foundation.mem_core.cbm_free                 797
<project>.tests.test_helpers.th_rmtree                     707
<project>.tests.test_c_lsp.find_resolved                   680
```

Top fan-out (note `test_pipeline.c.__file__`, a synthetic node that any report must filter):

```text
$ codebase-memory-cli query --project <p> --query \
  "MATCH (n)-[r:CALLS]->(m) RETURN n.qualified_name, count(r) ORDER BY count(r) DESC LIMIT 10"
<project>.tests.test_pipeline.c.__file__                  499
<project>.tests.test_cli.c.__file__                       299
<project>.tests.test_extraction.c.__file__                167
<project>.graph-ui.src.App.ProjectWindowView              148
<project>.tests.test_daemon_application.c.__file__        139
...
```

Largest files by symbol count:

```text
$ codebase-memory-cli query --project <p> --query \
  "MATCH (n) WHERE n.file_path <> '' RETURN n.file_path, count(n) ORDER BY count(n) DESC LIMIT 10"
tests/test_pipeline.c        1315
tests/test_extraction.c       805
tests/test_c_lsp.c            796
internal/cbm/cbm.h            772
internal/cbm/extract_defs.c   725
...
```

Highest complexity and cognitive load:

```text
$ codebase-memory-cli query --project <p> --query \
  "MATCH (n) WHERE n.complexity >= 30 RETURN n.qualified_name, n.complexity, n.cognitive ORDER BY n.complexity DESC LIMIT 5"
<project>.internal.cbm.lsp.c_lsp.c_eval_expr_type_inner   248   986
<project>.graph-ui.src.App.ProjectWindowView               206   276
<project>.internal.cbm.lsp.c_lsp.c_resolve_calls_in_node_inner 184 823
<project>.internal.cbm.lsp.rust_lsp.rust_eval_expr_type    172   690
<project>.src.operations.changes.cbm_changes_operation_execute 149 330
```

Highest `importance` (the stored weighted-degree score):

```text
$ codebase-memory-cli query --project <p> --query \
  "MATCH (n:Function) WHERE n.importance >= 10 RETURN n.qualified_name, n.importance ORDER BY n.importance DESC LIMIT 5"
<project>.src.foundation.arena.cbm_arena_strndup        98.99
<project>.src.store.store.store_set_error_sqlite        91.65
<project>.src.store.store.bind_text                     90.55
<project>.src.foundation.hash_table.cbm_ht_foreach      85.44
<project>.src.foundation.arena.cbm_arena_calloc         82.46
```

### 4.3 Cycles, coupling boundaries, layers and clusters

```text
$ codebase-memory-cli architecture --project <p> --aspects cycles
call_edges_scanned: 108612
cycles_total: 68
cycles: 68  (rows: size members; circular CALLS dependencies)
  2 ...src.foundation.compat_fs.cbm_mkdir_p;...cbm_mkdir_p_ex
  4 ...src.daemon.ipc.cbm_daemon_ipc_lifetime_reservation_try_acquire;...
  5 ...src.discover.gitignore_core.glob_match_doublestar_slash;...glob_match
  ...
```

From the overview aspect:

```text
boundaries: 10  (cols: from to calls)
  tests    src      24198
  tests    internal  5640
  internal src       3633
  src      internal   362
layers: 13
  src      core  "high fan-in (27831 in, 362 out)"
  internal core  "high fan-in (6002 in, 3633 out)"
  tests    entry "only outbound calls"
clusters: 12  (cols: id label members cohesion top_nodes packages edge_types)
  11 <project> 942 0.7414 strcmp;extract;has_def;count_defs_with_label;has_call ...
  51 <project> 805 0.826 cbm_store_close;cbm_store_open_path;write_temp_file;...
  138 <project> 759 0.9918 find_resolved;extract_cpp;extract_c;count_resolved;...
```

This is simultaneously a working capability and a caution: the layers are inferred from fan-in/out and route presence, and the cycle list needs ranking. A rules file (B1) and coupling metrics (B2) would turn this into an assessable architecture report.

### 4.4 Change impact between commits works today

```text
$ codebase-memory-cli changes --project <p> --since HEAD~3 --direction inbound \
    --depth 2 --changed-limit 5 --limit 5 --module-limit 5
base: HEAD~3
merge_base: a2005495...
changed_total: 28
seed_symbols: 50
impacted_total: 93
impacted_total_relation: eq
impacted: 5  (cols: qn label file hop)
  <project>.graph-ui.src.app.AtlasTree.AtlasTree  Function  graph-ui/src/app/AtlasTree.tsx  1
  ...
module_total: 11
impacted_modules: 5
  tests/test_cli.c 2
  graph-ui/src 42
  internal/cbm 19
  src/cli 5
  src/discover 2
```

This already answers "what does this diff put at risk?" at the symbol and module level, with deterministic ordering and cursor pagination.

### 4.5 Tests, coverage and index quality

```text
$ codebase-memory-cli query --project <p> --query "MATCH (t)-[r:TESTS]->(p) RETURN count(r)"
"2788"

$ codebase-memory-cli status --json
# reformatted for width
{"nodes":72123,"edges":361813,"status":"ready","index_mode":"fast",
 "parse_partial":{"count":120},"parse_unusable":{"count":0},
 "skipped":{"count":960},"not_indexed":{"files_count":394,"dirs_count":20},
 "cross_repo":{"status":"never_run"},
 "doc_links":{"mentions":139,"unresolved":{"ambiguous":14,"below_bar_tier":32,
              "graph_gap":1,"missing":36},"status":"ok"}}

$ codebase-memory-cli coverage --project <p> --scopes . --scope-limit 1
"metadata":{"index_mode":"fast","recording_status":"complete",
            "hash_records_complete":true,"coverage_version":25}
"scopes":[{"requested_scope":".","total":1494,"status":"known_gaps", ...}]
"caveat":"Best-effort signal only. No recorded issue does not prove graph or source completeness."
```

So this repo's index has 120 files with partial parses, 960 files skipped by design or reason, 394 not indexed, and 1,494 scope entries with recorded gaps. Any assessment report must repeat those caveats, and an indexer benchmark (E1) would track them over time.

### 4.6 What fast mode suppresses, and why a duplication report can still run

The index is `fast`, so `SIMILAR_TO`/`SEMANTICALLY_RELATED` edges and `FILE_CHANGES_WITH` are absent by design (`pipeline.h:48-54`; `pipeline.c:4318-4330`). But the raw fingerprints are still stored:

```text
$ codebase-memory-cli query --project <p> --query \
  "MATCH (n:Function) WHERE n.name = 'main' RETURN n.qualified_name, n.fp, n.sp LIMIT 3"
<project>.install.main      0046090b004cae... 35,1,3,0,0,0,15,51,39,...
<project>.tests.windows.test_daemon_stability.main  02732deb01124ab2... 5,1,0,0,4,5,19,78,...
<project>.tests.foundation_main.main  -  -
```

That is the evidence behind A4: a CLI can rebuild the LSH index from `fp` and report near-clone families without reindexing; only semantic clusters need full mode.

### 4.7 What did not work

`compare` between another indexed worktree (a different store generation) and this index failed:

```text
$ codebase-memory-cli compare --base-project <older-worktree> --target-project <p> --limit 3
{"error":"graph comparison query failed","code":"query_failed"}
```

That is an honest limitation for B3: snapshots must be schema/generation compatible, and the report must say "cannot compare" rather than invent a diff.

## 5. Step 4 — Ranking, first slice and roadmap

### 5.1 Ranking by value / effort / readiness

Value and readiness are 1–5 (5 = highest); effort is S/M/L. "Readiness" means how much of the needed data already exists and how well the computation is already proven in the codebase.

| Rank | Capability | Value | Effort | Readiness | Main risk |
|---:|---|---:|---|---:|---|
| 1 | **A1 Health scorecard + history** | 5 | M | 5 | Composite-score over-trust |
| 2 | **A2 Hotspots** | 4 | S/M | 5 | Noisy rankings without filtering |
| 3 | **C2 Impact review report** | 5 | S/M | 5 | Risk weights; test cost |
| 4 | **B1 Cycles/layers/violations** | 4 | S/M | 4 | Approximate call graph |
| 5 | **C1 Test-effectiveness map** | 4 | M | 4 | Incomplete test linkage |
| 6 | **B2 Coupling metrics** | 4 | M | 4 | Package-boundary modeling |
| 7 | **D2 Documentation coverage** | 3 | S | 5 | Shallow quality signal |
| 8 | **E1 Indexer benchmark** | 3 | S | 5 | Environment-dependent timings |
| 9 | **A4 Duplication families** | 3 | M | 4 | Boilerplate/generated noise |
| 10 | **A3 Reachability-aware dead code** | 3 | M | 3 | Dynamic-call false positives |
| 11 | **D1 Security/config inventory** | 3 | M | 4 | Over-claiming |
| 12 | **B3 Drift / API breaking diff** | 5 | M/L | 3 | Two-snapshot compatibility + renames |
| 13 | **C3 Runtime reconciliation** | 4 | M | 2 | Needs ingested traces |
| 14 | **E2 Portfolio view** | 4 | L | 2 | Many projects, generations |

B3 has the highest value after A1 but lower readiness; it is the natural phase-3 flagship. C3 and E2 are gated on data (traces, many projects), not on design.

### 5.2 Recommended first slice (MVP)

Ship one command with two aspects and one shared metrics module:

```text
codebase-memory-cli assess health     [--project P] [--path PREFIX] [--json] [--top N] [--history-file F]
codebase-memory-cli assess hotspots   [--by complexity|cognitive|fan-in|fan-out|loops|risk]
                                     [--project P] [--path PREFIX] [--limit N] [--json]
```

Deliverables:

1. **A shared read-only metrics module** in `src/operations/` (or a new `src/analysis/`) that owns the SQL currently living in `atlas_metrics.c`: callable scan, histograms, certainty mix, dead candidates, test linkage, doc coverage, missed files, bounded churn and churn × complexity. The Atlas UI then calls the same code, so the CLI and dashboard cannot drift.
2. **`assess health`** with the JSON schema in A1: sub-scores plus weights, explicit `unavailable` states, and a mandatory `caveats` array containing index mode, coverage-gap counts, dead-code semantics and churn availability.
3. **`assess hotspots`** with the four ranked lists and the filtering rules learned from §4.2 (exclude synthetic `__file__`-style nodes, separate test edges, show certainty mix).
4. **History is opt-in** via `--history-file` in the MVP; no writes by default, consistent with the read-only ethos.
5. **Integration tests** (the project preference): index a small fixture repo, run both commands with `--json`, assert the schema and a few known counts; assert `duplication: unavailable` on a fast index; assert entry/test/exported symbols are excluded from dead candidates; assert deterministic ordering.
6. **No new tables, no version bump, no raw allocations** (use `cbm_alloc`/`cbm_free`), and no MCP surface.

Why this slice: it is the only one that gives every later aspect a home (shared metrics + JSON conventions + caveat discipline), reuses code that already exists, and produces immediate user value on any indexed repo.

### 5.3 Phased roadmap

- **Phase 1 (MVP):** A1 health + A2 hotspots; shared metrics module; JSON schema v1; opt-in history.
- **Phase 2 (architecture and tests):** B1 cycles/layers/violations (with an optional rules file), B2 coupling metrics, C1 test-effectiveness map. These are all O(N+E) reads with existing data and establish the `assess architecture` / `assess tests` aspects.
- **Phase 3 (change safety):** B3 drift/API diff (extend `compare` with property-level diffs and pairing suggestions), polish C2 impact report, and C3 runtime reconciliation where traces exist.
- **Phase 4 (breadth):** D1 security inventory, D2 docs, E1 indexer benchmark, A3 dead code, A4 duplication, and E2 portfolio after A1/B3 are stable.

Dependencies: E2 uses A1; B3 uses the compare/architecture work; C3 uses `ingest-traces`; A4 can start any time because `fp` is stored.

### 5.4 Open questions for the maintainer

1. Is `assess` the right umbrella, or should these be flat top-level commands (`health`, `hotspots`, …) like every existing command?
2. Is a composite score acceptable at all, or should the CLI emit only sub-scores with no single number?
3. Where may history live: the cache sidecar, the ADR sidecar, `.codebase-memory/`, or only a user-supplied `--history-file`?
4. Should assessment commands require a `full` index for duplication/churn, or transparently report `unavailable` (as proposed)?
5. Which repositories and commits are the calibration set for score weights and hotspot thresholds?
6. Can architecture layering rules live in `.codebase-memory.json` next to `test_impact`, or should they be a separate file?
7. For B3, is retaining two project databases acceptable, or should the compressed artifact be the snapshot format?
8. What stability promise should `--json` carry (`schema_version` and a documented compatibility rule)?
9. Should `assess` be allowed to write anything besides opt-in history, given the read-only ethos?
10. How should evidence tiers be exposed: a per-metric `evidence` field, a global `caveats` block, or both?
11. Is the test-impact artifact bundle the intended input for C1/C3, and who produces it in CI?
12. Does the 0.11.0 version constraint mean everything ships behind existing commands/flags without a version bump, and what is the target repo size for the performance envelope?

---

## Appendix A — Evidence index

| Topic | Primary evidence |
|---|---|
| Store schema | `src/store/store.c:363-527`, `574-600`, `714-722` |
| Digests | `src/store/store.h:489-497`, `src/store/store_content_digest.c` |
| Complexity metrics | `internal/cbm/helpers.c:1029-1104`, `internal/cbm/extract_defs.c:6670-6673`, `internal/cbm/cbm.c:4855-4875` |
| MinHash / AST profile | `src/simhash/minhash.h:2-13,32-48`, `src/semantic/ast_profile.h:2-13,17-25` |
| Importance | `src/pipeline/pass_importance.c:10-27,313` |
| Interprocedural complexity | `src/pipeline/pass_complexity.c:1-13` |
| Similarity / semantic edges | `src/pipeline/pass_similarity.c:1-8,280-282`, `src/pipeline/pass_semantic_edges.c:1-9`, `src/semantic/semantic.h:4-21` |
| Tests | `src/pipeline/pass_tests.c:1-8,260-331` |
| Git history coupling | `src/pipeline/pass_githistory.c:1-11,499-502`, `src/pipeline/pipeline.c:4318-4330` |
| Doc links | `src/pipeline/pass_doclinks.c:1-23`, `src/pipeline/doc_links.h:2-22` |
| Config links | `src/pipeline/pass_configlink.c:1-9` |
| Infra/security surface | `src/pipeline/pass_infrascan.c:107-175`, `pass_k8s.c`, `pass_docker.c`, `pass_terraform.c`, `pass_envjoin.c:1-10`, `pass_spawns.c:1-7` |
| Cross-repo | `src/pipeline/pass_cross_repo.c:1-11,262-290` |
| Architecture projection | `src/operations/architecture.c:59-257`, `src/store/architecture_projection.c:471-760,1069-1175,1487-1500` |
| Changes / impact | `src/operations/changes.c:382-436,465-512,1049-1082,1277-1340`, `src/store/store_impact.h:1-15` |
| Compare | `src/operations/compare.c:29-31,347-374` |
| Test impact | `src/operations/test_impact_engine.h:1-15`, `src/operations/test_impact_result.h:185-245` |
| Runtime observation | `src/operations/trace_ingest.c:45`, `src/store/store.c:477-504`, `docs/RUNTIME_TRACE_MODEL.md` |
| Git / watcher | `src/git/git_context.h`, `src/watcher/watcher.c:1-26` |
| Atlas metrics / handout | `src/ui/atlas_metrics.c:1-11,309-360,377-625`, `src/ui/atlas_handout.c:1-6,98-105,167-265`, `src/ui/atlas.h` |
| Index metrics | `src/operations/index.c:95-135,775-800`, `src/pipeline/pipeline.h:36-41` |
| Existing evaluation docs | `docs/BENCHMARK.md`, `docs/EVALUATION_PLAN.md`, `docs/MEASURING_SAVINGS.md`, `docs/PERFORMANCE_BASELINE.md`, `docs/INDEX_RESOURCE_LIMITS.md` |

## Appendix B — What this index actually contains (proof snapshot)

- 72,123 nodes, 361,813 edges, 1,667 File nodes, 22 labels, 25 edge types, 10 languages.
- 120 parse-partial files, 0 parse-unusable, 960 skipped, 394 not-indexed files, 20 excluded directories.
- 68 `CALLS` cycles, 108,612 call edges scanned.
- 2,788 `TESTS` edges, 139 `MENTIONS`, 92 `REFERENCES_FILE`, 789 `CONFIGURES`, 178 `HTTP_CALLS`, 183 `SPAWNS`.
- 0 `SIMILAR_TO`, 0 `SEMANTICALLY_RELATED`, 0 `FILE_CHANGES_WITH` because the index is `fast`.
- `cross_repo: never_run`; `doc_links: status ok` with 83 unresolved references across four reasons.

