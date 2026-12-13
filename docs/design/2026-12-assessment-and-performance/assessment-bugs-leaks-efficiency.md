# Deep follow-up: locating inefficiency, bugs and leaks, and benchmarking or ingesting evidence

> **Review correction (2026-12-13).** The unsafe-libc counts in this report
> (412 `strcpy(`, 656 `sprintf(`, 60 `gets(`, 6 `scanf(`) are substring
> matches: they include names such as `snprintf(`, `fgets(` and prefixed
> helpers. Counted as direct calls in first-party sources (`src/`, `internal/cbm/`
> excluding vendored grammars and generated tables) at the indexed commit
> `f2b5428a`, the numbers are `strcpy(` 6, `sprintf(` 0, `gets(` 0, `scanf(` 0;
> the whole-word `sprintf` hits are comments and builtin-name tables. Zero
> `CALLS` edges to these functions is expected, because libc callees have no
> nodes, and the report body no longer presents the substring counts as calls.
> The rest of the report was spot-checked and stands.

Follow-up to the repo-insights report. Four questions, measured against the indexed graph of this project (main checkout, full-mode index, project `<project>`) and hand-checked against the exact indexed source commit. Absolute paths are replaced with `<repo>`; qualified names are abbreviated after the project prefix.

**Index snapshot used for measurement:** the existing main-checkout index was built at commit `f2b5428a` (`Branch.head_sha`), while the working checkout is at `09cfdc2d`. That mismatch is itself a finding: every `file:line` mapping below was checked against `git show f2b5428a:<file>`, never against the working tree. A report that maps findings to symbols must bind the source SHA and say when it is stale. The index holds 25 node labels and 33 edge types, 117,801 `CALLS` edges, 17,935 `SIMILAR_TO` edges and 1,079 `FILE_CHANGES_WITH` edges.

---

## 0. Answers in brief

**Q1 — inefficient code.** The per-call loop nesting is extracted (`CBMCall.loop_depth`, `internal/cbm/cbm.h:463`, set at `internal/cbm/extract_calls.c:5179`) but it is **not stored** on `CALLS` edges. Stored `CALLS` properties are `callee, confidence, strategy, candidates, line, args` (plus generated `url_path`/`via`). The exact change is small: append `loop_depth` and `branch_depth` in the two shared edge-property builders. Meanwhile, caller-level `loop_depth` is too coarse: of 15 string-library call sites checked, all 15 were genuinely inside loops but only 2 were clearly avoidable work; of 15 store/DB call sites, 1 was an actionable production repeat-query pattern and 14 were tests; of 15 file-I/O sites, 0 were actionable. `transitive_loop_depth` is a worst-case path metric: the top 20 values are compressed into 37–39 while own loop depth is 0–3, and `main` (37) simply inherits the depth of `handle_subcommand` (37) through a call that is not in a loop. A calibrated metric is feasible after the one-property change, and a cheap partial fix (`transitive_loop_depth − loop_depth`, plus reporting own loop depth) works today.

**Q2 — potential bugs.** The graph supports *risk ranking* well today: complexity × churn × fan-in × missing direct test link produces a defensible top list (`cbm_resolve_func_name` 1,022, `BrowserChatDock` 877, `c_process_statement` 778, `rust_eval_expr_type` 768). It also detects recursion risk (`recursive` + high complexity: 15 functions, mostly LSP) and flags `unguarded_recursion` (15 rows, but at least one is guarded by a depth cap, so it is a candidate list, not a verdict). It **cannot** detect unchecked error returns, null dereference, use-after-free, double free, buffer overflow, off-by-one, races or integer overflow: the graph has no value-flow, aliasing or per-expression types. Libc callees have no nodes, so the graph has **0** `CALLS` edges to `strcpy`/`sprintf`/`gets`/`scanf`, and an unsafe-libc query cannot be answered from edges. The earlier 412/656/60/6 counts were substring matches (`snprintf(`, `fgets(` and similar), not calls, and are withdrawn. Counted as direct first-party calls at the indexed commit, the exposure is small: 6 `strcpy(` calls (copies of a literal or a length-checked source into a sized buffer), and no `sprintf(`, `gets(` or `scanf(` calls; the whole-word `sprintf` hits are comments and builtin-name tables. This is a limit of the graph, not evidence of a large unsafe-call population; use `source-search` for these names.

**Q3 — memory leaks.** An alloc/free pairing heuristic over the graph flags almost everything and has near-zero precision as a leak detector: of 15 candidates hand-checked, 0 were confirmed leaks (14 were ownership-transfer or correctly freed, 1 initially suspicious error path is cleaned by its caller). The reason is structural: ownership transfer is invisible to the graph. `scripts/lint-memory-core.py` is a different tool entirely — an allocator ratchet (raw `malloc`/`free`/`strdup` counts per file against a baseline), not a leak checker. For actual leaks, ASan/LSan/valgrind or the clang static analyzer remain the right instruments; the graph is useful only for triage, ownership maps and ranking.

**Q4 — benchmark/profile the indexed code.** Executing indexed repositories inside the product is **not recommended**: it is arbitrary code execution, build scripts alone are enough to compromise the host, and the static indexer has no sandbox. Ingesting externally produced evidence is the high-value path. Generalizing `ingest-traces` into an evidence-ingestion subsystem (SARIF, sanitizers, valgrind, pprof/perf/py-spy/OTLP, benchmark JSON) with a normalized record model, symbol mapping bound to the indexed source SHA, and blast-radius/test/churn joins is a natural, medium-to-large effort. The design is in §5.

**Combined roadmap.** §6 ranks all capabilities from both rounds and marks each as *works today*, *needs a small pipeline change*, or *needs ingestion*.

## 1. Method and evidence standard

- **Index:** the existing full-mode index of the main checkout (`--project lump-apps-codebase-memory-cli`), read only. It was built at `f2b5428a`, not the current checkout `09cfdc2d`; all source checks use `git show f2b5428a:<file>`.
- **Query batching:** about a dozen CLI queries, each combining several aggregates or patterns; hand checks were done in batched source dumps rather than one file at a time.
- **Sample sizes:** Q1 string loops 15/15 checked, store/DB calls 15/15, file I/O 15/15, allocation-in-loop 5 of 15 (the small functions; the large script functions were not line-audited). Q2 recursion 3 spot-checked plus the full stored list. Q3 15 of 25 allocator callers hand-checked.
- **Precision definitions** are stated per prototype. "Shape true positive" means the syntactic pattern is really there (the call is in a loop, the function really allocates). "Actionable true positive" means the finding identifies work that could plausibly be removed or hoisted without changing behavior. These are different numbers, and the gap between them is the main result.
- **Evidence classes:** stored fact (a property or edge), derived heuristic (a model over stored facts), best-effort signal (incomplete by design). Absence in the last class is never proof of absence.
- No repository files were edited; all commands were read-only.

