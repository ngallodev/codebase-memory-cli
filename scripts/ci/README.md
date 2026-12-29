# scripts/ci/ — venue plumbing (single implementations)

These helpers share CI logic across Jenkins, local infrastructure, and the
manually dispatched GitHub workflows. See [CI policy](../../.github/CI_POLICY.md).
`release.yml` builds and verifies an explicitly tagged draft. It holds the
draft for external qualification by default. Registry publication is opt-in.
A verified Linux-only release can be published directly to GitHub as a prerelease.

| script | job | called by |
|---|---|---|
| `new-protected-temp-root.ps1` | Create the owner-stamped, inheritance-protected per-user TEMP root the daemon/install suites require (shared `/tmp` and default runner TEMP grant Authenticated-Users mutation rights, which the trust policy correctly refuses — running there produces security refusals, not signal). `-ProtectDir` stamps build dirs the same way. | `_test.yml`, `_soak.yml`, `vm-run-tests.sh` |
| `clean-test-residue.ps1` | Sweep `cbm-*` residue from the Windows VM and assert runner-like free disk (default 14 GB — the GitHub runner's SSD). Long-path `\\?\` fallback for the guard suites' adversarial trees; every removal VERIFIED (an earlier version counted attempts and reported 86 swept while 11 GB remained). BLOCKS below the floor: a disk that fills mid-run reads as a product bug. | `win.sh` before every build/run |
| `preflight-docker.sh` | Same idea for Colima/docker: prune runner-unlike residue, assert free space on the filesystem backing the docker data root (not the VM's `/`). Build cache + named volumes KEPT (the local analogue of actions/cache); `--deep` drops them. | `test-infrastructure/run.sh` |
| `check-glibc-compat.sh` | Run a linux binary in debian:bullseye (glibc 2.31) — the portable binary must start on old glibc. | `_smoke.yml` portable legs |
| `generate-sbom.py` | The release SPDX SBOM (vendored versions reviewable here, diffable by vendoring PRs — was inline YAML). | `release.yml` |
| `require-all-green.sh` | Validate job results against the selected lane set. | `tests/test_lane_gate_contract.sh` |
| `select-lanes.sh` | Map changed paths to test lanes and CodeQL scope. | `scripts/test-impact/replay-selector.sh`, `codeql-retrace-vendored.sh` |
| `windows-crash-dumps.sh` | Arm Windows Error Reporting minidumps for `test-runner.exe` and print dump diagnostics on failure; the probe is covered by `tests/test_windows_crash_dumps_contract.sh`. | `_test.yml` (manual/reusable workflow) |
| `verify-shard-union.sh` | Prove sharded test legs lost nothing: shard count agreement, indices 1..n, identical suite lists, union of slices == full list (was inline YAML). No manifests is green only when the lane selection holds no test leg. | `_test.yml` shard-completeness |
| `prepare-release-candidates.sh` | Strip one linker output into the target's single candidate form (stripped; the Windows binary carries a VERSIONINFO + manifest resource from `src/platform/windows/`, which strip keeps), finalize signatures, composition-check it without execution, and record its hash. | `_build.yml`, local artifact smoke |
| `stage-release-candidates.py` | Admit three candidate artifacts and three stripped binaries by default, or two and two for Linux-only releases, each artifact with exactly the stripped form, into the content-addressed VirusTotal scan set. | `_build.yml` |
| `select-release-candidates.py` | Apply the reviewed selection (policy `cbm-vt-candidate-selection-v3`: the stripped candidate ships if it is clean or a tolerated single-engine class, with no fallback form), or the explicit dry-run stripped default, and atomically copy one content-bound binary per target. | `_build.yml` |
| `verify-release-selection.py` | Recompute the selection policy and prove every executable member in the three CLI archives (two for Linux-only releases) equals its selected SHA-256. | `_build.yml`, `release.yml` final draft verification |
| `check-virustotal.sh` | Poll and validate the exact scan set, record engine coverage (never gated), apply policy `cbm-vt-candidate-selection-v3` (the narrow tolerance for a single Microsoft `!ml` or a single APEX `Malicious`; every other detection blocks), and emit content-bound results evidence naming every detecting engine. | `_build.yml`, `release.yml` surface scan |
| `validate-release-inputs.sh` | Reject unsafe release dispatch combinations. | `release.yml` preflight |
| `release-artifacts.sh` | List, checksum, and sign staged release artifacts and selection evidence. | `release.yml` |
| `retry-note.sh` | Report failed jobs from earlier attempts when an operator reruns a release. | `release.yml` draft notes |
| `soak-matrix.sh` | Select the Unix soak matrix for all platforms or Linux. | `_soak.yml` |
