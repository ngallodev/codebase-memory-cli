# Jenkins release rehearsal

`Jenkinsfile.release` runs the GitHub release path (`release.yml` ->
`_build.yml` -> `_smoke.yml` -> `_soak.yml` -> verify) on local hardware and
publishes nothing. It answers "would this commit release?" before the real
workflow is dispatched. Each stage calls the same scripts the workflows call;
the only substitutes are stash/unstash for checkout and artifact transfer, and
`scripts/ci/vt-submit.py` for the `ghaction-virustotal` step.

Targets rehearsed: `linux-amd64`, `linux-amd64-portable` (controller) and
`windows-amd64` (remote Windows agent).

## Setup

### a. Create the Windows node

Manage Jenkins > Nodes > New Node:

- Name `win-x64-01`, type Permanent Agent
- Remote root directory `C:\jenkins`
- Labels `windows-msys2-clang64`
- Number of executors `2`
- Launch method: Launch agent by connecting it to the controller (inbound
  agent), with "Use WebSocket" ticked

Save, then open the node page and copy the secret.

### b. Provision the Windows machine

On the Windows 10/11 x64 machine, from an elevated PowerShell:

```powershell
.\windows-agent-setup.ps1 -Secret <secret from the node page>
```

Optional: `-JenkinsUrl`, `-AgentName`, `-WorkDir`, `-TaskUser`. It installs
Temurin 21, MSYS2, PowerShell 7 and Node.js with winget, sets up the MSYS2
CLANG64 package set, downloads `agent.jar`, and registers a startup Scheduled
Task running the agent as a normal user (prompts for that user's password so it
runs while logged off). It is idempotent. The node should show online within a
minute. It prints a checklist; follow it, in particular keep Defender real-time
protection on with no exclusions and use Node 22.

### c. Add the VirusTotal credential

Manage Jenkins > Credentials > add a **Secret text** credential with id
`virustotal-api-key`. Only needed when `SCAN_VIRUSTOTAL` is on.

### d. Install the job

```bash
JENKINS_JOB_NAME=codebase-memory-cli-release-rehearsal scripts/jenkins-local-job.sh configure
```

`configure` also installs the post-commit hook unless
`JENKINS_INSTALL_POST_COMMIT_HOOK=0` is set; set it to 0 here, because the
rehearsal is long and should be started by hand. The job reads
`Jenkinsfile.release` from the local clone, branch `BRANCH` (default `main`).
Run it with "Build with Parameters".

The checked-in job XML is `scripts/jenkins-release-job.xml`; the separate
release-tooling job configuration is `scripts/jenkins-release-tooling-job.xml`.

Controller prerequisites (the pipeline checks them and fails clearly, it never
installs anything): gcc, g++, make, python3, jq, curl, file, zip, unzip, node 22
and npm, a usable docker (the old-glibc check runs `debian:bullseye-slim`),
static libc and zlib (`libc6-dev`, `zlib1g-dev`), and Go on `/usr/local/go/bin`
for the package-wrapper checks. `clamscan` is optional; without it the build is
marked UNSTABLE.

## Parameters

| Parameter | Default | Meaning |
| --- | --- | --- |
| `VERSION` | empty | Empty builds a dev version like the dry run. Otherwise it must be v-prefixed semver, the same check as `release.yml`. |
| `SCAN_VIRUSTOTAL` | on | Real VirusTotal gate. Off follows the dry-run `skip_virustotal` path: unscanned stripped candidates. |
| `SOAK_LEVEL` | quick | `quick` is the dry-run soak (10 minutes per leg, `quick` and `query-leak`). `none` skips soak. |
| `RUN_TESTS` | off | Runs the Linux test gate from `Jenkinsfile` and `scripts/test.sh` under MSYS2 before building. |
| `BRANCH` | main | Branch the job checks out. |

VirusTotal free API limits (4 requests per minute) apply: eight candidates of a
few hundred MB each take a while to upload and analyse. Uploads count against
the daily quota.

## Reading results

- The build description shows the revision, and per target the selected
  variant and the selection decision (VT policy outcome).
- The last console lines print `WOULD RELEASE` with any caveats, or
  `WOULD NOT RELEASE` if a stage failed. A run with `SCAN_VIRUSTOTAL`, soak or
  tests off still prints `WOULD RELEASE` but lists them under "Not exercised".
- Artifacts: `selection-evidence/` (candidate list, VT results,
  `release-selection.tsv`), `rehearsal-out/` (the three release containers,
  `checksums.txt`, `sbom.json`, soak metrics) and the verify-stage VT
  evidence under `binaries/`.
- The ClamAV or Defender scan not being able to run marks the build UNSTABLE,
  not failed.

## Not covered compared with GitHub

- ASan soak (`soak_level=full`).
- Build provenance attestations, cosign signing, tag/release creation, registry
  packages, external qualification, release notes. Nothing is published.
- CodeQL, the security workflow and lint (`release.yml` runs them in parallel);
  `RUN_TESTS` covers only the test phase, not `_test.yml`'s older-Ubuntu, arm,
  sanitizer-matrix and memwaste legs.
- ClamAV on the controller unless `clamscan` is installed; hosted-runner OS
  versions (Ubuntu 24.04, Windows Server) differ from this controller and
  agent, so byte-level toolchain output can differ.
- macOS is no longer released.
