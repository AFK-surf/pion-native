from datetime import datetime, timedelta, timezone
from http.server import BaseHTTPRequestHandler, HTTPServer
import io
import re
import threading
import unittest
import urllib.parse
from unittest.mock import patch

import prune_tmp_branches as m

REPO = "AFK-surf/pion-native"
OWNER = "AFK-surf"
REPO_ID = "R_kgDOPruneTest123"
BASE = f"{m.API_BASE}/repos/{REPO}"


def _sha(n):
    return f"{n:040x}"


def _iso(dt):
    return dt.astimezone(timezone.utc).isoformat().replace("+00:00", "Z")


def _ref_entry(ref, sha, obj_type="commit"):
    return {"ref": ref, "object": {"type": obj_type, "sha": sha}}


def _commit(sha, committer_date, author_date=None):
    return {
        "sha": sha,
        "commit": {
            "committer": {"date": committer_date},
            "author": {"date": committer_date if author_date is None else author_date},
        },
    }


def _pr(head_ref, base_ref="main"):
    return {"head": {"ref": head_ref}, "base": {"ref": base_ref}}


def _run(run_id, status="completed"):
    return {"id": run_id, "status": status}


def _gql_ok():
    return 200, {"data": {"updateRefs": {"clientMutationId": None}}}, {}


class FakeGitHub:
    def __init__(self, now):
        self.now = now
        self.repo_response = (200, {"full_name": REPO, "node_id": REPO_ID}, {})
        self.refs = {"tmp/": [], "try/": []}
        self.pulls = []
        self.recheck_pulls_base = {}
        self.recheck_pulls_head = {}
        self.runs_by_branch = {}
        self.runs_by_sha = {}
        self.commits = {}
        self.current_refs = {}
        self.post_results = {}
        self.post_side_effects = {}
        self.errors = {}
        self.page_map = {}
        self.get_calls = []
        self.post_calls = []
        self.stream = io.StringIO()
        self.log_before_post = []

    def add_branch(self, branch, sha, *, commit_date=None, author_date=None, current_sha=None):
        prefix = "tmp/" if branch.startswith("tmp/") else "try/"
        self.refs[prefix].append(_ref_entry(f"refs/heads/{branch}", sha))
        if commit_date is not None:
            self.commits[sha] = _commit(sha, commit_date, author_date)
        self.current_refs[branch] = _ref_entry(
            f"refs/heads/{branch}",
            sha if current_sha is None else current_sha,
        )

    def api_get(self, url):
        self.get_calls.append(url)
        if url in self.errors:
            err = self.errors[url]
            if isinstance(err, Exception):
                raise err
            return err, None, {}
        if url in self.page_map:
            body, headers = self.page_map[url]
            return 200, body, headers

        if url == BASE:
            return self.repo_response
        if url == f"{BASE}/pulls?state=open&per_page=100":
            return 200, list(self.pulls), {}

        base_pr_prefix = f"{BASE}/pulls?state=open&base="
        if url.startswith(base_pr_prefix) and url.endswith("&per_page=100"):
            branch = urllib.parse.unquote(url[len(base_pr_prefix):-len("&per_page=100")])
            return 200, list(self.recheck_pulls_base.get(branch, [])), {}

        head_pr_prefix = f"{BASE}/pulls?state=open&head="
        if url.startswith(head_pr_prefix) and url.endswith("&per_page=100"):
            head = urllib.parse.unquote(url[len(head_pr_prefix):-len("&per_page=100")])
            return 200, list(self.recheck_pulls_head.get(head, [])), {}

        runs_branch_prefix = f"{BASE}/actions/runs?branch="
        if url.startswith(runs_branch_prefix) and url.endswith("&per_page=100"):
            branch = urllib.parse.unquote(url[len(runs_branch_prefix):-len("&per_page=100")])
            runs = list(self.runs_by_branch.get(branch, []))
            return 200, {"total_count": len(runs), "workflow_runs": runs}, {}

        runs_sha_prefix = f"{BASE}/actions/runs?head_sha="
        if url.startswith(runs_sha_prefix) and url.endswith("&per_page=100"):
            sha = url[len(runs_sha_prefix):-len("&per_page=100")]
            runs = list(self.runs_by_sha.get(sha, []))
            return 200, {"total_count": len(runs), "workflow_runs": runs}, {}

        for prefix in ("tmp/", "try/"):
            if url == f"{BASE}/git/matching-refs/heads/{prefix}?per_page=100":
                return 200, list(self.refs[prefix]), {}

        commit_prefix = f"{BASE}/commits/"
        if url.startswith(commit_prefix):
            sha = url[len(commit_prefix):]
            if sha in self.commits:
                return 200, self.commits[sha], {}
            return 404, None, {}

        ref_prefix = f"{BASE}/git/ref/heads/"
        if url.startswith(ref_prefix):
            encoded = url[len(ref_prefix):]
            branch = urllib.parse.unquote(encoded)
            if branch in self.current_refs:
                return 200, self.current_refs[branch], {}
            return 404, None, {}

        raise AssertionError(f"unexpected GET url: {url}")

    def api_post(self, url, payload):
        self.post_calls.append((url, payload))
        self.log_before_post.append(self.stream.getvalue())
        ref_update = payload["variables"]["refUpdates"][0]
        name = ref_update["name"]
        if name in self.post_side_effects:
            self.post_side_effects[name]()
        result = self.post_results.get(name, _gql_ok())
        if isinstance(result, Exception):
            raise result
        return result

    def deleted_ref_names(self):
        return [payload["variables"]["refUpdates"][0]["name"] for _, payload in self.post_calls]

    def run(self, *, dry_run=False, max_age_hours=24.0):
        return m.prune_branches(
            REPO,
            api_get=self.api_get,
            api_post=self.api_post,
            now=self.now,
            max_age_hours=max_age_hours,
            dry_run=dry_run,
            stream=self.stream,
        )


