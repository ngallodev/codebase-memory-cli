# Upstream sync 18 handoff

## Result

- Sync branch: `sync/upstream-18-20261227`
- Pinned upstream target: `59ae66b1d01db72c79cf8c28ccc3f8056aa6a1c5`
- Sync merge tip before this receipt: `f668f88db458f5b87879a069b593dc21c1eed064`
- `git merge-base --is-ancestor 59ae66b1d01db72c79cf8c28ccc3f8056aa6a1c5 HEAD`: passed.
- `git rev-list --left-right --count sync/upstream-18-20261227...upstream/main`: `636 0`. The sync branch has 636 commits beyond pinned upstream and is 0 commits behind it.
- Literal `git rev-list --left-right --count main...upstream/main`: `623 923`. `main` was not merged or changed by this sync. Its zero-behind goal must be completed by the later authorized merge to main.
- At receipt time, `main` and `origin/main` were `25c609bb665ebfd93ceee93c5437f1d87f9cedf4`; the pinned `upstream/main` was `59ae66b1d01db72c79cf8c28ccc3f8056aa6a1c5`.
- No push, PR, Jenkins job, or GitHub Actions run was performed. The main checkout working tree was not modified.

## Checkpoints

Commit counts are `git rev-list --count <prior sync tip>..<checkpoint upstream SHA>`. Each listed commit is a two-parent merge commit whose second parent is the stated upstream SHA.

| Checkpoint | Upstream SHA | Commits | Local merge commit |
|---|---|---:|---|
| 1 | `9ec3b66058351db57769bcbdc6bbea4491804562` | 25 | `79e936305a54632632b03efd42111d0a42c9f6b3` |
| 2 | `4d915fab53dbacd88653c633beb992db6e14c0cb` | 90 | `ddfe135ce15fb200932d5256bf06e694018406fe` |
| 3 | `69e9a74c9cd97ade8d2daaf03c1834fc4d555baf` | 37 | `8f4cbd7d0fb7d7c66c0d532a13bf126aa6f58c14` |
| 4 | `4adccdca5e0a9d03a48aeadff3a3fbf48b5232ff` | 41 | `81f29108211bdb2ba4d51137c3a4882b10398cfd` |
| 5 | `8e030eaa0a775a3221281ba501c46d60c4560625` | 27 | `63a20a39a0533b046a534c69193cc9cca0aad76c` |
| 6 | `1a70950e839b75cc02ce1490167326aab0df6f7b` | 48 | `c715f8b4373c0a2655f4c6bf5296e16df35d6a2f` |
| 7 | `458d784fd154f0a59413c47a3610afc509c23b97` | 68 | `8d6c64e3829f22b6cbc96ff8b263015db5eeb4bb` |
| 8 | `17f53058877ce0da06638d18851a90a53d07c3b9` | 78 | `4f6fafcc48a4006f684eecec2364885ed5668adf` |
| 9a | `eab0448c584c9683635d22e9635e496ba4ad6f27` | 14 | `30798fe3d4145c15ddb29a28e086678ca6c6f0af` |
| 9b | `3e73b1af33b20ae10410cd55ad948f93ace49d1b` | 50 | `72a67cde1444b5b190aaf715b176bc9b87fa1457` |
| 10 | `23d993e09095f34efa1c51b76ccae8f91e5a8a20` | 103 | `6adddccd5f3f2b62c12bade64059e19fbc98135b` |
| 11 | `8d02a19038e6b2d01341aa93e8874cbc628edc3d` | 104 | `b8eea30787e651366948a311865a6ac08d154ff2` |
| 12 | `11f43048caed931e009e428d4438ef2e860dfac7` | 90 | `17f382ced583ca5aab10d11c0e626757ee75eb29` |
| 13 | `29d5468d13d6765d393094c23f4eacec2f026f2e` | 44 | `94b0adf8fa17ca431bb55439846b89ec83506fe1` |
| 14 | `59ae66b1d01db72c79cf8c28ccc3f8056aa6a1c5` | 104 | `f668f88db458f5b87879a069b593dc21c1eed064` |

Checkpoint 13 conflicts: retained the CLI README and both MCP file deletions; retained the fork’s DOMPurify 3.5.1 package override and lock entry; kept `src/store/store.c` baseline at 345 and `src/ui/http_server.c` at 25. The new `cbm_store_vector_search` argument was adapted in `src/operations/search.c` with a null `tests_last` filter, preserving CLI semantic-search behavior and avoiding MCP-only response hints.

Checkpoint 14 conflicts: retained the CLI README and MCP deletions. Kept the fork’s CLI cache paths and command names in `docs/CONFIGURATION.md`, while adding upstream `public_paths` documentation. Combined the parallel import-barrel signature with the fork’s shared `cbm_def_file_doc` call and removed the duplicate upstream helper. Preserved both `operations/cross_repo.h` and upstream `foundation/log.h` includes, used upstream’s Java nested-class fixture, and kept the userconfig test cleanup with the new public-path test. Adapted the new import test’s reindex call from `cbm_mcp_handle_tool` to the existing CLI operation-host seam. A stale LSP codec fixture was updated from version 18 to 19 after the decoder began requiring 19.

For checkpoints 1–12, checkpoint-specific conflict notes were not present in the available handoff/log material. Their recorded two-parent merge commits preserve real ancestry; no conflict details are inferred here.

## Kept, adapted, and excluded upstream work

