"""Prune repository Actions caches using GitHub's REST API."""

import argparse
from collections import defaultdict
from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
from http.client import HTTPException
import json
import os
import re
import sys
import time
from urllib.error import HTTPError
from urllib.parse import parse_qs, quote, urlencode, urlsplit
from urllib.request import Request, urlopen


STALE_AFTER = timedelta(hours=72)
PER_PAGE = 100
MAX_PAGES = 100
LIST_RETRIES = 2
WRITE_INTERVAL = 1.0
HASH = r"[0-9a-f]{16}"
PLATFORM = r"(?:linux|darwin|win32)-(?:x64|arm64)"
OS_NAME = r"(?:Linux|macOS|Windows)"
RUNNER = r"(?:Linux|macOS|Windows)-(?:X64|ARM64)"
APT_FFMPEG_HASH = "6862fa01d6f0bc4c"  # sha256("ffmpeg")[:16]
LINK_ENTRY_RE = re.compile(r"<([^>]+)>([^,]*)")
NEXT_REL_RE = re.compile(r';\s*rel\s*=\s*(?:"next"|next)(?:\s*;|\s*$)', re.IGNORECASE)
DECIMAL_POSITIVE_RE = re.compile(r"[1-9][0-9]*")

# Rolling or legacy families never keep an indefinite warm fallback on main.
EXPIRING_FAMILY_SPECS = (
    (
        re.compile(
            rf"(pion-native-cas-.+-{PLATFORM})-([a-z0-9_.]{{1,40}})-(cc-none|{HASH})-"
            rf"(?:none|{HASH})-\d{{4}}-\d{{2}}-\d{{2}}(?:-h(?:[01]\d|2[0-3]))?"
        ),
        lambda m: ((m.group(1), m.group(2), m.group(3)), False, f"{m.group(1)}-{m.group(2)}-{m.group(3)}-"),
    ),
    (
        re.compile(rf"(pion-cas-{RUNNER})-[0-9a-f]{{40}}-[0-9a-f]{{64}}"),
        lambda m: ((m.group(1),), False, f"{m.group(1)}-"),
    ),
    (
        re.compile(rf"(pionc-{RUNNER})-[0-9a-f]{{40}}-(v\d+)"),
        lambda m: ((m.group(1), m.group(2)), False, f"{m.group(1)}-"),
    ),
    (
        re.compile(r"(pion-wasm-rt-web)-[0-9a-f]{40}"),
        lambda m: ((m.group(1),), False, f"{m.group(1)}-"),
    ),
)

# Bounded static families retain one warm fallback on the default branch even when idle >72h.
WARM_FAMILY_SPECS = (
    (
        re.compile(rf"(pion-native-git-{PLATFORM})-(?:none|{HASH})"),
        lambda m: ((m.group(1),), True, f"{m.group(1)}-"),
    ),
    (
        re.compile(rf"(cc-v1-{OS_NAME})-{HASH}"),
        lambda m: ((m.group(1),), True, f"{m.group(1)}-"),
    ),
    (
        re.compile(rf"(c-suite-passed-v1-{OS_NAME})-{HASH}"),
        lambda m: ((m.group(1),), True, f"{m.group(1)}-"),
    ),
    (
        re.compile(rf"(ffmpeg-(?:linux|macos)-c-passed-v1-{OS_NAME})-{HASH}"),
        lambda m: ((m.group(1),), True, f"{m.group(1)}-"),
    ),
    (
        re.compile(rf"(apt-v1-[a-z0-9]+)-[^-]+-({HASH})"),
        lambda m: (
            (m.group(1), "ffmpeg" if m.group(2) == APT_FFMPEG_HASH else "ci"),
            True,
            f"{m.group(1)}-",
        ),
    ),
    (
        re.compile(rf"(pionc-prebuilt-{RUNNER})-[0-9a-f]{{40}}-(v\d+)"),
        lambda m: ((m.group(1), m.group(2)), True, f"{m.group(1)}-"),
    ),
    (
        re.compile(rf"(ffmpeg-web-npm)(?:-v\d+)?-({OS_NAME})-[0-9a-f]{{64}}"),
        lambda m: ((m.group(1), m.group(2)), True, f"{m.group(1)}-"),
    ),
    (
        re.compile(r"(ffmpeg-web-libs)-[0-9a-f]{64}"),
        lambda m: ((m.group(1),), True, f"{m.group(1)}-"),
    ),
)


