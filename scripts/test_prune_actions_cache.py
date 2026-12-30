import argparse
import contextlib
from datetime import datetime, timedelta, timezone
from http.client import BadStatusLine, IncompleteRead
import io
import os
import subprocess
import unittest
from unittest.mock import Mock, patch
from urllib.error import HTTPError

from prune_actions_cache import (
    APT_FFMPEG_HASH,
    BudgetExceeded,
    Cache,
    GitHub,
    PaginationError,
    family,
    family_spec,
    main,
    plan,
    positive_int,
)


NOW = datetime(2026, 12, 28, tzinfo=timezone.utc)
MAIN = "refs/heads/main"


def cache(cache_id, key, age, *, accessed=None, ref=MAIN, version="v", size=1024):
    return Cache(
        cache_id, key, ref, version, size,
        NOW - timedelta(hours=age),
        NOW - timedelta(hours=age if accessed is None else accessed),
    )


def cas(hour, *, slot="linux", platform="linux-x64", toolchain="0.1.0", compiler="a" * 16, lock="none"):
    return f"pion-native-cas-{slot}-{platform}-{toolchain}-{compiler}-{lock}-2026-12-26-h{hour:02}"


def apt(img_ver, pkg_hash, os_tag="ubuntu26"):
    return f"apt-v1-{os_tag}-{img_ver}-{pkg_hash}"


def http_error(code, msg="API error", headers=None):
    return HTTPError("https://api.github.com/test", code, msg, headers or {}, None)


class _FakeResponse:
    def __init__(self, status, body, headers=None):
        self.status = status
        self._buf = io.BytesIO(body)
        self.headers = headers or {}

    def read(self, n=-1):
        return self._buf.read(n)

    def __enter__(self):
        return self

    def __exit__(self, *args):
        return False


