#!/usr/bin/env bash
# Check primary diagnostics on staged lines of the C sources selected by Make.
# Headers and included sources still use the working tree, as in lint-tidy.
set -euo pipefail
cd "$(dirname "$0")/.."
# Git gives this environment override precedence over -U0.
unset GIT_DIFF_OPTS

exec python3 - "$@" <<'PY'
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def git(*args):
    return subprocess.check_output(["git", *args])


def main():
    if len(sys.argv) < 2:
        sys.exit("usage: lint-tidy-diff.sh <clang-tidy-bin> [LINT_SRCS...] -- [CFLAGS...]")
    tidy, *args = sys.argv[1:]
    end = args.index("--") if "--" in args else len(args)
    lint_sources = set(args[:end])
    cflags = args[end + 1:]

    ranges = {}
    staged = git("diff", "--cached", "--name-status", "-z", "--diff-filter=ACMR")
    entries = iter(map(os.fsdecode, staged.split(b"\0")[:-1]))
    for status in entries:
        old_path = next(entries)
        renamed_or_copied = status.startswith(("R", "C"))
        path = next(entries) if renamed_or_copied else old_path
        if path not in lint_sources:
            continue
        paths = (f"HEAD:{old_path}", f":{path}") if renamed_or_copied else ("--cached", "--", path)
        patch = git("--literal-pathspecs", "diff", "--no-ext-diff", "--no-textconv",
                    "--no-color", "--text", "-U0", "--inter-hunk-context=0", *paths)
        for start, count in re.findall(rb"^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@", patch, re.M):
            start, count = int(start), int(count or b"1")
            if count:
                ranges.setdefault(path, []).append([start, start + count - 1])

    if not ranges:
        print("lint-tidy-diff: no added or modified lines in staged lint sources")
        return 0

    print(f"lint-tidy-diff: {len(ranges)} changed file(s), diff-scoped clang-tidy", flush=True)
    line_filter = [{"name": path, "lines": lines} for path, lines in ranges.items()]
    with tempfile.TemporaryDirectory(prefix="cbm-tidy-") as directory:
        # Compile the staged bytes so unstaged edits cannot move a finding
        # into or out of the index's line ranges.
        roots = []
        for index, path in enumerate(ranges):
            source = Path(directory, f"{index}.c")
            source.write_bytes(git("show", f":{path}"))
            roots.append({"type": "file", "name": os.path.abspath(path),
                          "external-contents": str(source), "use-external-name": False})
        overlay = Path(directory, "overlay.json")
        overlay.write_text(json.dumps({"version": 0, "roots": roots}), encoding="utf-8")
        result = subprocess.run(
            [tidy, "--quiet", "--use-color=false", "--warnings-as-errors=-*",
             f"--vfsoverlay={overlay}", f"-line-filter={json.dumps(line_filter)}",
             *ranges, "--", *cflags],
            stdout=subprocess.PIPE, text=True, errors="replace",
        )

    # clang-tidy admits a whole finding if ANY location (including a note)
    # matches -line-filter. Gate on the primary location instead and keep its
    # notes. With promotion turned off above, a nonzero exit means analysis
    # itself failed and must still propagate, even for off-hunk compiler errors.
    if result.returncode:
        sys.stdout.write(result.stdout)
        return result.returncode if result.returncode > 0 else 128 - result.returncode

    primary = list(re.finditer(
        r"^(.+?):(\d+):\d+: (?:warning|error|fatal error): ", result.stdout, re.M
    ))
    prefix = result.stdout[:primary[0].start()] if primary else result.stdout
    if prefix:
        sys.stdout.write(prefix)
    failed = bool(prefix.strip())
    ranges_by_path = {os.path.normcase(os.path.realpath(path)): lines
                      for path, lines in ranges.items()}
    for index, match in enumerate(primary):
        path, line = os.path.normcase(os.path.realpath(match[1])), int(match[2])
        if any(start <= line <= end for start, end in ranges_by_path.get(path, ())):
            end = primary[index + 1].start() if index + 1 < len(primary) else len(result.stdout)
            sys.stdout.write(result.stdout[match.start():end])
            failed = True
    return int(failed)


sys.exit(main())
PY