class PaginationError(ValueError):
    """Transient pagination truncation, drift, or duplicate ID error."""


class BudgetExceeded(RuntimeError):
    """Raised when the monotonic wall-clock budget is exhausted."""


def _header_get(headers, name):
    if not headers:
        return None
    target = name.lower()
    for key, value in headers.items():
        if key.lower() == target:
            return value
    return None


def _next_link(headers, expected_base_url):
    raw = _header_get(headers, "Link")
    if not raw:
        return None
    expected = urlsplit(expected_base_url)
    for match in LINK_ENTRY_RE.finditer(raw):
        url, params = match.group(1).strip(), match.group(2)
        if not NEXT_REL_RE.search(params):
            continue
        parsed = urlsplit(url)
        if parsed.scheme != expected.scheme or parsed.netloc != expected.netloc:
            raise ValueError(f"Refusing cross-origin pagination link: {url}")
        return url
    return None


def _require_int(item, field, *, minimum=0):
    value = item.get(field)
    if not isinstance(value, int) or isinstance(value, bool) or value < minimum:
        raise ValueError(f"Cache field {field!r} must be an integer >= {minimum}")
    return value


def _require_str(item, field):
    value = item.get(field)
    if not isinstance(value, str) or not value:
        raise ValueError(f"Cache field {field!r} must be a non-empty string")
    return value


def _require_iso_utc(item, field):
    raw = _require_str(item, field)
    normalized = raw[:-1] + "+00:00" if raw.endswith("Z") else raw
    try:
        dt = datetime.fromisoformat(normalized)
    except ValueError as error:
        raise ValueError(f"Cache field {field!r} is not valid ISO-8601: {raw!r}") from error
    if dt.tzinfo is None or dt.utcoffset() is None:
        raise ValueError(f"Cache field {field!r} must include timezone offset: {raw!r}")
    try:
        return dt.astimezone(timezone.utc)
    except OverflowError as error:
        raise ValueError(f"Cache field {field!r} overflows UTC range: {raw!r}") from error


def _close_http_error(error):
    if getattr(error, "fp", None) is not None:
        error.close()


def _format_http_error(error):
    retry_after = _header_get(error.headers, "Retry-After")
    if retry_after:
        return f"{error} (Retry-After: {retry_after})"
    return str(error)


@dataclass(frozen=True)
class Cache:
    id: int
    key: str
    ref: str
    version: str
    size: int
    created: datetime
    accessed: datetime

    @property
    def last_activity(self):
        return max(self.created, self.accessed)

    @classmethod
    def from_json(cls, item):
        if not isinstance(item, dict):
            raise ValueError("Cache entry must be a JSON object")
        return cls(
            _require_int(item, "id", minimum=1),
            _require_str(item, "key"),
            _require_str(item, "ref"),
            _require_str(item, "version"),
            _require_int(item, "size_in_bytes", minimum=0),
            _require_iso_utc(item, "created_at"),
            _require_iso_utc(item, "last_accessed_at"),
        )


def family_spec(key):
    """Return (family_tuple, warm_fallback, query_prefix) for a cache key.

    Unrecognised keys fall back to (key,) with warm_fallback=False so temporary
    keys cannot leak indefinitely on the default branch.
    """
    for pattern, builder in WARM_FAMILY_SPECS:
        match = pattern.fullmatch(key)
        if match:
            return builder(match)
    for pattern, builder in EXPIRING_FAMILY_SPECS:
        match = pattern.fullmatch(key)
        if match:
            return builder(match)
    return (key,), False, key