class PlanTests(unittest.TestCase):
    def candidates(self, caches, keep=2):
        return [entry.id for entry, _ in plan(caches, {MAIN, "refs/heads/live"}, MAIN, NOW, 24, keep)]

    def reasons(self, caches, keep=2):
        return {
            entry.id: reason
            for entry, reason in plan(caches, {MAIN, "refs/heads/live"}, MAIN, NOW, 24, keep)
        }

    def test_retains_newest_generations_by_creation_within_each_family(self):
        entries = [
            cache(1, cas(0), 60, accessed=30),
            cache(2, cas(4, toolchain="0.2.0"), 50),
            cache(3, cas(8), 40),
            cache(4, cas(0, compiler="c" * 16), 60),
            cache(5, cas(0, compiler="cc-none"), 60),
            cache(6, cas(0, slot="windows-seep", platform="win32-x64"), 60),
            cache(7, cas(0, slot="macos", platform="darwin-arm64"), 60),
            cache(8, cas(0), 60, version="different-paths"),
        ]
        self.assertEqual(self.candidates(entries, keep=1), [1])

    def test_pion_native_cas_pion_id_and_cc_none_families(self):
        t1 = cas(0, toolchain="0.1.0", compiler="a" * 16)
        t2 = cas(4, toolchain="0.2.0", compiler="a" * 16)
        t3 = cas(8, toolchain="0.2.0", compiler="a" * 16)
        cc_none_1 = cas(0, toolchain="0.1.0", compiler="cc-none")
        cc_none_2 = cas(4, toolchain="0.1.0", compiler="cc-none")
        cc_none_3 = cas(8, toolchain="0.1.0", compiler="cc-none")
        # Different pion_id stays in its own family; cc-none is recognised and pruned by generation.
        entries = [
            cache(1, t1, 50),
            cache(2, t2, 40),
            cache(3, t3, 30),
            cache(4, cc_none_1, 60),
            cache(5, cc_none_2, 50),
            cache(6, cc_none_3, 40),
        ]
        self.assertEqual(self.candidates(entries), [4])
        # Stale pion_id and cc-none still expire after 72h on main (warm_fallback=False).
        stale_reasons = self.reasons([
            cache(10, t1, 80),
            cache(11, cc_none_1, 80),
        ])
        self.assertEqual(stale_reasons, {
            10: "inactive for more than 72 hours",
            11: "inactive for more than 72 hours",
        })
        self.assertEqual(family(cc_none_1)[1], False)

    def test_apt_v1_splits_ci_and_ffmpeg_consumers(self):
        ci1 = "1" * 16
        ci2 = "2" * 16
        ci3 = "3" * 16
        entries = [
            cache(1, apt("20261201.1.0", APT_FFMPEG_HASH), 60),
            cache(2, apt("20261207.1.0", ci1), 50),
            cache(3, apt("20261214.2.0", ci2), 40),
            cache(4, apt("20261221.3.0", ci3), 30),
        ]
        # Two CI updates evict only ci1; ffmpeg-web's sole cache survives.
        self.assertEqual(self.candidates(entries), [2])
        # When both consumers are idle >72h on main, each retains 1 warm fallback.
        stale = [
            cache(10, apt("20261201.1.0", APT_FFMPEG_HASH), 120),
            cache(11, apt("20261202.1.0", APT_FFMPEG_HASH), 100),
            cache(12, apt("20261201.1.0", ci1), 120),
            cache(13, apt("20261202.1.0", ci2), 100),
        ]
        self.assertEqual(self.candidates(stale), [10, 12])

    def test_static_families_group_and_keep_newest_generations(self):
        h1, h2, h3 = "1" * 16, "2" * 16, "3" * 16
        s1, s2, s3 = "a" * 64, "b" * 64, "c" * 64
        rev1, rev2, rev3 = "d" * 40, "e" * 40, "f" * 40
        entries = [
            cache(1, f"cc-v1-Linux-{h1}", 60),
            cache(2, f"cc-v1-Linux-{h2}", 50),
            cache(3, f"cc-v1-Linux-{h3}", 40),
            cache(4, f"c-suite-passed-v1-macOS-{h1}", 60),
            cache(5, f"c-suite-passed-v1-macOS-{h2}", 50),
            cache(6, f"c-suite-passed-v1-macOS-{h3}", 40),
            cache(19, f"ffmpeg-macos-c-passed-v1-macOS-{h1}", 60),
            cache(20, f"ffmpeg-macos-c-passed-v1-macOS-{h2}", 50),
            cache(21, f"ffmpeg-macos-c-passed-v1-macOS-{h3}", 40),
            cache(22, f"ffmpeg-linux-c-passed-v1-Linux-{h1}", 60),
            cache(23, f"ffmpeg-linux-c-passed-v1-Linux-{h2}", 50),
            cache(24, f"ffmpeg-linux-c-passed-v1-Linux-{h3}", 40),
            cache(7, apt("20261201.1.0", h1), 60),
            cache(8, apt("20261207.2.0", h2), 50),
            cache(9, apt("20261214.3.0", h3), 40),
            cache(10, f"pionc-prebuilt-Linux-X64-{rev1}-v1", 60),
            cache(11, f"pionc-prebuilt-Linux-X64-{rev2}-v1", 50),
            cache(12, f"pionc-prebuilt-Linux-X64-{rev3}-v1", 40),
            cache(13, f"ffmpeg-web-npm-Linux-{s1}", 60),
            cache(14, f"ffmpeg-web-npm-v2-Linux-{s2}", 50),
            cache(15, f"ffmpeg-web-npm-v3-Linux-{s3}", 40),
            cache(16, f"ffmpeg-web-libs-{s1}", 60),
            cache(17, f"ffmpeg-web-libs-{s2}", 50),
            cache(18, f"ffmpeg-web-libs-{s3}", 40),
        ]
        self.assertEqual(self.candidates(entries), [1, 4, 7, 10, 13, 16, 19, 22])

    def test_all_known_families_keys_start_with_query_prefix(self):
        rev = "a" * 40
        digest = "b" * 64
        h = "1" * 16
        keys = [
            cas(0, slot="linux", platform="linux-x64", toolchain="0.1.0", compiler=h),
            cas(4, slot="windows-seep", platform="win32-x64", toolchain="1.2.3", compiler="cc-none"),
            f"pion-cas-Linux-X64-{rev}-{digest}",
            f"pionc-Linux-X64-{rev}-v1",
            f"pion-wasm-rt-web-{rev}",
            f"pion-native-git-linux-x64-{h}",
            f"cc-v1-Linux-{h}",
            f"c-suite-passed-v1-macOS-{h}",
            f"ffmpeg-macos-c-passed-v1-macOS-{h}",
            f"ffmpeg-linux-c-passed-v1-Linux-{h}",
            f"pion-native-cas-ffmpeg-macos-darwin-arm64-{h}-{h}-{h}-2026-12-28",
            apt("20261214.36.1", APT_FFMPEG_HASH),
            apt("20261214.36.1", h),
            f"pionc-prebuilt-macOS-ARM64-{rev}-v1",
            f"ffmpeg-web-npm-Linux-{digest}",
            f"ffmpeg-web-npm-v2-macOS-{digest}",
            f"ffmpeg-web-libs-{digest}",
            "unknown-temp-key",
        ]
        for key in keys:
            with self.subTest(key=key):
                _, _, prefix = family_spec(key)
                self.assertTrue(key.startswith(prefix), f"{key!r} does not start with {prefix!r}")

    def test_largest_caches_first_then_oldest_activity_then_id(self):
        small = 30 * 1024
        large = 40 * 1024 * 1024
        entries = [
            cache(1, f"c-suite-passed-v1-Linux-{'1' * 16}", 160, size=small),
            cache(11, f"c-suite-passed-v1-Linux-{'4' * 16}", 10, size=small),
            cache(2, f"cc-v1-Linux-{'2' * 16}", 100, size=large),
            cache(12, f"cc-v1-Linux-{'5' * 16}", 10, size=large),
            cache(3, cas(0), 120, size=large),
            cache(4, cas(4), 120, size=large),
            cache(5, f"c-suite-passed-v1-Linux-{'3' * 16}", 140, size=small),
        ]
        self.assertEqual(self.candidates(entries, keep=1), [3, 4, 2, 1, 5])

    def test_recent_creation_and_recent_access_protect_even_orphans(self):
        gone = "refs/heads/gone"
        self.assertEqual(self.candidates([
            cache(1, cas(0), 3, ref=gone),
            cache(2, cas(4), 150, accessed=3, ref=gone),
            cache(3, cas(8), 150, accessed=24, ref=gone),
            cache(4, cas(12), 150, accessed=25, ref=gone),
            cache(5, cas(16), 150, accessed=23, ref=gone),
        ]), [4])

    def test_default_branch_keeps_latest_stale_warm_family_generation(self):
        h1, h2 = "1" * 16, "2" * 16
        s1, s2 = "a" * 64, "b" * 64
        rev = "c" * 40
        entries = [
            cache(1, f"pion-native-git-linux-x64-{h1}", 110),
            cache(2, f"pion-native-git-linux-x64-{h2}", 100),
            cache(3, f"cc-v1-Linux-{h1}", 110),
            cache(4, f"c-suite-passed-v1-Windows-{h1}", 110),
            cache(11, f"ffmpeg-macos-c-passed-v1-macOS-{h1}", 110),
            cache(12, f"ffmpeg-linux-c-passed-v1-Linux-{h1}", 110),
            cache(5, apt("20261214.36.1", h1), 110),
            cache(6, apt("20261214.36.1", APT_FFMPEG_HASH), 110),
            cache(7, f"pionc-prebuilt-macOS-ARM64-{rev}-v1", 110),
            cache(8, f"ffmpeg-web-npm-v2-macOS-{s1}", 110),
            cache(9, f"ffmpeg-web-libs-{s1}", 110),
            cache(10, f"ffmpeg-web-libs-{s2}", 100),
        ]
        self.assertEqual(self.candidates(entries), [1, 9])

    def test_expiring_families_and_unrecognised_keys_expire_on_main(self):
        rev = "a" * 40
        digest = "b" * 64
        entries = [
            cache(1, cas(20), 98),
            cache(2, f"pion-cas-Linux-X64-{rev}-{digest}", 90),
            cache(3, f"pionc-Linux-X64-{rev}-v1", 90),
            cache(4, f"pion-wasm-rt-web-{rev}", 90),
            cache(5, "temporary-unrecognised-key", 80),
        ]
        reasons = self.reasons(entries)
        self.assertEqual(sorted(reasons), [1, 2, 3, 4, 5])
        for reason in reasons.values():
            self.assertEqual(reason, "inactive for more than 72 hours")

    def test_existing_branch_and_pull_ref_rules(self):
        reasons = self.reasons([
            cache(1, "custom", 26, ref="refs/heads/live"),
            cache(2, "custom", 26, ref="refs/heads/deleted"),
            cache(3, "pr-old", 80, ref="refs/pull/42/merge"),
            cache(4, "pr-active", 40, ref="refs/pull/42/merge"),
        ])
        self.assertEqual(reasons, {
            2: "deleted branch",
            3: "inactive for more than 72 hours",
        })


