"""Unit tests for one_graph.py and common_rev.py (no Bazel needed)."""
import contextlib
import io
import os
import pathlib
import runpy
import subprocess
import sys
import tempfile
import unittest
import unittest.mock

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import common_rev  # noqa: E402
import one_graph  # noqa: E402

HUB = "host_services_crates"
SHA = "3caa533cb5c66366cf63949204dcdb0b1edfcf96"
OTHER = "db99fe5ebe00c5a6b8c1bb7f5e1b05bbaf3ce3f6"


def run_main(func, argv, env=None):
    """Run func(argv) with env added to os.environ; return (exit code, stdout lines)."""
    out = io.StringIO()
    with unittest.mock.patch.dict(os.environ, env or {}), contextlib.redirect_stdout(out):
        rc = func(argv)
    return rc, out.getvalue().splitlines()


def run_script(name, argv):
    """Run a check script as `python3 <name> argv...`; return (exit code, stdout lines)."""
    out = io.StringIO()
    with unittest.mock.patch.object(sys, "argv", [name, *argv]), contextlib.redirect_stdout(out):
        code = None
        try:
            runpy.run_path(str(HERE / name), run_name="__main__")
        except SystemExit as e:
            code = e.code
    return code, out.getvalue().splitlines()


class OneGraphTest(unittest.TestCase):
    def test_one_hub_passes(self):
        labels = ["@@rules_rs++crate+%s__serde_core-1.0.229//:serde_core" % HUB,
                  "@@rules_rs++crate+%s__tokio-1.54.1//:tokio" % HUB,
                  "@@rules_rs++crate+%s__github.com_sonic-net_sonic-swss-common_3caa533c//crates/swss-common:swss-common" % HUB,
                  "@@//crates/procdockerstatsd-rs:lib"]
        counts, problems = one_graph.problems_for(labels, HUB, ["serde_core", "tokio"])
        self.assertEqual(problems, [])
        self.assertEqual(counts, {"serde_core": 1, "tokio": 1})

    def test_two_serde_core_fails(self):
        labels = ["@@rules_rs++crate+%s__serde_core-1.0.229//:serde_core" % HUB,
                  "@@rules_rs++crate+sonic_rust_crates__serde_core-1.0.228//:serde_core"]
        _, problems = one_graph.problems_for(labels, HUB, ["serde_core"])
        self.assertEqual(len(problems), 2)
        self.assertTrue(problems[0].startswith("2 serde_core"))
        self.assertIn("not from hub", problems[1])

    def test_other_module_library_fails(self):
        labels = ["@@sonic-swss-common+//crates/swss-common:swss_common"]
        _, problems = one_graph.problems_for(labels, HUB, ["serde_core"])
        self.assertIn("1 not from hub", problems[0])

    def test_allow(self):
        labels = ["@@sonic-swss-common+//crates/swss-common:swss_common"]
        _, problems = one_graph.problems_for(labels, HUB, [], allow=r"sonic-swss-common\+")
        self.assertEqual(problems, [])

    def test_empty_graph_fails(self):
        _, problems = one_graph.problems_for([], HUB, ["serde_core"])
        self.assertIn("vacuous", problems[0])


def cquery(results):
    """A fake subprocess.run: results maps a target to (returncode, stdout, stderr)."""
    calls = []

    def run(cmd, **_):
        calls.append(cmd)
        target = cmd[-1][len('kind("rust_library rule", deps('):-2]
        rc, stdout, stderr = results[target]
        return subprocess.CompletedProcess(cmd, rc, stdout, stderr)
    return run, calls


