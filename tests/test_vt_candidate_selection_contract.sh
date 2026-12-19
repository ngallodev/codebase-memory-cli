#!/usr/bin/env bash
# Contract: candidate staging, VT-policy selection, and final archive
# reconciliation form one content-bound fail-closed boundary.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FIX="$(mktemp -d "${TMPDIR:-/tmp}/cbm-vt-select.XXXXXX")"
trap 'rm -rf "$FIX"' EXIT

STAGE="$ROOT/scripts/ci/stage-release-candidates.py"
SELECT="$ROOT/scripts/ci/select-release-candidates.py"
VERIFY="$ROOT/scripts/ci/verify-release-selection.py"
for tool in "$STAGE" "$SELECT" "$VERIFY"; do
    [[ -x "$tool" ]] || { echo "FAIL: missing executable candidate-boundary tool: $tool" >&2; exit 1; }
done

python3 - "$ROOT" "$FIX" <<'PY'
from __future__ import annotations

import csv
import hashlib
import io
import itertools
import os
import pathlib
import random
import shutil
import stat
import subprocess
import sys
import tarfile
import zipfile

root = pathlib.Path(sys.argv[1])
fix = pathlib.Path(sys.argv[2])
stage_tool = root / "scripts/ci/stage-release-candidates.py"
select_tool = root / "scripts/ci/select-release-candidates.py"
verify_tool = root / "scripts/ci/verify-release-selection.py"

TARGETS = (
    "linux-amd64", "linux-amd64-portable", "darwin-amd64", "darwin-arm64",
    "windows-amd64",
)
# The selection TSV keeps one column group per historical form; every product
# has only the stripped form, so the other groups stay empty.
VARIANTS = ("unstripped", "debug-stripped", "locals-stripped", "stripped")
# One candidate form per target (policy cbm-vt-candidate-selection-v3): the
# stripped binary is the only form scanned and shipped, with no fallback.
FORMS = {
    "linux": ("stripped",),
    "darwin": ("stripped",),
    "windows": ("stripped",),
}


def target_variants(target: str) -> tuple[str, ...]:
    return FORMS[target.split("-", 1)[0]]


CANDIDATE_COUNT = sum(len(target_variants(target)) for target in TARGETS)
FIELDS = (
    "target", "variant", "relative_path", "source_sha256", "pre_sign_sha256",
    "sha256", "size", "format", "architecture", "linkage", "transform",
    "signature", "strip_tool", "strip_version", "pair_verification",
)
RESULT_FIELDS = (
    "scan_path", "sha256", "size", "association_count", "completed_engines",
    "total_engines", "malicious", "suspicious", "analysis_id",
    "microsoft_category", "microsoft_result", "policy_classification",
    "microsoft_engine_version", "microsoft_engine_update", "virustotal_url",
    "detections",
)
ARCHIVES = tuple(
    f"codebase-memory-cli-{target}.tar.gz"
    for target in TARGETS if not target.startswith("windows-")
) + tuple(
    f"codebase-memory-cli-{target}.zip"
    for target in TARGETS if target.startswith("windows-")
)


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def run(*argv: object) -> subprocess.CompletedProcess[str]:
    return subprocess.run([sys.executable, *(str(item) for item in argv)],
                          text=True, capture_output=True)


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def manifest(path: pathlib.Path) -> tuple[dict[str, str], list[dict[str, str]]]:
    lines = path.read_text(encoding="utf-8").splitlines()
    marker = lines[0]
    metadata: dict[str, str] = {}
    cursor = 1
    while cursor < len(lines) and lines[cursor].startswith("# "):
        key, separator, value = lines[cursor][2:].partition("=")
        require(bool(separator), f"malformed metadata in {path}")
        metadata[key] = value
        cursor += 1
    return {"marker": marker, **metadata}, list(csv.DictReader(lines[cursor:], delimiter="\t"))


