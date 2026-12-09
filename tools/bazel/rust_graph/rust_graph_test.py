"""Unit tests for one_graph.py and common_rev.py (no Bazel needed)."""
import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import common_rev  # noqa: E402
import one_graph  # noqa: E402

HUB = "host_services_crates"
SHA = "3caa533cb5c66366cf63949204dcdb0b1edfcf96"
OTHER = "db99fe5ebe00c5a6b8c1bb7f5e1b05bbaf3ce3f6"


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


def lock(source):
    return '[[package]]\nname = "swss-common"\nversion = "0.1.0"\n%s\n' % (
        'source = "%s"' % source if source else "")


class CommonRevTest(unittest.TestCase):
    def run_check(self, lock_text, module_text, module_commit=None):
        with tempfile.TemporaryDirectory() as d:
            p = pathlib.Path(d)
            (p / "Cargo.lock").write_text(lock_text)
            (p / "MODULE.bazel").write_text(module_text)
            return common_rev.check(p, module_commit)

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


if __name__ == "__main__":
    unittest.main()