def family(key):
    """Return (family_tuple, warm_fallback) for a cache key."""
    key_family, warm_fallback, _ = family_spec(key)
    return key_family, warm_fallback


def _verify_identity(entry, latest):
    if (
        latest.ref != entry.ref
        or latest.key != entry.key
        or latest.version != entry.version
        or latest.created != entry.created
        or latest.size != entry.size
    ):
        raise ValueError(
            f"Cache identity mismatch for id={entry.id}: "
            f"expected ref={entry.ref!r} key={entry.key!r} version={entry.version!r} "
            f"created={entry.created.isoformat()} size={entry.size}, "
            f"got ref={latest.ref!r} key={latest.key!r} version={latest.version!r} "
            f"created={latest.created.isoformat()} size={latest.size}"
        )


def classify_family(entries, ref, default_ref, warm_fallback, orphan, now, min_age_hours, keep_per_family):
    """Map each entry ID in a single family to its deletion reason or None to keep."""
    cutoff = now - timedelta(hours=min_age_hours)
    stale_cutoff = now - STALE_AFTER
    active = any(entry.last_activity >= stale_cutoff for entry in entries)
    newest_first = sorted(entries, key=lambda entry: (entry.created, entry.id), reverse=True)
    decisions = {}
    for generation, entry in enumerate(newest_first):
        if entry.last_activity >= cutoff:
            decisions[entry.id] = None
        elif orphan:
            decisions[entry.id] = "deleted branch"
        # Keep one warm fallback for bounded static default-branch families.
        elif ref == default_ref and generation == 0 and warm_fallback:
            decisions[entry.id] = None
        elif generation < keep_per_family and active:
            decisions[entry.id] = None
        elif entry.last_activity < stale_cutoff:
            decisions[entry.id] = "inactive for more than 72 hours"
        else:
            decisions[entry.id] = "superseded generation"
    return decisions


def plan(caches, branches, default_ref, now, min_age_hours, keep_per_family):
    families = defaultdict(list)
    for entry in caches:
        key_family, warm_fallback, _ = family_spec(entry.key)
        families[entry.ref, entry.version, key_family, warm_fallback].append(entry)

    candidates = []
    for (ref, _, _, warm_fallback), entries in families.items():
        orphan = ref.startswith("refs/heads/") and ref not in branches and ref != default_ref
        decisions = classify_family(
            entries, ref, default_ref, warm_fallback, orphan, now, min_age_hours, keep_per_family
        )
        for entry in entries:
            reason = decisions[entry.id]
            if reason is not None:
                candidates.append((entry, reason))
    # Reclaim the largest caches first so tiny high-churn entries cannot starve GiB caches.
    return sorted(candidates, key=lambda item: (-item[0].size, item[0].last_activity, item[0].id))


