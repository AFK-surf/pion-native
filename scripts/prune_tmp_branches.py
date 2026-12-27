"""Delete stale tmp/* and try/* branches safely via GitHub REST + GraphQL APIs.

All safety checks fail closed:
- Repository identity and node_id are verified from GET /repos/{repo} before any work.
- Only refs matching refs/heads/tmp/<non-empty> or refs/heads/try/<non-empty> are considered.
- Open PRs protect both head.ref and base.ref initially and are rechecked per candidate.
- Commit responses must match the requested SHA; both commit.committer.date and
  commit.author.date must parse as timezone-aware ISO 8601 timestamps, and the newer
  must be strictly older than MAX_AGE_HOURS (default 24).
- Workflow runs are checked per candidate by both branch and head_sha without a status
  filter; truncation (>1000 or incomplete pagination), malformed items, or any non-completed
  status blocks deletion.
- Deletions use GraphQL updateRefs with beforeOid=sha and afterOid=0*40 for atomic
  conditional removal, never trusting error message text to classify outcomes.
- HTTP clients never follow redirects so Authorization headers cannot leak.
"""
from datetime import datetime, timedelta, timezone
import json
import os
import re
import sys
import urllib.parse
import urllib.request

API_BASE = "https://api.github.com"
GRAPHQL_URL = "https://api.github.com/graphql"
API_VERSION = "2022-11-28"
USER_AGENT = "pion-native-prune-tmp-branches"
DEFAULT_MAX_AGE_HOURS = 24.0
TARGET_PREFIXES = ("tmp/", "try/")
ALLOWED_REF_RE = re.compile(r"^refs/heads/(tmp|try)/(.+)$")
HEX40_RE = re.compile(r"^[0-9a-f]{40}$")
ZERO_OID = "0" * 40
REPO_RE = re.compile(r"^[A-Za-z0-9._-]+/[A-Za-z0-9._-]+$")
POSITIVE_NUMBER_RE = re.compile(r"^\d+(?:\.\d+)?$")
LINK_ENTRY_RE = re.compile(r"<([^>]+)>([^,]*)")
NEXT_REL_RE = re.compile(r';\s*rel\s*=\s*(?:"next"|next)(?:\s*;|\s*$)', re.IGNORECASE)
MAX_PAGES = 500
MAX_RUNS_RESULT_WINDOW = 1000
HTTP_TIMEOUT_SECONDS = 20

UPDATE_REFS_MUTATION = (
    "mutation($repositoryId: ID!, $refUpdates: [RefUpdate!]!) {"
    " updateRefs(input: { repositoryId: $repositoryId, refUpdates: $refUpdates }) {"
    " clientMutationId } }"
)

SUMMARY_KEYS = (
    "scanned",
    "kept_open_pr",
    "kept_active_run",
    "kept_recent",
    "deleted",
    "dry_run_deleted",
    "already_gone",
    "raced",
    "errors",
)