class PruneTmpBranchesTest(unittest.TestCase):
    def setUp(self):
        self.now = datetime(2026, 12, 27, 6, 0, 0, tzinfo=timezone.utc)
        self.stale = _iso(self.now - timedelta(hours=25))

    def test_repository_identity_check_fails_closed(self):
        for bad_resp in (
            (404, None, {}),
            (200, {"full_name": "other/repo", "node_id": REPO_ID}, {}),
            (200, {"full_name": REPO, "node_id": ""}, {}),
            (200, {"full_name": REPO}, {}),
        ):
            gh = FakeGitHub(self.now)
            gh.repo_response = bad_resp
            gh.add_branch("tmp/stale", _sha(1), commit_date=self.stale)
            with self.assertRaises(RuntimeError):
                gh.run()
            self.assertEqual(gh.post_calls, [])

    def test_prefix_whitelist_rejects_non_target_refs(self):
        gh = FakeGitHub(self.now)
        gh.add_branch("tmp/stale", _sha(1), commit_date=self.stale)
        gh.add_branch("try/nested/stale", _sha(2), commit_date=self.stale)
        for bad_ref, sha in (
            ("refs/heads/main", _sha(10)),
            ("refs/heads/feat/x", _sha(11)),
            ("refs/heads/fix/y", _sha(12)),
            ("refs/heads/release/v1", _sha(13)),
            ("refs/heads/tmp/", _sha(14)),
            ("refs/heads/try/", _sha(15)),
            ("refs/heads/tmp", _sha(16)),
            ("refs/heads/tmp2/x", _sha(17)),
            ("refs/tags/tmp/v1", _sha(18)),
        ):
            gh.refs["tmp/"].append(_ref_entry(bad_ref, sha))
        gh.refs["try/"].append(_ref_entry("refs/heads/try/tag-obj", _sha(19), obj_type="tag"))

        counts = gh.run()
        self.assertEqual(counts["scanned"], 2)
        self.assertEqual(counts["deleted"], 2)
        self.assertEqual(counts["errors"], 0)
        for skipped_sha in range(10, 20):
            self.assertNotIn(f"{BASE}/commits/{_sha(skipped_sha)}", gh.get_calls)
        self.assertEqual(
            gh.deleted_ref_names(),
            ["refs/heads/tmp/stale", "refs/heads/try/nested/stale"],
        )

    def test_graphql_update_refs_atomic_delete_and_audit_log(self):
        gh = FakeGitHub(self.now)
        sha = _sha(42)
        gh.add_branch("tmp/audit", sha, commit_date=self.stale)

        counts = gh.run()
        self.assertEqual(counts["deleted"], 1)
        self.assertEqual(counts["errors"], 0)
        self.assertEqual(len(gh.post_calls), 1)
        url, payload = gh.post_calls[0]
        self.assertEqual(url, m.GRAPHQL_URL)
        self.assertEqual(payload["variables"]["repositoryId"], REPO_ID)
        self.assertEqual(
            payload["variables"]["refUpdates"],
            [{"name": "refs/heads/tmp/audit", "beforeOid": sha, "afterOid": "0" * 40}],
        )
        self.assertIn("updateRefs", payload["query"])
        pattern = re.compile(
            rf"DELETE tmp/audit {sha} \(commit_date=\d{{4}}-\d{{2}}-\d{{2}}T\d{{2}}:\d{{2}}:\d{{2}}Z age_h=25\.0\)\n"
        )
        self.assertRegex(gh.log_before_post[0], pattern)
        self.assertEqual(
            gh.stream.getvalue().splitlines()[-1],
            "SUMMARY scanned=1 kept_open_pr=0 kept_active_run=0 kept_recent=0 "
            "deleted=1 dry_run_deleted=0 already_gone=0 raced=0 errors=0",
        )

    def test_update_refs_race_failure_rechecks_actual_sha(self):
        gh = FakeGitHub(self.now)
        old_sha, new_sha = _sha(1), _sha(2)
        gh.add_branch("tmp/raced", old_sha, commit_date=self.stale)
        gh.post_results["refs/heads/tmp/raced"] = (
            200,
            {"data": {"updateRefs": None}, "errors": [{"message": "stale oid"}]},
            {},
        )
        gh.post_side_effects["refs/heads/tmp/raced"] = lambda: gh.current_refs.__setitem__(
            "tmp/raced", _ref_entry("refs/heads/tmp/raced", new_sha)
        )

        counts = gh.run()
        self.assertEqual(counts["raced"], 1)
        self.assertEqual(counts["deleted"], 0)
        self.assertEqual(counts["already_gone"], 0)
        self.assertEqual(counts["errors"], 0)
        self.assertIn(f"RACED tmp/raced expected={old_sha} actual={new_sha}", gh.stream.getvalue())

    def test_update_refs_error_when_ref_unchanged_reports_error_and_cli_exits_1(self):
        gh = FakeGitHub(self.now)
        sha = _sha(3)
        gh.add_branch("tmp/protected", sha, commit_date=self.stale)
        gh.post_results["refs/heads/tmp/protected"] = (
            200,
            {"data": {"updateRefs": None}, "errors": [{"message": "branch is gone"}]},
            {},
        )

        counts = gh.run()
        self.assertEqual(counts["errors"], 1)
        self.assertEqual(counts["already_gone"], 0)
        self.assertEqual(counts["deleted"], 0)
        self.assertIn("ERROR_DELETE tmp/protected", gh.stream.getvalue())

        gh_cli = FakeGitHub(self.now)
        gh_cli.add_branch("tmp/http422", sha, commit_date=self.stale)
        gh_cli.post_results["refs/heads/tmp/http422"] = (422, None, {})
        with patch.object(m, "make_http_get", return_value=gh_cli.api_get), \
             patch.object(m, "make_http_post", return_value=gh_cli.api_post):
            rc = m.main({"GH_TOKEN": "tok", "REPO": REPO})
        self.assertEqual(rc, 1)

        gh_partial = FakeGitHub(self.now)
        gh_partial.add_branch("tmp/partial", sha, commit_date=self.stale)
        gh_partial.post_results["refs/heads/tmp/partial"] = (
            200,
            {"data": {"updateRefs": {"clientMutationId": None}}, "errors": [{"message": "denied"}]},
            {},
        )
        counts_partial = gh_partial.run()
        self.assertEqual(counts_partial["errors"], 1)
        self.assertEqual(counts_partial["deleted"], 0)

    def test_update_refs_error_when_ref_rechecks_404_is_already_gone(self):
        gh = FakeGitHub(self.now)
        sha = _sha(4)
        gh.add_branch("try/gone", sha, commit_date=self.stale)
        gh.post_results["refs/heads/try/gone"] = (
            200,
            {"data": {"updateRefs": None}, "errors": [{"message": "ref does not exist"}]},
            {},
        )
        gh.post_side_effects["refs/heads/try/gone"] = lambda: gh.current_refs.pop("try/gone", None)

        counts = gh.run()
        self.assertEqual(counts["already_gone"], 1)
        self.assertEqual(counts["deleted"], 0)
        self.assertEqual(counts["errors"], 0)

        gh_timeout = FakeGitHub(self.now)
        gh_timeout.add_branch("tmp/timeout", sha, commit_date=self.stale)
        gh_timeout.post_results["refs/heads/tmp/timeout"] = TimeoutError("timed out")
        counts_timeout = gh_timeout.run()
        self.assertEqual(counts_timeout["errors"], 1)
        self.assertEqual(counts_timeout["deleted"], 0)
        self.assertEqual(counts_timeout["already_gone"], 0)

    def test_open_pr_protects_head_base_and_rechecks_before_delete(self):
        gh = FakeGitHub(self.now)
        gh.add_branch("tmp/pr-head", _sha(1), commit_date=self.stale)
        gh.add_branch("tmp/pr-base", _sha(2), commit_date=self.stale)
        gh.add_branch("tmp/new-pr-base", _sha(3), commit_date=self.stale)
        gh.add_branch("tmp/new-pr-head", _sha(4), commit_date=self.stale)
        gh.add_branch("try/no-pr", _sha(5), commit_date=self.stale)

        gh.pulls.append(_pr("tmp/pr-head", "main"))
        gh.pulls.append(_pr("feat/other", "tmp/pr-base"))
        gh.recheck_pulls_base["tmp/new-pr-base"] = [_pr("feat/new", "tmp/new-pr-base")]
        gh.recheck_pulls_head[f"{OWNER}:tmp/new-pr-head"] = [_pr("tmp/new-pr-head", "main")]

        counts = gh.run()
        self.assertEqual(counts["scanned"], 5)
        self.assertEqual(counts["kept_open_pr"], 4)
        self.assertEqual(counts["deleted"], 1)
        self.assertEqual(gh.deleted_ref_names(), ["refs/heads/try/no-pr"])

        gh_bad_pr = FakeGitHub(self.now)
        gh_bad_pr.pulls.append({"head": {"ref": "tmp/x"}})
        with self.assertRaises(RuntimeError):
            gh_bad_pr.run()
        self.assertEqual(gh_bad_pr.post_calls, [])

    def test_unfiltered_runs_catch_transition_branch_sha_unknown_and_truncation(self):
        gh = FakeGitHub(self.now)
        gh.add_branch("tmp/transition", _sha(1), commit_date=self.stale)
        gh.add_branch("tmp/sha-active", _sha(2), commit_date=self.stale)
        gh.add_branch("tmp/unknown-status", _sha(3), commit_date=self.stale)
        gh.add_branch("tmp/over-1000", _sha(4), commit_date=self.stale)
        gh.add_branch("tmp/page11-short", _sha(5), commit_date=self.stale)
        gh.add_branch("tmp/malformed-run", _sha(6), commit_date=self.stale)
        gh.add_branch("tmp/completed-ok", _sha(7), commit_date=self.stale)

        # Unfiltered query sees a run transitioning queued -> in_progress on the same call path.
        gh.runs_by_branch["tmp/transition"] = [_run(101, "in_progress")]
        gh.runs_by_sha[_sha(2)] = [_run(102, "queued")]
        gh.runs_by_branch["tmp/unknown-status"] = [_run(103, "action_required_custom")]
        gh.runs_by_branch["tmp/malformed-run"] = [{"id": "not-an-int", "status": "completed"}]
        gh.runs_by_branch["tmp/completed-ok"] = [_run(107, "completed")]
        gh.runs_by_sha[_sha(7)] = [_run(107, "completed")]

        over_url = f"{BASE}/actions/runs?branch={urllib.parse.quote('tmp/over-1000', safe='')}&per_page=100"
        gh.page_map[over_url] = ({"total_count": 1001, "workflow_runs": [_run(200, "completed")]}, {})

        short_p1 = f"{BASE}/actions/runs?branch={urllib.parse.quote('tmp/page11-short', safe='')}&per_page=100"
        short_p2 = f"{short_p1}&page=2"
        gh.page_map[short_p1] = (
            {"total_count": 2, "workflow_runs": [_run(301, "completed")]},
            {"Link": f'<{short_p2}>; rel="next"'},
        )
        gh.page_map[short_p2] = ({"total_count": 2, "workflow_runs": []}, {})

        counts = gh.run()
        self.assertEqual(counts["scanned"], 7)
        self.assertEqual(counts["kept_active_run"], 3)
        self.assertEqual(counts["errors"], 3)
        self.assertEqual(counts["deleted"], 1)
        self.assertEqual(gh.deleted_ref_names(), ["refs/heads/tmp/completed-ok"])
        # Ensure no status= filter is ever sent to actions/runs.
        for url in gh.get_calls:
            if "/actions/runs" in url:
                self.assertNotIn("status=", url)
        self.assertIn("ERROR_RUNS_INCOMPLETE tmp/over-1000", gh.stream.getvalue())
        self.assertIn("ERROR_RUNS_INCOMPLETE tmp/page11-short", gh.stream.getvalue())

    def test_runs_pagination_total_drift_and_duplicates_fail_closed(self):
        # 1. total_count grows 101 -> 102 with a new queued run inserted at page 1 head.
        gh_grow = FakeGitHub(self.now)
        branch, sha = "tmp/drift-grow", _sha(42)
        gh_grow.add_branch(branch, sha, commit_date=self.stale)
        base_read = gh_grow.api_get
        history = [dict(id=i, status="completed", head_branch=branch, head_sha=sha) for i in range(101, 0, -1)]

        def get_grow(url):
            if "/actions/runs?" not in url:
                return base_read(url)
            q = urllib.parse.parse_qs(urllib.parse.urlsplit(url).query)
            by_sha = "head_sha" in q
            page = int(q.get("page", ["1"])[0])
            if by_sha and page == 2:
                history.insert(0, dict(id=102, status="queued", head_branch=branch, head_sha=sha))
            rows = history[(page - 1) * 100:page * 100]
            headers = {"Link": f"<{url}&page=2>; rel=\"next\""} if page == 1 else {}
            return 200, {"total_count": len(history), "workflow_runs": rows}, headers

        gh_grow.api_get = get_grow
        counts_grow = gh_grow.run()
        self.assertEqual(gh_grow.post_calls, [])
        self.assertEqual(counts_grow["deleted"], 0)
        self.assertEqual(counts_grow["errors"], 1)
        self.assertIn("total_count changed from 101 to 102", gh_grow.stream.getvalue())

        # 2. total_count shrinks 101 -> 100 between pages.
        gh_shrink = FakeGitHub(self.now)
        b_shrink, s_shrink = "tmp/drift-shrink", _sha(43)
        gh_shrink.add_branch(b_shrink, s_shrink, commit_date=self.stale)
        shrink_p1 = f"{BASE}/actions/runs?branch={urllib.parse.quote(b_shrink, safe='')}&per_page=100"
        shrink_p2 = f"{shrink_p1}&page=2"
        gh_shrink.page_map[shrink_p1] = (
            {"total_count": 101, "workflow_runs": [_run(i, "completed") for i in range(101, 1, -1)]},
            {"Link": f'<{shrink_p2}>; rel="next"'},
        )
        gh_shrink.page_map[shrink_p2] = (
            {"total_count": 100, "workflow_runs": []},
            {},
        )
        counts_shrink = gh_shrink.run()
        self.assertEqual(gh_shrink.post_calls, [])
        self.assertEqual(counts_shrink["deleted"], 0)
        self.assertEqual(counts_shrink["errors"], 1)
        self.assertIn("total_count changed from 101 to 100", gh_shrink.stream.getvalue())

        # 3. total_count stays constant, but a duplicate run id appears across pages.
        gh_dup = FakeGitHub(self.now)
        b_dup, s_dup = "tmp/dup-run-id", _sha(44)
        gh_dup.add_branch(b_dup, s_dup, commit_date=self.stale)
        dup_p1 = f"{BASE}/actions/runs?branch={urllib.parse.quote(b_dup, safe='')}&per_page=100"
        dup_p2 = f"{dup_p1}&page=2"
        gh_dup.page_map[dup_p1] = (
            {"total_count": 2, "workflow_runs": [_run(2, "completed")]},
            {"Link": f'<{dup_p2}>; rel="next"'},
        )
        gh_dup.page_map[dup_p2] = (
            {"total_count": 2, "workflow_runs": [_run(2, "completed")]},
            {},
        )
        counts_dup = gh_dup.run()
        self.assertEqual(gh_dup.post_calls, [])
        self.assertEqual(counts_dup["deleted"], 0)
        self.assertEqual(counts_dup["errors"], 1)
        self.assertIn("duplicate run id=2", gh_dup.stream.getvalue())

    def test_commit_sha_mismatch_fails_closed(self):
        gh = FakeGitHub(self.now)
        sha = _sha(9)
        gh.add_branch("tmp/wrong-commit", sha)
        gh.commits[sha] = _commit(_sha(99), self.stale)

        counts = gh.run()
        self.assertEqual(counts["deleted"], 0)
        self.assertEqual(counts["errors"], 1)
        self.assertEqual(gh.post_calls, [])
        self.assertIn(f"ERROR_COMMIT_SHA tmp/wrong-commit expected={sha} actual={_sha(99)}", gh.stream.getvalue())

    def test_pr_recheck_failure_fails_closed(self):
        gh = FakeGitHub(self.now)
        gh.add_branch("tmp/pr-err", _sha(1), commit_date=self.stale)
        encoded = urllib.parse.quote("tmp/pr-err", safe="")
        gh.errors[f"{BASE}/pulls?state=open&base={encoded}&per_page=100"] = 500
        counts = gh.run()
        self.assertEqual(counts["errors"], 1)
        self.assertEqual(counts["deleted"], 0)
        self.assertEqual(gh.post_calls, [])

    def test_age_boundary_23h59m_vs_24h01m_and_exact_24h(self):
        gh = FakeGitHub(self.now)
        gh.add_branch("tmp/recent", _sha(1), commit_date=_iso(self.now - timedelta(hours=23, minutes=59)))
        gh.add_branch("tmp/exact", _sha(2), commit_date=_iso(self.now - timedelta(hours=24)))
        gh.add_branch("tmp/future", _sha(3), commit_date=_iso(self.now + timedelta(minutes=5)))
        gh.add_branch("tmp/old", _sha(4), commit_date=_iso(self.now - timedelta(hours=24, minutes=1)))

        counts = gh.run()
        self.assertEqual(counts["scanned"], 4)
        self.assertEqual(counts["kept_recent"], 3)
        self.assertEqual(counts["deleted"], 1)
        self.assertEqual(gh.deleted_ref_names(), ["refs/heads/tmp/old"])

    def test_uses_newer_of_author_and_committer_dates(self):
        gh = FakeGitHub(self.now)
        old = _iso(self.now - timedelta(hours=48))
        recent = _iso(self.now - timedelta(hours=2))
        gh.add_branch("tmp/new-committer", _sha(1), commit_date=recent, author_date=old)
        gh.add_branch("tmp/new-author", _sha(2), commit_date=old, author_date=recent)
        gh.add_branch("try/both-old", _sha(3), commit_date=old, author_date=_iso(self.now - timedelta(hours=30)))

        counts = gh.run()
        self.assertEqual(counts["kept_recent"], 2)
        self.assertEqual(counts["deleted"], 1)
        self.assertEqual(gh.deleted_ref_names(), ["refs/heads/try/both-old"])
        self.assertIn("age_h=30.0", gh.stream.getvalue())

    def test_missing_or_invalid_timestamp_fails_closed(self):
        gh = FakeGitHub(self.now)
        cases = [
            ("tmp/missing-committer", _sha(1), {"sha": _sha(1), "commit": {"author": {"date": self.stale}}}),
            ("tmp/missing-author", _sha(2), {"sha": _sha(2), "commit": {"committer": {"date": self.stale}}}),
            ("tmp/bad-date", _sha(3), _commit(_sha(3), "not-a-date", self.stale)),
            ("tmp/naive-date", _sha(4), _commit(_sha(4), "2026-12-20T00:00:00", self.stale)),
            ("tmp/missing-commit", _sha(5), {"sha": _sha(5)}),
        ]
        for branch, sha, payload in cases:
            gh.add_branch(branch, sha)
            gh.commits[sha] = payload

        counts = gh.run()
        self.assertEqual(counts["scanned"], len(cases))
        self.assertEqual(counts["deleted"], 0)
        self.assertEqual(counts["errors"], len(cases))
        self.assertEqual(gh.post_calls, [])

    def test_pre_delete_race_and_already_gone_skip_mutation(self):
        gh = FakeGitHub(self.now)
        gh.add_branch("tmp/raced", _sha(1), commit_date=self.stale, current_sha=_sha(2))
        gh.add_branch("tmp/gone", _sha(3), commit_date=self.stale)
        del gh.current_refs["tmp/gone"]

        counts = gh.run()
        self.assertEqual(counts["raced"], 1)
        self.assertEqual(counts["already_gone"], 1)
        self.assertEqual(counts["deleted"], 0)
        self.assertEqual(counts["errors"], 0)
        self.assertEqual(gh.post_calls, [])

    def test_pr_list_failure_fails_closed(self):
        gh = FakeGitHub(self.now)
        gh.add_branch("tmp/stale", _sha(1), commit_date=self.stale)
        gh.errors[f"{BASE}/pulls?state=open&per_page=100"] = 502
        with self.assertRaises(RuntimeError):
            gh.run()
        self.assertEqual(gh.post_calls, [])

    def test_dry_run_logs_without_calling_graphql(self):
        gh = FakeGitHub(self.now)
        sha = _sha(7)
        gh.add_branch("tmp/preview", sha, commit_date=self.stale)

        counts = gh.run(dry_run=True)
        self.assertEqual(counts["dry_run_deleted"], 1)
        self.assertEqual(counts["deleted"], 0)
        self.assertEqual(gh.post_calls, [])
        self.assertRegex(
            gh.stream.getvalue(),
            re.compile(
                rf"^DRY_RUN_DELETE tmp/preview {sha} \(commit_date=\d{{4}}-\d{{2}}-\d{{2}}T\d{{2}}:\d{{2}}:\d{{2}}Z age_h=25\.0\)$",
                re.MULTILINE,
            ),
        )

    def test_special_char_branch_url_encoding(self):
        gh = FakeGitHub(self.now)
        branch = "tmp/feat+1#2?3%4 end"
        encoded_path = "tmp/feat%2B1%232%3F3%254%20end"
        encoded_q = urllib.parse.quote(branch, safe="")
        encoded_head = urllib.parse.quote(f"{OWNER}:{branch}", safe="")
        gh.add_branch(branch, _sha(8), commit_date=self.stale)

        counts = gh.run()
        self.assertEqual(counts["deleted"], 1)
        self.assertIn(f"{BASE}/git/ref/heads/{encoded_path}", gh.get_calls)
        self.assertIn(f"{BASE}/pulls?state=open&base={encoded_q}&per_page=100", gh.get_calls)
        self.assertIn(f"{BASE}/pulls?state=open&head={encoded_head}&per_page=100", gh.get_calls)
        self.assertIn(f"{BASE}/actions/runs?branch={encoded_q}&per_page=100", gh.get_calls)
        self.assertEqual(gh.deleted_ref_names(), [f"refs/heads/{branch}"])

    def test_link_pagination_untrusted_link_and_loop(self):
        gh = FakeGitHub(self.now)
        gh.add_branch("tmp/pr-page2", _sha(1), commit_date=self.stale)
        gh.add_branch("tmp/delete-page2", _sha(2), commit_date=self.stale)

        pr_p1 = f"{BASE}/pulls?state=open&per_page=100"
        pr_p2 = f"{BASE}/pulls?state=open&per_page=100&page=2"
        gh.page_map[pr_p1] = ([_pr("feat/other", "main")], {"Link": f'<{pr_p2}>; rel="next"'})
        gh.page_map[pr_p2] = ([_pr("tmp/pr-page2", "main")], {"Link": f'<{pr_p1}>; rel="prev"'})

        ref_p1 = f"{BASE}/git/matching-refs/heads/tmp/?per_page=100"
        ref_p2 = f"{BASE}/git/matching-refs/heads/tmp/?per_page=100&page=2"
        gh.page_map[ref_p1] = ([_ref_entry("refs/heads/tmp/pr-page2", _sha(1))], {"Link": f'<{ref_p2}>; rel="next"'})
        gh.page_map[ref_p2] = ([_ref_entry("refs/heads/tmp/delete-page2", _sha(2))], {})

        counts = gh.run()
        self.assertEqual(counts["scanned"], 2)
        self.assertEqual(counts["kept_open_pr"], 1)
        self.assertEqual(counts["deleted"], 1)
        self.assertEqual(gh.deleted_ref_names(), ["refs/heads/tmp/delete-page2"])

        gh_evil = FakeGitHub(self.now)
        gh_evil.page_map[pr_p1] = ([], {"Link": '<https://evil.example/pulls?page=2>; rel="next"'})
        with self.assertRaises(RuntimeError):
            gh_evil.run()
        self.assertEqual(gh_evil.post_calls, [])

        gh_loop = FakeGitHub(self.now)
        gh_loop.page_map[pr_p1] = ([], {"Link": f'<{pr_p1}>; rel="next"'})
        with self.assertRaises(RuntimeError):
            gh_loop.run()
        self.assertEqual(gh_loop.post_calls, [])

    def test_http_clients_never_follow_redirects_or_leak_auth(self):
        target_hits = []
        redirect_code = [302]

        class TargetHandler(BaseHTTPRequestHandler):
            def log_message(self, format, *args):
                return

            def _record(self):
                length = int(self.headers.get("Content-Length", "0"))
                if length:
                    self.rfile.read(length)
                target_hits.append((self.command, self.path, self.headers.get("Authorization")))
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.end_headers()
                self.wfile.write(b'{"ok":true}')

            do_GET = _record
            do_POST = _record

        target_server = HTTPServer(("127.0.0.1", 0), TargetHandler)
        target_url = f"http://127.0.0.1:{target_server.server_address[1]}/stolen"

        class RedirectHandler(BaseHTTPRequestHandler):
            def log_message(self, format, *args):
                return

            def _redirect(self):
                length = int(self.headers.get("Content-Length", "0"))
                if length:
                    self.rfile.read(length)
                self.send_response(redirect_code[0])
                self.send_header("Location", target_url)
                self.end_headers()

            do_GET = _redirect
            do_POST = _redirect

        redirect_server = HTTPServer(("127.0.0.1", 0), RedirectHandler)
        redirect_url = f"http://127.0.0.1:{redirect_server.server_address[1]}/start"

        t_target = threading.Thread(target=target_server.serve_forever, daemon=True)
        t_redirect = threading.Thread(target=redirect_server.serve_forever, daemon=True)
        t_target.start()
        t_redirect.start()
        try:
            api_get = m.make_http_get("secret-token", timeout=5)
            api_post = m.make_http_post("secret-token", timeout=5)
            for code in (301, 302, 303, 307, 308):
                redirect_code[0] = code
                get_status, _, _ = api_get(redirect_url)
                post_status, _, _ = api_post(redirect_url, {"query": "{ viewer { login } }"})
                self.assertEqual(get_status, code)
                self.assertEqual(post_status, code)
            self.assertEqual(target_hits, [])
            ok_get, ok_get_data, _ = api_get(target_url)
            ok_post, ok_post_data, _ = api_post(target_url, {"query": "{ viewer { login } }"})
            self.assertEqual((ok_get, ok_get_data), (200, {"ok": True}))
            self.assertEqual((ok_post, ok_post_data), (200, {"ok": True}))
            self.assertEqual(len(target_hits), 2)
        finally:
            redirect_server.shutdown()
            target_server.shutdown()
            redirect_server.server_close()
            target_server.server_close()
            t_redirect.join(timeout=5)
            t_target.join(timeout=5)

    def test_main_env_validation(self):
        self.assertEqual(m.main({}), 1)
        self.assertEqual(m.main({"GH_TOKEN": "tok", "REPO": "bad/repo/extra"}), 1)
        self.assertEqual(m.main({"GH_TOKEN": "tok", "REPO": REPO, "DRY_RUN": "ture"}), 1)
        self.assertEqual(m.main({"GH_TOKEN": "tok", "REPO": REPO, "MAX_AGE_HOURS": "0"}), 1)
        self.assertEqual(m.main({"GH_TOKEN": "tok", "REPO": REPO, "MAX_AGE_HOURS": "nan"}), 1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