## 2. Q1 — Can we locate inefficient code and suggest efficiency fixes?

### 2.1 What already exists

- **Local structural metrics** are stamped on every callable: cyclomatic `complexity`, `cognitive`, `loop_count`, `loop_depth`, `max_access_depth` (`internal/cbm/helpers.c:1029-1104`, `internal/cbm/extract_defs.c:6670-6673`), plus in-loop hazards `linear_scan_in_loop` and `alloc_in_loop` counted while walking loop bodies (`internal/cbm/cbm.c:4855-4875`).
- **Interprocedural propagation** writes `transitive_loop_depth` and `recursive` (`src/pipeline/pass_complexity.c:1-13`). Its recurrence is explicit at `pass_complexity.c:248`:

  ```
  tld(id) = loop_depth(id) + max over CALLS-callees of tld(callee)
  ```

  The comment on that line states the assumption: every call is treated as if it were made inside every loop of the caller.
- **Per-call loop nesting is extracted** into `CBMCall.loop_depth` and `branch_depth` (`internal/cbm/cbm.h:463`, set at `internal/cbm/extract_calls.c:5179`).

### 2.2 Does per-call loop depth reach the stored CALLS edge properties?

**No.** The `CALLS` edge properties in the main index are only `callee`, `confidence`, `strategy`, `candidates`, `line`, `args` (plus generated `url_path`/`via`). The edge payload is assembled in `calls_emit_edge` (`src/pipeline/pass_calls.c:775-787`) and in the shared `cbm_pipeline_close_call_props` used by both the sequential and parallel resolvers (`src/pipeline/pass_parallel.c:2030-2052`); neither reads `call->loop_depth`.

**Exact change to store it.** In `cbm_pipeline_close_call_props` (`pass_parallel.c:2030`) and `calls_emit_edge` (`pass_calls.c:775`), when `call != NULL` and the edge is `CALLS`, append `,"loop_depth":%d,"branch_depth":%d` from the existing `CBMCall` fields. One change in the shared closer covers the parallel resolver and the HTTP/async helpers; a second in `calls_emit_edge` covers the sequential CALLS path. Then extend the `tld_graph_t` in `pass_complexity.c` to carry one `int loop_depth` per CALLS edge (`tld_graph_alloc`, `pass_complexity.c:195-207`) and change the recurrence to:

```
tld(id) = max(loop_depth(id), max over CALLS edges e of (e.loop_depth + tld(callee(e))))
```

Call-site depth must survive edge deduplication. The graph buffer keys CALLS edges by source, target and type and keeps one property set per key, preferring higher confidence and then the earlier line (`src/graph_buffer/graph_buffer.c:202-220`, `edge_props_should_replace`). If A calls B before a loop and again inside it, the kept edge may carry the shallower depth, and the recurrence would understate the worst case. Either aggregate the maximum `loop_depth` (and `branch_depth`) across the merged call sites in the edge-property merge, or have the closer record the per-key maximum before the edge is inserted. The recurrence relies on this maximum, not on the kept call site's depth.

This propagates only through calls actually made inside loops, while preserving the callee's own worst case for calls made outside loops. It uses the same `cbm_alloc` arrays and needs no SQL schema change (edge properties are JSON), but it changes edge payloads, so the graph-content digest and any test-impact receipt baselines change and must be regenerated. Documenting the new properties belongs next to the existing edge list (`src/cli/cli.c:1927-1929`).

### 2.3 Calibrated-metric prototype and comparison against `transitive_loop_depth`

Because the edge property is absent, I compared by hand on the indexed source. Top 20 by `transitive_loop_depth`:

| Observation | Value |
|---|---|
| `transitive_loop_depth` range of the top 20 | 37–39 (14 of 20 are exactly 37) |
| Their own `loop_depth` | 0–3 |
| Interpretation | The ranking is saturated by one deep call chain; it does not separate the functions |

Three sampled nodes, checked at the exact call line:

| Node | tld | own loop | deepest callee | call line in a loop? | calibrated value |
|---|---:|---:|---|---|---:|
| `handle_subcommand` | 37 | 1 | `dispatch_named_help` 36 | **no** (`src/main.c:1390`, before the first loop) | 36 (overstated by 1) |
| `main` | 37 | 0 | `handle_subcommand` 37 | no (`src/main.c:3705`) | 37, but entirely inherited; main's own contribution is 0 |
| `TEST_repro_issue787_usage_stable_parallel` | 38 | 2 | `collect_usage_sources_n` 36 | **yes** (`tests/repro/repro_issue787.c:486`, inside `for (run...)`) | 38 (correct) |

So 1 of 3 sampled values is justified by an in-loop call, 1 is overstated, and 1 is calibrated but mis-attributed. Compounding is the deeper problem: each hop adds the caller's maximum loop depth even when the call is outside it, so a chain of loop-bearing callers inflates the value even with no in-loop calls.

**Cheap improvement available today, no pipeline change:** report `loop_depth` (own) and `transitive_loop_depth − loop_depth` (inherited) alongside the total, and rank only symbols with `loop_depth > 0` in a "loop risk" view. `main` (0 own / 37 inherited) and the repro test (2 own / 36 inherited) become distinguishable, which the single number does not.

### 2.4 Pattern prototypes

All queries had the same caller-level limitation: `a.loop_depth > 0` means "the caller contains a loop somewhere", not "this call is in a loop". Every hit was checked at its stored `line` against the indexed source.

**P1. String-library calls in loop-bearing functions.**

```cypher
MATCH (a)-[r:CALLS]->(b)
WHERE a.loop_depth > 0 AND b.name IN ['strlen','strcmp','strncmp','strchr','memcmp','strcpy','strcat','sprintf']
RETURN a.qualified_name, a.file_path, r.line, b.name, a.loop_depth
ORDER BY a.loop_depth DESC, a.qualified_name LIMIT 15
```

Hand check of all 15: **15/15 are genuinely inside a loop** (shape precision 100%). Actionable: **2/15 (13%)** — `strlen(source)` hoisted out of a loop in `rust_lsp.c:6132` and `go_lsp.c:2831`. Marginal: 3 (repeated `strlen(module_qn)` and an invariant setting-name branch). The other 10 are short constant `strcmp`s against AST node types, where the comparison is cheap and necessary; loop hoisting would not help. The unordered first query returned all 15 from one file (`callable_sig.c`), which is why the ordered query above is the one reported.