class _NoRedirectHandler(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def _build_opener():
    return urllib.request.build_opener(_NoRedirectHandler())


def _headers_get(headers, name):
    if not headers:
        return None
    target = name.lower()
    for key, value in headers.items():
        if key.lower() == target:
            return value
    return None


def _next_link(headers, expected_base_url):
    raw = _headers_get(headers, "Link")
    if not raw:
        return None
    expected = urllib.parse.urlsplit(expected_base_url)
    for match in LINK_ENTRY_RE.finditer(raw):
        url, params = match.group(1).strip(), match.group(2)
        if not NEXT_REL_RE.search(params):
            continue
        parsed = urllib.parse.urlsplit(url)
        if parsed.scheme != expected.scheme or parsed.netloc != expected.netloc:
            raise RuntimeError(f"refusing cross-origin pagination link: {url}")
        return url
    return None


def _make_headers(token, *, json_body=False):
    headers = {
        "Accept": "application/vnd.github+json",
        "Authorization": f"Bearer {token}",
        "X-GitHub-Api-Version": API_VERSION,
        "User-Agent": USER_AGENT,
    }
    if json_body:
        headers["Content-Type"] = "application/json"
    return headers


def make_http_get(token, timeout=HTTP_TIMEOUT_SECONDS):
    headers = _make_headers(token)
    opener = _build_opener()

    def api_get(url):
        req = urllib.request.Request(url, headers=headers, method="GET")
        try:
            with opener.open(req, timeout=timeout) as resp:
                body = resp.read().decode("utf-8")
                data = json.loads(body) if body else None
                return resp.status, data, dict(resp.headers.items())
        except urllib.request.HTTPError as err:
            try:
                err_headers = dict(err.headers.items()) if err.headers else {}
                return err.code, None, err_headers
            finally:
                err.close()

    return api_get


def make_http_post(token, timeout=HTTP_TIMEOUT_SECONDS):
    headers = _make_headers(token, json_body=True)
    opener = _build_opener()

    def api_post(url, payload):
        encoded = json.dumps(payload).encode("utf-8")
        req = urllib.request.Request(url, data=encoded, headers=headers, method="POST")
        try:
            with opener.open(req, timeout=timeout) as resp:
                body = resp.read().decode("utf-8")
                data = json.loads(body) if body else None
                return resp.status, data, dict(resp.headers.items())
        except urllib.request.HTTPError as err:
            try:
                err_headers = dict(err.headers.items()) if err.headers else {}
                return err.code, None, err_headers
            finally:
                err.close()

    return api_post


def _fetch_pages(start_url, api_get, extract_items, label):
    items = []
    seen_urls = set()
    url = start_url
    for _ in range(MAX_PAGES):
        if url in seen_urls:
            raise RuntimeError(f"{label}: pagination loop detected at {url}")
        seen_urls.add(url)
        status, data, headers = api_get(url)
        if status != 200:
            raise RuntimeError(f"{label}: unexpected HTTP {status} from {url}")
        page_items = extract_items(data, url)
        items.extend(page_items)
        next_url = _next_link(headers, start_url)
        if not next_url:
            return items
        url = next_url
    raise RuntimeError(f"{label}: exceeded max pagination limit ({MAX_PAGES})")


def _require_list(data, url):
    if not isinstance(data, list):
        raise RuntimeError(f"expected JSON list from {url}")
    return data


def _parse_iso_utc(value):
    if not isinstance(value, str) or not value:
        return None
    normalized = value[:-1] + "+00:00" if value.endswith("Z") else value
    try:
        dt = datetime.fromisoformat(normalized)
    except ValueError:
        return None
    if dt.tzinfo is None or dt.utcoffset() is None:
        return None
    return dt.astimezone(timezone.utc)


def _format_utc(dt):
    return dt.astimezone(timezone.utc).isoformat().replace("+00:00", "Z")


def _parse_branch_ref(entry):
    if not isinstance(entry, dict):
        return None, None, "non-dict ref entry"
    ref = entry.get("ref")
    if not isinstance(ref, str):
        return None, None, "missing ref name"
    match = ALLOWED_REF_RE.fullmatch(ref)
    if not match:
        return None, None, f"ref outside whitelist: {ref}"
    branch = ref[len("refs/heads/"):]
    if any(ord(ch) < 32 or ord(ch) == 127 for ch in branch):
        return None, None, f"control character in branch: {branch!r}"
    obj = entry.get("object")
    if not isinstance(obj, dict) or obj.get("type") != "commit":
        return None, None, f"non-commit object for {ref}"
    sha = obj.get("sha")
    if not isinstance(sha, str) or not HEX40_RE.fullmatch(sha):
        return None, None, f"invalid commit SHA for {ref}"
    return branch, sha, None


def _newest_commit_date(commit_data):
    if not isinstance(commit_data, dict):
        return None
    commit = commit_data.get("commit")
    if not isinstance(commit, dict):
        return None
    committer = commit.get("committer")
    author = commit.get("author")
    if not isinstance(committer, dict) or not isinstance(author, dict):
        return None
    committer_dt = _parse_iso_utc(committer.get("date"))
    author_dt = _parse_iso_utc(author.get("date"))
    if committer_dt is None or author_dt is None:
        return None
    return max(committer_dt, author_dt)


def _encode_branch(branch):
    return urllib.parse.quote(branch, safe="/")


def _encode_query_value(value):
    return urllib.parse.quote(value, safe="")


def _emit(stream, line):
    stream.write(line + "\n")
    stream.flush()


def _parse_bool_env(name, raw):
    val = raw.strip().lower()
    if val in ("true", "1", "yes"):
        return True
    if val in ("false", "0", "no", ""):
        return False
    raise ValueError(f"invalid boolean for {name}: {raw!r}")


def _parse_max_age_hours(raw):
    text = raw.strip()
    if not POSITIVE_NUMBER_RE.fullmatch(text):
        raise ValueError(f"invalid MAX_AGE_HOURS: {raw!r}")
    hours = float(text)
    if hours <= 0:
        raise ValueError(f"MAX_AGE_HOURS must be positive: {raw!r}")
    return hours


def _fetch_repository_id(repo, api_base, api_get):
    url = f"{api_base}/repos/{repo}"
    status, data, _ = api_get(url)
    if status != 200 or not isinstance(data, dict):
        raise RuntimeError(f"repository lookup failed: HTTP {status} from {url}")
    full_name = data.get("full_name")
    if not isinstance(full_name, str) or full_name.lower() != repo.lower():
        raise RuntimeError(f"repository full_name mismatch: expected {repo!r}, got {full_name!r}")
    node_id = data.get("node_id")
    if not isinstance(node_id, str) or not node_id:
        raise RuntimeError(f"repository lookup missing node_id for {repo!r}")
    return node_id


def _list_target_branches(repo, api_base, api_get, stream):
    branches = {}
    for prefix in TARGET_PREFIXES:
        url = f"{api_base}/repos/{repo}/git/matching-refs/heads/{prefix}?per_page=100"
        entries = _fetch_pages(url, api_get, _require_list, f"matching-refs:{prefix}")
        for entry in entries:
            branch, sha, reason = _parse_branch_ref(entry)
            if reason is not None:
                _emit(stream, f"SKIP_REF {reason}")
                continue
            branches[branch] = sha
    return sorted(branches.items())


def _extract_pr_refs(prs, label):
    branches = set()
    for pr in prs:
        if not isinstance(pr, dict):
            raise RuntimeError(f"{label}: non-dict entry")
        head = pr.get("head")
        base = pr.get("base")
        head_ref = head.get("ref") if isinstance(head, dict) else None
        base_ref = base.get("ref") if isinstance(base, dict) else None
        if not isinstance(head_ref, str) or not head_ref:
            raise RuntimeError(f"{label}: missing head.ref")
        if not isinstance(base_ref, str) or not base_ref:
            raise RuntimeError(f"{label}: missing base.ref")
        branches.add(head_ref)
        branches.add(base_ref)
    return branches


def _list_open_pr_branches(repo, api_base, api_get):
    url = f"{api_base}/repos/{repo}/pulls?state=open&per_page=100"
    prs = _fetch_pages(url, api_get, _require_list, "open-pulls")
    return _extract_pr_refs(prs, "open-pulls")


def _recheck_open_prs_for_branch(repo, owner, api_base, api_get, branch):
    """Return ('clear', None), ('open_pr', reason), or ('error', reason)."""
    encoded_branch = _encode_query_value(branch)
    encoded_head = _encode_query_value(f"{owner}:{branch}")
    queries = (
        ("base", f"{api_base}/repos/{repo}/pulls?state=open&base={encoded_branch}&per_page=100"),
        ("head", f"{api_base}/repos/{repo}/pulls?state=open&head={encoded_head}&per_page=100"),
    )
    for kind, url in queries:
        prs = _fetch_pages(url, api_get, _require_list, f"open-pulls-{kind}:{branch}")
        _extract_pr_refs(prs, f"open-pulls-{kind}:{branch}")
        if prs:
            return "open_pr", kind
    return "clear", None


def _check_runs_query(start_url, api_get, label):
    """Check one unfiltered actions/runs query.

    Returns ('clear', None), ('active', detail), or ('incomplete', detail).
    """
    seen_urls = set()
    seen_ids = set()
    first_total = None
    active_detail = None
    url = start_url
    for _ in range(MAX_PAGES):
        if url in seen_urls:
            return "incomplete", f"{label}: pagination loop at {url}"
        seen_urls.add(url)
        status, data, headers = api_get(url)
        if status != 200:
            return "incomplete", f"{label}: HTTP {status}"
        if not isinstance(data, dict):
            return "incomplete", f"{label}: non-dict payload"
        total_count = data.get("total_count")
        if type(total_count) is not int or total_count < 0:
            return "incomplete", f"{label}: invalid total_count={total_count!r}"
        if total_count > MAX_RUNS_RESULT_WINDOW:
            return "incomplete", f"{label}: total_count={total_count} exceeds {MAX_RUNS_RESULT_WINDOW}"
        if first_total is None:
            first_total = total_count
        elif total_count != first_total:
            return "incomplete", f"{label}: total_count changed from {first_total} to {total_count}"
        runs = data.get("workflow_runs")
        if not isinstance(runs, list):
            return "incomplete", f"{label}: missing workflow_runs list"
        for run in runs:
            if not isinstance(run, dict):
                return "incomplete", f"{label}: non-dict workflow run entry"
            run_id = run.get("id")
            if type(run_id) is not int or run_id < 0:
                return "incomplete", f"{label}: invalid run id={run_id!r}"
            run_status = run.get("status")
            if not isinstance(run_status, str) or not run_status:
                return "incomplete", f"{label}: invalid run status={run_status!r}"
            if run_id in seen_ids:
                return "incomplete", f"{label}: duplicate run id={run_id}"
            seen_ids.add(run_id)
            if run_status != "completed" and active_detail is None:
                active_detail = f"id={run_id} status={run_status}"
        next_url = _next_link(headers, start_url)
        if not next_url:
            if len(seen_ids) != first_total:
                return "incomplete", f"{label}: saw {len(seen_ids)} unique runs != total_count={first_total}"
            if active_detail is not None:
                return "active", active_detail
            return "clear", None
        url = next_url
    return "incomplete", f"{label}: exceeded max pagination limit ({MAX_PAGES})"


def _check_runs_for_candidate(repo, api_base, api_get, branch, sha):
    """Check unfiltered workflow runs for both branch and head_sha."""
    encoded_branch = _encode_query_value(branch)
    queries = (
        ("branch", f"{api_base}/repos/{repo}/actions/runs?branch={encoded_branch}&per_page=100"),
        ("head_sha", f"{api_base}/repos/{repo}/actions/runs?head_sha={sha}&per_page=100"),
    )
    for kind, url in queries:
        outcome, detail = _check_runs_query(url, api_get, f"runs-{kind}")
        if outcome != "clear":
            return outcome, detail
    return "clear", None


def _recheck_branch_ref(repo, api_base, api_get, branch, expected_sha):
    """Return ('ok', sha), ('already_gone', None), ('raced', actual_sha), or ('error', reason)."""
    encoded = _encode_branch(branch)
    recheck_url = f"{api_base}/repos/{repo}/git/ref/heads/{encoded}"
    status, ref_data, _ = api_get(recheck_url)
    if status == 404:
        return "already_gone", None
    if status != 200 or not isinstance(ref_data, dict):
        return "error", f"status={status}"
    actual_ref = ref_data.get("ref")
    actual_obj = ref_data.get("object")
    actual_sha = actual_obj.get("sha") if isinstance(actual_obj, dict) else None
    if (
        actual_ref != f"refs/heads/{branch}"
        or not isinstance(actual_obj, dict)
        or actual_obj.get("type") != "commit"
        or not isinstance(actual_sha, str)
        or not HEX40_RE.fullmatch(actual_sha)
    ):
        return "error", "invalid_payload"
    if actual_sha != expected_sha:
        return "raced", actual_sha
    return "ok", actual_sha


def _is_update_refs_success(status, data):
    if status != 200 or not isinstance(data, dict):
        return False
    if data.get("errors") not in (None, []):
        return False
    payload = data.get("data")
    if not isinstance(payload, dict):
        return False
    update_refs = payload.get("updateRefs")
    return isinstance(update_refs, dict) and bool(update_refs)


def prune_branches(
    repo,
    *,
    api_get,
    api_post,
    now,
    max_age_hours=DEFAULT_MAX_AGE_HOURS,
    dry_run=False,
    api_base=API_BASE,
    graphql_url=GRAPHQL_URL,
    stream=None,
):
    """Prune stale tmp/* and try/* branches and return summary counts.

    api_get(url) must return (status_code, decoded_json_or_none, headers_dict).
    api_post(url, payload) must return (status_code, decoded_json_or_none, headers_dict).
    """
    if not REPO_RE.fullmatch(repo):
        raise ValueError(f"invalid repository name: {repo!r}")
    if now.tzinfo is None or now.utcoffset() is None:
        raise ValueError("now must be timezone-aware")
    if max_age_hours <= 0:
        raise ValueError("max_age_hours must be positive")
    out = sys.stdout if stream is None else stream
    now_utc = now.astimezone(timezone.utc)
    max_age = timedelta(hours=max_age_hours)
    owner = repo.split("/", 1)[0]
    counts = {key: 0 for key in SUMMARY_KEYS}

    repository_id = _fetch_repository_id(repo, api_base, api_get)
    open_pr_branches = _list_open_pr_branches(repo, api_base, api_get)
    candidates = _list_target_branches(repo, api_base, api_get, out)

    for branch, sha in candidates:
        counts["scanned"] += 1
        if branch in open_pr_branches:
            counts["kept_open_pr"] += 1
            continue

        try:
            commit_url = f"{api_base}/repos/{repo}/commits/{sha}"
            status, commit_data, _ = api_get(commit_url)
            if status != 200:
                _emit(out, f"ERROR_COMMIT {branch} {sha} status={status}")
                counts["errors"] += 1
                continue
            if not isinstance(commit_data, dict) or commit_data.get("sha") != sha:
                actual = commit_data.get("sha") if isinstance(commit_data, dict) else None
                _emit(out, f"ERROR_COMMIT_SHA {branch} expected={sha} actual={actual}")
                counts["errors"] += 1
                continue
            commit_dt = _newest_commit_date(commit_data)
            if commit_dt is None:
                _emit(out, f"KEEP_INVALID_DATE {branch} {sha}")
                counts["errors"] += 1
                continue
            age = now_utc - commit_dt
            if age <= max_age:
                counts["kept_recent"] += 1
                continue

            recheck_state, recheck_detail = _recheck_branch_ref(repo, api_base, api_get, branch, sha)
            if recheck_state == "already_gone":
                _emit(out, f"ALREADY_GONE {branch} {sha}")
                counts["already_gone"] += 1
                continue
            if recheck_state == "raced":
                _emit(out, f"RACED {branch} expected={sha} actual={recheck_detail}")
                counts["raced"] += 1
                continue
            if recheck_state != "ok":
                _emit(out, f"ERROR_RECHECK {branch} {sha} {recheck_detail}")
                counts["errors"] += 1
                continue

            pr_state, pr_kind = _recheck_open_prs_for_branch(repo, owner, api_base, api_get, branch)
            if pr_state == "open_pr":
                _emit(out, f"KEEP_OPEN_PR {branch} {sha} match={pr_kind}")
                counts["kept_open_pr"] += 1
                continue

            run_state, run_detail = _check_runs_for_candidate(repo, api_base, api_get, branch, sha)
            if run_state == "active":
                _emit(out, f"KEEP_ACTIVE_RUN {branch} {sha} {run_detail}")
                counts["kept_active_run"] += 1
                continue
            if run_state == "incomplete":
                _emit(out, f"ERROR_RUNS_INCOMPLETE {branch} {sha} {run_detail}")
                counts["errors"] += 1
                continue

            age_h = age.total_seconds() / 3600.0
            commit_iso = _format_utc(commit_dt)
            if dry_run:
                _emit(out, f"DRY_RUN_DELETE {branch} {sha} (commit_date={commit_iso} age_h={age_h:.1f})")
                counts["dry_run_deleted"] += 1
                continue

            _emit(out, f"DELETE {branch} {sha} (commit_date={commit_iso} age_h={age_h:.1f})")
            graphql_payload = {
                "query": UPDATE_REFS_MUTATION,
                "variables": {
                    "repositoryId": repository_id,
                    "refUpdates": [
                        {
                            "name": f"refs/heads/{branch}",
                            "beforeOid": sha,
                            "afterOid": ZERO_OID,
                        }
                    ],
                },
            }
            post_err = None
            post_status = None
            post_data = None
            try:
                post_status, post_data, _ = api_post(graphql_url, graphql_payload)
            except Exception as err:
                post_err = f"{type(err).__name__}: {err}"

            if post_err is None and _is_update_refs_success(post_status, post_data):
                counts["deleted"] += 1
                continue

            try:
                after_state, after_detail = _recheck_branch_ref(repo, api_base, api_get, branch, sha)
            except Exception as err:
                after_state, after_detail = "error", f"{type(err).__name__}: {err}"

            if after_state == "already_gone":
                _emit(out, f"ALREADY_GONE {branch} {sha}")
                counts["already_gone"] += 1
            elif after_state == "raced":
                _emit(out, f"RACED {branch} expected={sha} actual={after_detail}")
                counts["raced"] += 1
            else:
                reason = post_err if post_err is not None else f"status={post_status} recheck={after_state}:{after_detail}"
                _emit(out, f"ERROR_DELETE {branch} {sha} {reason}")
                counts["errors"] += 1
        except Exception as err:
            _emit(out, f"ERROR {branch} {sha} {type(err).__name__}: {err}")
            counts["errors"] += 1

    summary = " ".join(["SUMMARY"] + [f"{key}={counts[key]}" for key in SUMMARY_KEYS])
    _emit(out, summary)
    return counts


def main(env=None):
    environ = os.environ if env is None else env
    token = environ.get("GH_TOKEN", "")
    if not token:
        print("missing GH_TOKEN", file=sys.stderr)
        return 1
    repo = environ.get("REPO", "")
    if not REPO_RE.fullmatch(repo):
        print(f"invalid REPO: {repo!r}", file=sys.stderr)
        return 1
    try:
        dry_run = _parse_bool_env("DRY_RUN", environ.get("DRY_RUN", "false"))
        max_age_hours = _parse_max_age_hours(environ.get("MAX_AGE_HOURS", str(int(DEFAULT_MAX_AGE_HOURS))))
    except ValueError as err:
        print(str(err), file=sys.stderr)
        return 1

    try:
        counts = prune_branches(
            repo,
            api_get=make_http_get(token),
            api_post=make_http_post(token),
            now=datetime.now(timezone.utc),
            max_age_hours=max_age_hours,
            dry_run=dry_run,
        )
    except Exception as err:
        print(f"prune failed: {type(err).__name__}: {err}", file=sys.stderr)
        return 1
    return 1 if counts["errors"] > 0 else 0


if __name__ == "__main__":
    raise SystemExit(main())
