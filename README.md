# Codebase Memory CLI

**Portfolio case study:** https://ngallodev-software.uk/projects/codebase-memory-cli  
**Documentation:** https://ngallodev.github.io/codebase-memory-cli/

## Summary

- **What it is:** a **modified fork** of [DeusData/codebase-memory-mcp](https://github.com/DeusData/codebase-memory-mcp), not an independently originated code-intelligence system.
- **Upstream credit:** DeusData authored the original architecture and substantial implementation, including the graph/index engine, parser pipeline, storage, daemon/watcher foundation, and broad language support.
- **What this fork changes:** it removes the supported MCP server/integration surface and makes a local CLI/JSON interface the product boundary for environments where third-party MCP servers are prohibited.
- **When to use it:** prefer the upstream project in ordinary environments; use this fork when policy requires the CLI-only boundary.

> **Upstream attribution:** this repository is a **modified fork** of
> [DeusData/codebase-memory-mcp](https://github.com/DeusData/codebase-memory-mcp),
> originally authored and maintained by **DeusData**. The upstream project
> supplies the original architecture and substantial implementation, including
> the code-intelligence engine, tree-sitter parsing, persistent knowledge graph,
> indexing/storage pipeline, daemon/watcher foundation, language support, and
> related capabilities. This fork does **not** claim original authorship of
> those systems. The upstream MIT copyright is preserved in [LICENSE](LICENSE).
> See [UPSTREAM_ATTRIBUTION.md](UPSTREAM_ATTRIBUTION.md) for the explicit
> upstream/fork boundary.

Codebase Memory CLI is a CLI-first modification of that upstream project. Its
purpose is narrower: remove the supported MCP server/integration surface, make
the CLI the product boundary, and adapt agent-facing CLI/JSON integration,
installation/security behavior, and qualification around that boundary for
environments where third-party MCP servers are prohibited.

The underlying code-intelligence product remains substantially upstream work;
this repository should be read as a modified fork, not as an independently
originated implementation.

The product executable is `codebase-memory-cli`. Running it with no command shows CLI help; there is no supported MCP stdio server entry point.

> The CLI is the supported product surface. Some cache and package paths retain
> the historical `codebase-memory-mcp` name for compatibility; they do not
> enable or start an MCP server.

## Features

Codebase Memory parses source with tree-sitter and optional language-server enrichment, then stores functions, classes, methods, call relationships, imports, routes, cross-service links, and other structural facts in a local graph-backed index.

Use it when you need to answer questions such as:

- Where is this concept implemented?
- Who calls this function?
- What does this function call?
- What code is likely affected by a change?
- What is the exact source for a graph result?
- Is the relevant code actually covered by the current index?
- What projects have already been indexed?

The graph is a discovery and structural-evidence layer, not a substitute for source verification. For material claims, especially negative or exhaustive claims, verify exact source and index coverage.

It includes:

- tree-sitter parsing for 165 languages;
- hybrid LSP-style semantic enrichment for supported languages;
- definitions, calls, imports, usages, routes, channels, and cross-service links;
- architecture summaries, change-impact analysis, dead-code queries, ADRs, and Cypher queries;
- BM25, semantic, structural, and graph-augmented source search;
- infrastructure and configuration linking for Ansible, Kubernetes, Helm, Compose, Terraform, TOML and INI, including `CONNECTS_TO` topology;
- in-memory adjacency acceleration for trace traversal and degree-filtered search;
- cross-repository graph intelligence and the CBM Atlas web UI: an explorer and read-only reader, a semantic twin that follows the caret, flow, bug-hunt and change-scope reading modes, the 3D galaxy and project management, served by the binary on loopback (`localhost:9749`) through native `/api/*` endpoints and `POST /api/tool`;
- a persistent local index with incremental updates and optional shared graph artifacts;
- a coordination daemon, supervised workers, and filesystem watcher for reliable background indexing.

## Quick start

Build or install the binary, then from a repository:

```sh
codebase-memory-cli index .
codebase-memory-cli status
codebase-memory-cli search "ClaimValidator"
codebase-memory-cli snippet ClaimValidator.validate
codebase-memory-cli trace ClaimValidator.validate --direction both
codebase-memory-cli coverage src/Claims/ClaimValidator.cs
```

For scripts and coding agents, add `--json`:

```sh
codebase-memory-cli search "ClaimValidator" --json
codebase-memory-cli trace ClaimValidator.validate --direction inbound --json
```

Canonical machine output is ordinary CLI output or stable JSON. Operational
failures return a non-zero exit status.

## Core commands

| Command | Purpose |
|---|---|
| `index [PATH]` | Build or refresh an index. Defaults naturally to the current repository when possible. |
| `status` | Show index/runtime status for the current or selected project. |
| `search [QUERY]` | Find graph-backed symbols and structural candidates. |
| `trace SYMBOL` | Trace inbound, outbound, or bidirectional call relationships. |
| `snippet SYMBOL` | Retrieve exact source for a qualified symbol. |
| `coverage [PATH]` | Check whether graph evidence covers a file/scope before relying on absence or completeness. |
| `projects` | List indexed projects. |
| `schema` | Describe graph labels and relationships. |
| `query [QUERY]` | Run a Cypher graph query. |
| `architecture` | Describe indexed architecture. |
| `changes` | Show changed files and their impact. |
| `source-search [PATTERN]` | Search source text with graph context. |
| `outline [PATH]` | List indexed symbols in a source file. |
| `delete-project [PROJECT]` | Delete an indexed project. |
| `manage-adr` | Read and update the project ADR. |
| `compare` | Compare two indexed project snapshots. |
| `ingest-traces` | Accept runtime trace observations. |

Use command-specific help for the complete schema-derived flags:

```sh
codebase-memory-cli search --help
codebase-memory-cli trace --help
codebase-memory-cli coverage --help
```

When the working directory does not identify the intended index unambiguously, pass `--project NAME`.

Repeat `--paths` or `--scopes` once per file or prefix, or pass a quoted JSON
array. Bare comma-separated lists are rejected. Use a JSON array to pass a
flag value containing a literal comma.

```sh
codebase-memory-cli coverage --paths src/main.c --paths src/cli/cli.c
codebase-memory-cli coverage --scopes '["src/cli","src/operations"]'
```

Each path row carries `status`, `freshness`, and `recommended_action`. A
missing file has `status` set to `missing_path` and `recommended_action` set to
`verify_path`. `freshness` compares the file on disk with the indexed metadata
(`metadata_match`, `metadata_changed`, `not_tracked`, `missing`,
`outside_project`, or `unavailable`). When the recorded coverage cannot be trusted for a path,
`status` is `coverage_unavailable`; other statuses include `partial`,
`unusable`, `excluded`, `skipped`, `no_recorded_issue`, `outside_project`, and
`invalid_path`. Coverage can return a successful exit status for a report
containing missing files, so automation should check each path's `status`,
`freshness`, and `recommended_action`. A changed file can report
`status=no_recorded_issue` with `freshness=metadata_changed` and
`recommended_action=read_source_and_reindex`; treat that as stale evidence.

`trace --limit` caps the combined page size. With `--direction both`, callees
come first. Pass the response's `next_cursor` as `--cursor` with the original
flags to read the next page. If the result is truncated and has no cursor,
check `truncation_reason`, the effective `limit`, and the caller and callee
totals. An older index may require a larger limit or a reindex. Increase
`--max-output-tokens` if the output budget cannot fit a row. A traversal
ceiling reports its total as a lower bound (`gte`).

### Compatibility interface

The generic operation form remains available for scripts that need the complete
operation catalog:

```sh
codebase-memory-cli cli search_graph --project my-project --name-pattern '.*Handler.*' --file-pattern 'src/*'
```

`--name-pattern` and `--qn-pattern` use regular expressions. `--file-pattern` matches
repository-relative paths with `*` and `?` wildcards that can cross directory
boundaries. A value without a wildcard matches a path substring. Path matching
is case-insensitive for ASCII characters.

The named commands above are preferred for normal use.

Manage the project architecture decision record with `codebase-memory-cli manage-adr`.
The default `--mode outline` pages headings and their source line ranges.
Use `--mode get` to read the full document and `--mode sections` to list section names. Run `codebase-memory-cli manage-adr --help`
for the complete flags; writes require `--mode update` or `--mode set_sections`.

## Agent workflow

The shipped Codebase Memory skill lists the core CLI commands and teaches a graph-first evidence loop.

1. `projects` / `status` — establish project and freshness.
2. `search` — discover candidate symbols.
3. `snippet` — establish exact source truth.
4. `trace` — establish callers, callees, and likely impact.
5. `coverage` — establish where graph evidence is trustworthy.
6. Fall back to direct source reads/grep for literals, configs, non-code files, or every reported coverage gap.

To find dead-code candidates, use separate inbound `NOT EXISTS` clauses for `CALLS` and
`CALL_REFERENCE` in `codebase-memory-cli query`. Verify entry points, dynamic dispatch,
framework conventions, and index coverage before removing code.

For semantic search on a moderate or full index, pass individual keywords with
`codebase-memory-cli search --semantic-query '["handle","scan"]'`. Results use the
minimum cosine score across keywords. Use the positional search query for BM25.

The skill preserves three evidence levels:

- **Scout** — fast positive/provisional discovery; no negative or exhaustive claims.
- **Verify** — default task-directed evidence with source and coverage verification.
- **Auditor** — bounded exhaustive review with complete relevant pagination, coverage fallback, and explicit limitations.

### Skills and hooks

`install` may place CLI-first skills and durable instructions for detected coding agents. It **never installs hooks** and does not create, migrate, or remove `codebase-memory-mcp` registrations or MCP-owned assets.

For Codex, `install` writes CLI-only Scout, Verify, and Auditor profiles under
`$CODEX_HOME/agents` (default `~/.codex/agents`). Profiles from older releases
that embedded an MCP server table are migrated or removed when they still match
known installer-owned content; edited or foreign profiles are preserved.

Hooks are a separate, explicit opt-in surface. Install only `codebase-memory-cli`-owned lifecycle/context hooks with:

```sh
codebase-memory-cli install-hooks
```

Hooks are an optimization and guidance surface, not the only route to the graph. If a warm runtime is absent or a hook cannot augment context, it fails open and the ordinary CLI still works.

To configure detected agent assets without replacing an externally managed binary:

```sh
codebase-memory-cli install --skip-binary
```

For MiniMax Code, `install --clients=minimax-code --skip-binary` sets up
`AGENTS.md` and the Codebase Memory skill in `$MINIMAX_DATA_DIR` (default
`~/.minimax`).

Use `install --plan` to inspect asset writes and `install-hooks --plan` to inspect hook writes before applying either surface. `--clients=<list>` is supported independently by both commands. `install --no-hooks` removes CLI-owned hooks and stores the opt-out (`config get install_hooks`); later `install`, `update`, and `install-hooks` honour it until `install --hooks` clears it.

## Installation

### From source

```sh
git clone https://github.com/ngallodev/codebase-memory-cli.git
cd codebase-memory-cli
scripts/build.sh
./build/c/codebase-memory-cli --help
```

### Setup scripts

macOS/Linux:

```sh
curl -fsSL https://raw.githubusercontent.com/ngallodev/codebase-memory-cli/main/scripts/setup.sh | bash
```

Windows PowerShell:

```powershell
irm https://raw.githubusercontent.com/ngallodev/codebase-memory-cli/main/scripts/setup-windows.ps1 | iex
```

The setup scripts install the executable. They do not install hooks or write
MCP client configuration. Afterward, run `codebase-memory-cli install
--skip-binary` for CLI skills and instructions. Run
`codebase-memory-cli install-hooks` separately only if you explicitly want
CLI-owned agent hooks.

Manual release candidates published on GitHub appear under
[Releases](https://github.com/ngallodev/codebase-memory-cli/releases) as
prereleases. The first fork release candidate is planned as `v0.11.0-rc.1`,
with Linux, Windows, and macOS archives. Choose the archive for your platform
from the tagged release. The default setup scripts download the latest stable
release; the fork has not published one yet, so until it does they fail and you
should install from source (above) or from a release-candidate archive.

To install without downloading anything, extract a Windows release zip and run
the `install-windows.ps1` inside it; it also adds an entry to Settings > Apps for
uninstalling. See [`docs/WINDOWS_INSTALLER.md`](docs/WINDOWS_INSTALLER.md).

To download the latest published Windows package, install its exact bytes, and
run the five-repository benchmark in one command, review and run the launcher
from the Windows benchmark runbook:

```powershell
$launcher = Join-Path $env:TEMP 'cbm-fetch-benchmark.ps1'
curl.exe -fsSL https://raw.githubusercontent.com/ngallodev/codebase-memory-cli/main/scripts/qualification/fetch-install-run-windows-benchmark.ps1 -o $launcher
pwsh.exe -NoProfile -File $launcher -ReleaseTag <exact-release-tag>
```

It verifies the package against `checksums.txt`, uses the matching source tag,
installs the native executable, and stores timestamped benchmark evidence under
`C:\cbm-benchmark`. See [`docs/WINDOWS_BENCHMARK_RUNBOOK.md`](docs/WINDOWS_BENCHMARK_RUNBOOK.md)
for prerequisites and the full qualification path.
For common Windows setup and runtime issues, see
[`docs/WINDOWS_TROUBLESHOOTING.md`](docs/WINDOWS_TROUBLESHOOTING.md).

To run the same build, install, and benchmark flow on a GitHub-hosted Windows
runner, manually dispatch the **Manual Windows Benchmark** workflow from the
desired branch. It uploads the complete benchmark evidence as a workflow
artifact and requires no local Windows build.

## Human and machine output

Human-readable output is the default. `--json` is the stable machine-oriented surface for the canonical commands in this slice.

Design rules:

- stdout is reserved for command results;
- progress and diagnostics belong on stderr;
- `cli --progress` forces lifecycle progress when stderr is redirected, `cli --quiet` disables automatic terminal progress and ordinary diagnostics while keeping errors (it cannot be combined with `--progress` or `cli --verbose`), and `cli --verbose` includes routine informational logs;
- errors produce non-zero exit codes;
- canonical JSON hides the historical transport envelope;
- result ordering/pagination remain explicit where the underlying operation supports them.

## Project and trust boundaries

Codebase Memory can infer the current repository/project in common cases, but authorization is not inferred.

`allow-root` remains deliberately human-only. An agent/tool caller must not be able to expand its own indexing authorization boundary. `CBM_ALLOWED_ROOT` and the always-on sensitive/root-directory restrictions continue to constrain indexing scope.

See [`docs/CONFIGURATION.md`](docs/CONFIGURATION.md) for cache, runtime, extension mapping, and environment settings.

VirusTotal scans exactly three binaries, the stripped form of each release
target, with no fallback between forms. The Microsoft `!ml` tolerance permits
one such result per binary, and a single APEX `Malicious` is tolerated the same
way; any other detection blocks the release.
Release notes identify the shipped bytes and disclose any tolerated result.
See [the release policy](SECURITY.md#our-release-policy).

## Indexing and language support

The upstream indexing engine is intentionally preserved through the CLI-first migration. The capabilities below originate substantially in DeusData/codebase-memory-mcp; this fork exposes them through the modified CLI-first product boundary:

- tree-sitter-based extraction across 165 vendored grammars, including IEC 61131-3 Structured Text (`.st`, detected by content);
- hybrid LSP semantic enrichment for selected languages;
- persistent local indexes;
- call/import/definition and selected cross-service relationships;
- change detection, architecture, Cypher, ADR, trace ingestion, and other operations exposed through the canonical CLI and its compatibility form.

The first vertical slice does **not** rewrite the graph schema, parser pipeline, store format, or existing indexes.

Index compatibility is versioned. The current semantic index version is 26;
an index written by an older version is rebuilt by the next `index` run rather
than reused.

### Shared graph artifact

`.codebase-memory/graph.db.zst` is an optional zstd-compressed snapshot of the graph that sits next to the source. `codebase-memory-cli index` writes or refreshes it (the watcher refreshes it with a faster, lower-compression tier), and a first `index` on a clone with no local database imports it before running incremental indexing. A `.codebase-memory/.gitattributes` line with `merge=ours` is created on first export so concurrent edits do not conflict on the binary file.

- **Commit it deliberately.** The artifact is rewritten on every index, including the watcher's fast tier, and git stores each rewrite as a full new blob. Committing every refresh turns a 20 MB file into gigabytes of history. Pick a cadence (a release, a milestone, a nightly job) rather than committing every save.
- **Git LFS, if it must move on every commit.** Track it from the repo-root `.gitattributes` and leave the auto-created `.codebase-memory/.gitattributes` in place; the nearer file keeps supplying `merge=ours`, and only `filter` comes from the root:
  ```gitattributes
  .codebase-memory/graph.db.zst filter=lfs diff=lfs merge=lfs -text
  ```
  Track only the `.zst`; `artifact.json` is small and carries the schema version. The attribute applies to future commits only, so a repo that already has the blobs in history needs `git-filter-repo` first. GitHub meters LFS storage and bandwidth, and every teammate needs `git lfs install`; without it the checkout leaves a pointer file, the integrity-checked import refuses it, and they fall back to a full reindex.
- **Optional.** Add `.codebase-memory/` to `.gitignore` if everyone should reindex from scratch.

## Configuration

Common commands:

```sh
codebase-memory-cli config list
codebase-memory-cli config get auto_index
codebase-memory-cli config set auto_index true
codebase-memory-cli config set watcher_enabled false
codebase-memory-cli config reset auto_index
```

`index_resource_profile` defaults to `off` and accepts `off`, `balanced`, or
`strict`. The six individual resource settings also default to `off`; an
explicit value, including `off`, replaces that dimension of a selected
profile. `index_max_rss_mb` cannot exceed 80% of detected host memory: a higher
explicit value is lowered to that ceiling and logged. Exceeding an effective
limit fails the complete index attempt rather
than publishing a partial graph, and an existing serving index is preserved.
`index_status` reports the latest physical indexing attempt after the first
recorded attempt, and does not add a `freshness` string. While that attempt is
failed or cancelled, the graph-answering tools attach a
`last_index_attempt_failed` notice so a rebuild that failed in the background
cannot go unnoticed. The notice does not claim the graph is stale. See
[Index resource limits](docs/INDEX_RESOURCE_LIMITS.md).

Important environment variables include:

| Variable | Purpose |
|---|---|
| `CBM_CACHE_DIR` | Override the local cache/index root. |
| `CBM_ALLOWED_ROOT` | Constrain permissible indexing roots. |
| `CBM_RUNTIME_DIR` | Override the secure local coordination rendezvous parent; the fix when the default coordination directory fails the permission check. |
| `CBM_WORKERS` | Override indexing worker count. |
| `CBM_LOG_LEVEL` | Control runtime logging. One-shot CLI and hook commands default to `warn`; the detached daemon and supervised index workers default to `info`. |

See [`docs/CONFIGURATION.md`](docs/CONFIGURATION.md) for the full reference.

## Architecture

The intended direction is:

```text
human shell ─┐
agent skill ─┼──> CLI / hooks ──> protocol-neutral operations ──> graph/index engine
agent hooks ─┘
```

The CLI-first fork changes how the inherited application is exposed and integrated. The daemon, supervised workers, watcher, UI, graph/index engine, and much of the underlying runtime architecture originate upstream in DeusData/codebase-memory-mcp. Fork-specific work should be understood as modifications around the product boundary, CLI/JSON surfaces, MCP removal, integration/install behavior, security tightening, and qualification—not original authorship of the upstream architecture.

## Build

The native production build is:

```sh
make -f Makefile.cbm cbm
```

or:

```sh
scripts/build.sh
```

The build remains C11-based and uses the existing vendored parser/storage dependencies. On
Debian or Ubuntu, install `build-essential` and `zlib1g-dev`. On openSUSE, install `gcc`,
`gcc-c++`, `make`, and `zlib-devel`.

Contributor checks have additional tools: `scripts/test.sh` requires `zip`,
`python3`, and `curl`; `scripts/lint.sh` requires `cppcheck`, `clang-format`,
and `clang-tidy`. CI uses `scripts/lint.sh --ci`, which skips `clang-tidy`.

## Security

Codebase Memory indexes source that the current account can read. Treat an allowed repository root as a real data-access boundary.

Key safeguards retained through the CLI migration include:

- human-controlled root enrollment;
- refusal of filesystem roots, broad system trees, home directories, and known credential directories as index roots;
- canonical cache/runtime paths and owner-private local coordination;
- exact-build/version-cohort admission;
- mutation locks around shared project state;
- supervised index workers with cancellation/resource controls;
- ownership-aware integration edits and removals.

See [`SECURITY.md`](SECURITY.md) and [`docs/SECURITY-DISCLOSURE.md`](docs/SECURITY-DISCLOSURE.md).

## Migration documents

- [`docs/internal/CLI_MIGRATION_STATUS.md`](docs/internal/CLI_MIGRATION_STATUS.md) — current port and qualification status.
- [`docs/RELEASE_QUALIFICATION_PLAN.md`](docs/RELEASE_QUALIFICATION_PLAN.md) — build, platform, benchmark, and release gates.
- [`docs/CLI_ONLY_MIGRATION_PLAN.md`](docs/CLI_ONLY_MIGRATION_PLAN.md) — historical rationale and scope of the MCP removal.

## License and upstream attribution

MIT. The root [`LICENSE`](LICENSE) preserves the upstream `Copyright (c) 2025 DeusData` notice. See [`UPSTREAM_ATTRIBUTION.md`](UPSTREAM_ATTRIBUTION.md) for the explicit distinction between inherited DeusData work and modifications made in this fork.

Uninstall keeps project indexes by default, including with `--yes`, `--no`, or noninteractive input. Use `--delete-indexes` to remove them explicitly; `--dry-run` previews the changes.
