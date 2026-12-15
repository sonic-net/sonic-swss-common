#!/usr/bin/env python3
"""Check that a consumer compiles Common's Rust source from the commit of Common's C++.

A repository that compiles Common's Rust crate from the git rev in its own
Cargo.lock takes Common's C++ library and the Bazel-generated bindings from the
`sonic-swss-common` Bazel module. This check says whether both name the same
commit. It reads files only (no Bazel, no network). Under `bazel run`, a
relative <repo dir> is read from BUILD_WORKSPACE_DIRECTORY.

Usage: common_rev.py <repo dir> [--module-commit SHA]
  --module-commit  the commit of the Common module really in use, when
                   MODULE.bazel cannot say it (local_path_override, or a build
                   run with --override_module).

Output, one line; exit code 0 only on PASS:
  PASS  lock rev == module commit; or the lock has no git-sourced swss-common
        (a path dependency, or no Common at all): nothing can skew.
  FAIL  the two differ (both printed), or the module version carries no
        commit and none was given.
The module commit is the 40-hex suffix of the `sonic-swss-common` version
(bazel_dep, or a single_version_override that replaces it), or git_override's
commit.
"""
import argparse
import os
import re
import sys
import tomllib
from pathlib import Path

HEX40 = re.compile(r"[0-9a-f]{40}")


def calls(text, func):
    """Keyword arguments of each `func(...)` call (no nested parentheses in these calls)."""
    for body in re.findall(r"\b%s\((.*?)\)" % func, text, re.S):
        yield dict(re.findall(r'(\w+)\s*=\s*"([^"]*)"', body))


def module_commit(module_text):
    """Return (commit or None, how it was found)."""
    module_text = re.sub(r"#[^\n]*", "", module_text)  # commented-out calls do not count
    version = how = None
    for kw in calls(module_text, "bazel_dep"):
        if kw.get("name") == "sonic-swss-common":
            version, how = kw.get("version", ""), "bazel_dep"
    for kw in calls(module_text, "single_version_override"):
        if kw.get("module_name") == "sonic-swss-common" and kw.get("version"):
            version, how = kw["version"], "single_version_override"
    for kw in calls(module_text, "git_override"):
        if kw.get("module_name") == "sonic-swss-common":
            return kw.get("commit"), "git_override"
    for func in ("archive_override", "local_path_override"):
        for kw in calls(module_text, func):
            if kw.get("module_name") == "sonic-swss-common":
                return None, "%s (pass --module-commit)" % func
    if version is None:
        return None, "no sonic-swss-common bazel_dep"
    suffix = version.rsplit("-", 1)[-1].lower()
    return (suffix if HEX40.fullmatch(suffix) else None), "%s version %s" % (how, version)


def check(repo, module_commit_arg=None):
    """Return (ok, message)."""
    lock = tomllib.loads((repo / "Cargo.lock").read_text())
    git = sorted({p["source"] for p in lock.get("package", [])
                  if p["name"] in ("swss-common", "swss-common-testing")
                  and p.get("source", "").startswith("git+")})
    if not git:
        return True, "PASS common-rev: %s: no git-sourced swss-common in Cargo.lock (path dependency or unused)" % repo
    revs = sorted({s.rsplit("#", 1)[-1] for s in git})
    if len(revs) != 1:
        return False, "FAIL common-rev: %s: Cargo.lock has several swss-common revs %s" % (repo, revs)
    rev = revs[0]
    if module_commit_arg:
        commit, how = module_commit_arg.lower(), "--module-commit"
        if len(commit) < 7:
            return False, "FAIL common-rev: %s: --module-commit needs at least 7 hex digits" % repo
    else:
        commit, how = module_commit((repo / "MODULE.bazel").read_text())
    if not commit:
        return False, "FAIL common-rev: %s: lock %s, module commit unknown (%s)" % (repo, rev[:12], how)
    if rev == commit or (len(commit) < 40 and rev.startswith(commit)):
        return True, "PASS common-rev: %s: lock rev == module commit %s (%s)" % (repo, rev[:12], how)
    return False, "FAIL common-rev: %s: lock %s (%s) != module %s (%s)" % (
        repo, rev[:12], git[0].split("#")[0], commit[:12], how)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("repo", type=Path)
    ap.add_argument("--module-commit")
    a = ap.parse_args(argv)
    repo = a.repo
    if not repo.is_absolute() and os.environ.get("BUILD_WORKSPACE_DIRECTORY"):
        repo = Path(os.environ["BUILD_WORKSPACE_DIRECTORY"]) / repo
    ok, message = check(repo, a.module_commit)
    print(message)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