def _parse_cache_page(
    data,
    headers,
    expected_base_url,
    *,
    page,
    per_page=PER_PAGE,
    expected_ref=None,
    expected_key_prefix=None,
):
    if not isinstance(data, dict):
        raise ValueError("Cache list response must be a JSON object")
    total_count = data.get("total_count")
    if not isinstance(total_count, int) or isinstance(total_count, bool) or total_count < 0:
        raise ValueError(f"Cache list total_count must be a non-negative integer, got {total_count!r}")
    raw_entries = data.get("actions_caches")
    if not isinstance(raw_entries, list):
        raise ValueError("Cache list actions_caches must be a JSON list")
    if len(raw_entries) > per_page:
        raise PaginationError(f"Cache page {page} exceeded per_page={per_page}: got {len(raw_entries)}")
    next_url = _next_link(headers, expected_base_url)
    offset = (page - 1) * per_page
    if len(raw_entries) == 0 and total_count > 0:
        raise PaginationError(f"Truncated cache page {page}: empty page with total_count={total_count}")
    if len(raw_entries) < per_page and (offset + len(raw_entries) < total_count or next_url is not None):
        raise PaginationError(
            f"Truncated cache page {page}: got {len(raw_entries)} items at offset {offset}, "
            f"total_count={total_count}, has_next={next_url is not None}"
        )
    if offset + len(raw_entries) > total_count:
        raise PaginationError(
            f"Inconsistent cache page {page}: offset {offset} + {len(raw_entries)} > total_count={total_count}"
        )
    parsed = []
    seen = set()
    for item in raw_entries:
        entry = Cache.from_json(item)
        if expected_ref is not None and entry.ref != expected_ref:
            raise ValueError(
                f"Cache page {page} returned unexpected ref {entry.ref!r}; expected {expected_ref!r}"
            )
        if expected_key_prefix is not None and not entry.key.lower().startswith(expected_key_prefix.lower()):
            raise ValueError(
                f"Cache page {page} returned key {entry.key!r} outside prefix {expected_key_prefix!r}"
            )
        if entry.id in seen:
            raise PaginationError(f"Duplicate cache id {entry.id} on page {page}")
        seen.add(entry.id)
        parsed.append(entry)
    return parsed, total_count, next_url


def _same_family_entries(entries, ref, version, key_family, warm_fallback):
    return [
        entry for entry in entries
        if entry.ref == ref
        and entry.version == version
        and family_spec(entry.key)[:2] == (key_family, warm_fallback)
    ]