class CommandTests(unittest.TestCase):
    def setUp(self):
        self.api = Mock()
        self.entries = [cache(1, cas(0), 160), cache(2, cas(4), 140)]
        self.api.repo_metadata.return_value = (1487664675, "main")
        self.api.caches.return_value = self.entries
        self.api.cache_page.side_effect = lambda **kw: (self.entries, len(self.entries), None)
        self.api.branch_refs.return_value = {MAIN}
        self.api.branch_exists.return_value = False
        self.api.wait_for_write_slot.return_value = True

    def run_main(self, *args, env_extra=None, clear_ref=False):
        env = {"GITHUB_TOKEN": "test", "GITHUB_REPOSITORY": "test/test", "GITHUB_REF": MAIN}
        if clear_ref:
            env.pop("GITHUB_REF", None)
        if env_extra:
            env.update(env_extra)
        output = io.StringIO()
        with patch("prune_actions_cache.GitHub", return_value=self.api), \
                patch.dict("os.environ", env, clear=True), \
                patch("prune_actions_cache.datetime") as clock, \
                contextlib.redirect_stdout(output), \
                contextlib.redirect_stderr(output):
            clock.now.return_value = NOW
            status = main(list(args))
        return status, output.getvalue()

    def test_dry_run_never_deletes_or_rechecks(self):
        status, output = self.run_main("--dry-run")
        self.assertEqual(status, 0)
        self.assertIn("planned=2", output)
        self.api.delete.assert_not_called()
        self.api.cache_page.assert_not_called()

    def test_max_deletes_prefers_largest_cache(self):
        small = 30 * 1024
        large = 40 * 1024 * 1024
        entries = [
            cache(1, f"c-suite-passed-v1-Linux-{'1' * 16}", 160, size=small),
            cache(2, f"cc-v1-Linux-{'2' * 16}", 100, size=large),
            cache(3, f"c-suite-passed-v1-Linux-{'3' * 16}", 10, size=small),
            cache(4, f"cc-v1-Linux-{'4' * 16}", 10, size=large),
        ]
        self.api.caches.return_value = entries
        self.api.cache_page.side_effect = lambda **kw: (
            [e for e in entries if e.key.startswith(kw["key"])],
            sum(1 for e in entries if e.key.startswith(kw["key"])),
            None,
        )
        status, output = self.run_main("--max-deletes", "1", "--keep-per-family", "1")
        self.assertEqual(status, 0)
        self.assertIn("eligible=2 planned=1", output)
        self.api.delete.assert_called_once_with(2)

    def test_equal_total_count_drift_skips_when_fresh_sibling_appears(self):
        # Initial list missed a 3h-old sibling in the same family; pre-delete prefix recheck catches it.
        stale = cache(1, cas(0), 100)
        fresh = cache(2, cas(8), 3)
        self.api.caches.return_value = [stale]
        self.api.cache_page.side_effect = None
        self.api.cache_page.return_value = ([fresh, stale], 2, None)
        status, output = self.run_main("--keep-per-family", "2")
        self.assertEqual(status, 0)
        self.assertIn("skipped=1", output)
        self.assertIn("deleted=0", output)
        self.api.delete.assert_not_called()

    def test_refresh_corrects_last_accessed_to_30h_making_family_active(self):
        stale = cache(1, cas(0), 100)
        refreshed = cache(1, cas(0), 100, accessed=30)
        self.api.caches.return_value = [stale]
        self.api.cache_page.side_effect = None
        self.api.cache_page.return_value = ([refreshed], 1, None)
        status, output = self.run_main("--keep-per-family", "1")
        self.assertEqual(status, 0)
        self.assertIn("protected after refresh", output)
        self.api.delete.assert_not_called()

    def test_newer_warm_generation_gone_protects_sole_remaining_fallback(self):
        older = cache(1, f"cc-v1-Linux-{'1' * 16}", 120)
        newer = cache(2, f"cc-v1-Linux-{'2' * 16}", 100)
        self.api.caches.return_value = [older, newer]
        # During recheck for id=1, id=2 is gone so id=1 becomes generation 0 warm fallback on main.
        self.api.cache_page.side_effect = None
        self.api.cache_page.return_value = ([older], 1, None)
        status, output = self.run_main()
        self.assertEqual(status, 0)
        self.assertIn("protected after refresh", output)
        self.api.delete.assert_not_called()

    def test_large_family_skips_when_insufficient_and_checks_page1_target(self):
        entries = [
            cache(i, f"c-suite-passed-v1-Linux-{i:016x}", 200 - i)
            for i in range(1, 121)
        ]
        oldest = entries[0]
        # Fast path: page 1 has >= keep_per_family strictly newer entries -> delete.
        self.api.caches.side_effect = [entries, [oldest]]
        self.api.cache_page.side_effect = None
        self.api.cache_page.return_value = (list(reversed(entries[-100:])), 120, None)
        status, output = self.run_main("--max-deletes", "1", "--keep-per-family", "2")
        self.assertEqual(status, 0)
        self.assertIn("deleted=1", output)
        self.api.delete.assert_called_once_with(1)
        self.assertEqual(self.api.caches.call_count, 2)

        # Insufficient newer entries on page 1 (r2_drift A): skip without full rescan.
        self.api.reset_mock()
        self.api.caches.side_effect = [entries, [oldest]]
        self.api.cache_page.return_value = ([entries[-1]], 120, None)
        status, output = self.run_main("--max-deletes", "1", "--keep-per-family", "2")
        self.assertEqual(status, 0)
        self.assertIn("protected after refresh", output)
        self.assertEqual(self.api.caches.call_count, 2)
        self.api.delete.assert_not_called()

        # Page 1 already shows target recently accessed (r2_drift B): protect even if exact is stale.
        self.api.reset_mock()
        recent_hit = cache(1, oldest.key, 199, accessed=1)
        self.api.caches.side_effect = [entries, [oldest]]
        self.api.cache_page.return_value = ([entries[-1], entries[-2], recent_hit], 120, None)
        status, output = self.run_main("--max-deletes", "1", "--keep-per-family", "2")
        self.assertEqual(status, 0)
        self.assertIn("protected after refresh", output)
        self.api.delete.assert_not_called()

        # Page 1 shows target version mutated: fail immediately with identity mismatch.
        self.api.reset_mock()
        mutated = cache(1, oldest.key, 199, version="mutated-version")
        self.api.caches.side_effect = [entries, [oldest]]
        self.api.cache_page.return_value = ([entries[-1], entries[-2], mutated], 120, None)
        status, output = self.run_main("--max-deletes", "1", "--keep-per-family", "2")
        self.assertEqual(status, 1)
        self.assertIn("identity mismatch", output)
        self.api.delete.assert_not_called()

    def test_deleted_branch_recheck_200_uses_fresh_reason_and_404_deletes(self):
        orphan = cache(1, "custom", 30, ref="refs/heads/feature/a")
        self.api.caches.return_value = [orphan]
        # Branch still exists (HTTP 200) -> falls back to non-orphan recheck and protects 30h entry.
        self.api.branch_exists.return_value = True
        self.api.cache_page.side_effect = None
        self.api.cache_page.return_value = ([orphan], 1, None)
        status, output = self.run_main()
        self.assertEqual(status, 0)
        self.assertIn("protected after refresh", output)
        self.api.delete.assert_not_called()

        # Branch still exists (HTTP 200) and entry is >72h -> deletes with fresh non-orphan reason.
        stale = cache(1, "custom", 80, ref="refs/heads/feature/a")
        self.api.caches.return_value = [stale]
        self.api.cache_page.return_value = ([stale], 1, None)
        status, output = self.run_main()
        self.assertEqual(status, 0)
        self.assertIn("(inactive for more than 72 hours)", output)
        self.assertNotIn("(deleted branch)", output)
        self.api.delete.assert_called_once_with(1)

        # Branch confirmed deleted (HTTP 404) -> exact key lookup confirms entry -> deletes.
        self.api.reset_mock()
        self.api.branch_exists.return_value = False
        self.api.caches.side_effect = [[orphan], [orphan]]
        status, output = self.run_main()
        self.assertEqual(status, 0)
        self.assertIn("deleted=1", output)
        self.assertIn("(deleted branch)", output)
        self.api.delete.assert_called_once_with(1)

    def test_delete_404_skips_only_when_strict_confirm_proves_gone(self):
        self.api.cache_page.side_effect = [
            (self.entries, 2, None),
            ([self.entries[1]], 1, None),
        ]
        self.api.caches.side_effect = [self.entries, []]
        self.api.delete.side_effect = [http_error(404, "Not Found"), None]
        status, output = self.run_main()
        self.assertEqual(status, 0)
        self.assertIn("already gone", output)
        self.assertIn("deleted=1 deleted_bytes=1024 skipped=1 failed=0 unattempted=0", output)

    def test_delete_404_with_truncated_confirm_fails_nonzero(self):
        self.api.caches.side_effect = [self.entries, PaginationError("Truncated cache page 1: empty page with total_count=1")]
        self.api.delete.side_effect = http_error(404, "Not Found")
        status, output = self.run_main()
        self.assertEqual(status, 1)
        self.assertIn("Truncated cache page", output)
        self.assertIn("failed=1", output)

    def test_delete_errors_log_retry_after_and_return_nonzero(self):
        for code, hdrs in ((403, {"Retry-After": "60"}), (404, {}), (500, {})):
            with self.subTest(code=code):
                self.api.delete.reset_mock()
                self.api.caches.side_effect = [self.entries, self.entries]
                self.api.delete.side_effect = http_error(code, "API error", hdrs)
                status, output = self.run_main()
                self.assertEqual(status, 1)
                self.assertIn(f"HTTP Error {code}", output)
                if "Retry-After" in hdrs:
                    self.assertIn("Retry-After: 60", output)
                self.assertIn("deleted=0", output)
                self.assertIn("failed=1", output)
                self.assertIn("unattempted=1", output)

    def test_refresh_identity_mismatch_aborts_nonzero(self):
        mismatched = cache(1, cas(0), 160, version="other-version")
        self.api.caches.return_value = [self.entries[0]]
        self.api.cache_page.side_effect = None
        self.api.cache_page.return_value = ([mismatched], 1, None)
        status, output = self.run_main()
        self.assertEqual(status, 1)
        self.assertIn("identity mismatch", output)
        self.api.delete.assert_not_called()

    def test_time_budget_stops_cleanly_and_returns_nonzero(self):
        self.api.wait_for_write_slot.side_effect = BudgetExceeded("Time budget exceeded before write slot")
        status, output = self.run_main("--max-seconds", "1")
        self.assertEqual(status, 1)
        self.assertIn("Time budget exceeded", output)
        self.assertIn("deleted=0 deleted_bytes=0 skipped=0 failed=0 unattempted=2", output)
        self.api.delete.assert_not_called()

    def test_time_budget_after_recheck_and_after_last_delete_and_on_empty_plan(self):
        # Slow recheck pushes clock past deadline right before DELETE.
        self.api.caches.return_value = [self.entries[0]]
        self.api.cache_page.side_effect = None
        self.api.cache_page.return_value = ([self.entries[0]], 1, None)
        with patch("prune_actions_cache.time.monotonic", side_effect=[0.0, 0.0, 0.0, 2.0]):
            status, output = self.run_main("--max-seconds", "1")
        self.assertEqual(status, 1)
        self.assertIn("deleted=0 deleted_bytes=0 skipped=0 failed=0 unattempted=1", output)
        self.api.delete.assert_not_called()

        # Final delete succeeds right as clock crosses deadline -> summary printed and exit 1.
        self.api.delete.reset_mock()
        with patch("prune_actions_cache.time.monotonic", side_effect=[0.0, 0.0, 0.0, 0.5, 2.0]):
            status, output = self.run_main("--max-seconds", "1")
        self.assertEqual(status, 1)
        self.assertIn("deleted=1 deleted_bytes=1024 skipped=0 failed=0 unattempted=0", output)
        self.api.delete.assert_called_once_with(1)

        # Empty plan after planning budget exhaustion -> summary printed and exit 1.
        self.api.caches.return_value = []
        self.api.delete.reset_mock()
        with patch("prune_actions_cache.time.monotonic", side_effect=[0.0, 2.0]):
            status, output = self.run_main("--max-seconds", "1")
        self.assertEqual(status, 1)
        self.assertIn("deleted=0 deleted_bytes=0 skipped=0 failed=0 unattempted=0", output)

    def test_ref_guard_refuses_non_default_or_missing_ref_writes(self):
        status, output = self.run_main(env_extra={"GITHUB_ACTIONS": "true", "GITHUB_REF": "refs/heads/feature"})
        self.assertEqual(status, 1)
        self.assertIn("Refusing to delete caches", output)
        self.api.delete.assert_not_called()

        # Missing GITHUB_REF must also be refused unconditionally even when GITHUB_ACTIONS is absent/false.
        for actions_val in ("", "false"):
            with self.subTest(actions_val=actions_val):
                status, output = self.run_main(clear_ref=True, env_extra={"GITHUB_ACTIONS": actions_val})
                self.assertEqual(status, 1)
                self.assertIn("Refusing to delete caches", output)
                self.api.delete.assert_not_called()

    def test_missing_default_branch_is_nonzero_and_never_deletes(self):
        self.api.branch_refs.return_value = {"refs/heads/other"}
        status, output = self.run_main()
        self.assertEqual(status, 1)
        self.assertIn("Default branch", output)
        self.api.delete.assert_not_called()

    def test_repository_default_branch_mismatch_is_nonzero_and_never_deletes(self):
        self.api.repo_metadata.return_value = (1487664675, "develop")
        status, output = self.run_main()
        self.assertEqual(status, 1)
        self.assertIn("Repository default branch 'develop' does not match expected 'main'", output)
        self.api.delete.assert_not_called()

    def test_invalid_cli_and_repo_arguments_fail(self):
        parser_fn = positive_int(1, 120)
        for bad in ("0", "-1", "1_0", "+01", "121", "abc"):
            with self.subTest(bad=bad):
                with self.assertRaises(argparse.ArgumentTypeError):
                    parser_fn(bad)
        with self.assertRaises(ValueError):
            GitHub("token", "not-a-repo")
        with self.assertRaises(ValueError):
            GitHub("token", "owner/repo/extra")
        output = io.StringIO()
        with contextlib.redirect_stderr(output):
            with self.assertRaises(SystemExit) as ctx:
                main(["--max-deletes", "121"])
        self.assertNotEqual(ctx.exception.code, 0)

    def test_workflow_dispatch_rejects_invalid_dry_run_value(self):
        snippet = """
set -eu
case "$DRY_RUN" in
  true) args+=(--dry-run) ;;
  false) ;;
  *) echo "Invalid dry_run input: '$DRY_RUN'" >&2; exit 1 ;;
esac
"""
        for bad in ("", "TRUE", "1", "invalid"):
            with self.subTest(bad=bad):
                res = subprocess.run(
                    ["bash", "-c", snippet],
                    env={**os.environ, "DRY_RUN": bad},
                    capture_output=True, text=True,
                )
                self.assertNotEqual(res.returncode, 0)
                self.assertIn("Invalid dry_run input", res.stderr)


