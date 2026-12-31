#!/usr/bin/env bash
# bootstrap.sh — run the Basecamp pipeline stages for this repository.
#
# Reads the stages from .basecamp.yml next to this script and executes their
# `run:` commands in order, inside this repository, exactly as Basecamp would.
# The first failing stage stops the run unless it is marked allow_failure.
#
# Usage:
#   ./bootstrap.sh              # run every stage
#   ./bootstrap.sh --list       # show the stages, execute nothing
#   ./bootstrap.sh --dry-run    # same as --list
#   ./bootstrap.sh --plain      # plain log output (default is plain here)
#   ./bootstrap.sh --with-sync  # also run a sync stage (destructive)
#   ./bootstrap.sh <stage>      # run only the named stage(s)
#
# Exit status is 0 when every stage succeeds (or is allowed to fail), 1 otherwise.

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(basename "$ROOT")"
FILE="$ROOT/.basecamp.yml"

WITH_SYNC=0
DRY_RUN=0
ONLY=()

for arg in "$@"; do
  case "$arg" in
    --help|-h)
      sed -n '2,20p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    --with-sync) WITH_SYNC=1 ;;
    --list|--dry-run) DRY_RUN=1 ;;
    --plain|--no-tui) : ;;
    -*) echo "bootstrap: unknown option: $arg" >&2; exit 2 ;;
    *) ONLY+=("$arg") ;;
  esac
done

if [ ! -f "$FILE" ]; then
  echo "bootstrap: $REPO has no .basecamp.yml" >&2
  exit 2
fi

# Print the pipeline of a .basecamp.yml as one line per stage:
#   <name>\t<allow_failure: 1|0>\t<run command>
parse_pipeline() {
  python3 - "$1" <<'PY'
import re, sys

path = sys.argv[1]
stages = []
cur = None
in_stages = False

def scalar(text):
    """Decode a YAML scalar: single-quoted ('' escape), double-quoted, or plain."""
    text = text.strip()
    if len(text) >= 2 and text[0] == "'" and text[-1] == "'":
        return text[1:-1].replace("''", "'")
    if len(text) >= 2 and text[0] == '"' and text[-1] == '"':
        return text[1:-1].replace('\\"', '"').replace('\\\\', '\\')
    return text

for raw in open(path, encoding="utf-8"):
    line = raw.rstrip("\n")
    stripped = line.strip()
    if not stripped or stripped.startswith("#"):
        continue
    if re.match(r"^stages\s*:", line):
        in_stages = True
        continue
    if not in_stages:
        continue
    if not line.startswith((" ", "\t")):
        in_stages = False
        continue
    if re.match(r"^\s*-\s*name\s*:", line):
        cur = {"name": scalar(line.split(":", 1)[1]), "run": "", "allow_failure": False}
        stages.append(cur)
        continue
    if cur is None:
        continue
    if re.match(r"^\s*run\s*:", line):
        cur["run"] = scalar(line.split(":", 1)[1])
    elif re.match(r"^\s*allow_failure\s*:\s*true\b", line):
        cur["allow_failure"] = True

for st in stages:
    if not st["run"]:
        continue
    print("%s\t%d\t%s" % (st["name"], 1 if st["allow_failure"] else 0, st["run"]))
PY
}

pipeline="$(parse_pipeline "$FILE")"
if [ -z "$pipeline" ]; then
  echo "bootstrap: $REPO has no runnable stages in .basecamp.yml"
  exit 0
fi

if [ "$DRY_RUN" -eq 1 ]; then
  echo "Basecamp bootstrap — $REPO (dry run)"
  echo
  while IFS=$'\t' read -r name allow cmd; do
    [ -n "$name" ] || continue
    if [ "$name" = "sync" ] && [ "$WITH_SYNC" -eq 0 ]; then
      printf '  SKIP  %-12s %s\n' "$name" "skipped; pass --with-sync"
    else
      printf '  RUN   %-12s %s\n' "$name" "$cmd"
    fi
  done <<< "$pipeline"
  exit 0
fi

failed=0
while IFS=$'\t' read -r name allow cmd; do
  [ -n "$name" ] || continue
  if [ "${#ONLY[@]}" -gt 0 ]; then
    keep=0
    for want in "${ONLY[@]}"; do [ "$want" = "$name" ] && keep=1; done
    [ "$keep" -eq 0 ] && continue
  fi
  if [ "$name" = "sync" ] && [ "$WITH_SYNC" -eq 0 ]; then
    echo "--- [$REPO] stage: $name (skipped; pass --with-sync)"
    continue
  fi
  echo "--- [$REPO] stage: $name -> $cmd"
  (cd "$ROOT" && bash -c "$cmd")
  rc=$?
  if [ "$rc" -ne 0 ]; then
    if [ "$allow" -eq 1 ]; then
      echo "--- [$REPO] stage: $name failed (exit $rc) but is allow_failure; continuing"
      continue
    fi
    echo "--- [$REPO] stage: $name FAILED (exit $rc); stopping" >&2
    failed=1
    break
  fi
done <<< "$pipeline"

if [ "$failed" -eq 0 ]; then
  echo "bootstrap: $REPO PASS"
else
  echo "bootstrap: $REPO FAIL" >&2
fi
exit "$failed"