class GitHub:
    def __init__(self, token, repository, *, list_retries=LIST_RETRIES, retry_delay=0.25, deadline=None):
        if not re.fullmatch(r"[\w.-]+/[\w.-]+", repository):
            raise ValueError("GITHUB_REPOSITORY must be owner/repo")
        api_url = os.environ.get("GITHUB_API_URL", "https://api.github.com").rstrip("/")
        self.repository = repository
        self.repo_id = None
        self.api_base = api_url
        self.api_path = urlsplit(api_url).path.rstrip("/")
        self.url = f"{api_url}/repos/{repository}"
        self.headers = {
            "Accept": "application/vnd.github+json",
            "Authorization": f"Bearer {token}",
            "X-GitHub-Api-Version": "2022-11-28",
        }
        self.list_retries = list_retries
        self.retry_delay = retry_delay
        self.deadline = deadline
        self.last_delete = 0.0

    def _check_budget(self):
        if self.deadline is None:
            return 10.0
        remaining = self.deadline - time.monotonic()
        if remaining <= 0:
            raise BudgetExceeded("Time budget exceeded")
        return remaining

    def _validate_next_url(self, next_url, endpoint, expected_params=None, expected_page=None):
        expected = urlsplit(self.api_base)
        parsed = urlsplit(next_url)
        if parsed.scheme != expected.scheme or parsed.netloc != expected.netloc:
            raise ValueError(f"Refusing cross-origin pagination link: {next_url}")
        repo_path = f"{self.api_path}/repos/{self.repository}{endpoint}"
        if self.repo_id is not None:
            numeric_ok = parsed.path == f"{self.api_path}/repositories/{self.repo_id}{endpoint}"
        else:
            numeric_re = rf"{re.escape(self.api_path)}/repositories/[0-9]+{re.escape(endpoint)}"
            numeric_ok = bool(re.fullmatch(numeric_re, parsed.path))
        if parsed.path != repo_path and not numeric_ok:
            raise ValueError(f"Refusing pagination link outside {endpoint!r}: {next_url}")
        qs = parse_qs(parsed.query, keep_blank_values=True)
        if expected_page is not None and qs.get("page") != [str(expected_page)]:
            raise ValueError(
                f"Pagination link page mismatch for {endpoint!r}: expected {expected_page}, got {qs.get('page')!r}"
            )
        if expected_params:
            for key, value in expected_params.items():
                if qs.get(key) != [str(value)]:
                    raise ValueError(
                        f"Pagination link param {key!r} mismatch for {endpoint!r}: "
                        f"expected {str(value)!r}, got {qs.get(key)!r}"
                    )
        return next_url

    def request(self, target, method="GET"):
        remaining = self._check_budget()
        url = target if target.startswith(("https://", "http://")) else self.url + target
        try:
            with urlopen(Request(url, headers=self.headers, method=method), timeout=min(10.0, remaining)) as response:
                headers = dict(response.headers.items()) if response.headers else {}
                if method == "GET":
                    if response.status != 200:
                        raise ValueError(f"GET {target} returned unexpected status {response.status}")
                    try:
                        data = json.load(response)
                    except (ValueError, UnicodeDecodeError) as error:
                        raise ValueError(f"GET {target} returned invalid JSON: {error}") from error
                    return data, headers
                if response.status != 204:
                    raise ValueError(f"DELETE {target} returned unexpected status {response.status}")
                return None, headers
        except HTTPException as error:
            raise OSError(f"{method} {target} HTTP read failed: {error}") from error

    def repo_metadata(self):
        data, _ = self.request("", method="GET")
        if not isinstance(data, dict):
            raise ValueError("Repository metadata response must be a JSON object")
        repo_id = _require_int(data, "id", minimum=1)
        branch = _require_str(data, "default_branch")
        self.repo_id = repo_id
        return repo_id, branch

    def cache_page(self, **filters):
        query = urlencode(dict(filters, per_page=PER_PAGE, page=1))
        data, headers = self.request(f"/actions/caches?{query}")
        return _parse_cache_page(
            data,
            headers,
            self.url,
            page=1,
            expected_ref=filters.get("ref"),
            expected_key_prefix=filters.get("key"),
        )

    def _fetch_cache_pages(self, **filters):
        params = dict(sort="created_at", direction="asc")
        params.update(filters)
        expected_params = dict(params, per_page=PER_PAGE)
        seen_ids = {}
        seen_targets = set()
        prev_total_count = None
        target = f"/actions/caches?{urlencode(dict(expected_params, page=1))}"
        for page in range(1, MAX_PAGES + 1):
            if target in seen_targets:
                raise PaginationError(f"Cache pagination loop detected at {target}")
            seen_targets.add(target)
            data, headers = self.request(target)
            entries, total_count, next_url = _parse_cache_page(
                data,
                headers,
                self.url,
                page=page,
                expected_ref=filters.get("ref"),
                expected_key_prefix=filters.get("key"),
            )
            if prev_total_count is not None and total_count < prev_total_count:
                raise PaginationError(
                    f"Cache total_count decreased during pagination: {prev_total_count} -> {total_count}"
                )
            prev_total_count = total_count
            for entry in entries:
                if entry.id in seen_ids:
                    raise PaginationError(f"Duplicate cache id {entry.id} across pages")
                seen_ids[entry.id] = entry
            offset = (page - 1) * PER_PAGE
            if next_url is None and offset + len(entries) >= total_count:
                if len(seen_ids) != total_count:
                    raise PaginationError(
                        f"Unique cache count mismatch: saw {len(seen_ids)} != total_count={total_count}"
                    )
                return list(seen_ids.values())
            if next_url is not None:
                target = self._validate_next_url(
                    next_url,
                    "/actions/caches",
                    expected_params=expected_params,
                    expected_page=page + 1,
                )
            else:
                target = f"/actions/caches?{urlencode(dict(expected_params, page=page + 1))}"
        raise PaginationError(f"Exceeded max cache pagination limit ({MAX_PAGES})")

    def caches(self, **filters):
        last_error = None
        for attempt in range(self.list_retries + 1):
            try:
                return self._fetch_cache_pages(**filters)
            except PaginationError as error:
                last_error = error
                if attempt < self.list_retries:
                    if self.deadline is not None and self.deadline - time.monotonic() <= self.retry_delay:
                        raise BudgetExceeded("Time budget exceeded before cache list retry") from error
                    if self.retry_delay > 0:
                        time.sleep(self.retry_delay)
        raise last_error

    def branch_refs(self):
        refs = set()
        seen_targets = set()
        expected_params = dict(per_page=PER_PAGE)
        target = f"/branches?{urlencode(dict(expected_params, page=1))}"
        for page in range(1, MAX_PAGES + 1):
            if target in seen_targets:
                raise PaginationError(f"Branch pagination loop detected at {target}")
            seen_targets.add(target)
            data, headers = self.request(target)
            if not isinstance(data, list):
                raise ValueError("Branch list response must be a JSON list")
            if len(data) > PER_PAGE:
                raise PaginationError(f"Branch page {page} exceeded per_page={PER_PAGE}: got {len(data)}")
            next_url = _next_link(headers, self.url)
            if len(data) < PER_PAGE and next_url is not None:
                raise PaginationError(f"Truncated branch page {page}: got {len(data)} items with next link")
            for branch in data:
                if not isinstance(branch, dict):
                    raise ValueError("Branch entry must be a JSON object")
                name = branch.get("name")
                if not isinstance(name, str) or not name:
                    raise ValueError("Branch entry name must be a non-empty string")
                refs.add(f"refs/heads/{name}")
            if next_url is not None:
                target = self._validate_next_url(
                    next_url,
                    "/branches",
                    expected_params=expected_params,
                    expected_page=page + 1,
                )
            elif len(data) == PER_PAGE:
                target = f"/branches?{urlencode(dict(expected_params, page=page + 1))}"
            else:
                return refs
        raise PaginationError(f"Exceeded max branch pagination limit ({MAX_PAGES})")

    def branch_exists(self, branch_name):
        encoded = quote(branch_name, safe="")
        try:
            self.request(f"/branches/{encoded}", method="GET")
            return True
        except HTTPError as error:
            code = error.code
            _close_http_error(error)
            if code == 404:
                return False
            raise

    def wait_for_write_slot(self, deadline=None):
        effective_deadline = self.deadline if deadline is None else deadline
        # Space write starts 1 s apart, including time already spent on requests.
        delay = self.last_delete + WRITE_INTERVAL - time.monotonic()
        if effective_deadline is not None and time.monotonic() + max(delay, 0.0) >= effective_deadline:
            raise BudgetExceeded("Time budget exceeded before write slot")
        if delay > 0:
            time.sleep(delay)
        self._check_budget()
        return True

    def delete(self, cache_id):
        self._check_budget()
        self.last_delete = time.monotonic()
        self.request(f"/actions/caches/{cache_id}", method="DELETE")