- Kept shared parser, extractor, graph/store, incremental-index, registry, Go/Python/Java/Kotlin, TypeScript import/export, route, parallel pipeline, and test changes from upstream PRs in this range, including integration PRs #3579, #3581, #3583, #3585, #3590, and #3594, and nested changes #3563, #3570, #3571, #3576, #3580, #3582, and #3584.
- Kept cross-repository `public_paths` resolution from `.codebase-memory.json`, with CLI docs and tests. Kept semantic-search/store correctness changes at the shared store layer. The CLI caller supplies the non-MCP filter behavior.
- Adapted MCP-specific reindexing in `tests/test_edge_imports.c` to `cbm_test_operation_execute` on the existing CLI test host. MCP-only unknown-keyword response hints were not added to CLI JSON output.
- Excluded upstream `src/mcp/mcp.c` and `tests/test_mcp.c` at checkpoints 13 and 14; both remain deleted. No MCP server, JSON-RPC transport, MCP tool registration, package, installer, or host-config feature was restored.
- Upstream PR #3583 proposed DOMPurify 3.5.0. The fork’s matching package and lock entries remain at 3.5.1.
- Checkpoints 13–14 update semantic index compatibility through version 91. The changes include re-export/barrel handling, wide-body fingerprints, C#/VB attribute stacks, and untyped JavaScript parameter inference. They use the existing semantic index rebuild path; no separate SQLite schema migration was identified in these checkpoints.
- No dedicated security-fix PR was identified in checkpoints 13–14. Jenkins-only CI policy files were retained; the policy checker passed at checkpoints 13 and 14.

## Build and test evidence

All claims below use captured command output from the stated checkpoint or final sync tip. Historical failed attempts are included where found; later passing targeted checks are listed separately.

| Checkpoint | Evidence |
|---|---|
| 1–2 | No checkpoint-specific build/test transcript was present in the available `/tmp/cbm-sync18-*` logs. |
| 3 | `scripts/test.sh` iteration suites `edge_types_probe go_lsp ts_lsp graph_buffer importance pipeline extraction daemon_ipc`: 1438 passed (`/tmp/cbm-sync18-check3-final.log`). |
| 4 | No checkpoint-specific test transcript was present in the available logs. |
| 5 | `scripts/test.sh --suites extraction,parse_coverage,cli,agent_clients`: 827 passed, 19 failed. Failures were in CLI install/uninstall activation tests; no claim of a clean checkpoint 5 gate. |
| 6 | Historical `scripts/test.sh --smart --tests cypher:cypher_apply_limit`: 0/1; expected 10 rows, observed 30. Final-tip rerun of the same focused test passed 1/1 (`/tmp/cbm-sync18-final-cypher.log`). |
| 7 | Historical `scripts/test.sh --smart --tests pipeline:pipeline_lsp_surface_decode_preserves_array_order_and_nulls`: failed because its fixture used stale codec v18. Final-tip rerun after changing the fixture to v19 passed 1/1 (`/tmp/cbm-sync18-checkpoint14-targeted.log`). |
| 8 | `scripts/test.sh` suite output: 1258 passed, 1 failed, 3 skipped. The failure was `userconfig_visualbasic_aliases` (`tests/test_userconfig.c:70`, fixture write assertion). The final checkpoint 14 focused `userconfig` suite passed as part of 450 tests. |
| 9a | No separate checkpoint 9a transcript was present. |
| 9b | `scripts/test.sh --suites pipeline,daemon_application,index_supervisor,index_policy,type_scope`: 355 passed (`/tmp/cbm-sync18-cp9b-focused-final3.log`). |
| 10 | `scripts/test.sh --suites daemon_application,daemon_runtime,daemon_bootstrap,pipeline,extraction,store_checkpoint,store_pragmas,platform,git_context,py_lsp,rust_lsp,go_lsp,c_lsp,lang_contract,parallel,index_policy,version_cohort`: 2129 passed. |
| 11 | Focused `scripts/test.sh --suites cli,daemon,pipeline,store_nodes`: 340 passed (`/tmp/cbm-sync18-cp11-focused-final.log`). A broader recorded run had 2588 passed, 13 failed, 1 skipped; failures were CLI activation lifecycle assertions, so it is not reported as a full pass. |
| 12 | `scripts/build-dev.sh` passed. The broader focused test attempt stopped on the stale codec-v18 fixture and a 64 KiB arena leak caused by that early assertion return. The codec test was separately rerun and passed 1/1 after its fixture update; checkpoint 14 updated it again to current v19. |
| 13 (`94b0adf8f`) | `python3 scripts/ci/check-github-actions-policy.py` passed. `umask 022; scripts/build-dev.sh` passed. `umask 022; scripts/test.sh --suites cli,daemon,pipeline,store_nodes`: 344 passed. |
| 14 (`f668f88db`) | Policy check passed. `umask 022; scripts/build-dev.sh` passed after adapting the shared file-doc helper. `umask 022; scripts/test.sh --smart --tests pipeline:pipeline_lsp_surface_decode_preserves_array_order_and_nulls`: 1 passed. Final `umask 022; scripts/test.sh --suites pipeline,edge_imports,cross_repo,userconfig,store_nodes`: 450 passed. An initial suite attempt failed on the stale v18 fixture; the corrected rerun passed. |

Recommended Jenkins `CBM_TEST_SUITES`: `cli,daemon,pipeline,edge_imports,cross_repo,userconfig,store_nodes`.

## Risks and open questions

- The sync branch is ready for review at merge tip `f668f88db`; `main` remains 923 commits behind pinned upstream by design. The orchestrator must merge the sync branch to main locally before the fork-main zero-behind count can become 0.
- Historical broader test runs at checkpoints 5, 8, and 11 reported CLI activation/userconfig failures. Later targeted results are recorded above, but those historical failures were not individually re-run against the final tree as one broad suite.
- Windows and macOS builds/tests were not run. Jenkins/release qualification remains unverified and was intentionally not triggered.