**P2. Allocation inside loops.** This uses the stored `alloc_in_loop` count, not the call-site flag.

```cypher
MATCH (n) WHERE n.alloc_in_loop > 0
RETURN n.qualified_name, n.file_path, n.start_line, n.end_line,
       n.alloc_in_loop, n.loop_depth, n.linear_scan_in_loop
ORDER BY n.alloc_in_loop DESC LIMIT 15
```

Top hits are JS/Python tooling (`smoke-w12.mjs` 23, `gen-py-stdlib.py` 18, `smoke-w11b.mjs` 16) and two TypeScript graph builders (`semantic-graph.ts` 10, `container-topology.ts` 8). I line-audited 5 of 15: 2 plausible wins (`layout3d.c` `realloc` inside a nested edge scan; `semantic-graph.ts` repeated `filter`/spread allocations inside a loop), 2 low-severity (the two Python linters' per-character `append` chains), 1 false positive (`coverage-map.py` per-entry dict work is inherent). The stored count is a real fact (the extractor only counts allocations while `loop_depth > 0`), but "allocation in a loop" is not the same as "waste".

**P3. Store/DB/HTTP calls in loop-bearing functions (N+1).**

```cypher
MATCH (a)-[r:CALLS]->(b)
WHERE a.loop_depth > 0 AND (b.qualified_name CONTAINS 'sqlite3' OR b.qualified_name CONTAINS 'cbm_store'
      OR b.name IN ['execute','query','prepare','fetch','send','recv','curl_easy_perform','write','read'])
RETURN a.qualified_name, a.file_path, r.line, b.name, a.loop_depth
ORDER BY a.loop_depth DESC, a.qualified_name LIMIT 15
```

Hand check of all 15: 1 actionable production pattern (`test_impact_engine_reach.c:1107`: per-role edge query repeated every round of a chained fixpoint; caching edges or one bulk query would remove it), 1 free call in the same loop, and 13 are test-code loops exercising distinct queries (intentional, not N+1). Actionable precision **1/15 (7%)**. Excluding test files would have removed nearly all hits, which is itself the lesson: the prototype needs `is_test` filtering and per-call loop membership.

**P4. File I/O in loop-bearing functions.**

```cypher
MATCH (a)-[r:CALLS]->(b)
WHERE a.loop_depth > 0 AND b.name IN ['fopen','fread','fwrite','fclose','open','read','write',
      'stat','opendir','readdir','glob','access']
RETURN a.qualified_name, a.file_path, r.line, b.name, a.loop_depth
ORDER BY a.loop_depth DESC, a.qualified_name LIMIT 15
```

Hand check of all 15: **0 actionable (0%)**. Five are per-file reads/writes where one I/O per item is the point (graph-ui source scans, fixture builders); five are not in the relevant loop at all (the caller-level flag fired on a different loop); five are security-motivated component-by-component directory walks or one-shot writes. This prototype mostly detects "I/O exists in a function that also loops".

### 2.5 Q1 recommendation

1. **Keep `alloc_in_loop`/`linear_scan_in_loop`** as stored facts and rank by them; they are the most trustworthy existing signals.
2. **Treat caller-level `loop_depth` patterns as candidates only.** They have high shape precision and low actionable precision, and must say so in every report.
3. **Make the one-property change** (per-call `loop_depth`/`branch_depth`) and recalibrate `pass_complexity`. That converts the prototypes from "caller has a loop" to "this call is in a loop", which is the difference between a 7–13% and a plausible 30–50% actionable rate.
4. **Add a cost model**: callee complexity/tld, loop-invariant operands, allocation size, I/O per iteration. Without it, "in a loop" is not "inefficient".
5. **Never call this a bug finder.** It is a refactoring-candidate ranker with evidence.

## 3. Q2 — Can we locate potential bugs?

### 3.1 Risk ranking (separate from bug patterns)

Risk ranking is a prioritization question, and the graph answers it today. Using the same ingredients as the Atlas dashboard (`src/ui/atlas_metrics.c:1-11,377-625`) plus fan-in:

```
risk = complexity × ln(1 + fan_in) × ln(1 + churn) × (direct TESTS edge ? 0.25 : 1)
```

`complexity` is the stored cyclomatic value; `fan_in` is incoming `CALLS`; `churn` is the bounded one-year `git log` count Atlas already computes; the test factor is a direct `TESTS` in-edge only (indirect exercise is not counted). Values below are measured on the indexed main checkout; weights are illustrative and should be versioned.

| Symbol | complexity | fan-in | churn | direct test link | risk |
|---|---:|---:|---:|---|---:|
| `cbm_resolve_func_name` (`extract_defs.c`) | 117 | 4 | 226 | no | **1,022** |
| `BrowserChatDock` (`graph-ui`) | 140 | 4 | 48 | no | **877** |
| `c_process_statement` (`c_lsp.c`) | 145 | 3 | 47 | no | **778** |
| `rust_eval_expr_type` (`rust_lsp.c`) | 172 | 3 | 24 | no | **768** |
| `GalaxyPanel` (`graph-ui`) | 102 | 6 | 42 | no | **747** |
| `c_eval_expr_type_inner` (`c_lsp.c`) | 248 | 1 | 47 | no | **666** |
| `ProjectWindowView` (`graph-ui`) | 206 | 1 | 39 | no | **527** |
| `py_eval_expr_type_uncached` (`py_lsp.c`) | 148 | 1 | 72 | no | **440** |
| `cbm_changes_operation_execute` | 149 | 1 | 9 | no | **238** |
| `cbm_source_search_operation_execute` | 85 | 1 | 11 | no | **146** |

`cbm_java_stdlib_register` has the highest complexity (869) but sits in generated code with zero churn, so any ranking must exclude generated files or it will be dominated by them. The ranking is explainable and cheap; it does not claim a bug exists.

### 3.2 Bug patterns the graph can actually detect

| Pattern | Query shape | Result on this index | Verdict |
|---|---|---|---|
| Recursive + high complexity (stack risk) | `MATCH (n) WHERE n.recursive = true AND n.complexity >= 25` | 15 rows, concentrated in LSP recursive descent (`rust_eval_expr_type` 172, `go_eval_expr_type` 115, `kotlin_eval_expr_type` 79, …), plus `pdf_text.run` and `type_rep.cbm_type_equal` | **Detectable.** The recursion flag comes from a call-graph cycle (`pass_complexity.c:248-295`), so it is a real structural fact; stack safety still needs review. |
| `unguarded_recursion` flag | `MATCH (n) WHERE n.unguarded_recursion = true` | 15 rows (`r_collect_imports` 13, `doc_links_msbuild.st_union` 13, `path_alias.find_alias_files` 10, `pass_complexity.tld_dfs` 9, …) | **Candidate list only.** `tld_dfs` is guarded by `depth > CBM_TLD_MAX_DEPTH` (`pass_complexity.c:262-264`), so the flag is a false positive there. |
| Allocation/free imbalance | see Q3 | 25 allocator callers; 0 confirmed leaks in 15 checks | **Low precision** (see §4). |
| In-loop allocation / linear scan | `n.alloc_in_loop`, `n.linear_scan_in_loop` | 15 allocation-in-loop functions ranked | **Detectable fact**, needs cost context (Q1). |
| Unsafe libc calls (`strcpy`, `sprintf`, `gets`, …) | `MATCH (a)-[:CALLS]->(b) WHERE b.name IN [...]` | **0 edges**; libc callees have no nodes. Direct first-party calls at the indexed commit: 6 `strcpy(`, none of `sprintf(`/`gets(`/`scanf(` (the 412/656/60/6 counts were substring matches; the whole-word `sprintf` hits are comments and name tables) | **Not detectable from edges**, and the real population is small. Use `source-search`. |
| Process execution (`system`, `popen`, `exec*`) | same shape | 1 edge (a test calling `execv`) | **Mostly not resolvable**; libc callees have no nodes. |
| Ignored return values | would need assignment/return-use information | not stored | **Not possible as graph dataflow**; only a source-text heuristic is possible. |
| TODO/FIXME/BUG markers | `source-search` | text available | Not graph; use `source-search`. |

The recursive result is the strongest new bug-risk signal. Most of the 15 are parser/LSP recursive-descent functions, where adversarial nesting is plausible; a depth guard should be verified per function. Spot checks of `rust_eval_expr_type`, `c_eval_expr_type_inner` and `pass_complexity.tld_dfs` confirmed genuine recursion; `tld_dfs` has an explicit depth cap.

### 3.3 What is not possible, and why

The graph is a symbol/relationship index, not a program representation. It stores calls, references, imports, definitions and metadata counts; it does **not** store assignments, return-value uses, aliases, points-to sets, per-expression types, control-flow graphs or taint. The `args` property on a `CALLS` edge holds argument expressions, not what happens to the result (`pass_calls.c:728-765`).

Therefore these are out of reach without a new intraprocedural analysis pass: unchecked error returns, null dereference, use-after-free, double free, buffer overflow, off-by-one, data races, integer overflow, and injection/taint. The closest existing evidence is aggregate: the AST profile records `params_in_returns` and `params_in_conditions` counts (`src/semantic/ast_profile.h:35-44`), and `WRITES`/`DATA_FLOWS` edges exist for narrow route-level cases. Neither supports a per-expression verdict.

A feasible middle ground is a **text-assisted heuristic**: for each call site of a function returning a non-void type, read the stored `line` and classify whether the call is assigned, tested, returned or discarded. This is not dataflow and must be labeled as a source heuristic, but it would find the common "ignored `malloc`/`fopen`/`sqlite3_prepare` result" pattern that the graph alone cannot.

## 4. Q3 — Can we find potential memory leaks?

### 4.1 Alloc/free pairing heuristic

**Heuristic.** For each function that calls an allocator (`malloc`, `calloc`, `realloc`, `strdup`, `fopen`, `cbm_alloc`, `cbm_calloc`, `cbm_mem_strdup`, …), check whether a deallocator (`free`, `fclose`, `cbm_free`) is reachable in the function itself or through its callees (≤3 `CALLS` hops), and exclude functions that return the resource (pointer return type or an out-parameter) or store it into an owning container/global. Flag the rest.

```cypher
MATCH (n)-[r:CALLS]->(m)
WHERE m.name IN ['malloc','calloc','realloc','strdup','fopen','cbm_alloc','cbm_calloc','cbm_mem_strdup']
RETURN n.qualified_name, n.file_path, n.start_line, n.end_line, count(r)
ORDER BY count(r) DESC LIMIT 25
```

**Result.** 25 allocator-calling functions. Only one of them has a direct `free`/`fclose`/`cbm_free` call in the same function, so a naive pairing report would flag 24 of 25. I hand-checked 15 of the 25 against the indexed source:

| Primary reason it is not a leak | Count (of 15) | Examples |
|---|---:|---|
| Returns the resource (ownership transfer) | 8 | `cbm_env_dup`, `file_pattern_like`, `cbm_gbuf_new`, `load_tsconfig_file`, `cbm_doclinks_scope_from_surface_json` |
| Stores it into an owning structure/global | 2 | `cbm_gbuf_store_token_vector`, `cbm_helm_defines_add` |
| Frees every allocation on every path | 4 | `sort_bindings`, `search_scan_patterns_parse`, `spread_open`, `emit_search_results_grouped_tree` |
| Error path cleaned by the caller | 1 | `cbm_subprocess_copy_environment` (the caller's `cbm_subprocess_free_config` frees the environment, `subprocess.c:1167-1196,1316-1318`) |

**Confirmed leaks: 0/15 (0%).** Ten of the 25 were not audited. This is the expected outcome, not a surprise: ownership transfer is the dominant idiom, and the graph cannot see it. A pairing heuristic without alias/ownership analysis is a candidate generator with very low precision.

### 4.2 What `scripts/lint-memory-core.py` already enforces

The linter is an **allocator ratchet**, not a leak checker (`scripts/lint-memory-core.py:2-13`). It scans `src/` and `internal/` for raw `malloc|calloc|realloc|free|strdup|strndup` calls outside the memory core (`:57`), compares per-file counts against `scripts/memory-core-baseline.txt`, and fails when any file grows a raw site or a new file appears (`:14-30`). It enforces *where memory comes from*, not *whether it is released*. A graph pairing report would address a different question, and would have to beat the tools below to be worth shipping.

### 4.3 Limits versus clang static analyzer, ASan/LSan and valgrind

| Tool | What it does | Needs | Strength | Weakness |
|---|---|---|---|---|
| This graph heuristic | Whole-repo candidate list from call relationships and metadata | Existing index | Free, instant, multilingual, ranks by ownership map | No aliasing, ownership, error-path or runtime semantics; 0% precision in the sample |
| clang static analyzer | Symbolic execution with path sensitivity and interprocedural summaries | Compile database, per-function analysis | Finds real leaks, null derefs, UAF on paths; explains them | C/C++ only, slow, many false positives, needs `compile_commands.json` |
| AddressSanitizer | Runtime redzones, UAF, double free, overflow | Instrumented build + execution | Precise, actionable stack traces | Needs execution (Q4), ~2× slowdown, C/C++ (and some others) |
| LeakSanitizer | Runtime leak detection at exit | Instrumented build + execution | Definitive "allocated and unreachable" report | Only what the executed tests reach; needs execution |
| Valgrind memcheck | Dynamic binary instrumentation | Execution, no rebuild | Rich leak kinds (definitely/indirectly/possibly lost) | 10–50× slowdown, platform-dependent |

The honest role for the graph is **triage and ownership**, not detection: map which modules own which allocation style, find functions that allocate in loops (Q1), and feed candidates to the analyzer/sanitizer. A standalone "leak report" from the graph would mislead users.

## 5. Q4 — Can we benchmark or profile the indexed code?

### 5.1 (a) Executing it

**What execution means.** Running a benchmark, profile or test from an indexed repository executes arbitrary code: build scripts (`Makefile`, `build.rs`, `setup.py`, `package.json` lifecycle hooks, Gradle plugins), test fixtures, and the program itself. The indexer today never executes repository code; it runs only validated `git` commands. Adding execution would turn "index this repo" into "run this repo", which is a different security product.

**Threat model.** Malicious or compromised repos; CI secrets inherited from the environment; network exfiltration; writes outside the repo; fork bombs and resource exhaustion; kernel/syscall attack surface; supply-chain dependencies fetched at build time. A sandbox has to assume the code is hostile, not merely buggy.

**What would be required if it were ever done.** A disposable VM or container per run, unprivileged user, no network namespace, read-only source mount plus writable tmpfs, seccomp/syscall filtering, cgroup CPU/memory/process limits, wall-clock timeout, no inherited secrets or SSH agent, capped output, explicit per-repo opt-in, a recorded command and environment fingerprint, and cleanup even on failure. Even then, the sandbox is the only boundary; the build system will run whatever it wants inside it.

**Scope.** Execution is only needed for dynamic evidence (ASan/LSan/valgrind, CPU profiles, benchmark timings). Most of that evidence can be produced by the user's own CI, where it already runs with the project's real toolchain and permissions, and then ingested. Static evidence (SARIF from cppcheck/clang-tidy/semgrep/CodeQL, coverage maps, compiler diagnostics) needs no execution at all.

**Recommendation: against executing indexed code inside the CLI/indexer.** The value is in ingestion and joining (§5.2), and the security cost of in-product execution is high and permanent. If dynamic evidence is ever required, delegate it to a user-controlled CI job or a separate, explicitly sandboxed runner with a user-supplied command, never to an automatic step of `index` or `assess`. This also matches the product's CLI-first, local, read-only posture.

### 5.2 (b) A generic evidence-ingestion path

#### 5.2.1 What `ingest-traces` already generalizes

`ingest-traces` is the right seed. It takes a bounded array of `{path:[qn,...]}` or `{caller,callee}` entries (`src/operations/trace_ingest.c:11-17,89-101`), resolves every hop against `nodes.qualified_name` before storing anything (`:163-185`), writes `observed_calls`/`observed_paths` keyed by qualified name so reindexing cannot rot them (`src/store/store.c:477-504`), holds the mutation lock (`trace_ingest.c:62-70`), evicts whole oldest runs at a 200k-pair cap (`:206-220`), and returns `pairs_stored`, `pairs_unmatched`, an `unmatched_sample` of up to 10 names, and eviction counts (`:222-244`). Its philosophy is exactly what a general ingester needs: **resolve or report, never silently drop; store provenance; bound and evict.**

The generalization is to replace the one input shape (`traces`) with format parsers that normalize into a common record model, and to add evidence tables alongside `observed_*`.

#### 5.2.2 Normalized record model

Every parser emits records of four kinds:

```
record = {
  kind: "finding" | "sample" | "benchmark" | "span",
  rule_id, severity, message,
  location { file, start_line, end_line, start_col },
  symbol_hint { qualified_name?, name? },
  frames [ { symbol, file, line, self_ns?, total_ns? } ],
  metrics { count, self_ns, total_ns, bytes, value, unit, iterations },
  fingerprint, properties_json
}
```

A finding is a diagnostic with a location; a sample is an aggregated profile row (symbol, self/total time); a benchmark is a named measurement; a span is a runtime call/journey that can also feed `observed_calls`.

#### 5.2.3 Table schemas

These live in the graph database next to `observed_*` (so joins are local) but outside the tables hashed by the graph-content digest (`src/store/store_content_digest.c`), exactly as `observed_*` are:

```sql
CREATE TABLE evidence_runs (
  id INTEGER PRIMARY KEY,
  project TEXT NOT NULL,
  kind TEXT NOT NULL,              -- sarif|lsan|asan|valgrind|pprof|perf|pyspy|otlp|gbench|pytest-benchmark|go-bench
  label TEXT NOT NULL,
  tool TEXT DEFAULT '', tool_version TEXT DEFAULT '',
  source_sha TEXT DEFAULT '',      -- commit the evidence describes
  graph_generation TEXT DEFAULT '',-- index generation at ingest
  graph_sha256 TEXT DEFAULT '',    -- topology digest, for staleness checks
  created_at TEXT NOT NULL, observed_at TEXT DEFAULT '',
  record_count INTEGER DEFAULT 0, mapped_count INTEGER DEFAULT 0,
  unmapped_count INTEGER DEFAULT 0, stale INTEGER DEFAULT 0, truncated INTEGER DEFAULT 0,
  metadata_json TEXT DEFAULT '{}'
);
CREATE TABLE evidence_findings (
  id INTEGER PRIMARY KEY,
  run_id INTEGER NOT NULL REFERENCES evidence_runs(id) ON DELETE CASCADE,
  project TEXT NOT NULL, kind TEXT NOT NULL,
  rule_id TEXT DEFAULT '', severity TEXT DEFAULT '', message TEXT DEFAULT '',
  file_path TEXT DEFAULT '', start_line INTEGER DEFAULT 0, end_line INTEGER DEFAULT 0,
  start_col INTEGER DEFAULT 0,
  symbol_qn TEXT DEFAULT '',
  resolution TEXT DEFAULT 'unmapped',  -- exact|range|name|ambiguous|unmapped|stale
  fingerprint TEXT DEFAULT '', properties_json TEXT DEFAULT '{}'
);
CREATE UNIQUE INDEX evidence_findings_fp ON evidence_findings(run_id, fingerprint)
  WHERE fingerprint != '';
CREATE TABLE evidence_frames (          -- profile stacks / sanitizer stacks
  run_id INTEGER NOT NULL REFERENCES evidence_runs(id) ON DELETE CASCADE,
  sample_id INTEGER NOT NULL, frame INTEGER NOT NULL,
  symbol_qn TEXT DEFAULT '', file_path TEXT DEFAULT '', line INTEGER DEFAULT 0,
  self_ns INTEGER DEFAULT 0, total_ns INTEGER DEFAULT 0,
  resolution TEXT DEFAULT 'unmapped',
  PRIMARY KEY (run_id, sample_id, frame)
);
CREATE TABLE evidence_samples (         -- aggregated profile rows
  run_id INTEGER NOT NULL REFERENCES evidence_runs(id) ON DELETE CASCADE,
  symbol_qn TEXT NOT NULL,
  samples INTEGER DEFAULT 0, self_ns INTEGER DEFAULT 0, total_ns INTEGER DEFAULT 0,
  bytes INTEGER DEFAULT 0,
  PRIMARY KEY (run_id, symbol_qn)
);
CREATE TABLE evidence_benchmarks (
  run_id INTEGER NOT NULL REFERENCES evidence_runs(id) ON DELETE CASCADE,
  name TEXT NOT NULL, symbol_qn TEXT DEFAULT '',
  unit TEXT DEFAULT '', value REAL, iterations INTEGER DEFAULT 0, cv REAL DEFAULT 0,
  properties_json TEXT DEFAULT '{}',
  PRIMARY KEY (run_id, name)
);
CREATE INDEX evidence_findings_symbol ON evidence_findings(project, symbol_qn);
CREATE INDEX evidence_findings_file ON evidence_findings(project, file_path, start_line);
CREATE INDEX evidence_findings_rule ON evidence_findings(project, rule_id);
CREATE INDEX evidence_runs_project ON evidence_runs(project, kind, created_at);
CREATE INDEX evidence_samples_run ON evidence_samples(run_id, symbol_qn);
```

A run row is the unit of retention and deletion, matching the existing whole-run eviction semantics. All four child tables (findings, frames, samples, benchmarks) reference `evidence_runs(id)` with `ON DELETE CASCADE`, so deleting a run removes every child row; the store already runs with `PRAGMA foreign_keys = ON` (`src/store/store.c:771`). Findings uniqueness is a partial index over non-empty fingerprints, so a run keeps several findings that have no fingerprint; findings with a fingerprint stay unique within a run.

#### 5.2.4 Mapping evidence to graph nodes

The mapper is the load-bearing part. It must be conservative and auditable:

1. **Freshness gate.** Compare the run's `source_sha` with `index_checkout.indexed_checkout_sha` (`src/store/store.c:520-527`). Equal → `fresh`. Empty → `unverified`. Different → `stale`: store the raw location, set `resolution='stale'`, and do not attach blast radius or test linkage, because a line in another commit can point at a different function. If the file hash matches `file_hashes.sha256` for the changed file, a per-file exception is defensible; otherwise refuse.

   Equal SHAs are not enough for `fresh`. The pipeline records the HEAD SHA in `index_checkout` even when the worktree is dirty (`src/pipeline/pipeline.c:4257-4258`), while extraction reads worktree files (`src/pipeline/pass_parallel.c:1006`), so evidence for a clean commit can match a graph built from edited files. Mark an equal-SHA match `fresh` only when the indexed contents are known to match the commit (clean worktree at index time, or evidence file hashes equal `file_hashes.sha256`); otherwise mark it `unverified`, which keeps the stale-evidence rule: no blast radius or test linkage is attached. This is exactly the failure I hit measuring: the index was at `f2b5428a` while the checkout was `09cfdc2d`.
2. **File + line → symbol.** `SELECT ... FROM nodes WHERE project=? AND file_path=? AND start_line<=? AND end_line>=? ORDER BY (end_line-start_line) ASC LIMIT 2`. One row → `resolution='range'` (exact span). Tie or multiple → `ambiguous` with candidates recorded in properties. None → step 3.
3. **Symbol name → node.** Exact `qualified_name` → `exact`. Otherwise unique `name` → `name`. Multiple → `ambiguous`.
4. **Mangled/profile names.** Strip leading `_`, parameter lists, template arguments and clone suffixes; use `signature`, `param_count` and `param_types` to disambiguate overloads. A frame with a file/line is preferred over a bare name.
5. **Never guess.** Every record keeps its raw file/line and a `resolution` value. `assess findings` reports counts by resolution, and a later reindex can `--remap` stored raw locations without re-ingesting.

#### 5.2.5 Format parsers

| Format / producers | Parse notes | Maps to |
|---|---|---|
| **SARIF 2.1** (cppcheck, clang-tidy, semgrep, CodeQL, gcc `-fanalyzer`) | `runs[].tool.driver`, `results[].ruleId/level/message.text`, `locations[].physicalLocation.artifactLocation.uri` + `region.startLine/endLine/startColumn`, `partialFingerprints`, `codeFlows[].threadFlows[].locations[]` | findings; code-flow frames → `evidence_frames` |
| **LSan / ASan** text reports | Header lines (`Direct leak of N byte(s)`, `ERROR: AddressSanitizer: heap-use-after-free`), then `#N ... in fn file:line` stacks | finding + frames; allocation and access sites mapped |
| **Valgrind** XML or text | `<error kind="Leak_DefinitelyLost">`, `<stack><frame><fn>/<file>/<line>`; text `==PID== at 0x...: fn (file:line)` | findings with leak kind and frames |
| **pprof** (`go tool pprof`, perf) | protobuf `Profile{sample[], location[], function[]}`; prefer `pprof -top`/`-text` or `-proto` output; gzip | samples per symbol, frames |
| **perf script / folded stacks** | `perf script` text or `frameA;frameB 1234` folded lines | samples per leaf/stack, self time by leaf |
| **py-spy** | `py-spy dump --json` (threads → frames) or raw text stacks | Python frames → QN; samples |
| **OTLP spans** (JSON first) | `resourceSpans[].scopeSpans[].spans[]` with `name`, `startTimeUnixNano`, `endTimeUnixNano`, `attributes` (`code.filepath`, `code.lineno`, `code.function`), `parentSpanId` | spans → observed call pairs/paths and samples |
| **Google Benchmark JSON** | `benchmarks[].name`, `iterations`, `cpu_time`, `real_time`, `time_unit`, counters | benchmarks per name |
| **pytest-benchmark JSON** | `benchmarks[].name/fullname`, `stats.mean/median/stddev`, `group` | benchmarks |
| **`go test -bench`** | lines `BenchmarkFoo-8 123456 789 ns/op` (or `-json` events whose output contains them) | benchmarks |

pprof and OTLP protobuf are the expensive parsers (protobuf dependency); text/folded/JSON first keeps the first version small. Every parser must be fuzzed or at least fed malformed input: these files are untrusted.

#### 5.2.6 CLI surface

```text
codebase-memory-cli ingest --project P --format sarif          --file <repo>/out.sarif [--label ci-123]
codebase-memory-cli ingest --project P --format lsan           --file lsan.txt
codebase-memory-cli ingest --project P --format valgrind       --file vg.xml
codebase-memory-cli ingest --project P --format pprof          --file cpu.pprof
codebase-memory-cli ingest --project P --format perf-folded    --file perf.folded
codebase-memory-cli ingest --project P --format pyspy          --file dump.json
codebase-memory-cli ingest --project P --format otlp           --file spans.json
codebase-memory-cli ingest --project P --format gbench         --file bench.json
codebase-memory-cli ingest --project P --format pytest-benchmark --file .benchmarks/*.json
codebase-memory-cli ingest --project P --format go-bench       --file bench.txt

  common flags: --label L --source-sha SHA --observed-at TS --tool NAME --tool-version V
                --dry-run --max-records N --replace-run ID --json
codebase-memory-cli ingest --project P --list-runs [--kind K] [--json]
codebase-memory-cli ingest --project P --delete-run ID

codebase-memory-cli assess findings [--project P] [--run ID|--kind sarif] [--rule R]
                                   [--severity error] [--path src/] [--group-by rule|file|symbol]
                                   [--with-impact] [--json]
codebase-memory-cli assess hot      [--project P] [--run ID] [--join findings]
                                   [--path src/] [--limit 20] [--json]
```

`--dry-run` parses and maps without writing, returning the same counts and unmatched sample as a real ingest.

#### 5.2.7 Blast radius, test linkage and churn

For each mapped finding or hot symbol:

- **Blast radius:** reverse `CALLS` walk from `symbol_qn` (the existing `cbm_impact_walk`, `src/store/store_impact.h:1-15`), depth 2 by default. Report `impacted_total` and the nearest parents.
- **Tests:** reverse `TESTS` edges from the symbol, plus the test-impact registry/artifact (`test_impact_engine.h:1-15`) when available. Report test count and whether any test reaches it; a finding with no test is a stronger signal.
- **Churn:** the bounded one-year `git log` file count Atlas already computes (`atlas_metrics.c:159-306`), cached per `(project, commit)`.
- **Structure:** complexity, importance, cycle membership (architecture SCCs), alloc-in-loop flags.

That combination turns "semgrep says buffer overflow here" into "…in a function called by 12 sites, exercised by 2 tests, changed 40 times this year" — the review-priority question.

#### 5.2.8 Retention and privacy

- **Never store raw artifacts.** Keep a SHA-256 digest, tool/version, counts and normalized rows. Raw SARIF can embed source snippets and secrets; sanitizer logs embed absolute paths and memory contents; profiles embed thread names and command lines.
- **Normalize paths** to repository-relative, and reject or strip absolute prefixes; a report must never print a host path.
- **Cap and redact** messages (e.g. 512 bytes), drop `snippet`/`artifact.contents`, and redact secret-looking tokens. Store `properties_json` up to 4 KB.
- **Bound** records per run (e.g. 100k), runs per `(project, kind)` (e.g. 8) and age (e.g. 30 days), with whole-run eviction like `observed_calls` (`trace_ingest.c:206-220`) and an explicit `--delete-run`.
- **No network.** File or stdin input only; the ingester never fetches an artifact.
- **Local by default:** same DB permissions as the index; JSON output carries repo-relative paths only.

#### 5.2.9 Effort

| Piece | Effort |
|---|---|
| Evidence tables + run lifecycle + mapping engine + `assess findings`/`assess hot` | **M** |
| SARIF parser (highest value, JSON, well specified) | **S** |
| LSan/ASan and valgrind text/XML parsers | **S** each |
| perf folded, py-spy, Google Benchmark, pytest-benchmark, go-bench | **S** each |
| pprof protobuf, OTLP (JSON then protobuf) | **M/L** each |
| Blast-radius/test/churn joins | **S** (existing walks) |
| Fuzzing/malformed-input hardening + integration tests | **M** |

The natural first slice is **SARIF + `assess findings` with blast radius**, because SARIF already unifies five popular analyzers and needs no execution.

### 5.3 Output sketches

```text
$ codebase-memory-cli assess findings --project <p> --kind sarif --with-impact
run: ci-123 (semgrep 1.90)   source: f2b5428a   fresh
findings: 214   mapped: 171 (range 150, name 21)   ambiguous: 12   unmapped: 31   stale: 0
by severity: error 8, warning 96, note 110
top rules: cppcheck/nullPointer 22, semgrep/c.lang.security.audit 18
symbol (impacted callers, tests)                          rule
  <project>.src.store.store.cbm_store_open_path (37, 4)   cppcheck/nullPointer
  <project>.src.pipeline.pass_calls.calls_emit_edge (12, 1) semgrep/...
```

```json
{"schema_version":1,
 "run":{"id":3,"kind":"sarif","label":"ci-123","source_sha":"...","fresh":true},
 "totals":{"findings":214,"mapped":171,"ambiguous":12,"unmapped":31,"stale":0},
 "by_severity":{"error":8,"warning":96,"note":110},
 "groups":[{"rule":"cppcheck/nullPointer","count":22,
            "symbols":[{"qn":"...","impacted":37,"tests":4}]}]}
```

```text
$ codebase-memory-cli assess hot --project <p> --run 7 --join findings
profile: cpu.pprof (go)   1,204 samples   87% mapped
rank  self%  symbol                          complexity  churn  findings  tests
1     12.4   <project>.internal.cbm.extract_defs.cbm_resolve_func_name  117  226  3  0
2      7.1   <project>.src.cypher.cypher.sort_bindings                   34  104  0  2
```

```json
{"run":{"id":7,"kind":"pprof","label":"cpu"},"rows":[
  {"qn":"...","self_pct":12.4,"complexity":117,"churn":226,"findings":3,"tests":0}]}
```

Numbers in these sketches are illustrative; the measured values are in §2–§4.

## 6. Combined roadmap from both rounds

"Works today" means no new index data or pipeline pass is needed (a report command may still need writing). "Small pipeline change" means a contained indexer change. "Ingestion" means external evidence must be brought in.

| Rank | Capability | Round | Status | Phase |
|---:|---|---|---|---|
| 1 | Health scorecard + trend history (`assess health`) | R1 A1 | Works today | 1 |
| 2 | Hotspots by complexity/cognitive/fan-in/fan-out/loops (`assess hotspots`) | R1 A2 | Works today | 1 |
| 3 | Risk ranking (complexity × churn × fan-in × test link) | R2 Q2 | Works today | 1 |
| 4 | Change-impact review report (`assess impact`) | R1 C2 | Works today | 1 |
| 5 | Recursive / stack-risk report | R2 Q2 | Works today | 1 |
| 6 | Inefficiency candidates (caller-level loop flags, clearly caveated) | R2 Q1 | Works today | 1 |
| 7 | Cycles + layer overview (`assess architecture`) | R1 B1 | Works today | 2 |
| 8 | Test-effectiveness map | R1 C1 | Works today | 2 |
| 9 | Coupling / instability / distance metrics | R1 B2 | Works today | 2 |
| 10 | Documentation coverage + unresolved reasons | R1 D2 | Works today | 2 |
| 11 | Indexer benchmark / index-quality report | R1 E1 | Works today | 2 |
| 12 | Duplication families from stored MinHash fingerprints | R1 A4 | Works today | 2 |
| 13 | Reachability-aware dead-code report | R1 A3 | Works today | 2 |
| 14 | Memory pairing triage (low precision; ownership map only) | R2 Q3 | Works today | 2 |
| 15 | **Calibrated loop metric** (store per-call `loop_depth`, recalibrate `pass_complexity`) | R2 Q1 | **Small pipeline change** | 2 |
| 16 | Architecture rules (forbidden layer edges) | R1 B1 | Rules config + report | 2 |
| 17 | Property-level snapshot/API diff (`assess drift`) | R1 B3 | Small pipeline change (compare extension) | 3 |
| 18 | Security/config exposure inventory | R1 D1 | Works today | 3 |
| 19 | **Evidence ingestion core + SARIF + `assess findings`** | R2 Q4 | **Ingestion** | 3 |
| 20 | Sanitizer / valgrind ingestion | R2 Q4 | Ingestion | 3 |
| 21 | Runtime-vs-static reconciliation | R1 C3 | Ingestion (traces) | 3 |
| 22 | Profile ingestion (perf, py-spy, pprof, OTLP) + `assess hot` | R2 Q4 | Ingestion | 4 |
| 23 | Benchmark ingestion (Google Benchmark, pytest-benchmark, go bench) | R2 Q4 | Ingestion | 4 |
| 24 | Cross-repo portfolio view | R1 E2 | Works today per project; needs many indexes | 4 |
| 25 | Executing indexed code inside the product | R2 Q4a | **Not recommended** | — |

Phase 1 is the MVP: one `assess` command, a shared metrics module, JSON schema v1, and the Phase-1 reports. Phase 2 is all cheap reads plus two contained changes (edge loop depth, rules config). Phase 3 starts ingestion with SARIF and adds drift/security. Phase 4 covers the heavier profile/benchmark formats and the portfolio.

## 7. Open questions for the maintainer

1. Is `assess` the right umbrella, or should these be flat commands (`health`, `hotspots`, …) like the existing CLI?
2. Is adding `loop_depth`/`branch_depth` to `CALLS` edge properties acceptable, given that graph-content digests and test-impact receipts will change? (No SQL schema change is needed.)
3. What is the calibration set for risk weights and hotspot thresholds?
4. Is a composite health score acceptable, or should the CLI emit only sub-scores?
5. Where may assessment history live (cache sidecar, ADR sidecar, `.codebase-memory/`, or only `--history-file`)?
6. For evidence ingestion, should evidence tables live in the graph DB (joins are local) or a sidecar DB (cleaner digests)? This design proposes the graph DB, outside the hashed tables, like `observed_*`.
7. Which ingestion format is first in CI: SARIF, sanitizer logs, or profiles? SARIF is recommended.
8. What retention policy is acceptable for evidence runs (count, age, explicit deletion)?
9. Should `assess hot` join findings by default, or only with `--join`?
10. For API drift, is retaining two project databases acceptable, or should the compressed artifact be the snapshot format?
11. Confirm that executing indexed repositories is out of scope permanently, or name the sandbox conditions under which it would be considered.

---

## Appendix A — Commands and samples

- Index queried: `lump-apps-codebase-memory-cli` (full mode, built at `f2b5428a`).
- Q1: `query` for top `transitive_loop_depth`, `alloc_in_loop`, string-library calls, store/DB calls, file-I/O calls; 15 hand checks per prototype (5 for allocation); 3 calibrated call sites checked.
- Q2: `query` for complexity × fan-in, recursive high-complexity, `unguarded_recursion`; churn from `git log --since=1.year --name-only`; direct `TESTS` links queried; unsafe-libc occurrence counts from `git grep` at the indexed commit.
- Q3: allocator-caller query (25 rows), direct deallocator query, 15 hand checks against `git show f2b5428a:<file>`.
- Q4: design only, based on `ingest-traces` (`src/operations/trace_ingest.c`), `observed_*` tables (`src/store/store.c:477-504`) and the runtime trace model (`docs/RUNTIME_TRACE_MODEL.md`).

## Appendix B — Evidence index

| Topic | Primary evidence |
|---|---|
| Per-call loop depth extracted | `internal/cbm/cbm.h:463`, `internal/cbm/extract_calls.c:5179` |
| CALLS edge properties | `src/pipeline/pass_calls.c:775-787`, `src/pipeline/pass_parallel.c:2030-2052` |
| tld recurrence / assumption | `src/pipeline/pass_complexity.c:248-295` |
| Local complexity metrics | `internal/cbm/helpers.c:1029-1104`, `internal/cbm/extract_defs.c:6670-6673` |
| In-loop hazards | `internal/cbm/cbm.c:4855-4875` |
| MinHash / AST profile | `src/simhash/minhash.h:2-13,32-48`, `src/semantic/ast_profile.h:2-13,35-44` |
| Risk metric ingredients | `src/ui/atlas_metrics.c:1-11,377-625` |
| Recursion property | `src/pipeline/pass_complexity.c:248-295` |
| Store/observed schema | `src/store/store.c:363-527`, `477-504` |
| Ingest-traces behavior | `src/operations/trace_ingest.c:11-17,43-48,62-70,163-185,206-244` |
| Memory-core linter | `scripts/lint-memory-core.py:2-30,57` |
| Test-impact receipts | `src/operations/test_impact_engine.h:1-15`, `src/operations/test_impact_result.h:185-245` |
| Git snapshot identity | `src/git/git_context.h`, `src/store/store.c:520-527` |
| Index metrics | `src/operations/index.c:95-135,775-800` |