def recheck_non_orphan(api, entry, default_ref, now_check, min_age_hours, keep_per_family):
    """Recheck a non-orphan candidate against its live family before deletion."""
    key_family, warm_fallback, query_prefix = family_spec(entry.key)
    entries, total_count, next_url = api.cache_page(
        ref=entry.ref, key=query_prefix, sort="created_at", direction="desc"
    )
    if total_count <= PER_PAGE and next_url is None:
        latest = next((current for current in entries if current.id == entry.id), None)
        if latest is None:
            return "gone", None
        _verify_identity(entry, latest)
        same_family = _same_family_entries(entries, entry.ref, entry.version, key_family, warm_fallback)
        decisions = classify_family(
            same_family, entry.ref, default_ref, warm_fallback, False,
            now_check, min_age_hours, keep_per_family,
        )
        fresh_reason = decisions[entry.id]
        return ("delete", fresh_reason) if fresh_reason is not None else ("protected", None)

    # Large families (>100 entries): verify page 1 if seen, then exact key, never full rescan.
    seen_on_p1 = next((current for current in entries if current.id == entry.id), None)
    if seen_on_p1 is not None:
        _verify_identity(entry, seen_on_p1)
        if seen_on_p1.last_activity >= now_check - timedelta(hours=min_age_hours):
            return "protected", None
    exact = api.caches(ref=entry.ref, key=entry.key)
    latest = next((current for current in exact if current.id == entry.id), None)
    if latest is None:
        return "gone", None
    _verify_identity(entry, latest)
    if latest.last_activity >= now_check - timedelta(hours=min_age_hours):
        return "protected", None
    same_family_p1 = _same_family_entries(entries, entry.ref, entry.version, key_family, warm_fallback)
    newer = sum(1 for other in same_family_p1 if (other.created, other.id) > (latest.created, latest.id))
    if newer >= max(keep_per_family, 1):
        stale_reason = (
            "inactive for more than 72 hours"
            if latest.last_activity < now_check - STALE_AFTER
            else "superseded generation"
        )
        return "delete", stale_reason
    return "protected", None


