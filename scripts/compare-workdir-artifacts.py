#!/usr/bin/env python3
"""Compare two ctest artifact/workdir trees for behavior equivalence.

Refactors of the decompiler must not change recovered types or emitted IR.  The
ctest suites already write every case's workdir reports into
build/test/artifacts/<suite>/<case>/, so capturing that tree before a change and
diffing it afterwards is a byte-level equivalence check for the covered corpus.

Noise that is ignored on purpose:
  - *.log / run.log: command lines, workdir paths and symbolized stack
    addresses that shift with the binary layout.
  - CallGraph*.dot / CallGraph.txt: LLVM prints raw Value* addresses.
  - compare.json: records absolute artifact paths.
ImportantHTypes.txt is compared after canonicalizing anonymous record ids and
record order: the ids are assigned in emission order of pointer-keyed
containers, so two runs of the same binary can print the same records with
different numbers.  Everything else is compared byte for byte.

Usage:
  # before the change
  python3 scripts/compare-workdir-artifacts.py --snapshot build/test/artifacts /tmp/before
  # after the change (rebuild + ctest)
  python3 scripts/compare-workdir-artifacts.py /tmp/before build/test/artifacts
"""

import argparse
import hashlib
import os
import re
import shutil
import sys

BLOCK_RE = re.compile(
    r"^(struct|union) ((?:struct|union)_\d+) \{\n(.*?)^\};\n", re.M | re.S
)
ID_RE = re.compile(r"\b(?:struct|union)_\d+\b")

IGNORED_NAMES = {
    "run.log",
    "compare.json",
    "CallGraph.dot",
    "CallGraphFull.dot",
    "CallGraph.txt",
}
IGNORED_SUFFIXES = (".log",)


def fingerprint(blocks, rounds=6):
    """Iterative structural hash so record ids become content-independent."""
    kind_of = {name: kind for kind, name, _ in blocks}
    body_of = {name: body for _, name, body in blocks}
    cur = {name: hashlib.sha1(kind_of[name].encode()).hexdigest()
           for name in body_of}
    for _ in range(rounds):
        nxt = {}
        for name, body in body_of.items():
            refs = ID_RE.sub(lambda m: cur.get(m.group(0), "?"), body)
            nxt[name] = hashlib.sha1(
                (kind_of[name] + "\n" + refs).encode()).hexdigest()
        if nxt == cur:
            break
        cur = nxt
    return cur


def canonicalize_htypes(text):
    matches = list(BLOCK_RE.finditer(text))
    blocks = [(m.group(1), m.group(2), m.group(3)) for m in matches]
    fps = fingerprint(blocks)

    def rename(m):
        return "REC<%s>" % fps.get(m.group(0), "?")[:12]

    rendered = [ID_RE.sub(rename, m.group(0)) for m in matches]
    rest, pos = [], 0
    for m in matches:
        rest.append(text[pos:m.start()])
        pos = m.end()
    rest.append(text[pos:])
    rest_text = re.sub(r"\n{3,}", "\n\n",
                       ID_RE.sub(rename, "".join(rest))).rstrip("\n")
    ordered = "\n".join(
        b.rstrip("\n") for b in sorted(r.rstrip("\n") for r in rendered))
    return rest_text + "\n\n" + ordered + "\n"


def ignored(name):
    return name in IGNORED_NAMES or name.endswith(IGNORED_SUFFIXES)


def collect(root):
    found = {}
    for dirpath, _, filenames in os.walk(root):
        for name in filenames:
            if ignored(name):
                continue
            full = os.path.join(dirpath, name)
            found[os.path.relpath(full, root)] = full
    return found


def read(path, rel):
    with open(path, "r", errors="replace") as f:
        text = f.read()
    if rel.endswith("ImportantHTypes.txt"):
        return canonicalize_htypes(text)
    return text


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--snapshot", nargs=2, metavar=("SOURCE", "DEST"),
                        help="copy SOURCE artifact tree to DEST and exit")
    parser.add_argument("base", nargs="?", help="artifact tree before the change")
    parser.add_argument("new", nargs="?", help="artifact tree after the change")
    args = parser.parse_args()

    if args.snapshot:
        source, dest = args.snapshot
        shutil.copytree(source, dest, dirs_exist_ok=True)
        print("snapshot: %s -> %s" % (source, dest))
        return 0
    if not args.base or not args.new:
        parser.error("expected BASE and NEW, or --snapshot SOURCE DEST")

    base_files = collect(args.base)
    new_files = collect(args.new)
    problems = []
    for rel in sorted(set(base_files) | set(new_files)):
        if rel not in base_files:
            problems.append("only in new: " + rel)
        elif rel not in new_files:
            problems.append("only in base: " + rel)
        elif read(base_files[rel], rel) != read(new_files[rel], rel):
            problems.append("content differs: " + rel)

    if problems:
        print("FAIL: %d artifact difference(s)" % len(problems))
        for p in problems[:80]:
            print("  " + p)
        return 1
    print("PASS: %d stable artifact(s) identical" % len(base_files))
    return 0


if __name__ == "__main__":
    sys.exit(main())
