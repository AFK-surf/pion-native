"""Offline checks for compare.py. Run with python3 -B test_compare.py."""
import json, shlex, subprocess, tempfile, unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

import compare as c


class Compare(unittest.TestCase):
    def setUp(self):
        self.args = SimpleNamespace(others=[], machines=3, layouts=8, minutes=1.5, github=True, fresh=False, at_once=9, auto=None)
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.run_info = dict(databaseId=42, url="run/42", status="completed", workflowName="compare", headSha="head")

    def test_builds(self):
        builds, runs = c.plan("zio", "main", c.CELLS, self.args)
        jobs = json.loads(c.workflow(builds, runs, 9))["jobs"]
        self.assertEqual(len(builds), 5)
        for side, os, first in [("a", "ubuntu-22.04", 1), ("b", "ubuntu-latest", 9)]:
            programs = []
            for name, line in builds.items():
                if name.startswith(side + "-"):
                    job = jobs["build-" + name]
                    self.assertEqual(job["runs-on"], os)
                    self.assertIn("--differ tree", job["steps"][2]["run"])
                    only, layouts = shlex.split(line)[:2]
                    programs.extend(only.removeprefix("ONLY=").split())
                    self.assertEqual(layouts.split("=")[1].split(), ["0"] + list(map(str, range(first, first + 8))))
            self.assertCountEqual(programs, ["sleep", "queue_ping_pong", "worker_pool", "tcp_server"])
        matrix = jobs["run"]["strategy"]["matrix"]["include"]
        self.assertEqual(len(matrix), 30)
        for row in matrix:
            self.assertEqual(row["os"], "ubuntu-22.04" if row["n"] in (1, 3) else "ubuntu-latest")
        self.args.layouts = 32
        self.assertEqual(len(c.plan("zio", "main", c.CELLS, self.args)[0]), 9)

    def test_auto(self):
        for self.args.auto in (None, "", "threads"):
            builds, runs = c.plan("main", "zio", c.CELLS, self.args)
            for name, line in builds.items():
                self.assertEqual("AUTO=1" in shlex.split(line), self.args.auto is not None and name != "rest")
            for line in runs.values():
                self.assertEqual(line.startswith("env PION_AIO_TASKS=threads python3 "), self.args.auto == "threads")

    def test_auto_said(self):
        for words, auto in ([], None), (["--auto"], ""), (["--auto", "fibers"], "fibers"), (["--auto", "threads"], "threads"):
            with self.subTest(words=words), patch("sys.argv", ["compare.py", "zio", "main", "lat", *words]), \
                 patch.object(c, "commit", return_value="0" * 40), patch.object(c, "all_of_it", side_effect=KeyboardInterrupt) as go:
                self.assertRaises(KeyboardInterrupt, c.main)
                self.assertEqual(go.call_args.args[2].auto, auto)
        with patch("sys.argv", ["compare.py", "zio", "main", "lat", "--auto", "fiber"]):
            self.assertRaises(SystemExit, c.main)

    def test_gap(self):
        self.args.machines, self.args.layouts = 24, 16
        _, runs = c.plan("zio", "main", c.CELLS, self.args)
        self.assertEqual(len(runs), 240)
        missing = ("send1-send8", 22)
        done = set(runs) - {missing}
        b, r = c.plan("zio", "main", c.CELLS, self.args, done)
        self.assertEqual(set(b), {"rest", "a-tcp_server", "b-tcp_server"})
        self.assertEqual(json.loads(c.workflow(b, r, 9))["jobs"]["run"]["strategy"]["matrix"]["include"],
                         [dict(cells=missing[0], n=22, os="ubuntu-latest", run=runs[missing])])
        with patch.object(c, "with_workflow"), patch.object(c, "on_github", side_effect=[(done, True), (set(), False)]) as submit:
            self.assertFalse(c.github("zio", "main", c.CELLS, self.args, "tree", self.tmp.name))
            self.assertEqual([call.args[2] for call in submit.call_args_list], [runs, r])

    def test_logs(self):
        def gh(*argv):
            if argv[1] == "view":
                return json.dumps({"jobs": [dict(name="lat 1", conclusion="success"), dict(name="lat 2", conclusion="cancelled")]})
            for n in (1, 2):
                d = Path(argv[-1], f"log-lat-{n}")
                d.mkdir(parents=True)
                (d / "lat.log").write_text('{"machine": {}}\n{"cases": {}}\n{"engine": "a"}\n' + suffix)
        with patch.object(c, "gh", gh):
            suffix = "{"
            with self.assertRaises(json.JSONDecodeError):
                c.collect(self.run_info, self.tmp.name, [("lat", 1), ("lat", 2)])
            self.assertFalse(list(Path(self.tmp.name).iterdir()))
            suffix = ""
            self.assertEqual(c.collect(self.run_info, self.tmp.name, [("lat", 1), ("lat", 2)]), {("lat", 1)})
        self.assertEqual(list(Path(self.tmp.name).glob("*/*/*.log")), [Path(self.tmp.name, "42/log-lat-1/lat.log")])

    def test_add_machine(self):
        d = Path(self.tmp.name, "42/log-lat-1")
        d.mkdir(parents=True)
        (d / "lat.log").write_text('{"machine": {}}\n{"cases": {}}\n{"engine": "a"}\n')
        def compare():
            return c.github("zio", "main", ["lat"], self.args, "tree", self.tmp.name)
        with patch.object(c, "with_workflow"), patch.object(c, "on_github", return_value=({("lat", 2)}, False)) as submit:
            self.args.machines = 1
            self.assertTrue(compare())
            submit.assert_not_called()
            self.args.machines = 2
            self.assertTrue(compare())
            self.assertEqual(list(submit.call_args.args[2]), [("lat", 2)])

    def test_reuse(self):
        for state in ("in_progress", "completed"):
            with patch.object(c, "git", side_effect=AssertionError("unexpected git call")) as git, patch.object(c, "collect", return_value={("lat", 1)}), \
                 patch.object(c, "gh", side_effect=[json.dumps([dict(self.run_info, status=state)]), "tree"]) as gh:
                self.assertEqual(c.on_github("tree", self.tmp.name, [("lat", 1)], False), ({("lat", 1)}, state == "completed"))
                self.assertIn("tmp/zio-suite-tree", gh.call_args_list[0].args)
                git.assert_not_called()
        with patch.object(c, "gh", side_effect=[json.dumps([self.run_info]), "a different tree"]):
            with self.assertRaisesRegex(SystemExit, "ran something else"):
                c.recent("branch", "tree")

    def test_two_pushes(self):
        race = ["ours", subprocess.CalledProcessError(1, "push"), "theirs refs/heads/tmp/zio-suite-tree", None]
        with patch.object(c, "recent", side_effect=[None, self.run_info]) as find, patch.object(c, "top", return_value=self.tmp.name), \
             patch.object(c, "git", side_effect=race) as git, \
             patch.object(c, "collect", side_effect=KeyboardInterrupt), patch.object(subprocess, "Popen") as cancel:
            with self.assertRaises(KeyboardInterrupt):
                c.on_github("tree", self.tmp.name, [], False)
            self.assertEqual(find.call_args.args[-1], "theirs")
            cancel.assert_not_called()
            self.assertEqual([call.args[0] for call in git.call_args_list], ["commit-tree", "push", "ls-remote"])

    def test_fresh(self):
        with patch.object(c, "recent", return_value=self.run_info) as find, patch.object(c, "top", return_value=self.tmp.name), \
             patch.object(c, "git", return_value="mine") as git, patch.object(c, "collect", side_effect=KeyboardInterrupt), \
             patch.object(subprocess, "Popen") as cancel:
            with self.assertRaises(KeyboardInterrupt):
                c.on_github("tree", self.tmp.name, [], True)
            find.assert_called_once()
            branch, tree, head = find.call_args.args
            self.assertNotEqual(branch, "tmp/zio-suite-tree")
            self.assertEqual((tree, head), ("tree", "mine"))
            self.assertIn("--commit mine", cancel.call_args.args[0])
            self.assertIn(f"--force-with-lease=refs/heads/{branch}:mine", git.call_args.args)


if __name__ == "__main__":
    unittest.main(buffer=True)