def recheck_candidate(api, entry, reason, default_ref, now_check, min_age_hours, keep_per_family):
    """Recheck candidate eligibility immediately before DELETE.

    Returns (verdict, fresh_reason).
    """
    if reason == "deleted branch":
        branch_name = entry.ref[len("refs/heads/"):]
        if api.branch_exists(branch_name):
            return recheck_non_orphan(api, entry, default_ref, now_check, min_age_hours, keep_per_family)
        exact = api.caches(ref=entry.ref, key=entry.key)
        latest = next((current for current in exact if current.id == entry.id), None)
        if latest is None:
            return "gone", None
        _verify_identity(entry, latest)
        if latest.last_activity >= now_check - timedelta(hours=min_age_hours):
            return "protected", None
        return "delete", "deleted branch"
    return recheck_non_orphan(api, entry, default_ref, now_check, min_age_hours, keep_per_family)


def positive_int(min_value=1, max_value=None):
    def parse(value):
        if not isinstance(value, str) or not DECIMAL_POSITIVE_RE.fullmatch(value):
            raise argparse.ArgumentTypeError("must be a base-10 positive integer")
        number = int(value, 10)
        if number < min_value or (max_value is not None and number > max_value):
            bound = f"{min_value}..{max_value}" if max_value is not None else f">= {min_value}"
            raise argparse.ArgumentTypeError(f"must be in range {bound}")
        return number
    return parse


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dry-run", action="store_true", help="list candidates without deleting")
    parser.add_argument("--max-deletes", type=positive_int(1, 120), default=60)
    parser.add_argument("--min-age-hours", type=positive_int(1, 8760), default=24)
    parser.add_argument("--keep-per-family", type=positive_int(1, 100), default=2)
    parser.add_argument("--max-seconds", type=positive_int(1, 3600), default=135)
    parser.add_argument("--default-branch", default="main")
    args = parser.parse_args(argv)

    default_ref = f"refs/heads/{args.default_branch}"
    if not args.dry_run:
        actual_ref = os.environ.get("GITHUB_REF")
        if actual_ref != default_ref:
            print(
                f"Refusing to delete caches from ref {actual_ref!r}; expected {default_ref!r}",
                file=sys.stderr,
            )
            return 1

    deadline = time.monotonic() + args.max_seconds

    try:
        api = GitHub(os.environ["GITHUB_TOKEN"], os.environ["GITHUB_REPOSITORY"], deadline=deadline)
        _, repo_default_branch = api.repo_metadata()
        if repo_default_branch != args.default_branch:
            raise ValueError(
                f"Repository default branch {repo_default_branch!r} does not match expected {args.default_branch!r}"
            )
        caches = api.caches()
        branch_refs = api.branch_refs()
        if default_ref not in branch_refs:
            raise ValueError(f"Default branch {default_ref!r} is missing from the branch inventory")
        now = datetime.now(timezone.utc)
        candidates = plan(caches, branch_refs, default_ref, now, args.min_age_hours, args.keep_per_family)
    except HTTPError as error:
        message = _format_http_error(error)
        _close_http_error(error)
        print(f"Cache planning failed before deletion: {message}", file=sys.stderr)
        return 1
    except (BudgetExceeded, KeyError, OSError, ValueError, OverflowError) as error:
        print(f"Cache planning failed before deletion: {error}", file=sys.stderr)
        return 1

    selected = candidates[:args.max_deletes]
    print(f"Cache plan: total={len(caches)} eligible={len(candidates)} planned={len(selected)} "
          f"planned_bytes={sum(entry.size for entry, _ in selected)} dry_run={args.dry_run}", flush=True)
    deleted = deleted_bytes = skipped = failed = 0
    budget_exceeded = False
    if time.monotonic() >= deadline:
        remaining = 0 if args.dry_run else len(selected)
        print(
            f"Cache pruning stopped: time budget of {args.max_seconds}s exceeded "
            f"after planning with {remaining} entries unattempted",
            file=sys.stderr,
        )
        budget_exceeded = True
    else:
        for entry, reason in selected:
            label = f"id={entry.id} ref={entry.ref!r} key={entry.key!r} bytes={entry.size}"
            if args.dry_run:
                print(f"Would delete {label} ({reason})")
                continue

            try:
                if time.monotonic() >= deadline:
                    raise BudgetExceeded("Time budget exceeded")
                api.wait_for_write_slot(deadline)
                now_check = max(now, datetime.now(timezone.utc))
                verdict, fresh_reason = recheck_candidate(
                    api, entry, reason, default_ref, now_check, args.min_age_hours, args.keep_per_family
                )
                if verdict != "delete":
                    note = "gone" if verdict == "gone" else "protected after refresh"
                    print(f"Skipped {label} ({note})", flush=True)
                    skipped += 1
                    continue
                if time.monotonic() >= deadline:
                    raise BudgetExceeded("Time budget exceeded before delete")
                try:
                    api.delete(entry.id)
                except HTTPError as error:
                    if error.code != 404:
                        raise
                    _close_http_error(error)
                    confirm = api.caches(ref=entry.ref, key=entry.key)
                    if any(current.id == entry.id for current in confirm):
                        raise ValueError(
                            f"DELETE returned 404 ({error}) but cache id={entry.id} still exists"
                        ) from error
                    print(f"Skipped {label} (already gone)", flush=True)
                    skipped += 1
                    continue
            except BudgetExceeded as error:
                remaining = len(selected) - deleted - skipped - failed
                print(
                    f"Cache pruning stopped: {error} ({args.max_seconds}s) "
                    f"with {remaining} entries unattempted",
                    file=sys.stderr,
                )
                budget_exceeded = True
                break
            except HTTPError as error:
                message = _format_http_error(error)
                _close_http_error(error)
                print(f"Cache refresh or deletion failed for {label}: {message}", file=sys.stderr)
                failed += 1
                break
            except (KeyError, OSError, ValueError, OverflowError) as error:
                print(f"Cache refresh or deletion failed for {label}: {error}", file=sys.stderr)
                failed += 1
                break

            deleted += 1
            deleted_bytes += entry.size
            print(f"Deleted {label} ({fresh_reason})", flush=True)

    if not args.dry_run and not budget_exceeded and not failed and time.monotonic() >= deadline:
        print(
            f"Cache pruning exceeded time budget of {args.max_seconds}s after completing selected entries",
            file=sys.stderr,
        )
        budget_exceeded = True

    unattempted = 0 if args.dry_run else len(selected) - deleted - skipped - failed
    print(f"Cache result: deleted={deleted} deleted_bytes={deleted_bytes} skipped={skipped} "
          f"failed={failed} unattempted={unattempted}")
    return int(failed != 0 or budget_exceeded)


if __name__ == "__main__":
    sys.exit(main())
