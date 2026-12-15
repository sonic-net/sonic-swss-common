#!/usr/bin/env python3
"""Check that each Rust binary or test is built from one Cargo crate graph.

A repository whose Bazel build reads its own Cargo.lock through a rules_rs
`crate.from_cargo` hub must not link a crate from any other graph: two copies
of serde_core make Common's Serialize impls invisible to the caller (E0277
"multiple different versions of crate"), and two copies of tokio build but
panic at run time ("there is no reactor running").

For each target this runs, from the Bazel workspace root,
`bazel cquery --noimplicit_deps 'kind("rust_library rule", deps(T))'`
(declared dependencies only, not toolchains). Under `bazel run` it changes to
BUILD_WORKSPACE_DIRECTORY first.

Usage: one_graph.py --hub <hub name> [--crate serde_core --crate tokio]
                    [--allow REGEX] [--bazel-arg ARG ...] <target> ...

Output, one line per target, then SUMMARY; exit code 0 only when all pass:
  PASS   every crate named by --crate (default serde_core and tokio) appears
         as at most one rust_library label (0 means not linked), and every
         rust_library outside the main repository is in a repository the hub
         owns (`<hub>__<crate>-<version>` or `<hub>__<git source>`).
  FAIL   two labels for one of those crates, or a library from another
         repository: another hub, such as sonic-rust-deps, or another
         module's own rust_library. The offending labels follow.
  ERROR  cquery failed; nothing about the graph can be read from it.
A label counts once whatever its configurations.
"""
import argparse
import os
import re
import subprocess
import sys


def repo_of(label):
    """'@@rules_rs++crate+hub__serde_core-1.0.228//:serde_core' -> 'rules_rs++crate+hub__serde_core-1.0.228'."""
    m = re.match(r"@@?([^/]*)//", label)
    return m.group(1) if m else ""


def owned(repo, hub):
    """Canonical names end in "+<apparent name>"; extension repos are "<module>+<ext>+<name>"."""
    return repo.rsplit("+", 1)[-1].startswith(hub + "__")


def problems_for(labels, hub, crates, allow=None):
    """Return ({crate: count}, [problem text]) for one target's rust_library labels."""
    problems = [] if labels else ["no rust_library in the graph (the check would be vacuous)"]
    counts = {}
    for crate in crates:
        hits = [l for l in labels if l.rsplit(":", 1)[-1] == crate]
        counts[crate] = len(hits)
        if len(hits) > 1:
            problems.append("%d %s: %s" % (len(hits), crate, " ".join(hits)))
    foreign = [l for l in labels
               if repo_of(l) and not owned(repo_of(l), hub) and not (allow and re.search(allow, l))]
    if foreign:
        problems.append("%d not from hub %s: %s" % (
            len(foreign), hub, " ".join(foreign[:6]) + (" ..." if len(foreign) > 6 else "")))
    return counts, problems


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--hub", required=True)
    ap.add_argument("--crate", action="append")
    ap.add_argument("--allow", help="regex of extra labels to accept (none by default)")
    ap.add_argument("--bazel-arg", action="append", default=[])
    ap.add_argument("targets", nargs="+")
    a = ap.parse_args(argv)
    if os.environ.get("BUILD_WORKSPACE_DIRECTORY"):
        os.chdir(os.environ["BUILD_WORKSPACE_DIRECTORY"])
    crates = a.crate or ["serde_core", "tokio"]
    failed = 0
    for t in a.targets:
        cmd = ["bazel", "cquery", *a.bazel_arg, "--noimplicit_deps", "--output=starlark",
               "--starlark:expr=str(target.label)", 'kind("rust_library rule", deps(%s))' % t]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            err = [l for l in r.stderr.splitlines() if l.startswith("ERROR")]
            print("ERROR one-graph %s: cquery rc=%d %s" % (t, r.returncode, (err or [""])[0][:240]))
            failed += 1
            continue
        labels = sorted(set(l.strip() for l in r.stdout.splitlines() if l.strip()))
        counts, problems = problems_for(labels, a.hub, crates, a.allow)
        summary = " ".join("%s=%d" % kv for kv in counts.items()) + " libs=%d" % len(labels)
        if problems:
            failed += 1
            print("FAIL one-graph %s: %s; %s" % (t, summary, "; ".join(problems)))
        else:
            print("PASS one-graph %s: %s, all external libs from %s" % (t, summary, a.hub))
    print("SUMMARY one-graph %s %d passed (of %d)" % (
        "PASS" if not failed else "FAIL", len(a.targets) - failed, len(a.targets)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