def write_tsv(path: pathlib.Path, marker: str, metadata: dict[str, object],
              fields: tuple[str, ...], rows: list[dict[str, object]]) -> None:
    with path.open("w", encoding="utf-8", newline="") as handle:
        handle.write(f"# {marker}\n")
        for key, value in metadata.items():
            handle.write(f"# {key}={value}\n")
        writer = csv.DictWriter(handle, fieldnames=fields, delimiter="\t", lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def candidate_bytes(target: str, variant: str) -> bytes:
    linked = f"codebase-memory-cli:{target}:same-linker-output\n".encode()
    suffix = {
        "unstripped": b"debug-and-local-symbols\n",
        "stripped": b"stripped\n",
    }[variant]
    return linked + suffix


def make_artifacts(directory: pathlib.Path, *, reverse: bool = False) -> dict[tuple[str, str], bytes]:
    objects: dict[tuple[str, str], bytes] = {}
    targets = list(reversed(TARGETS)) if reverse else list(TARGETS)
    for index, target in enumerate(targets):
        artifact = directory / f"download-{index:02d}" / "nested" / target
        artifact.mkdir(parents=True)
        rows = []
        # The linker output, which is never published as a candidate.
        source_hash = digest(candidate_bytes(target, "unstripped"))
        for variant in target_variants(target):
            name = "codebase-memory-cli.exe" if target.startswith("windows-") else "codebase-memory-cli"
            data = candidate_bytes(target, variant)
            objects[target, variant] = data
            path = artifact / variant / name
            path.parent.mkdir()
            path.write_bytes(data)
            path.chmod(0o500)
            rows.append({
                "target": target,
                "variant": variant,
                "relative_path": f"{variant}/{name}",
                "source_sha256": source_hash,
                "pre_sign_sha256": digest(data),
                "sha256": digest(data),
                "size": len(data),
                "format": "pe" if target.startswith("windows-") else "macho" if target.startswith("darwin-") else "elf",
                "architecture": target.split("-")[1],
                "linkage": "portable" if target.endswith("-portable") else "dynamic" if target.startswith("linux-") else "native",
                "transform": "strip",
                "signature": "adhoc-verified" if target.startswith("darwin-") else "not-applicable",
                "strip_tool": "contract-strip",
                "strip_version": "1.0",
                "pair_verification": "same-linker-output-v1",
            })
        write_tsv(artifact / "candidate-provenance.tsv",
                  "cbm-release-candidate-provenance-v1", {}, FIELDS, rows)
        # Required target-bound notice adjacent to each downloaded artifact.
        (artifact / "THIRD_PARTY_NOTICES.md").write_text(
            f"third-party notice for {target}\n", encoding="utf-8")
    return objects


def invoke_stage(source: pathlib.Path, output: pathlib.Path) -> subprocess.CompletedProcess[str]:
    return run(stage_tool, source, output, "--expect-targets", len(TARGETS), "--expect-candidates", CANDIDATE_COUNT)


artifacts = fix / "artifacts"
candidate_data = make_artifacts(artifacts)
staged = fix / "scan"
result = invoke_stage(artifacts, staged)
require(result.returncode == 0, f"valid 5-target candidate set rejected: {result.stdout}{result.stderr}")
require(sorted(path.name for path in staged.iterdir()) ==
        ["associations.tsv", "candidates.tsv", "notices", "objects", "scan-set.tsv"],
        "stager output is not the exact atomic bundle")

cmeta, candidates = manifest(staged / "candidates.tsv")
require(cmeta["marker"] == "# cbm-release-candidates-v1", "candidate marker changed")
require(CANDIDATE_COUNT == 5, "fixture form set drifted from one candidate per target")
require(cmeta.get("targets") == "5" and cmeta.get("candidates") == "5", "candidate counts not bound")
require([(row["target"], row["variant"]) for row in candidates] ==
        [(target, "stripped") for target in TARGETS],
        "candidate rows are not one stripped row per target in canonical order")
require(not any(row["target"].endswith("-arm64") and not row["target"].startswith("darwin-")
                for row in candidates), "an arm64 Linux or Windows candidate was staged")
for target in TARGETS:
    notice = staged / "notices" / target / "THIRD_PARTY_NOTICES.md"
    require(notice.read_text(encoding="utf-8") == f"third-party notice for {target}\n",
            f"wrong/missing target notice: {target}")

# Discovery/row order must not affect any staged manifest bytes.
reverse_artifacts = fix / "reverse-artifacts"
make_artifacts(reverse_artifacts, reverse=True)
reverse_stage = fix / "reverse-scan"
result = invoke_stage(reverse_artifacts, reverse_stage)
require(result.returncode == 0, f"reverse-order artifact set rejected: {result.stdout}{result.stderr}")
for name in ("candidates.tsv", "scan-set.tsv", "associations.tsv"):
    require((staged / name).read_bytes() == (reverse_stage / name).read_bytes(),
            f"{name} depends on discovery/row order")


def expect_stage_failure(label: str, mutate) -> None:
    case = fix / f"bad-stage-{label}"
    shutil.copytree(artifacts, case, symlinks=True)
    mutate(case)
    out = fix / f"bad-stage-out-{label}"
    result = invoke_stage(case, out)
    require(result.returncode != 0, f"stager accepted {label}")
    require(not out.exists(), f"failed stage {label} published a partial output")


def provenance_paths(root_path: pathlib.Path) -> list[pathlib.Path]:
    return sorted(root_path.rglob("candidate-provenance.tsv"))


expect_stage_failure("missing", lambda path: provenance_paths(path)[0].unlink())
expect_stage_failure("surplus", lambda path: shutil.copytree(
    provenance_paths(path)[0].parent, path / "ninth" / "nested" / "extra"))


def replace_candidate_with_symlink(path: pathlib.Path) -> None:
    provenances = provenance_paths(path)
    binary = next(provenances[0].parent.glob("stripped/*"))
    # Windows maps the fixture's read-only mode to FILE_ATTRIBUTE_READONLY,
    # which must be cleared before unlink; Unix only needs a writable parent.
    binary.chmod(0o700)
    binary.unlink()
    target = provenances[1].parent / "stripped" / (
        "codebase-memory-cli.exe" if "windows" in str(provenances[1])
        else "codebase-memory-cli"
    )
    binary.symlink_to(target)


expect_stage_failure("symlink", replace_candidate_with_symlink)


def tamper_candidate(path: pathlib.Path) -> None:
    candidate = next(provenance_paths(path)[0].parent.glob("stripped/*"))
    candidate.chmod(0o700)
    candidate.write_bytes(b"tampered")


expect_stage_failure("tamper", tamper_candidate)


def target_provenance(path: pathlib.Path, target: str) -> pathlib.Path:
    return next(p for p in provenance_paths(path) if manifest(p)[1][0]["target"] == target)


def add_extra_form(path: pathlib.Path, target: str, variant: str, *,
                   with_binary: bool = True, with_row: bool = True) -> None:
    # A form the product must not have. With its row and binary it is a
    # well-formed extra candidate; with only the row (a phantom) the artifact
    # inventory still matches; with only the binary the inventory does not.
    # The one-form set rejects each.
    provenance = target_provenance(path, target)
    meta, rows = manifest(provenance)
    data = candidate_bytes(target, "unstripped")
    name = "codebase-memory-cli.exe" if target.startswith("windows-") else "codebase-memory-cli"
    if with_binary:
        binary = provenance.parent / variant / name
        binary.parent.mkdir()
        binary.write_bytes(data)
    if with_row:
        extra = dict(rows[0], variant=variant, relative_path=f"{variant}/{name}",
                     pre_sign_sha256=digest(data), sha256=digest(data), size=len(data),
                     transform={"unstripped": "copy", "debug-stripped": "strip-debug",
                                "locals-stripped": "strip-locals"}[variant])
        provenance.chmod(0o600)
        write_tsv(provenance, meta["marker"][2:], {}, FIELDS, [extra, *rows])


for extra_target, extra_variant in (("linux-amd64", "unstripped"),
                                    ("linux-amd64-portable", "debug-stripped"),
                                    ("windows-amd64", "unstripped"),
                                    ("darwin-arm64", "locals-stripped")):
    expect_stage_failure(f"extra-{extra_target}-{extra_variant}",
                         lambda path, t=extra_target, v=extra_variant: add_extra_form(path, t, v))
    expect_stage_failure(f"phantom-{extra_target}-{extra_variant}",
                         lambda path, t=extra_target, v=extra_variant: add_extra_form(
                             path, t, v, with_binary=False))
    expect_stage_failure(f"unlisted-{extra_target}-{extra_variant}",
                         lambda path, t=extra_target, v=extra_variant: add_extra_form(
                             path, t, v, with_row=False))


def result_rows(classifications: dict[tuple[str, str], str], *, shuffle: bool = False) -> list[dict[str, object]]:
    rows = []
    for row in candidates:
        classification = classifications[row["target"], row["variant"]]
        clean = classification == "clean"
        microsoft_flag = classification == "microsoft-ml"
        detections = ""
        if classification == "apex-ml":
            detections = "APEX|malicious|Malicious|6.849|20261204"
        elif microsoft_flag:
            detections = "Microsoft|malicious|Trojan:Win32/Wacatac.B!ml|1.1.1|20260813"
        elif classification == "isolated":
            # The retired single-engine class; the selector must refuse it.
            detections = "OtherAV|malicious|Malicious|1|20261204"
        rows.append({
            "scan_path": row["scan_path"], "sha256": row["sha256"], "size": row["size"],
            "association_count": 1, "completed_engines": 71, "total_engines": 71,
            "malicious": 0 if clean else 1, "suspicious": 0,
            "analysis_id": "analysis-" + row["sha256"][:24],
            "microsoft_category": "malicious" if microsoft_flag else "undetected",
            "microsoft_result": "Trojan:Win32/Wacatac.B!ml" if microsoft_flag else "",
            "policy_classification": classification,
            "microsoft_engine_version": "1.1.1", "microsoft_engine_update": "20260813",
            "virustotal_url": "https://www.virustotal.com/gui/file/" + row["sha256"] + "/detection",
            "detections": detections,
        })
    if shuffle:
        random.Random(8675309).shuffle(rows)
    return rows


def write_results(path: pathlib.Path, rows: list[dict[str, object]]) -> None:
    write_tsv(path, "cbm-virustotal-results-v3", {
        "scan_objects": len(rows), "associations": len(rows), "min_engines_policy": 50,
        "min_completed_engines": 71, "max_completed_engines": 71,
    }, RESULT_FIELDS, rows)


# One stripped candidate per product, three tolerated classifications (clean,
# microsoft-ml, apex-ml). Round 0 is all clean (the selection the negative
# checks below build on); rounds 1-3 rotate the classes across the targets so
# every product is exercised with every class.
TOLERATED = ("clean", "microsoft-ml", "apex-ml")
TRUTH_ROUNDS = 1 + len(TOLERATED)


def round_keys(round_index: int) -> dict[str, str]:
    if round_index == 0:
        return {target: "clean" for target in TARGETS}
    return {target: TOLERATED[(round_index - 1 + position) % len(TOLERATED)]
            for position, target in enumerate(TARGETS)}


covered = {target: set() for target in TARGETS}
for round_index in range(TRUTH_ROUNDS):
    for target, key in round_keys(round_index).items():
        covered[target].add(key)
require(all(covered[target] == set(TOLERATED) for target in TARGETS),
        "the truth-table rounds do not cover every class for every product")


def expected_choice(target: str, key: str) -> tuple[str, str]:
    """Return (selected_variant, decision): the stripped form ships as-is."""
    return "stripped", {
        "clean": "stripped-preferred",
        "microsoft-ml": "stripped-all-candidates-microsoft-ml",
        "apex-ml": "stripped-all-candidates-tolerated-ml",
    }[key]


# The oracle is pinned to literal decisions, so it cannot drift together with
# the selector it checks.
for oracle_target, oracle_key, oracle_want in (
    ("darwin-arm64", "microsoft-ml", ("stripped", "stripped-all-candidates-microsoft-ml")),
    ("windows-amd64", "apex-ml", ("stripped", "stripped-all-candidates-tolerated-ml")),
    ("linux-amd64", "clean", ("stripped", "stripped-preferred")),
    ("linux-amd64-portable", "microsoft-ml", ("stripped", "stripped-all-candidates-microsoft-ml")),
):
    require(expected_choice(oracle_target, oracle_key) == oracle_want,
            f"truth-table oracle drifted for {oracle_target} {oracle_key}")


def selection_rows(directory: pathlib.Path) -> tuple[dict[str, str], list[dict[str, str]]]:
    return manifest(directory / "release-selection.tsv")


EVIDENCE_SUFFIXES = ("sha256", "scan_path", "classification", "analysis_id", "virustotal_url")


def build_containers(directory: pathlib.Path, rows: list[dict[str, str]]) -> dict[str, bytes]:
    """All CLI archives carrying exactly each target's selected bytes."""
    payload = {row["target"]: candidate_data[row["target"], row["selected_variant"]] for row in rows}
    for name in ARCHIVES:
        target = next(target for target in TARGETS if name.startswith(f"codebase-memory-cli-{target}."))
        destination = directory / target / "archive" / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        binary_name = "codebase-memory-cli.exe" if target.startswith("windows-") else "codebase-memory-cli"
        member = binary_name
        if name.endswith(".zip"):
            with zipfile.ZipFile(destination, "w") as handle:
                info = zipfile.ZipInfo(member)
                info.create_system = 3
                permissions = 0o755 if not target.startswith("windows-") else 0o644
                info.external_attr = (stat.S_IFREG | permissions) << 16
                handle.writestr(info, payload[target])
        else:
            with tarfile.open(destination, "w:gz") as handle:
                info = tarfile.TarInfo(member)
                info.size = len(payload[target])
                info.mode = 0o755
                handle.addfile(info, io.BytesIO(payload[target]))
    return payload


# Exhaustive truth table, one selector run per round, each reconciled by the
# verifier against its own archives: the verifier re-derives the policy,
# so it must agree with the selector on EVERY combination. Round 0 (every
# product is clean) is the selection the negative
# checks below build on.
for round_index in range(TRUTH_ROUNDS):
    keys = round_keys(round_index)
    round_classes: dict[tuple[str, str], str] = {}
    for target, key in keys.items():
        round_classes[target, "stripped"] = key
    results_file = fix / f"vt-results-{round_index}.tsv"
    write_results(results_file, result_rows(round_classes, shuffle=True))
    out = fix / ("selected" if round_index == 0 else f"selected-round-{round_index}")
    result = run(select_tool, "--candidates", staged / "candidates.tsv",
                 "--objects-dir", staged / "objects", "--out-dir", out,
                 "--results", results_file)
    require(result.returncode == 0,
            f"valid truth-table round {round_index} rejected: {result.stdout}{result.stderr}")
    smeta, round_rows = selection_rows(out)
    require(smeta["marker"] == "# cbm-release-selection-v2", "selection marker changed")
    require(smeta.get("policy") == "virustotal-v3", "scanned selection policy not recorded")
    require(smeta.get("candidates") == str(CANDIDATE_COUNT), "selection candidate count not bound")
    require([row["target"] for row in round_rows] == list(TARGETS), "selection order is not canonical")
    for row in round_rows:
        target = row["target"]
        want_variant, want_decision = expected_choice(target, keys[target])
        require(row["selected_variant"] == want_variant,
                f"round {round_index}: truth-table decision wrong for {target} {keys[target]}")
        require(row["decision"] == want_decision,
                f"round {round_index}: decision reason wrong for {target}: {row['decision']!r}")
        chosen = next(c for c in candidates if c["target"] == target and c["variant"] == want_variant)
        path = out / "selected" / target / ("codebase-memory-cli.exe" if target.startswith("windows-") else "codebase-memory-cli")
        require(path.read_bytes() == candidate_data[target, want_variant], f"wrong selected bytes for {target}")
        require(row["selected_sha256"] == chosen["sha256"], f"selection hash wrong for {target}")
        for variant in VARIANTS:
            cells = [row[f"{variant.replace('-', '_')}_{suffix}"] for suffix in EVIDENCE_SUFFIXES]
            if variant in target_variants(target):
                require(all(cells), f"{target} {variant}: evidence cells missing")
                require(cells[2] == round_classes[target, variant],
                        f"{target} {variant}: classification not carried into the evidence")
            else:
                require(not any(cells), f"{target} has evidence for a form it does not have: {variant}")
    round_archives = fix / ("containers" if round_index == 0 else f"containers-round-{round_index}")
    round_payload = build_containers(round_archives, round_rows)
    result = run(verify_tool, "--selection", out / "release-selection.tsv",
                 "--archive-dir", round_archives)
    require(result.returncode == 0,
            f"round {round_index}: exact canonical containers rejected: {result.stdout}{result.stderr}")
    if round_index == 0:
        selected, selections, classes, first_keys = out, round_rows, round_classes, keys
        archives, archive_for = round_archives, round_payload

# Same logical results in canonical/reverse order produce identical evidence.
ordered_results = fix / "ordered-results.tsv"
write_results(ordered_results, result_rows(classes, shuffle=False))
selected_ordered = fix / "selected-ordered"
result = run(select_tool, "--candidates", staged / "candidates.tsv",
             "--objects-dir", staged / "objects", "--out-dir", selected_ordered,
             "--results", ordered_results)
require(result.returncode == 0, "canonical-order results unexpectedly rejected")
require((selected / "release-selection.tsv").read_bytes() ==
        (selected_ordered / "release-selection.tsv").read_bytes(),
        "selection evidence depends on VT result row order")

# Default policy is explicit dry-run evidence, not a fake clean result.
defaulted = fix / "default-selected"
result = run(select_tool, "--candidates", staged / "candidates.tsv",
             "--objects-dir", staged / "objects", "--out-dir", defaulted,
             "--default-stripped")
require(result.returncode == 0, f"default-stripped dry-run rejected: {result.stdout}{result.stderr}")
dmeta, drows = selection_rows(defaulted)
require(dmeta.get("policy") == "unscanned-dry-run", "default policy is not visibly marked unscanned")
require(all(row["selected_variant"] == "stripped" and
            all(row[f"{variant.replace('-', '_')}_classification"] ==
                ("unscanned-dry-run" if variant in target_variants(row["target"]) else "")
                for variant in VARIANTS)
            for row in drows),
        "default policy does not bind every target to visibly unscanned stripped bytes")


def expect_select_failure(label: str, mutate) -> None:
    rows = result_rows({key: "clean" for key in candidate_data})
    mutate(rows)
    evidence = fix / f"bad-results-{label}.tsv"
    write_results(evidence, rows)
    out = fix / f"bad-selected-{label}"
    result = run(select_tool, "--candidates", staged / "candidates.tsv",
                 "--objects-dir", staged / "objects", "--out-dir", out,
                 "--results", evidence)
    require(result.returncode != 0, f"selector accepted {label}")
    require(not out.exists(), f"failed selection {label} published partial output")


expect_select_failure("hard", lambda rows: rows[0].update(policy_classification="hard"))
def apex_ml_row(rows, **updates):
    rows[0].update(malicious=1, policy_classification="apex-ml", microsoft_category="undetected",
                   microsoft_result="", detections="APEX|malicious|Malicious|6.849|20261204")
    rows[0].update(updates)


# A well-formed apex-ml row is accepted; every contradiction of the exact class is not.
apex_ok_rows = result_rows({key: "clean" for key in candidate_data})
apex_ml_row(apex_ok_rows)
apex_ok = fix / "apex-ok-results.tsv"
write_results(apex_ok, apex_ok_rows)
result = run(select_tool, "--candidates", staged / "candidates.tsv",
             "--objects-dir", staged / "objects", "--out-dir", fix / "apex-ok-selected",
             "--results", apex_ok)
require(result.returncode == 0, f"a coherent apex-ml row must be accepted: {result.stdout}{result.stderr}")
expect_select_failure("apex-named-label", lambda rows: apex_ml_row(
    rows, detections="APEX|malicious|Win32.Named|6.849|20261204"))
expect_select_failure("apex-other-engine", lambda rows: apex_ml_row(
    rows, detections="OtherAV|malicious|Malicious|6.849|20261204"))
expect_select_failure("apex-suspicious", lambda rows: apex_ml_row(rows, suspicious=1))
expect_select_failure("apex-plus-microsoft", lambda rows: apex_ml_row(
    rows, microsoft_category="malicious", microsoft_result="Trojan:Win32/Wacatac.B!ml"))
expect_select_failure("apex-two-detections", lambda rows: apex_ml_row(
    rows, malicious=2,
    detections="APEX|malicious|Malicious|6.849|20261204;OtherAV|malicious|Generic|1|20261204"))
expect_select_failure("incoherent-coverage", lambda rows: rows[0].update(total_engines=49))
expect_select_failure("missing", lambda rows: rows.pop())
expect_select_failure("surplus", lambda rows: rows.append(dict(rows[0], analysis_id="extra-analysis")))
expect_select_failure("tampered-hash", lambda rows: rows[0].update(sha256="0" * 64))
expect_select_failure("cross-target", lambda rows: (
    rows[0].update(scan_path=rows[2]["scan_path"], sha256=rows[2]["sha256"], size=rows[2]["size"]),
    rows[2].update(scan_path=candidates[0]["scan_path"], sha256=candidates[0]["sha256"], size=candidates[0]["size"]),
))

# Policy cbm-vt-candidate-selection-v3: the "isolated" single-engine class is
# retired. It relied on clean sibling forms, which no longer exist, so a result
# row carrying it (with or without the old evidence column) blocks selection,
# and so does any other flagged classification: there is no fallback form.
expect_select_failure("isolated-class", lambda rows: rows[0].update(
    malicious=1, policy_classification="isolated", detections="OtherAV|malicious|Malicious|1|20261204"))
expect_select_failure("unknown-class", lambda rows: rows[0].update(policy_classification="isolated-sibling"))
retired_column = fix / "retired-column-results.tsv"
write_tsv(retired_column, "cbm-virustotal-results-v3", {
    "scan_objects": len(candidates), "associations": len(candidates), "min_engines_policy": 50,
    "min_completed_engines": 71, "max_completed_engines": 71,
}, (*RESULT_FIELDS, "isolated_evidence"),
    [dict(row, isolated_evidence="") for row in result_rows({key: "clean" for key in candidate_data})])
result = run(select_tool, "--candidates", staged / "candidates.tsv",
             "--objects-dir", staged / "objects", "--out-dir", fix / "retired-column-selected",
             "--results", retired_column)
require(result.returncode != 0, "selector accepted a results file with the retired isolated_evidence column")
# A flagged stripped candidate that is not a tolerated class never ships, whatever
# the other products say.
for flagged_label, flagged_updates in (
    ("two-engines", {"malicious": 2, "policy_classification": "hard",
                     "detections": "OtherAV|malicious|Generic|1|20261204;APEX|malicious|Malicious|6.849|20261204"}),
    ("suspicious", {"suspicious": 1, "policy_classification": "hard"}),
):
    expect_select_failure(f"flagged-{flagged_label}", lambda rows, u=flagged_updates: rows[0].update(u))

# The canonical CLI archives of every truth-table round were reconciled by
# the verifier above; round 0's (`archives`) are the base for the negatives.


def expect_verify_failure(label: str, mutate) -> None:
    case = fix / f"bad-containers-{label}"
    shutil.copytree(archives, case)
    mutate(case)
    result = run(verify_tool, "--selection", selected / "release-selection.tsv",
                 "--archive-dir", case)
    require(result.returncode != 0, f"archive verifier accepted {label}")


expect_verify_failure("missing", lambda path: next(path.rglob("codebase-memory-cli-linux-amd64.tar.gz")).unlink())


# The verifier re-derives the policy from the selection alone. These rewrite
# the round-0 truth-table selection (whose containers are the ones built
# above) on an all-clean product, so the ONLY thing that differs is the
# rewritten cells.
for clean_target in TARGETS:
    require(first_keys[clean_target] == "clean",
            f"round 0 must leave {clean_target} clean for the verifier rewrites")


def verify_rewritten(label: str, target: str, rewrite) -> subprocess.CompletedProcess:
    source = selected / "release-selection.tsv"
    lines = source.read_text().splitlines(keepends=True)
    header_index = next(i for i, line in enumerate(lines) if line.startswith("target\t"))
    header = lines[header_index].rstrip("\n").split("\t")
    rows = [dict(zip(header, line.rstrip("\n").split("\t"))) for line in lines[header_index + 1:]]
    rewrite(next(row for row in rows if row["target"] == target))
    rewritten = fix / f"selection-{label}.tsv"
    rewritten.write_text("".join(lines[:header_index + 1]) +
                         "".join("\t".join(row[field] for field in header) + "\n" for row in rows))
    return run(verify_tool, "--selection", rewritten, "--archive-dir", archives)


result = verify_rewritten("control", "linux-amd64", lambda row: None)
require(result.returncode == 0, f"the unmodified selection must verify: {result.stdout}{result.stderr}")
for rewrite_target in TARGETS:
    result = verify_rewritten(f"ships-isolated-{rewrite_target}", rewrite_target,
                              lambda row: row.update(stripped_classification="isolated"))
    require(result.returncode != 0 and "hard classification" in result.stderr,
            f"a selection shipping an isolated form must be rejected: {result.stdout}{result.stderr}")
    result = verify_rewritten(f"ships-hard-{rewrite_target}", rewrite_target,
                              lambda row: row.update(stripped_classification="hard"))
    require(result.returncode != 0 and "hard classification" in result.stderr,
            f"a selection shipping a hard form must be rejected: {result.stdout}{result.stderr}")
    # The classification says the shipped candidate is flagged, but the recorded
    # decision still claims it was clean: the truth table must catch it.
    result = verify_rewritten(f"flag-without-decision-{rewrite_target}", rewrite_target,
                              lambda row: row.update(stripped_classification="microsoft-ml"))
    require(result.returncode != 0 and "contradicts the policy truth table" in result.stderr,
            f"a flagged candidate under a clean decision must be rejected: {result.stdout}{result.stderr}")
    result = verify_rewritten(f"stripped-evidence-missing-{rewrite_target}", rewrite_target,
                              lambda row: row.update(**{f"stripped_{suffix}": "" for suffix in EVIDENCE_SUFFIXES}))
    require(result.returncode != 0,
            f"a selection without stripped evidence must be rejected: {result.stdout}{result.stderr}")
for extra_variant in ("unstripped", "debug_stripped", "locals_stripped"):
    result = verify_rewritten(f"extra-form-{extra_variant}", "linux-amd64",
                              lambda row, v=extra_variant: row.update(**{f"{v}_classification": "clean"}))
    require(result.returncode != 0 and "evidence for a form" in result.stderr,
            f"evidence for a form the product does not have must be rejected: {result.stdout}{result.stderr}")
expect_verify_failure("surplus", lambda path: (path / "surplus.zip").write_bytes(b"not allowed"))


def mutate_zip(path: pathlib.Path) -> None:
    archive = next(path.rglob("codebase-memory-cli-windows-amd64.zip"))
    with zipfile.ZipFile(archive, "w") as handle:
        handle.writestr("codebase-memory-cli.exe", b"mutated-selected-binary")


expect_verify_failure("mutation", mutate_zip)


def remove_unix_executable_mode(path: pathlib.Path) -> None:
    archive = next(path.rglob("codebase-memory-cli-darwin-arm64.tar.gz"))
    with tarfile.open(archive, "r:gz") as handle:
        entries = [(member, handle.extractfile(member).read()) for member in handle.getmembers()]
    with tarfile.open(archive, "w:gz") as handle:
        for member, payload in entries:
            member.mode = 0o644 if member.name == "codebase-memory-cli" else member.mode
            member.size = len(payload)
            handle.addfile(member, io.BytesIO(payload))


expect_verify_failure("unix-executable-mode", remove_unix_executable_mode)


def wrong_target(path: pathlib.Path) -> None:
    archive = next(path.rglob("codebase-memory-cli-linux-amd64.tar.gz"))
    with tarfile.open(archive, "w:gz") as handle:
        data = archive_for["linux-amd64-portable"]
        info = tarfile.TarInfo("codebase-memory-cli")
        info.size = len(data)
        handle.addfile(info, io.BytesIO(data))


expect_verify_failure("wrong-target", wrong_target)

# ── Linux-only target set (--targets) ───────────────────────────────────────
# The default (all five) is pinned above. The Linux prerelease route narrows
# every stage to the two Linux targets; each tool must keep full strictness for
# that set and reject anything that is not a canonical-order subset.
LINUX = TARGETS[:2]
LINUX_CSV = ",".join(LINUX)
for tool in (stage_tool, select_tool, verify_tool):
    for label, bad in (("empty", ""), ("unknown", "linux-amd64,plan9-amd64"),
                       ("out-of-order", "linux-amd64-portable,linux-amd64"),
                       ("retired-linux-arm64", "linux-arm64,linux-amd64-portable"),
                       ("retired-windows-arm64", "linux-amd64,windows-arm64"),
                       ("duplicate", "linux-amd64,linux-amd64"),
                       ("trailing-comma", "linux-amd64,")):
        probe = [tool, "--targets", bad]
        if tool is stage_tool:
            probe += [fix / "none", fix / "none-out", "--expect-targets", 1, "--expect-candidates", 3]
        elif tool is select_tool:
            probe += ["--candidates", staged / "candidates.tsv", "--objects-dir", staged / "objects",
                      "--out-dir", fix / "never-selected", "--default-stripped"]
        else:
            probe += ["--selection", selected / "release-selection.tsv", "--archive-dir", archives]
        result = run(*probe)
        require(result.returncode != 0, f"{tool.name} accepted --targets that is {label}")
        require("--targets" in result.stderr or "targets" in result.stderr,
                f"{tool.name} rejected {label} --targets without naming it: {result.stderr[-200:]}")

linux_artifacts = fix / "linux-artifacts"
shutil.copytree(artifacts, linux_artifacts, symlinks=True)
for provenance in provenance_paths(linux_artifacts):
    if not provenance.parent.name.startswith("linux-"):
        # Copied candidate modes become FILE_ATTRIBUTE_READONLY on Windows.
        for candidate in provenance.parent.rglob("*"):
            if candidate.is_file() and not candidate.is_symlink():
                candidate.chmod(0o700)
        shutil.rmtree(provenance.parent)
# Counts are bound to the chosen set: 2 targets / 2 candidates, never 5 / 5.
result = run(stage_tool, linux_artifacts, fix / "linux-bad-count", "--targets", LINUX_CSV,
             "--expect-targets", 5, "--expect-candidates", 5)
require(result.returncode != 0, "stager accepted 5/5 counts for the linux set")
result = run(stage_tool, linux_artifacts, fix / "linux-no-targets", "--expect-targets", 2,
             "--expect-candidates", 2)
require(result.returncode != 0, "stager accepted 2/2 counts without --targets")
result = run(stage_tool, artifacts, fix / "linux-surplus", "--targets", LINUX_CSV,
             "--expect-targets", 2, "--expect-candidates", 2)
require(result.returncode != 0, "stager accepted a full five-target tree for the linux set")
linux_staged = fix / "linux-scan"
result = run(stage_tool, linux_artifacts, linux_staged, "--targets", LINUX_CSV,
             "--expect-targets", 2, "--expect-candidates", 2)
require(result.returncode == 0, f"valid linux candidate set rejected: {result.stdout}{result.stderr}")
lmeta, lcandidates = manifest(linux_staged / "candidates.tsv")
require(lmeta.get("targets") == "2" and lmeta.get("candidates") == "2", "linux candidate counts not bound")
require([row["target"] for row in lcandidates] == [t for t in LINUX for _ in target_variants(t)],
        "linux candidate rows are not canonical")

linux_rows = [row for row in result_rows({key: "clean" for key in candidate_data})
              if next(c for c in candidates if c["scan_path"] == row["scan_path"])["target"] in LINUX]
# Re-point scan paths at the linux staging (hashes are identical by construction).
linux_results = fix / "linux-results.tsv"
write_tsv(linux_results, "cbm-virustotal-results-v3", {
    "scan_objects": 2, "associations": 2, "min_engines_policy": 50,
    "min_completed_engines": 71, "max_completed_engines": 71,
}, RESULT_FIELDS, linux_rows)
linux_selected = fix / "linux-selected"
result = run(select_tool, "--candidates", linux_staged / "candidates.tsv",
             "--objects-dir", linux_staged / "objects", "--out-dir", linux_selected,
             "--results", linux_results, "--targets", LINUX_CSV)
require(result.returncode == 0, f"valid linux selection rejected: {result.stdout}{result.stderr}")
# The same 2-target evidence must not satisfy the default five-target contract.
result = run(select_tool, "--candidates", linux_staged / "candidates.tsv",
             "--objects-dir", linux_staged / "objects", "--out-dir", fix / "linux-as-eight",
             "--results", linux_results)
require(result.returncode != 0, "selector accepted 2-target evidence under the default five-target set")
lsmeta, lselections = selection_rows(linux_selected)
require(lsmeta.get("targets") == "2" and lsmeta.get("candidates") == "2" and
        lsmeta.get("policy") == "virustotal-v3", "linux selection metadata not bound")
require([row["target"] for row in lselections] == list(LINUX), "linux selection order is not canonical")

linux_archives = fix / "linux-containers"
for target in LINUX:
    shutil.copytree(archives / target, linux_archives / target)
result = run(verify_tool, "--selection", linux_selected / "release-selection.tsv",
             "--targets", LINUX_CSV, "--archive-dir", linux_archives)
require(result.returncode == 0, f"exact linux containers rejected: {result.stdout}{result.stderr}")
result = run(verify_tool, "--selection", linux_selected / "release-selection.tsv",
             "--archive-dir", linux_archives)
require(result.returncode != 0, "verifier accepted a 2-target selection under the default five-target set")
result = run(verify_tool, "--selection", linux_selected / "release-selection.tsv",
             "--targets", LINUX_CSV, "--archive-dir", archives)
require(result.returncode != 0, "verifier accepted surplus darwin/windows containers for the linux set")
result = run(verify_tool, "--selection", selected / "release-selection.tsv",
             "--targets", LINUX_CSV, "--archive-dir", linux_archives)
require(result.returncode != 0, "verifier accepted a five-target selection for the linux set")
shutil.rmtree(linux_archives / "linux-amd64-portable")
result = run(verify_tool, "--selection", linux_selected / "release-selection.tsv",
             "--targets", LINUX_CSV, "--archive-dir", linux_archives)
require(result.returncode != 0, "verifier accepted a linux set missing a portable archive")

print("PASS: exact candidate staging, exhaustive VT truth table, fail-closed selection, deterministic evidence, dry-run marking, 5-container reconciliation, and the 2-target linux set")
PY