class OneGraphMainTest(unittest.TestCase):
    GOOD = "@@rules_rs++crate+%s__serde_core-1.0.229//:serde_core\n@@//crates/x:lib\n" % HUB
    MIXED = GOOD + "@@rules_rs++crate+sonic_rust_crates__tokio-1.54.1//:tokio\n"

    def test_pass_fail_error_and_summary(self):
        run, calls = cquery({"//:good": (0, self.GOOD, ""),
                             "//:mixed": (0, self.MIXED, ""),
                             "//:broken": (1, "", "INFO: x\nERROR: no such target '//:broken'\n")})
        with unittest.mock.patch.object(one_graph.subprocess, "run", run):
            rc, lines = run_main(one_graph.main, [
                "--hub", HUB, "--bazel-arg=--config=ci", "//:good", "//:mixed", "//:broken"])
        self.assertEqual(rc, 1)
        self.assertTrue(lines[0].startswith("PASS one-graph //:good: serde_core=1 tokio=0 libs=2"), lines)
        self.assertTrue(lines[1].startswith("FAIL one-graph //:mixed: "), lines)
        self.assertIn("1 not from hub %s" % HUB, lines[1])
        self.assertEqual(lines[2], "ERROR one-graph //:broken: cquery rc=1 ERROR: no such target '//:broken'")
        self.assertEqual(lines[3], "SUMMARY one-graph FAIL 1 passed (of 3)")
        self.assertEqual(calls[0][:3], ["bazel", "cquery", "--config=ci"])
        self.assertIn("--noimplicit_deps", calls[0])

    def test_all_pass_in_workspace_dir(self):
        run, _ = cquery({"//:good": (0, self.GOOD, "")})
        with tempfile.TemporaryDirectory() as d, unittest.mock.patch.object(one_graph.subprocess, "run", run), \
                unittest.mock.patch.object(one_graph.os, "chdir") as chdir:
            rc, lines = run_main(one_graph.main, ["--hub", HUB, "--crate", "serde_core", "//:good"],
                                 {"BUILD_WORKSPACE_DIRECTORY": d})
        chdir.assert_called_once_with(d)
        self.assertEqual(rc, 0)
        self.assertEqual(lines[-1], "SUMMARY one-graph PASS 1 passed (of 1)")

    def test_script_exit_code(self):
        run, _ = cquery({"//:mixed": (0, self.MIXED, "")})
        with unittest.mock.patch.object(subprocess, "run", run):
            code, lines = run_script("one_graph.py", ["--hub", HUB, "//:mixed"])
        self.assertEqual(code, 1)
        self.assertEqual(lines[-1], "SUMMARY one-graph FAIL 0 passed (of 1)")


def lock(source):
    return '[[package]]\nname = "swss-common"\nversion = "0.1.0"\n%s\n' % (
        'source = "%s"' % source if source else "")


