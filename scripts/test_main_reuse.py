import io
import json
import unittest
import zipfile
from datetime import datetime, timedelta, timezone
from pathlib import Path
from unittest.mock import Mock

import main_reuse as m


class Reuse(unittest.TestCase):
    def setUp(self):
        self.now = datetime(2026, 12, 26, 5, tzinfo=timezone.utc)
        self.tree = "c" * 40
        repo = "example/native"
        self.env = dict(GITHUB_EVENT_NAME="push", GITHUB_REF=m.MAIN, GITHUB_SHA="a"*40,
                        GITHUB_REPOSITORY=repo, PION_REV="d"*40, DEB_KEY="apt-v1-image")
        self.pr = dict(number=7, merged_at="today", merge_commit_sha="a"*40, base=dict(ref="main"),
                       head=dict(sha="b"*40, repo=dict(full_name=repo)))
        success = dict(head_sha="b"*40, run_attempt=1, status="completed", conclusion="success")
        self.run = dict(success, id=8, event="pull_request", path=".github/workflows/ci.yml",
                        head_repository=dict(full_name=repo), head_commit=dict(id="b"*40, tree_id=self.tree))
        self.jobs = [dict(success, name=name) for name in m.JOBS.values()]
        self.files, self.proofs = [], {}
        self.keys = ["apt-v1-image"]
        for i, (platform, name) in enumerate(m.JOBS.items()):
            os = name.split()[0]
            key = f"c-suite-passed-v1-{os}-0123456789abcdef"
            self.keys.append(key)
            cas = git = ""
            if platform != "windows":
                arch, target = ("X64", "linux-x64") if i == 0 else ("ARM64", "darwin-arm64")
                cas = f"pion-native-cas-{platform}-{target}-" + "abc1234567890123-"*3 + "2026-12-26-h04"
                git = f"pion-native-git-{target}-abc1234567890123"
                self.keys.extend([cas, git, f"pionc-prebuilt-{os}-{arch}-{'d'*40}-v1"])
            self.files.append(dict(id=i, name=f"c-suite-passed-pr7-{os}", expired=False, size_in_bytes=99))
            self.proofs[str(i)] = [self.tree, key, cas, git]
        self.created = self.now

    def fetch(self, path):
        if path.startswith("commits/"):
            return json.dumps([self.pr])
        if path.startswith("actions/workflows/"):
            return json.dumps(dict(workflow_runs=[self.run], total_count=1))
        if path == "actions/runs/8/attempts/1/jobs":
            return json.dumps(dict(jobs=self.jobs, total_count=len(self.jobs)))
        if path == "actions/runs/8/artifacts":
            return json.dumps(dict(artifacts=self.files, total_count=len(self.files)))
        if path.startswith("actions/caches?"):
            return json.dumps(dict(total_count=len(self.keys), actions_caches=[
                dict(key=k, ref=m.MAIN, size_in_bytes=42, created_at=self.created.isoformat(),
                     last_accessed_at=self.now.isoformat()) for k in self.keys]))
        buf = io.BytesIO()
        with zipfile.ZipFile(buf, "w") as z:
            z.writestr("reuse.txt", "\n".join(self.proofs[path.split("/")[2]]) + "\n")
        return buf.getvalue()

    def skipped(self):
        return m.decide(self.env, self.tree, self.fetch, self.now)

    def test_both_trees(self):
        self.assertEqual(self.skipped(), set(m.JOBS))
        self.run["head_commit"]["tree_id"] = "e"*40
        self.assertEqual(self.skipped(), set(m.JOBS))
        self.proofs["1"][0] = "e"*40
        self.assertEqual(self.skipped(), {"linux", "windows"})
        self.run["head_commit"]["tree_id"] = self.tree
        self.assertEqual(self.skipped(), {"linux", "windows"})
        self.run["head_commit"]["id"] = "f"*40
        self.assertFalse(self.skipped())

    def test_fork(self):
        for repo in (self.pr["head"]["repo"], self.run["head_repository"]):
            name = repo["full_name"]
            repo["full_name"] = "fork/native"
            self.assertFalse(self.skipped())
            repo["full_name"] = name

    def test_first_success_only(self):
        for attempt in (2, True, "1"):
            self.run["run_attempt"] = attempt
            self.assertFalse(self.skipped())
        self.run["run_attempt"] = 1
        self.jobs[0]["run_attempt"] = 2
        self.jobs[1]["conclusion"] = "skipped"
        self.assertEqual(self.skipped(), {"windows"})
        self.jobs.append(self.jobs[2])
        self.assertFalse(self.skipped())

    def test_each_cache_required(self):
        for key in self.keys[:]:
            with self.subTest(key=key):
                platform = "windows" if "Windows" in key else "macos" if any(
                    s in key for s in ("darwin", "macOS")) else "linux"
                self.keys.remove(key)
                self.assertEqual(self.skipped(), set(m.JOBS) - {platform})
                self.keys.append(key)

    def test_c_pass_changed_or_expired_artifact(self):
        self.keys.insert(0, "c-suite-passed-v1-Windows-" + "a"*16)
        self.files[0]["expired"] = True
        self.assertEqual(self.skipped(), {"macos"})

    def test_refresh_age_and_utc_boundary(self):
        self.created -= timedelta(hours=4)
        self.assertEqual(self.skipped(), {"windows"})
        self.created = self.now
        self.now += timedelta(hours=3)
        self.assertEqual(self.skipped(), {"windows"})

    def test_api_error_rate_limit_and_bad_json(self):
        for fetch in (Mock(side_effect=TimeoutError), Mock(return_value=b'{"message":"rate limit"}'),
                      Mock(return_value=b"{"), Mock(return_value=b"[]")):
            self.assertFalse(m.reuse(self.env, self.tree, fetch))

    def test_missing_or_truncated_evidence(self):
        self.files.pop()
        self.assertEqual(self.skipped(), {"linux", "macos"})
        with self.assertRaises(ValueError):
            m.listing('{"total_count":2, "jobs":[{}]}', "jobs")

    def test_other_events_do_not_query(self):
        for event, ref in (("pull_request", m.MAIN), ("workflow_dispatch", m.MAIN), ("push", "refs/heads/dev")):
            self.env.update(GITHUB_EVENT_NAME=event, GITHUB_REF=ref)
            fetch = Mock()
            self.assertFalse(m.reuse(self.env, self.tree, fetch))
            fetch.assert_not_called()

    def test_workflow_fallback(self):
        workflow = Path(".github/workflows/ci.yml").read_text()
        self.assertIn("  main-reuse:\n    if: github.event_name == 'push' && github.ref == 'refs/heads/main'", workflow)
        for job in m.JOBS:
            self.assertIn(f"  {job}:\n    needs: main-reuse\n    if: " + "${{ !cancelled() && "
                          "(needs.main-reuse.result != 'success' || needs.main-reuse.outputs.skip_"
                          + job + " != 'true') }}", workflow)
        self.assertIn("  ci-policy:\n    uses:", workflow)


if __name__ == "__main__":
    unittest.main(verbosity=2)
