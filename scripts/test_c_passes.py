#!/usr/bin/env python3
"""Offline unit tests for scripts/c-passes.sh."""

import io
import json
import os
import re
import shutil
import stat
import subprocess
import tarfile
import tempfile
import textwrap
import time
import unittest
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "scripts" / "c-passes.sh"
REPO = "AFK-surf/pion-native"
RUNNER_OS = "Linux"
NOW = 1798368000  # 2026-12-27T10:40:00Z


def iso(epoch):
    return datetime.fromtimestamp(epoch, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def pass_key(pkg, tag):
    digest = (tag * 64)[:64]
    return f"{pkg}-{digest}"


def make_tar(path, entries):
    """Create a passed.tar archive containing regular files and optional symlinks."""
    with tarfile.open(path, "w") as tf:
        for name, spec in entries.items():
            if isinstance(spec, tuple) and spec[0] == "symlink":
                info = tarfile.TarInfo(name=name)
                info.type = tarfile.SYMTYPE
                info.linkname = spec[1]
                tf.addfile(info)
            else:
                data = spec.encode("ascii") if isinstance(spec, str) else spec
                info = tarfile.TarInfo(name=name)
                info.size = len(data)
                info.mode = 0o644
                tf.addfile(info, io.BytesIO(data))


FAKE_GH = "#!/usr/bin/env python3\n" + textwrap.dedent(
    r"""
    import json
    import os
    import shutil
    import subprocess
    import sys
    import time
    from pathlib import Path

    state_path = Path(os.environ["FAKE_GH_STATE"])
    state = json.loads(state_path.read_text(encoding="utf-8"))
    log_path = Path(os.environ["FAKE_GH_LOG"])

    args = sys.argv[1:]
    with log_path.open("a", encoding="utf-8") as fh:
        fh.write(json.dumps({
            "args": args,
            "env": {
                "GITHUB_SHA": os.environ.get("GITHUB_SHA"),
                "GITHUB_REPOSITORY": os.environ.get("GITHUB_REPOSITORY"),
                "C_PASSES_CUTOFF": os.environ.get("C_PASSES_CUTOFF"),
                "C_PASSES_PRIMARY_PR": os.environ.get("C_PASSES_PRIMARY_PR"),
                "C_PASSES_RECENT_LIMIT": os.environ.get("C_PASSES_RECENT_LIMIT"),
            },
        }) + "\n")

    sleep_s = float(state.get("sleep", 0))
    if sleep_s > 0:
        time.sleep(sleep_s)

    def run_jq(expr, payload):
        jq_bin = shutil.which("jq")
        if jq_bin is None:
            sys.stderr.write("jq is required by fake gh\n")
            sys.exit(2)
        proc = subprocess.run(
            [jq_bin, "-r", expr],
            input=json.dumps(payload),
            text=True,
            capture_output=True,
        )
        if proc.returncode != 0:
            sys.stderr.write(proc.stderr)
            sys.exit(proc.returncode)
        sys.stdout.write(proc.stdout)

    if len(args) >= 2 and args[0] == "api":
        jq_expr = None
        fields = {}
        endpoint = None
        i = 1
        while i < len(args):
            a = args[i]
            if a == "--jq":
                jq_expr = args[i + 1]
                i += 2
            elif a == "--method":
                i += 2
            elif a == "-f":
                k, v = args[i + 1].split("=", 1)
                fields[k] = v
                i += 2
            else:
                endpoint = a
                i += 1
        if endpoint is None or jq_expr is None:
            sys.stderr.write(f"unexpected gh api args: {args}\n")
            sys.exit(2)
        if endpoint.endswith("/pulls") and "/commits/" in endpoint:
            if state.get("fail_commit_pulls"):
                sys.exit(1)
            payload = state.get("commit_pulls", [])
        elif endpoint.endswith("/pulls"):
            if state.get("fail_recent_pulls"):
                sys.exit(1)
            payload = state.get("recent_pulls", [])
        elif endpoint.endswith("/actions/artifacts"):
            name = fields.get("name", "")
            if name in state.get("fail_artifact_names", []):
                sys.exit(1)
            payload = {"artifacts": state.get("artifacts", {}).get(name, [])}
        else:
            sys.stderr.write(f"unexpected endpoint: {endpoint}\n")
            sys.exit(2)
        run_jq(jq_expr, payload)
        sys.exit(0)

    if len(args) >= 3 and args[0] == "run" and args[1] == "download":
        run_id = args[2]
        name = None
        target_dir = None
        i = 3
        while i < len(args):
            if args[i] == "--name":
                name = args[i + 1]
                i += 2
            elif args[i] == "--dir":
                target_dir = args[i + 1]
                i += 2
            elif args[i] == "--repo":
                i += 2
            else:
                i += 1
        if run_id in state.get("fail_download_runs", []):
            sys.exit(1)
        src = state.get("tars", {}).get(f"{run_id}:{name}")
        if not src:
            sys.exit(1)
        out = Path(target_dir) / "passed.tar"
        out.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, out)
        sys.exit(0)

    sys.stderr.write(f"unexpected gh args: {args}\n")
    sys.exit(2)
    """
)


def extract_jq_expressions():
    text = SCRIPT.read_text(encoding="utf-8")
    exprs = re.findall(r"--jq\s+\\\s*\n\s*'([^']+)'", text)
    if len(exprs) != 3:
        raise AssertionError(f"expected 3 --jq expressions in c-passes.sh, got {len(exprs)}")
    return exprs


class CPassesTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.bin_dir = self.root / "bin"
        self.bin_dir.mkdir()
        self.passed_dir = self.root / "passed"
        self.state_path = self.root / "state.json"
        self.log_path = self.root / "calls.jsonl"
        self.tars_dir = self.root / "tars"
        self.tars_dir.mkdir()

        gh_path = self.bin_dir / "gh"
        gh_path.write_text(FAKE_GH, encoding="utf-8")
        gh_path.chmod(gh_path.stat().st_mode | stat.S_IXUSR)

    def tearDown(self):
        self.tmp.cleanup()

    def write_tar(self, label, entries):
        path = self.tars_dir / f"{label}.tar"
        make_tar(path, entries)
        return str(path)

    def artifact(self, art_id, run_id, updated_at, created_at=None, expired=False,
                 head_repo_id=100, repo_id=100):
        return {
            "id": art_id,
            "expired": expired,
            "created_at": created_at or updated_at,
            "updated_at": updated_at,
            "workflow_run": {
                "id": run_id,
                "head_repository_id": head_repo_id,
                "repository_id": repo_id,
            },
        }

    def pr_entry(self, number, merged_at, base_ref="main", head_repo=REPO,
                 merge_commit_sha=None):
        entry = {
            "number": number,
            "merged_at": merged_at,
            "base": {"ref": base_ref},
            "head": {"repo": None if head_repo is None else {"full_name": head_repo}},
        }
        if merge_commit_sha is not None:
            entry["merge_commit_sha"] = merge_commit_sha
        return entry

    def run_script(self, state, extra_env=None):
        self.state_path.write_text(json.dumps(state), encoding="utf-8")
        if self.log_path.exists():
            self.log_path.unlink()
        env = {
            "PATH": f"{self.bin_dir}:{os.environ['PATH']}",
            "C_SUITE_PASSED": str(self.passed_dir),
            "C_PASSES_NOW": str(NOW),
            "GITHUB_REPOSITORY": REPO,
            "RUNNER_OS": RUNNER_OS,
            "GITHUB_EVENT_NAME": "pull_request",
            "GITHUB_REF": "refs/pull/615/merge",
            "GITHUB_SHA": "a" * 40,
            "FAKE_GH_STATE": str(self.state_path),
            "FAKE_GH_LOG": str(self.log_path),
        }
        if extra_env:
            env.update(extra_env)
        proc = subprocess.run(
            ["sh", str(SCRIPT)],
            env=env,
            text=True,
            capture_output=True,
            timeout=15,
        )
        calls = []
        if self.log_path.exists():
            for line in self.log_path.read_text(encoding="utf-8").splitlines():
                calls.append(json.loads(line))
        return proc, calls

    def passed_files(self):
        if not self.passed_dir.exists():
            return {}
        return {
            p.name: p.read_text(encoding="ascii")
            for p in self.passed_dir.iterdir()
        }

    def test_shell_syntax_and_jq_expressions(self):
        proc = subprocess.run(["sh", "-n", str(SCRIPT)], capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        jq_bin = shutil.which("jq")
        self.assertIsNotNone(jq_bin, "jq must be installed to validate --jq expressions")
        art_jq, commit_jq, recent_jq = extract_jq_expressions()
        env = dict(
            os.environ,
            GITHUB_SHA="a" * 40,
            GITHUB_REPOSITORY=REPO,
            C_PASSES_CUTOFF=str(NOW - 600),
            C_PASSES_PRIMARY_PR="614",
            C_PASSES_RECENT_LIMIT="3",
        )
        samples = [
            (
                art_jq,
                {"artifacts": [self.artifact(1, 2001, iso(NOW), expired=False)]},
                "2001\n",
            ),
            (
                commit_jq,
                [
                    self.pr_entry(614, iso(NOW - 10), head_repo=None, merge_commit_sha="a" * 40),
                    self.pr_entry(615, iso(NOW - 5), head_repo=REPO, merge_commit_sha="a" * 40),
                ],
                "615\n",
            ),
            (
                recent_jq,
                [
                    self.pr_entry(614, iso(NOW - 10), head_repo=REPO),
                    self.pr_entry(613, None, head_repo=REPO),
                    self.pr_entry(612, iso(NOW - 20), head_repo=None),
                    self.pr_entry(611, iso(NOW - 30), head_repo=REPO),
                ],
                "611\n",
            ),
        ]
        for expr, payload, expected in samples:
            res = subprocess.run(
                [jq_bin, "-r", expr],
                input=json.dumps(payload),
                env=env,
                text=True,
                capture_output=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stdout, expected)

    def test_pr_att1_without_own_artifact_takes_recent_main_pr(self):
        ffmpeg_key = pass_key("ffmpeg", "1")
        tar_603 = self.write_tar("603", {ffmpeg_key: "ffmpeg-ok\n"})
        state = {
            "recent_pulls": [self.pr_entry(603, iso(NOW - 120))],
            "artifacts": {
                f"c-suite-passed-pr615-{RUNNER_OS}": [],
                f"c-suite-passed-pr603-{RUNNER_OS}": [self.artifact(10, 1003, iso(NOW - 100))],
            },
            "tars": {
                f"1003:c-suite-passed-pr603-{RUNNER_OS}": tar_603,
            },
        }
        proc, calls = self.run_script(state)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.passed_files(), {ffmpeg_key: "ffmpeg-ok\n"})
        self.assertIn("C passes: took 1 from run 1003 of pull request #603", proc.stdout)
        self.assertNotIn("C passes: none taken", proc.stdout)
        recent_calls = [c for c in calls if "repos/AFK-surf/pion-native/pulls" in c["args"]]
        self.assertEqual(len(recent_calls), 1)

    def test_pr_merges_own_and_recent_without_overwriting_existing(self):
        k_existing = pass_key("sqlite", "a")
        k_own = pass_key("udp", "b")
        k_shared = pass_key("tcp", "c")
        k_recent = pass_key("ffmpeg", "d")
        self.passed_dir.mkdir(parents=True)
        (self.passed_dir / k_existing).write_text("keep-existing\n", encoding="ascii")

        tar_615 = self.write_tar("615", {
            k_existing: "overwrite-from-own\n",
            k_own: "own-udp\n",
            k_shared: "own-tcp\n",
        })
        tar_603 = self.write_tar("603", {
            k_existing: "overwrite-from-recent\n",
            k_shared: "recent-tcp\n",
            k_recent: "recent-ffmpeg\n",
        })
        state = {
            "recent_pulls": [self.pr_entry(603, iso(NOW - 60))],
            "artifacts": {
                f"c-suite-passed-pr615-{RUNNER_OS}": [self.artifact(20, 1015, iso(NOW - 30))],
                f"c-suite-passed-pr603-{RUNNER_OS}": [self.artifact(10, 1003, iso(NOW - 50))],
            },
            "tars": {
                f"1015:c-suite-passed-pr615-{RUNNER_OS}": tar_615,
                f"1003:c-suite-passed-pr603-{RUNNER_OS}": tar_603,
            },
        }
        proc, _ = self.run_script(state)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.passed_files(), {
            k_existing: "keep-existing\n",
            k_own: "own-udp\n",
            k_shared: "own-tcp\n",
            k_recent: "recent-ffmpeg\n",
        })
        self.assertIn("C passes: took 2 from run 1015 of pull request #615", proc.stdout)
        self.assertIn("C passes: took 1 from run 1003 of pull request #603", proc.stdout)

    def test_push_main_takes_primary_and_recent_without_duplicate(self):
        sha = "b" * 40
        k_614 = pass_key("aio", "e")
        k_613 = pass_key("ffmpeg", "f")
        tar_614 = self.write_tar("614", {k_614: "aio-614\n"})
        tar_613 = self.write_tar("613", {k_613: "ffmpeg-613\n"})
        state = {
            "commit_pulls": [self.pr_entry(614, iso(NOW - 10), merge_commit_sha=sha)],
            "recent_pulls": [
                self.pr_entry(614, iso(NOW - 10)),
                self.pr_entry(613, iso(NOW - 40)),
            ],
            "artifacts": {
                f"c-suite-passed-pr614-{RUNNER_OS}": [self.artifact(30, 1014, iso(NOW - 20))],
                f"c-suite-passed-pr613-{RUNNER_OS}": [self.artifact(25, 1013, iso(NOW - 50))],
            },
            "tars": {
                f"1014:c-suite-passed-pr614-{RUNNER_OS}": tar_614,
                f"1013:c-suite-passed-pr613-{RUNNER_OS}": tar_613,
            },
        }
        proc, calls = self.run_script(
            state,
            extra_env={
                "GITHUB_EVENT_NAME": "push",
                "GITHUB_REF": "refs/heads/main",
                "GITHUB_SHA": sha,
            },
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.passed_files(), {k_614: "aio-614\n", k_613: "ffmpeg-613\n"})
        art_calls = [
            c["args"] for c in calls
            if f"repos/{REPO}/actions/artifacts" in c["args"]
        ]
        pr614_queries = [a for a in art_calls if f"name=c-suite-passed-pr614-{RUNNER_OS}" in a]
        pr613_queries = [a for a in art_calls if f"name=c-suite-passed-pr613-{RUNNER_OS}" in a]
        self.assertEqual(len(pr614_queries), 1)
        self.assertEqual(len(pr613_queries), 1)

    def test_strict_filtering_of_prs_artifacts_and_tar_entries(self):
        k_good = pass_key("zstd", "1")
        k_upper = "ZSTD-" + "2" * 64
        k_short = "zstd-" + "3" * 63
        k_sym = pass_key("opus", "4")
        tar_traversal = self.write_tar("traversal", {
            "../escape-" + "5" * 64: "bad-path\n",
        })
        tar_good = self.write_tar("good", {
            k_good: "valid-record\n",
            k_upper: "bad-upper\n",
            k_short: "bad-short\n",
            k_sym: ("symlink", "/etc/passwd"),
            "sub/" + pass_key("tcp", "6"): "bad-subdir\n",
        })
        state = {
            "recent_pulls": [
                self.pr_entry(701, None),                                # unmerged closed PR
                self.pr_entry(702, iso(NOW - 30), head_repo="fork/x"),   # fork PR
                self.pr_entry(703, iso(NOW - 30), head_repo=None),       # deleted fork repo
                self.pr_entry(704, iso(NOW - 30), base_ref="dev"),       # non-main base
                self.pr_entry(705, iso(NOW - 601)),                      # older than 600s
                self.pr_entry(706, iso(NOW - 50)),                       # expired artifact only
                self.pr_entry(707, iso(NOW - 40)),                       # cross-repo artifact only
                self.pr_entry(708, iso(NOW - 20)),                       # path traversal tar
                self.pr_entry(709, iso(NOW - 25)),                       # valid PR with mixed tar
            ],
            "artifacts": {
                f"c-suite-passed-pr615-{RUNNER_OS}": [],
                f"c-suite-passed-pr706-{RUNNER_OS}": [self.artifact(1, 2006, iso(NOW - 45), expired=True)],
                f"c-suite-passed-pr707-{RUNNER_OS}": [
                    self.artifact(2, 2007, iso(NOW - 35), head_repo_id=999, repo_id=100)
                ],
                f"c-suite-passed-pr708-{RUNNER_OS}": [self.artifact(3, 2008, iso(NOW - 15))],
                f"c-suite-passed-pr709-{RUNNER_OS}": [self.artifact(4, 2009, iso(NOW - 10))],
            },
            "tars": {
                f"2008:c-suite-passed-pr708-{RUNNER_OS}": tar_traversal,
                f"2009:c-suite-passed-pr709-{RUNNER_OS}": tar_good,
            },
        }
        proc, calls = self.run_script(state)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.passed_files(), {k_good: "valid-record\n"})
        queried_names = []
        for c in calls:
            for i, arg in enumerate(c["args"]):
                if arg == "-f" and i + 1 < len(c["args"]) and c["args"][i + 1].startswith("name="):
                    queried_names.append(c["args"][i + 1].split("=", 1)[1])
        self.assertEqual(
            queried_names,
            [
                f"c-suite-passed-pr615-{RUNNER_OS}",
                f"c-suite-passed-pr708-{RUNNER_OS}",
                f"c-suite-passed-pr709-{RUNNER_OS}",
                f"c-suite-passed-pr707-{RUNNER_OS}",
            ],
        )

    def test_selects_newest_artifact_by_timestamp_not_id(self):
        k_new = pass_key("ffmpeg", "9")
        k_old = pass_key("ffmpeg", "8")
        tar_old = self.write_tar("old", {k_old: "old\n"})
        tar_new = self.write_tar("new", {k_new: "new\n"})
        state = {
            "recent_pulls": [self.pr_entry(610, iso(NOW - 30))],
            "artifacts": {
                f"c-suite-passed-pr615-{RUNNER_OS}": [],
                f"c-suite-passed-pr610-{RUNNER_OS}": [
                    self.artifact(999, 3001, iso(NOW - 90)),
                    self.artifact(100, 3002, iso(NOW - 10)),
                    self.artifact(500, 3003, None, created_at=iso(NOW - 50)),
                ],
            },
            "tars": {
                f"3001:c-suite-passed-pr610-{RUNNER_OS}": tar_old,
                f"3002:c-suite-passed-pr610-{RUNNER_OS}": tar_new,
            },
        }
        proc, _ = self.run_script(state)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.passed_files(), {k_new: "new\n"})
        self.assertIn("from run 3002 of pull request #610", proc.stdout)

    def test_recent_limit_zero_window_and_non_main_push(self):
        tars = {}
        artifacts = {f"c-suite-passed-pr615-{RUNNER_OS}": []}
        pulls = []
        for idx, num in enumerate((801, 802, 803, 804, 805)):
            pulls.append(self.pr_entry(num, iso(NOW - (idx + 1) * 30)))
            k = pass_key(f"pkg{num}", str(idx + 1))
            run_id = 4000 + num
            artifacts[f"c-suite-passed-pr{num}-{RUNNER_OS}"] = [self.artifact(num, run_id, iso(NOW - 10))]
            tars[f"{run_id}:c-suite-passed-pr{num}-{RUNNER_OS}"] = self.write_tar(str(num), {k: f"{num}\n"})
        state = {"recent_pulls": list(reversed(pulls)), "artifacts": artifacts, "tars": tars}

        # Default limit=3 takes 801, 802, 803 ordered by merged_at desc.
        proc, _ = self.run_script(state, extra_env={"C_PASSES_RECENT_LIMIT": "3"})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(
            set(self.passed_files().values()),
            {"801\n", "802\n", "803\n"},
        )

        # C_PASSES_RECENT_SECONDS=0 skips Step 2 entirely.
        shutil.rmtree(self.passed_dir)
        proc, calls = self.run_script(state, extra_env={"C_PASSES_RECENT_SECONDS": "0"})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.passed_files(), {})
        self.assertIn("C passes: none taken", proc.stdout)
        self.assertFalse(any(f"repos/{REPO}/pulls" in c["args"] for c in calls))

        # Push to non-main branch makes no gh calls at all.
        proc, calls = self.run_script(
            state,
            extra_env={"GITHUB_EVENT_NAME": "push", "GITHUB_REF": "refs/heads/feature"},
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(calls, [])
        self.assertIn("C passes: none taken", proc.stdout)

    def test_download_failure_continues_to_next_recent_pr(self):
        k_603 = pass_key("ffmpeg", "7")
        tar_603 = self.write_tar("603ok", {k_603: "ok\n"})
        state = {
            "recent_pulls": [
                self.pr_entry(612, iso(NOW - 20)),
                self.pr_entry(603, iso(NOW - 40)),
            ],
            "artifacts": {
                f"c-suite-passed-pr615-{RUNNER_OS}": [],
                f"c-suite-passed-pr612-{RUNNER_OS}": [self.artifact(12, 5012, iso(NOW - 10))],
                f"c-suite-passed-pr603-{RUNNER_OS}": [self.artifact(11, 5003, iso(NOW - 30))],
            },
            "fail_download_runs": ["5012"],
            "tars": {
                f"5003:c-suite-passed-pr603-{RUNNER_OS}": tar_603,
            },
        }
        proc, _ = self.run_script(state)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.passed_files(), {k_603: "ok\n"})

    def test_budget_exhausted_exits_zero_without_hanging(self):
        k_603 = pass_key("ffmpeg", "2")
        state = {
            "recent_pulls": [self.pr_entry(603, iso(NOW - 10))],
            "artifacts": {
                f"c-suite-passed-pr615-{RUNNER_OS}": [],
                f"c-suite-passed-pr603-{RUNNER_OS}": [self.artifact(1, 6003, iso(NOW - 5))],
            },
            "tars": {
                f"6003:c-suite-passed-pr603-{RUNNER_OS}": self.write_tar("b", {k_603: "x\n"}),
            },
        }
        proc, calls = self.run_script(state, extra_env={"C_PASSES_SECONDS": "0"})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(calls, [])
        self.assertEqual(self.passed_files(), {})
        self.assertIn("C passes: none taken (time budget exhausted)", proc.stdout)

        # Short budget kills a hanging gh call and returns 0 promptly.
        hanging_state = dict(state, sleep=5)
        start = time.monotonic()
        proc, _ = self.run_script(hanging_state, extra_env={"C_PASSES_SECONDS": "1"})
        elapsed = time.monotonic() - start
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertLess(elapsed, 4.0)
        self.assertIn("C passes: none taken (time budget exhausted)", proc.stdout)

    def test_custom_artifact_prefix_fetches_same_repo_only_and_rejects_bad_prefix(self):
        prefix = "ffmpeg-macos-c-passed"
        k_own = pass_key("ffmpeg_macos_c", "a")
        k_recent = pass_key("ffmpeg_macos_c", "b")
        k_fork = pass_key("ffmpeg_macos_c", "c")
        tar_own = self.write_tar("ff_own", {k_own: f"{k_own} {NOW} run 2015\n"})
        tar_recent = self.write_tar("ff_recent", {k_recent: f"{k_recent} {NOW} run 2010\n"})
        tar_fork = self.write_tar("ff_fork", {k_fork: f"{k_fork} {NOW} run 2099\n"})
        state = {
            "recent_pulls": [
                self.pr_entry(610, iso(NOW - 30)),
                self.pr_entry(611, iso(NOW - 20), head_repo="fork/x"),
                self.pr_entry(612, iso(NOW - 10)),
            ],
            "artifacts": {
                f"{prefix}-pr615-macOS": [self.artifact(1, 2015, iso(NOW - 5))],
                f"{prefix}-pr610-macOS": [self.artifact(2, 2010, iso(NOW - 15))],
                f"{prefix}-pr612-macOS": [
                    self.artifact(3, 2099, iso(NOW - 8), head_repo_id=999, repo_id=100)
                ],
                f"c-suite-passed-pr615-macOS": [self.artifact(4, 3015, iso(NOW - 1))],
            },
            "tars": {
                f"2015:{prefix}-pr615-macOS": tar_own,
                f"2010:{prefix}-pr610-macOS": tar_recent,
                f"2099:{prefix}-pr612-macOS": tar_fork,
            },
        }
        proc, calls = self.run_script(
            state,
            extra_env={
                "RUNNER_OS": "macOS",
                "C_PASSES_ARTIFACT_PREFIX": prefix,
            },
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(
            set(self.passed_files().keys()),
            {k_own, k_recent},
        )
        queried_names = []
        for c in calls:
            for i, arg in enumerate(c["args"]):
                if arg == "-f" and i + 1 < len(c["args"]) and c["args"][i + 1].startswith("name="):
                    queried_names.append(c["args"][i + 1].split("=", 1)[1])
        self.assertEqual(
            queried_names,
            [
                f"{prefix}-pr615-macOS",
                f"{prefix}-pr612-macOS",
                f"{prefix}-pr610-macOS",
            ],
        )

        for bad in ("../evil", "-bad", "bad/prefix", "bad prefix"):
            with self.subTest(bad=bad):
                proc, calls = self.run_script(
                    {"artifacts": {}},
                    extra_env={"C_PASSES_ARTIFACT_PREFIX": bad},
                )
                self.assertEqual(proc.returncode, 2)
                self.assertEqual(calls, [])


if __name__ == "__main__":
    unittest.main()