class CommonRevTest(unittest.TestCase):
    def run_check(self, lock_text, module_text, module_commit=None, module_version=None):
        with tempfile.TemporaryDirectory() as d:
            p = pathlib.Path(d)
            (p / "Cargo.lock").write_text(lock_text)
            (p / "MODULE.bazel").write_text(module_text)
            return common_rev.check(p, module_commit, module_version)

    def test_equal_passes(self):
        ok, msg = self.run_check(
            lock("git+https://github.com/sonic-net/sonic-swss-common?branch=master#" + SHA),
            'bazel_dep(name = "sonic-swss-common", version = "0.0.10-%s")' % SHA)
        self.assertTrue(ok, msg)

    def test_skew_fails(self):
        ok, msg = self.run_check(
            lock("git+https://github.com/sonic-net/sonic-swss-common?branch=master#" + OTHER),
            'bazel_dep(name = "sonic-swss-common", version = "0.0.10-%s")' % SHA)
        self.assertFalse(ok)
        self.assertIn(" != module ", msg)

    def test_resolved_version_wins(self):
        # MODULE.bazel asks for an older Common; another module made Bazel resolve a newer one.
        module = 'bazel_dep(name = "sonic-swss-common", version = "0.0.10-%s")' % OTHER
        source = "git+https://github.com/sonic-net/sonic-swss-common#"
        ok, msg = self.run_check(lock(source + SHA), module, module_version="0.0.11-" + SHA)
        self.assertTrue(ok, msg)
        self.assertIn("(resolved version 0.0.11-%s)" % SHA, msg)
        self.assertFalse(self.run_check(lock(source + OTHER), module, module_version="0.0.11-" + SHA)[0])

    def test_empty_resolved_version_is_an_override(self):
        source = "git+https://github.com/sonic-net/sonic-swss-common#" + SHA
        ok, msg = self.run_check(lock(source), 'bazel_dep(name = "sonic-swss-common", version = "0.0.10-%s")' % SHA,
                                 module_version="")
        self.assertFalse(ok)
        self.assertIn("overridden outside MODULE.bazel", msg)
        module = 'git_override(module_name = "sonic-swss-common", remote = "r", commit = "%s")' % SHA
        self.assertTrue(self.run_check(lock(source), module, module_version="")[0])

    def test_single_version_override_wins(self):
        ok, msg = self.run_check(
            lock("git+https://github.com/sonic-net/sonic-swss-common#" + SHA),
            'bazel_dep(name = "sonic-swss-common", version = "0.0.8-%s")\n'
            'single_version_override(module_name = "sonic-swss-common", version = "0.0.10-%s")' % (OTHER, SHA))
        self.assertTrue(ok, msg)

    def test_commented_out_dep_ignored(self):
        ok, msg = self.run_check(
            lock("git+https://github.com/sonic-net/sonic-swss-common#" + SHA),
            '# bazel_dep(name = "sonic-swss-common", version = "0.0.10-%s")' % SHA)
        self.assertFalse(ok)
        self.assertIn("no sonic-swss-common bazel_dep", msg)

    def test_local_path_override_needs_commit(self):
        module = 'bazel_dep(name = "sonic-swss-common")\nlocal_path_override(module_name = "sonic-swss-common", path = "x")'
        source = "git+https://github.com/sonic-net/sonic-swss-common#" + SHA
        self.assertFalse(self.run_check(lock(source), module)[0])
        self.assertTrue(self.run_check(lock(source), module, SHA[:12])[0])

    def test_path_dependency_passes(self):
        ok, msg = self.run_check(lock(None), "")
        self.assertTrue(ok, msg)

    def test_git_override_commit(self):
        module = ('bazel_dep(name = "sonic-swss-common", version = "0.0.8-%s")\n'
                  'git_override(module_name = "sonic-swss-common", remote = "r", commit = "%s")' % (OTHER, SHA))
        ok, msg = self.run_check(lock("git+https://github.com/sonic-net/sonic-swss-common#" + SHA), module)
        self.assertTrue(ok, msg)
        self.assertIn("(git_override)", msg)

    def test_several_lock_revs_fail(self):
        text = (lock("git+https://github.com/sonic-net/sonic-swss-common#" + SHA)
                + '[[package]]\nname = "swss-common-testing"\nversion = "0.1.0"\n'
                  'source = "git+https://github.com/sonic-net/sonic-swss-common#%s"\n' % OTHER)
        ok, msg = self.run_check(text, 'bazel_dep(name = "sonic-swss-common", version = "0.0.10-%s")' % SHA)
        self.assertFalse(ok)
        self.assertIn("several swss-common revs", msg)

    def test_short_module_commit_fails(self):
        ok, msg = self.run_check(lock("git+https://github.com/sonic-net/sonic-swss-common#" + SHA), "", SHA[:6])
        self.assertFalse(ok)
        self.assertIn("at least 7 hex digits", msg)


class CommonRevMainTest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        repo = pathlib.Path(self.dir.name) / "repo"
        repo.mkdir()
        (repo / "Cargo.lock").write_text(lock("git+https://github.com/sonic-net/sonic-swss-common#" + SHA))
        (repo / "MODULE.bazel").write_text(
            'bazel_dep(name = "sonic-swss-common", version = "0.0.10-%s")' % OTHER)
        self.repo = repo

    def test_relative_repo_from_workspace_dir(self):
        rc, lines = run_main(common_rev.main, ["repo"], {"BUILD_WORKSPACE_DIRECTORY": self.dir.name})
        self.assertEqual(rc, 1)
        self.assertTrue(lines[0].startswith("FAIL common-rev: %s: lock " % self.repo), lines)

    def test_resolved_version_only_for_the_workspace(self):
        version = "--module-version=0.0.11-" + SHA
        rc, lines = run_main(common_rev.main, [".", version], {"BUILD_WORKSPACE_DIRECTORY": str(self.repo)})
        self.assertEqual(rc, 0, lines)
        rc, lines = run_main(common_rev.main, ["repo", version], {"BUILD_WORKSPACE_DIRECTORY": self.dir.name})
        self.assertEqual(rc, 1, lines)

    def test_module_commit_argument(self):
        rc, lines = run_main(common_rev.main, [str(self.repo), "--module-commit", SHA.upper()])
        self.assertEqual(rc, 0)
        self.assertIn("(--module-commit)", lines[0])

    def test_script_exit_code(self):
        code, lines = run_script("common_rev.py", [str(self.repo), "--module-commit", SHA])
        self.assertEqual(code, 0)
        self.assertTrue(lines[0].startswith("PASS common-rev: "), lines)


if __name__ == "__main__":
    unittest.main()
