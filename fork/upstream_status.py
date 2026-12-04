#!/usr/bin/env python3
"""Track each fork change's standing against upstream develop in fork/upstream-status.tsv.

The computed columns come from FORK-CHANGES.md and git: an item's commits (the links that open its detail line), its
FileCheck tests (the test files with a RUN line those commits add or change), and its size in lines of code and of test.
With --check, each item's tests also run against a develop build: `fails` means the bug the item fixes is still on
develop, `passes` that develop no longer needs it, `new pass` that the test names a pass develop does not have, so it
cannot tell. The hand-kept columns, impact, state and note, survive every regeneration.

    fork/upstream_status.py                       # refresh commits, tests and sizes
    fork/upstream_status.py --check DEVELOP_SRC DEVELOP_BUILD [ITEM...]   # also run the tests, in the build env
"""

import csv
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TSV = os.path.join(ROOT, "fork", "upstream-status.tsv")
COMPUTED = ["item", "change", "part", "interest", "proof", "commits", "tests", "code_lines", "test_lines",
            "develop", "develop_result"]
KEPT = ["impact", "state", "note"]
STATES = {"", "candidate", "shortlisted", "offered", "picked", "pr-open", "merged", "dropped", "fork-only"}


def git(*args, cwd=ROOT):
    return subprocess.run(["git", *args], cwd=cwd, check=True, capture_output=True, text=True).stdout


def fork_changes():
    """Rows of FORK-CHANGES.md's rated tables, and each numbered detail line's commits, by item number"""
    rows, commits = {}, {}
    for line in open(os.path.join(ROOT, "FORK-CHANGES.md")):
        cells = [c.strip() for c in re.split(r"(?<!\\)\|", line.strip().strip("|"))]
        if line.startswith("| ") and len(cells) == 6 and cells[0].isdigit():
            rows[cells[0]] = dict(zip(["item", "change", "kind", "part", "interest", "proof"], cells))
        detail = re.match(r"(\d+)\. (.*?\)): ", line)
        if detail and detail.group(1) not in commits:
            commits[detail.group(1)] = re.findall(r"/wakamex/revng/commit/([0-9a-f]{40})", detail.group(2))
    return rows, commits


def tests_and_size(hashes):
    tests, code, test = [], 0, 0
    for h in hashes:
        for line in git("show", "--name-status", "--format=", h, "--", "tests/filecheck").splitlines():
            status, path = line.split("\t")[0], line.split("\t")[-1]
            full = os.path.join(ROOT, path)
            if status[0] in "AMR" and os.path.exists(full) and "RUN:" in open(full, errors="replace").read():
                test_path = os.path.relpath(full, os.path.join(ROOT, "tests", "filecheck"))
                if test_path not in tests:
                    tests.append(test_path)
        for line in git("show", "--numstat", "--format=", h).splitlines():
            added, removed, path = line.split("\t", 2)
            n = (int(added) if added.isdigit() else 0) + (int(removed) if removed.isdigit() else 0)
            if path.startswith("tests/"):
                test += n
            else:
                code += n
    return tests, code, test


def run_test(test, develop_src, develop_build):
    """`fails`, `passes` or `new pass` for one FileCheck test of the fork run against develop's build"""
    source = os.path.join(ROOT, "tests", "filecheck", test)
    if not os.path.exists(source):
        return "missing"
    # develop's lit configuration places outputs relative to its own test tree, so the test runs from inside it
    staging = os.path.join(develop_src, "tests", "filecheck", "zz-upstream-status")
    target = os.path.join(staging, test)
    os.makedirs(os.path.dirname(target), exist_ok=True)
    shutil.copy(source, target)
    filecheck = os.path.join(develop_src, "tests", "filecheck")
    with tempfile.TemporaryDirectory() as tmp:
        result = subprocess.run([os.path.join(filecheck, "simplit"), os.path.join(filecheck, "lit.cfg.py"), target],
                                cwd=develop_build, capture_output=True, text=True, timeout=900,
                                env=dict(os.environ, REVNG_BUILD_DIR=develop_build, TMPDIR=tmp))
    output = result.stdout + result.stderr
    if result.returncode == 0:
        return "passes"
    if "Unknown command line argument" in output or "unknown pass" in output.lower():
        return "new pass"
    return "fails"


def main():
    args = sys.argv[1:]
    check = args[:1] == ["--check"]
    if check:
        develop_src, develop_build, only = args[1], args[2], set(args[3:])
        develop = git("rev-parse", "--short=9", "HEAD", cwd=develop_src).strip()
    old = {}
    if os.path.exists(TSV):
        old = {r["item"]: r for r in csv.DictReader(open(TSV), delimiter="\t")}
    rows, commits = fork_changes()
    out = []
    for item in sorted(rows, key=int):
        row = {k: rows[item].get(k, "") for k in ("item", "change", "part", "interest", "proof")}
        tests, code, test = tests_and_size(commits.get(item, []))
        row.update(commits=" ".join(h[:9] for h in commits.get(item, [])), tests=" ".join(tests),
                   code_lines=str(code), test_lines=str(test))
        previous = old.get(item, {})
        row["develop"] = previous.get("develop", "")
        row["develop_result"] = previous.get("develop_result", "")
        if check and (not only or item in only):
            results = [run_test(t, develop_src, develop_build) for t in tests]
            row["develop"] = develop
            row["develop_result"] = ("no test" if not results else "fails" if "fails" in results
                                     else "new pass" if "new pass" in results else results[0])
            print(item, row["develop_result"], " ".join(tests), flush=True)
        for k in KEPT:
            row[k] = previous.get(k, "")
        if row["state"] not in STATES:
            raise SystemExit(f"item {item}: unknown state {row['state']!r}; use one of {sorted(STATES - {''})}")
        out.append(row)
    if check:
        shutil.rmtree(os.path.join(develop_src, "tests", "filecheck", "zz-upstream-status"), ignore_errors=True)
    with open(TSV, "w", newline="") as f:
        writer = csv.DictWriter(f, COMPUTED + KEPT, delimiter="\t", lineterminator="\n")
        writer.writeheader()
        writer.writerows(out)
    print(f"{len(out)} items written to {os.path.relpath(TSV, ROOT)}")


if __name__ == "__main__":
    main()
