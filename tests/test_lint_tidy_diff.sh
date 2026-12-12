#!/usr/bin/env bash
# Exercise the staged-line gate with real Git hunks and clang-tidy.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TIDY="${CLANG_TIDY:-clang-tidy-22}"
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT
mkdir "$scratch/scripts"
cp "$ROOT/scripts/lint-tidy-diff.sh" "$scratch/scripts/"
cd "$scratch"
git init -q
git config core.hooksPath "$scratch/no-hooks"

cat > .clang-tidy <<'YAML'
Checks: '-*,readability-function-cognitive-complexity'
WarningsAsErrors: '*'
CheckOptions:
  readability-function-cognitive-complexity.Threshold: 1
YAML

cat > sample.c <<'C'
int sample(int a, int b) {
    if (a) {
        if (b) {
            return a + b;
        }
    }
    return 0;
}
C
git add sample.c
git -c user.name=Test -c user.email=test@example.invalid commit -qm baseline

lint() {
    scripts/lint-tidy-diff.sh "$TIDY" sample.c renamed.c -- -std=c11
}

# Both path spellings admit the off-hunk primary when a note is in the hunk.
sed '2s/$/ \/\* note line changed \*\//' sample.c > changed.c
mv changed.c sample.c
git add sample.c
for path in sample.c "$PWD/sample.c"; do
    if "$TIDY" --quiet "-line-filter=[{\"name\":\"$path\",\"lines\":[[2,2]]}]" \
        sample.c -- -std=c11 > result 2>&1; then
        echo "expected clang-tidy to admit the warning through the note" >&2
        exit 1
    fi
    grep -q 'sample.c:1:.*cognitive complexity' result
    grep -q 'sample.c:2:.*note:' result
done
GIT_DIFF_OPTS=--unified=5 lint > result
if grep -q 'cognitive complexity' result; then
    cat result >&2
    exit 1
fi

# Stage the primary but shift it in the working copy. The staged warning
# still fails, and its explanatory notes remain in the output.
sed '1s/$/ \/\* primary line changed \*\//' sample.c > changed.c
mv changed.c sample.c
git add sample.c
printf '\n' > shifted.c
cat sample.c >> shifted.c
mv shifted.c sample.c
if lint > result 2>&1; then
    cat result >&2
    exit 1
fi
grep -q 'sample.c:1:.*cognitive complexity' result
grep -q 'sample.c:[23]:.*note:' result

# A deletion hunk has no new line to check.
git restore --source=HEAD --staged --worktree -- sample.c
sed '2d' sample.c > changed.c
mv changed.c sample.c
git add sample.c
lint > result
grep -q 'no added or modified lines' result

# A rename with identical content has no changed lines.
git restore --source=HEAD --staged --worktree -- sample.c
git mv sample.c renamed.c
lint > result
grep -q 'no added or modified lines' result

# A rename with a changed primary checks the new path and the edited line.
sed '1s/$/ \/\* primary line changed \*\//' renamed.c > changed.c
mv changed.c renamed.c
git add renamed.c
git diff --cached --name-status | grep -q '^R[0-9]'
if lint > result 2>&1; then
    cat result >&2
    exit 1
fi
grep -q 'renamed.c:1:.*cognitive complexity' result

# A compiler error leaves analysis incomplete and must propagate.
printf 'int bad = ;\n' >> renamed.c
git add renamed.c
if lint > result 2>&1; then
    cat result >&2
    exit 1
fi
grep -q '\[clang-diagnostic-error\]' result

printf 'diff-scoped clang-tidy integration passed\n'
