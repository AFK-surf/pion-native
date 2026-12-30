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


# Stands for gh: it answers out of the files that `run_script` wrote, and writes down what it was asked (0x1f behind each
# word, 0x1e behind each call). It is sh and jq, since each call of one in Python took longer than all else that a test does.
FAKE_GH = r"""#!/bin/sh
no() { echo "unexpected: gh $asked" >&2; exit 2; }
wait_barrier() {
  bdir=$1 btag=$2 bwant=$3
  mkdir -p "$bdir" || exit 3
  printf '%s\n' "$$" >"$bdir/$btag.tmp" && mv "$bdir/$btag.tmp" "$bdir/$btag"
  bi=0
  while [ "$bi" -lt 100 ]; do
    bc=$(ls -1 "$bdir" 2>/dev/null | grep -vc '\.tmp$' || true)
    if [ "$bc" -ge "$bwant" ]; then
      return 0
    fi
    sleep 0.05
    bi=$((bi + 1))
  done
  echo "barrier timeout at $btag ($bc/$bwant)" >&2
  exit 3
}
asked=$*
{ printf '%s\037' "$@"; printf '\036'; } >>"$FAKE_GH/calls"
if [ -e "$FAKE_GH/check_no_update_notifier" ]; then
  [ "${GH_NO_UPDATE_NOTIFIER:-}" = 1 ] || { echo "missing GH_NO_UPDATE_NOTIFIER=1" >&2; exit 4; }
fi
[ ! -e "$FAKE_GH/hangs" ] || exec sleep 5 # as one process, like gh itself: whoever gives up kills that alone
case "$1 $2" in
"run download")
  run=$3 name="" dir=""
  shift 3
  while [ $# -gt 0 ]; do
    case "$1" in --name) name=$2 ;; --dir) dir=$2 ;; --repo) ;; *) no ;; esac
    shift 2
  done
  if [ -e "$FAKE_GH/dl_barrier" ]; then
    wait_barrier "$FAKE_GH/dl_started" "$name" "$(cat "$FAKE_GH/dl_barrier")"
  fi
  exec cp "$FAKE_GH/$run:$name" "$dir/passed.tar" ;;
"api "*)
  shift
  jq="" name="" at=""
  while [ $# -gt 0 ]; do
    case "$1" in
    --jq) jq=$2; shift ;;
    --method) shift ;;
    -f) case "$2" in name=*) name=${2#name=} ;; esac; shift ;;
    *) at=$1 ;;
    esac
    shift
  done
  case "$at" in
  */commits/*/pulls) at=commit_pulls ;;
  */pulls) at=recent_pulls ;;
  */actions/artifacts)
    if [ -n "$name" ]; then
      at="art:$name"
    else
      at=all_artifacts
    fi ;;
  *) no ;;
  esac
  if [ -e "$FAKE_GH/meta_barrier" ] && [ -z "$name" ]; then
    wait_barrier "$FAKE_GH/meta_started" "$at" "$(cat "$FAKE_GH/meta_barrier")"
  fi
  exec jq -r "$jq" "$FAKE_GH/$at" ;;
esac
no
"""


def extract_jq_expressions():
    text = SCRIPT.read_text(encoding="utf-8")
    exprs = re.findall(r"--jq\s+\\\s*\n\s*'([^']+)'", text)
    if len(exprs) != 4:
        raise AssertionError(f"expected 4 --jq expressions in c-passes.sh, got {len(exprs)}")
    return exprs


class CPassesTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.bin_dir = self.root / "bin"
        self.bin_dir.mkdir()
        self.passed_dir = self.root / "passed"
        self.fake_dir = self.root / "fake"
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
        shutil.rmtree(self.fake_dir, ignore_errors=True)
        self.fake_dir.mkdir()
        for name in ("commit_pulls", "recent_pulls"):
            (self.fake_dir / name).write_text(json.dumps(state.get(name, [])), encoding="utf-8")
        for name, found in state["artifacts"].items():
            (self.fake_dir / f"art:{name}").write_text(json.dumps({"artifacts": found}), encoding="utf-8")
        if "all_artifacts" in state:
            all_arts = state["all_artifacts"]
        else:
            all_arts = []
            for name, found in state["artifacts"].items():
                for item in found:
                    entry = dict(item)
                    entry.setdefault("name", name)
                    all_arts.append(entry)
            all_arts.sort(key=lambda a: a.get("id", 0), reverse=True)
        (self.fake_dir / "all_artifacts").write_text(json.dumps({"artifacts": all_arts}), encoding="utf-8")
        for name, tar in state.get("tars", {}).items():
            shutil.copyfile(tar, self.fake_dir / name)
        if state.get("dl_barrier") is not None:
            (self.fake_dir / "dl_barrier").write_text(str(state["dl_barrier"]), encoding="utf-8")
        if state.get("meta_barrier") is not None:
            (self.fake_dir / "meta_barrier").write_text(str(state["meta_barrier"]), encoding="utf-8")
        if state.get("check_no_update_notifier"):
            (self.fake_dir / "check_no_update_notifier").touch()
        if state.get("hangs"):
            (self.fake_dir / "hangs").touch()
        env = {
            "PATH": f"{self.bin_dir}:{os.environ['PATH']}",
            "C_SUITE_PASSED": str(self.passed_dir),
            "C_PASSES_NOW": str(NOW),
            "GITHUB_REPOSITORY": REPO,
            "RUNNER_OS": RUNNER_OS,
            "GITHUB_EVENT_NAME": "pull_request",
            "GITHUB_REF": "refs/pull/615/merge",
            "GITHUB_SHA": "a" * 40,
            "FAKE_GH": str(self.fake_dir),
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
        log = self.fake_dir / "calls"
        calls = log.read_text(encoding="utf-8").split("\x1e")[:-1] if log.exists() else []
        return proc, [call.split("\x1f")[:-1] for call in calls]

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
        exact_jq, recent_jq, list_jq, commit_jq = extract_jq_expressions()
        env = dict(
            os.environ,
            GITHUB_SHA="a" * 40,
            GITHUB_REPOSITORY=REPO,
            C_PASSES_CUTOFF=str(NOW - 600),
            C_PASSES_PRIMARY_PR="614",
            C_PASSES_RECENT_LIMIT="3",
            C_PASSES_NAME_PREFIX="c-suite-passed-pr",
            C_PASSES_NAME_SUFFIX=f"-{RUNNER_OS}",
        )
        samples = [
            (
                exact_jq,
                {"artifacts": [self.artifact(1, 2001, iso(NOW), expired=False)]},
                "2001\n",
            ),
            (
                list_jq,
                {
                    "artifacts": [
                        dict(self.artifact(1, 2001, iso(NOW - 10)), name=f"c-suite-passed-pr615-{RUNNER_OS}"),
                        dict(self.artifact(2, 2002, iso(NOW - 5)), name=f"c-suite-passed-pr615-{RUNNER_OS}"),
                        dict(self.artifact(3, 2003, iso(NOW - 1)), name=f"c-suite-passed-pr6150-{RUNNER_OS}"),
                        dict(self.artifact(4, 2004, iso(NOW - 2)), name=f"c-suite-passed-pr611-{RUNNER_OS}"),
                        dict(self.artifact(5, 2005, iso(NOW - 1)), name=f"c-suite-passed-pr012-{RUNNER_OS}"),
                        dict(self.artifact(6, 2006, iso(NOW - 1)), name=f"c-suite-passed-pr615-extra-{RUNNER_OS}"),
                    ]
                },
                "PARTIAL\n611 2004\n615 2002\n6150 2003\n",
            ),
            (
                commit_jq,
                [
                    self.pr_entry(613, iso(NOW - 20), head_repo=REPO, merge_commit_sha="b" * 40),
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
        recent_calls = [c for c in calls if f"repos/{REPO}/pulls" in c]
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
        art_calls = [c for c in calls if f"repos/{REPO}/actions/artifacts" in c]
        self.assertEqual(len(art_calls), 1)
        self.assertIn("per_page=100", art_calls[0])
        self.assertFalse(any(w.startswith("name=") for w in art_calls[0]))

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
                f"2006:c-suite-passed-pr706-{RUNNER_OS}": self.write_tar("expired", {pass_key("udp", "7"): "expired\n"}),
                f"2007:c-suite-passed-pr707-{RUNNER_OS}": self.write_tar("cross", {pass_key("udp", "8"): "cross-repo\n"}),
                f"2008:c-suite-passed-pr708-{RUNNER_OS}": tar_traversal,
                f"2009:c-suite-passed-pr709-{RUNNER_OS}": tar_good,
            },
        }
        proc, calls = self.run_script(state, extra_env={"C_PASSES_RECENT_LIMIT": "9"})  # more than there are
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.passed_files(), {k_good: "valid-record\n"})
        art_calls = [c for c in calls if f"repos/{REPO}/actions/artifacts" in c]
        self.assertEqual(len(art_calls), 1)
        self.assertIn("per_page=100", art_calls[0])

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
        self.assertFalse(any(f"repos/{REPO}/pulls" in c for c in calls))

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
            "tars": { # none of run 5012, whose download fails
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
        hanging_state = dict(state, hangs=True)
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
        art_calls = [c for c in calls if f"repos/{REPO}/actions/artifacts" in c]
        self.assertEqual(len(art_calls), 1)
        self.assertIn("per_page=100", art_calls[0])

        for bad in ("../evil", "-bad", "bad/prefix", "bad prefix"):
            with self.subTest(bad=bad):
                proc, calls = self.run_script(
                    {"artifacts": {}},
                    extra_env={"C_PASSES_ARTIFACT_PREFIX": bad},
                )
                self.assertEqual(proc.returncode, 2)
                self.assertEqual(calls, [])

    def test_primary_pr_falls_back_when_absent_from_first_100_artifacts(self):
        k_own = pass_key("aio", "1")
        k_recent = pass_key("udp", "2")
        tar_615 = self.write_tar("fb615", {k_own: "own-fb\n"})
        tar_603 = self.write_tar("fb603", {k_recent: "recent-fb\n"})
        filler = [
            dict(
                self.artifact(1000 + i, 8000 + i, iso(NOW - i)),
                name=f"c-suite-passed-pr9{i:03d}-{RUNNER_OS}",
            )
            for i in range(99)
        ]
        # 100 items total (page FULL): recent #603 is on the page, primary #615 fell off page 1.
        all_arts = [
            dict(self.artifact(2000, 9603, iso(NOW - 5)), name=f"c-suite-passed-pr603-{RUNNER_OS}"),
        ] + filler
        state = {
            "recent_pulls": [self.pr_entry(603, iso(NOW - 30))],
            "all_artifacts": all_arts,
            "artifacts": {
                f"c-suite-passed-pr615-{RUNNER_OS}": [self.artifact(500, 9615, iso(NOW - 120))],
            },
            "tars": {
                f"9615:c-suite-passed-pr615-{RUNNER_OS}": tar_615,
                f"9603:c-suite-passed-pr603-{RUNNER_OS}": tar_603,
            },
        }
        proc, calls = self.run_script(state)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.passed_files(), {k_own: "own-fb\n", k_recent: "recent-fb\n"})
        art_calls = [c for c in calls if f"repos/{REPO}/actions/artifacts" in c]
        self.assertEqual(len(art_calls), 2)
        self.assertIn("per_page=100", art_calls[0])
        self.assertIn(f"name=c-suite-passed-pr615-{RUNNER_OS}", art_calls[1])

    def test_single_list_fallback_when_primary_only_expired_or_fork_on_full_page(self):
        k_own = pass_key("tcp", "3")
        tar_615 = self.write_tar("fb_exp_615", {k_own: "own-valid-older\n"})
        filler = [
            dict(
                self.artifact(1000 + i, 8100 + i, iso(NOW - i)),
                name=f"c-suite-passed-pr9{i:03d}-{RUNNER_OS}",
            )
            for i in range(98)
        ]
        all_arts = [
            dict(self.artifact(2001, 7001, iso(NOW - 1), expired=True), name=f"c-suite-passed-pr615-{RUNNER_OS}"),
            dict(
                self.artifact(2002, 7002, iso(NOW - 2), head_repo_id=999, repo_id=100),
                name=f"c-suite-passed-pr615-{RUNNER_OS}",
            ),
        ] + filler
        state = {
            "recent_pulls": [self.pr_entry(603, iso(NOW - 30))],
            "all_artifacts": all_arts,
            "artifacts": {
                f"c-suite-passed-pr615-{RUNNER_OS}": [
                    self.artifact(2001, 7001, iso(NOW - 1), expired=True),
                    self.artifact(2002, 7002, iso(NOW - 2), head_repo_id=999, repo_id=100),
                    self.artifact(500, 7615, iso(NOW - 200)),
                ],
            },
            "tars": {
                f"7615:c-suite-passed-pr615-{RUNNER_OS}": tar_615,
            },
        }
        proc, calls = self.run_script(state)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.passed_files(), {k_own: "own-valid-older\n"})
        art_calls = [c for c in calls if f"repos/{REPO}/actions/artifacts" in c]
        self.assertEqual(len(art_calls), 2)
        self.assertIn(f"name=c-suite-passed-pr615-{RUNNER_OS}", art_calls[1])

    def test_single_list_skips_prefix_collisions_and_skips_fallback_when_partial(self):
        k_coll = pass_key("aio", "9")
        state = {
            "recent_pulls": [self.pr_entry(603, iso(NOW - 30))],
            "all_artifacts": [
                dict(self.artifact(10, 96150, iso(NOW - 1)), name=f"c-suite-passed-pr6150-{RUNNER_OS}"),
                dict(self.artifact(11, 96151, iso(NOW - 1)), name=f"c-suite-passed-pr0615-{RUNNER_OS}"),
                dict(self.artifact(12, 96152, iso(NOW - 1)), name=f"c-suite-passed-pr615-extra-{RUNNER_OS}"),
            ],
            "artifacts": {
                f"c-suite-passed-pr615-{RUNNER_OS}": [],
            },
            "tars": {
                f"96150:c-suite-passed-pr6150-{RUNNER_OS}": self.write_tar("coll", {k_coll: "wrong\n"}),
            },
        }
        proc, calls = self.run_script(state)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.passed_files(), {})
        art_calls = [c for c in calls if f"repos/{REPO}/actions/artifacts" in c]
        self.assertEqual(len(art_calls), 1)
        self.assertFalse(any(w.startswith("name=") for w in art_calls[0]))

    def test_pull_request_fetches_recent_and_artifacts_concurrently(self):
        k_own = pass_key("aio", "5")
        tar_615 = self.write_tar("pr615conc", {k_own: "own\n"})
        state = {
            "recent_pulls": [],
            "artifacts": {
                f"c-suite-passed-pr615-{RUNNER_OS}": [self.artifact(40, 5615, iso(NOW - 5))],
            },
            "tars": {
                f"5615:c-suite-passed-pr615-{RUNNER_OS}": tar_615,
            },
            "meta_barrier": 2,
            "check_no_update_notifier": True,
        }
        proc, calls = self.run_script(state)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.passed_files(), {k_own: "own\n"})
        self.assertEqual(sum(1 for c in calls if f"repos/{REPO}/pulls" in c), 1)
        art_calls = [c for c in calls if f"repos/{REPO}/actions/artifacts" in c]
        self.assertEqual(len(art_calls), 1)
        self.assertIn("per_page=100", art_calls[0])

    def test_push_main_fetches_commit_recent_and_artifacts_concurrently(self):
        sha = "c" * 40
        k_614 = pass_key("aio", "6")
        k_613 = pass_key("udp", "7")
        state = {
            "commit_pulls": [self.pr_entry(614, iso(NOW - 10), merge_commit_sha=sha)],
            "recent_pulls": [
                self.pr_entry(614, iso(NOW - 10)),
                self.pr_entry(613, iso(NOW - 40)),
            ],
            "artifacts": {
                f"c-suite-passed-pr614-{RUNNER_OS}": [self.artifact(30, 6014, iso(NOW - 20))],
                f"c-suite-passed-pr613-{RUNNER_OS}": [self.artifact(25, 6013, iso(NOW - 50))],
            },
            "tars": {
                f"6014:c-suite-passed-pr614-{RUNNER_OS}": self.write_tar("m614", {k_614: "614\n"}),
                f"6013:c-suite-passed-pr613-{RUNNER_OS}": self.write_tar("m613", {k_613: "613\n"}),
            },
            "meta_barrier": 3,
            "check_no_update_notifier": True,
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
        self.assertEqual(self.passed_files(), {k_614: "614\n", k_613: "613\n"})
        art_calls = [c for c in calls if f"repos/{REPO}/actions/artifacts" in c]
        self.assertEqual(len(art_calls), 1)
        self.assertIn("per_page=100", art_calls[0])

    def test_parallel_downloads_overlap_and_preserve_priority_order(self):
        k_shared = pass_key("sqlite", "a")
        k_recent_tie = pass_key("udp", "b")
        k_615 = pass_key("aio", "1")
        k_801 = pass_key("tcp", "2")
        k_802 = pass_key("opus", "3")
        k_803 = pass_key("gpu", "4")
        state = {
            "recent_pulls": [
                self.pr_entry(801, iso(NOW - 10)),
                self.pr_entry(802, iso(NOW - 20)),
                self.pr_entry(803, iso(NOW - 30)),
            ],
            "artifacts": {
                f"c-suite-passed-pr615-{RUNNER_OS}": [self.artifact(40, 4615, iso(NOW - 5))],
                f"c-suite-passed-pr801-{RUNNER_OS}": [self.artifact(30, 4801, iso(NOW - 10))],
                f"c-suite-passed-pr802-{RUNNER_OS}": [self.artifact(20, 4802, iso(NOW - 20))],
                f"c-suite-passed-pr803-{RUNNER_OS}": [self.artifact(10, 4803, iso(NOW - 30))],
            },
            "tars": {
                f"4615:c-suite-passed-pr615-{RUNNER_OS}": self.write_tar("p615", {k_shared: "from-615\n", k_615: "615\n"}),
                f"4801:c-suite-passed-pr801-{RUNNER_OS}": self.write_tar("p801", {k_shared: "from-801\n", k_recent_tie: "from-801\n", k_801: "801\n"}),
                f"4802:c-suite-passed-pr802-{RUNNER_OS}": self.write_tar("p802", {k_shared: "from-802\n", k_recent_tie: "from-802\n", k_802: "802\n"}),
                f"4803:c-suite-passed-pr803-{RUNNER_OS}": self.write_tar("p803", {k_shared: "from-803\n", k_recent_tie: "from-803\n", k_803: "803\n"}),
            },
            "dl_barrier": 4,
            "check_no_update_notifier": True,
        }
        proc, calls = self.run_script(state)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(
            self.passed_files(),
            {
                k_shared: "from-615\n",
                k_recent_tie: "from-801\n",
                k_615: "615\n",
                k_801: "801\n",
                k_802: "802\n",
                k_803: "803\n",
            },
        )
        lines = [line for line in proc.stdout.splitlines() if line.startswith("C passes: took ")]
        self.assertEqual(
            lines,
            [
                "C passes: took 2 from run 4615 of pull request #615",
                "C passes: took 2 from run 4801 of pull request #801",
                "C passes: took 1 from run 4802 of pull request #802",
                "C passes: took 1 from run 4803 of pull request #803",
            ],
        )
        art_calls = [c for c in calls if f"repos/{REPO}/actions/artifacts" in c]
        self.assertEqual(len(art_calls), 1)


if __name__ == "__main__":
    unittest.main()
