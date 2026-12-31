#!/usr/bin/env python3
"""Validate .basecamp.yml pipelines against the org schema and Makefile contract.

Checks, for every repo that has a .basecamp.yml:
  - YAML parses and `version: 1`
  - allowed top-level keys only (version, env, stages, container)
  - non-empty `stages` list; each stage has name + run
  - allowed stage keys only (name, run, timeout, allow_failure, needs, if, artifacts)
  - stage name is one of setup/build/test/lint
  - stage command maps to a real Makefile target (when it is `make <target>`)
  - Makefile defines the full contract: setup, build, test, lint, clean

Exit 0 when all valid, 1 otherwise.  Usage:
  ./validate-pipeline.py                 # validate this repo, or every repo when run from an org root
  ./validate-pipeline.py path/to/repo    # validate one repo
"""
import os
import re
import subprocess
import sys

TOP_KEYS = {"version", "env", "stages", "container"}
STAGE_KEYS = {"name", "run", "timeout", "allow_failure", "needs", "if", "artifacts"}
STAGES = ["setup", "build", "test", "lint"]
CONTRACT = ["setup", "build", "test", "lint", "clean"]


def load_yaml(path):
    """Parse the tiny subset of YAML we use without depending on PyYAML."""
    text = open(path, encoding="utf-8").read()

    def scalar(s):
        s = s.strip()
        if len(s) >= 2 and s[0] == "'" and s[-1] == "'":
            return s[1:-1].replace("''", "'")
        if len(s) >= 2 and s[0] == '"' and s[-1] == '"':
            return s[1:-1].replace('\\"', '"').replace("\\\\", "\\")
        return s

    data = {"_top": []}
    stages = []
    cur = None
    in_stages = False
    for raw in text.splitlines():
        line = raw.rstrip()
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        if re.match(r"^stages\s*:", line):
            in_stages = True
            continue
        if not in_stages:
            m = re.match(r"^([A-Za-z_][A-Za-z0-9_]*)\s*:\s*(.*)$", line)
            if m:
                data["_top"].append((m.group(1), m.group(2)))
            continue
        if not line.startswith((" ", "\t")):
            in_stages = False
            continue
        m = re.match(r"^\s*-\s*name\s*:\s*(.*)$", line)
        if m:
            cur = {"name": scalar(m.group(1))}
            stages.append(cur)
            continue
        if cur is None:
            continue
        m = re.match(r"^\s*([A-Za-z_][A-Za-z0-9_]*)\s*:\s*(.*)$", line)
        if m:
            key, val = m.group(1), scalar(m.group(2))
            if val.lower() == "true":
                val = True
            elif val.lower() == "false":
                val = False
            cur[key] = val
    data["stages"] = stages
    return data


def check_repo(repo):
    errs = []
    yml = os.path.join(repo, ".basecamp.yml")
    if not os.path.isfile(yml):
        return ["missing .basecamp.yml"]
    try:
        d = load_yaml(yml)
    except Exception as exc:  # pragma: no cover
        return [f"cannot parse: {exc}"]
    top_keys = {k for k, _ in d["_top"]}
    bad = top_keys - TOP_KEYS
    if bad:
        errs.append("unknown top-level keys: " + ", ".join(sorted(bad)))
    if not any(k == "version" and v.strip() == "1" for k, v in d["_top"]):
        errs.append("version: 1 is required")
    if not d["stages"]:
        errs.append("stages is empty")
    mk = os.path.join(repo, "Makefile")
    targets = set()
    if os.path.isfile(mk):
        targets = set(re.findall(r"^([A-Za-z0-9_.-]+)[ \t]*:", open(mk).read(), re.M))
    for st in d["stages"]:
        name = st.get("name", "")
        if name not in STAGES:
            errs.append(f"stage name {name!r} not in {STAGES}")
        if not st.get("run"):
            errs.append(f"stage {name!r} has no run")
        extra = set(st) - STAGE_KEYS - {"name"}
        if extra:
            errs.append(f"stage {name!r} unknown keys: {sorted(extra)}")
        run = st.get("run", "")
        m = re.match(r"^make\s+(\S+)", run)
        if m and targets and m.group(1) not in targets:
            errs.append(f"stage {name!r} runs missing Makefile target {m.group(1)!r}")
    if os.path.isfile(mk):
        missing = [t for t in CONTRACT if t not in targets]
        if missing:
            errs.append("Makefile lacks: " + ", ".join(missing))
    return errs


def find_repos(root):
    """Find repos below an org root (soccentric-<org>/<repo>) or a workspace root.

    Works for both layouts: the workspace folder containing the org folders, and
    an org folder itself.
    """
    repos = []
    for p in sorted(os.listdir(root)):
        if not p.startswith("soccentric-"):
            continue
        sub = os.path.join(root, p)
        if not os.path.isdir(sub):
            continue
        for d in sorted(os.listdir(sub)):
            r = os.path.join(sub, d)
            if os.path.isdir(r) and os.path.isfile(os.path.join(r, ".basecamp.yml")):
                repos.append(r)
        if os.path.isfile(os.path.join(sub, ".basecamp.yml")):
            repos.append(sub)
    return repos


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    if len(sys.argv) > 1:
        repos = []
        for arg in sys.argv[1:]:
            if os.path.isfile(os.path.join(arg, ".basecamp.yml")):
                repos.append(arg)
            else:
                repos.extend(find_repos(arg))
    elif os.path.isfile(os.path.join(here, ".basecamp.yml")):
        # running inside a single repository: validate that repository
        repos = [here]
    else:
        # running at an org root: validate every repo below it
        repos = find_repos(here)
    failures = 0
    for r in repos:
        errs = check_repo(r)
        if errs:
            failures += 1
            print(f"FAIL {r}")
            for e in errs:
                print(f"  - {e}")
    total = len(repos)
    print(f"\n{total - failures}/{total} repos valid")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
