#!/usr/bin/env python3
"""Check that a consumer compiles Common's Rust source from the commit of Common's C++.

A repository that compiles Common's Rust crate from the git rev in its own
Cargo.lock takes Common's C++ library and the Bazel-generated bindings from the
`sonic-swss-common` Bazel module. This check says whether both name the same
commit. It reads files only (no Bazel, no network). Under `bazel run`, a
relative <repo dir> is read from BUILD_WORKSPACE_DIRECTORY.

Usage: common_rev.py <repo dir> [--module-commit SHA] [--module-version V]
  --module-commit  the commit of the Common module really in use, when
                   MODULE.bazel cannot say it (local_path_override, or a build
                   run with --override_module).
  --module-version the version of Common that Bazel resolved (the
                   `common_rev` target passes it); used only when <repo dir>
                   is the workspace that ran `bazel run`. Empty means a
                   non-registry override.

Output, one line; exit code 0 only on PASS:
  PASS  lock rev == module commit; or the lock has no git-sourced swss-common
        (a path dependency, or no Common at all): nothing can skew.
  FAIL  the two differ (both printed), or the module version carries no
        commit and none was given.
The module commit is the 40-hex suffix of the `sonic-swss-common` version
Bazel resolved. That can be newer than the version MODULE.bazel asks for, when
another module needs a newer Common. Without it (a plain file read), the
version is the one in MODULE.bazel (bazel_dep, or a single_version_override
that replaces it), or git_override's commit.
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
    return version_commit(version), "%s version %s" % (how, version)


def version_commit(version):
    """The 40-hex suffix of a module version, or None."""
    suffix = version.rsplit("-", 1)[-1].lower()
    return suffix if HEX40.fullmatch(suffix) else None


def check(repo, module_commit_arg=None, module_version=None):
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
    elif module_version:
        commit, how = version_commit(module_version), "resolved version %s" % module_version
    else:
        commit, how = module_commit((repo / "MODULE.bazel").read_text())
        if module_version == "" and how.startswith(("bazel_dep", "single_version_override")):
            commit, how = None, "overridden outside MODULE.bazel (pass --module-commit)"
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
    ap.add_argument("--module-version")
    a = ap.parse_args(argv)
    repo = a.repo
    workspace = os.environ.get("BUILD_WORKSPACE_DIRECTORY")
    if not repo.is_absolute() and workspace:
        repo = Path(workspace) / repo
    # The resolved version belongs to the workspace that ran `bazel run`.
    same = bool(workspace) and repo.resolve() == Path(workspace).resolve()
    ok, message = check(repo, a.module_commit, a.module_version if same else None)
    print(message)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