class ApiTests(unittest.TestCase):
    def _item(self, cache_id):
        return dict(
            id=cache_id, key=cas(0), ref=MAIN, version="v", size_in_bytes=100,
            created_at="2026-12-26T00:00:00Z", last_accessed_at="2026-12-26T00:00:00Z",
        )

    def test_cache_from_json_rejects_invalid_types(self):
        bad_items = [
            "not-a-dict",
            {**self._item(1), "id": True},
            {**self._item(1), "id": 0},
            {**self._item(1), "size_in_bytes": -1},
            {**self._item(1), "size_in_bytes": False},
            {**self._item(1), "key": ""},
            {**self._item(1), "version": 123},
            {**self._item(1), "created_at": "2026-12-26T00:00:00"},
            {**self._item(1), "created_at": "0001-01-01T00:00:00+01:00"},
        ]
        for bad in bad_items:
            with self.subTest(bad=bad):
                with self.assertRaises(ValueError):
                    Cache.from_json(bad)

    def test_get_rejects_non_200_and_wraps_http_exceptions(self):
        api = GitHub("test", "test/test")
        with patch("prune_actions_cache.urlopen", return_value=_FakeResponse(206, b'{"total_count":0,"actions_caches":[]}')):
            with self.assertRaises(ValueError):
                api.request("/actions/caches")
        for exc in (IncompleteRead(b""), BadStatusLine("bad")):
            with self.subTest(exc=type(exc).__name__):
                with patch("prune_actions_cache.urlopen", side_effect=exc):
                    with self.assertRaises(OSError):
                        api.request("/actions/caches")

    def test_retry_sleep_respects_deadline(self):
        api = GitHub("test", "AFK-surf/pion-native", list_retries=2, retry_delay=0.5, deadline=1.2)
        with patch.object(api, "request", return_value=({"total_count": 1, "actions_caches": []}, {})), \
                patch("prune_actions_cache.time.monotonic", return_value=1.0), \
                patch("prune_actions_cache.time.sleep") as sleep_mock:
            with self.assertRaises(BudgetExceeded):
                api.caches()
        sleep_mock.assert_not_called()

    def test_paginates_strictly_with_numeric_repo_link_and_scope_checks(self):
        api = GitHub("test", "AFK-surf/pion-native", list_retries=0, retry_delay=0)
        api.repo_id = 1487664675
        p1 = [self._item(i) for i in range(1, 101)]
        p2 = [self._item(101)]
        next_url = (
            "https://api.github.com/repositories/1487664675/actions/caches"
            "?per_page=100&page=2&sort=created_at&direction=asc"
        )
        with patch.object(api, "request", side_effect=[
            ({"total_count": 101, "actions_caches": p1}, {"Link": f'<{next_url}>; rel="next"'}),
            ({"total_count": 101, "actions_caches": p2}, {}),
        ]) as request:
            result = api.caches()
            self.assertEqual(len(result), 101)
        self.assertEqual(request.call_args.args[0], next_url)
        # Wrong numeric repository ID must be rejected.
        wrong_id_url = (
            "https://api.github.com/repositories/999/actions/caches"
            "?per_page=100&page=2&sort=created_at&direction=asc"
        )
        with patch.object(api, "request", return_value=(
            {"total_count": 101, "actions_caches": p1},
            {"Link": f'<{wrong_id_url}>; rel="next"'},
        )):
            with self.assertRaises(ValueError):
                api.caches()
        # Tampered query param must be rejected.
        tampered_url = (
            "https://api.github.com/repositories/1487664675/actions/caches"
            "?per_page=100&page=2&sort=last_accessed_at&direction=asc"
        )
        with patch.object(api, "request", return_value=(
            {"total_count": 101, "actions_caches": p1},
            {"Link": f'<{tampered_url}>; rel="next"'},
        )):
            with self.assertRaises(ValueError):
                api.caches()
        # Cross-endpoint link must be refused.
        bad_url = "https://api.github.com/repositories/1487664675/issues?page=2"
        with patch.object(api, "request", return_value=(
            {"total_count": 101, "actions_caches": p1},
            {"Link": f'<{bad_url}>; rel="next"'},
        )):
            with self.assertRaises(ValueError):
                api.caches()
        # Unexpected ref or key outside prefix must be rejected.
        with patch.object(api, "request", return_value=(
            {"total_count": 1, "actions_caches": [{**self._item(1), "ref": "refs/heads/other"}]}, {}
        )):
            with self.assertRaises(ValueError):
                api.caches(ref=MAIN, key="pion-native-cas-")
        with patch.object(api, "request", return_value=(
            {"total_count": 1, "actions_caches": [{**self._item(1), "key": "unrelated-key"}]}, {}
        )):
            with self.assertRaises(ValueError):
                api.caches(ref=MAIN, key="pion-native-cas-")

    def test_rejects_decreasing_total_count_and_truncated_pages(self):
        api = GitHub("test", "test/test", list_retries=0, retry_delay=0)
        p1 = [self._item(i) for i in range(1, 101)]
        # Decreasing total_count during pagination (101 -> 100)
        with patch.object(api, "request", side_effect=[
            ({"total_count": 101, "actions_caches": p1}, {}),
            ({"total_count": 100, "actions_caches": []}, {}),
        ]):
            with self.assertRaises(PaginationError):
                api.caches()
        # Empty page with total_count=1
        with patch.object(api, "request", return_value=({"total_count": 1, "actions_caches": []}, {})):
            with self.assertRaises(PaginationError):
                api.caches()
        # Short page with total_count=2
        with patch.object(api, "request", return_value=({"total_count": 2, "actions_caches": [self._item(1)]}, {})):
            with self.assertRaises(PaginationError):
                api.caches()

    def test_branch_refs_follows_numeric_repo_link_and_rejects_truncation(self):
        api = GitHub("test", "AFK-surf/pion-native")
        b1 = [{"name": f"b{i}"} for i in range(100)]
        b2 = [{"name": "main"}]
        next_url = "https://api.github.com/repositories/1487664675/branches?per_page=100&page=2"
        next_hdr = {"Link": f'<{next_url}>; rel="next"'}
        with patch.object(api, "request", side_effect=[(b1, next_hdr), (b2, {})]) as request:
            refs = api.branch_refs()
            self.assertEqual(len(refs), 101)
            self.assertIn(MAIN, refs)
        self.assertEqual(request.call_args.args[0], next_url)
        # Over-sized page (>PER_PAGE) must fail.
        with patch.object(api, "request", return_value=([{"name": f"b{i}"} for i in range(101)], {})):
            with self.assertRaises(PaginationError):
                api.branch_refs()
        # Short page with next link must fail.
        with patch.object(api, "request", return_value=([{"name": "main"}], next_hdr)):
            with self.assertRaises(PaginationError):
                api.branch_refs()
        # Cross-endpoint link must fail.
        wrong_endpoint_hdr = {"Link": '<https://api.github.com/repositories/1487664675/issues?page=2>; rel="next"'}
        with patch.object(api, "request", return_value=(b1, wrong_endpoint_hdr)):
            with self.assertRaises(ValueError):
                api.branch_refs()
        # Cross-origin next link must fail.
        bad_hdr = {"Link": '<https://evil.example/branches?page=2>; rel="next"'}
        with patch.object(api, "request", return_value=(b1, bad_hdr)):
            with self.assertRaises(ValueError):
                api.branch_refs()


if __name__ == "__main__":
    unittest.main()
