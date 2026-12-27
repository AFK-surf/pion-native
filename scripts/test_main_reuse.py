import io
import json
import re
import subprocess
import tempfile
import unittest
import zipfile
from datetime import datetime, timedelta, timezone
from pathlib import Path
from unittest.mock import Mock

import main_reuse as m


def _make_zip(content):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as z:
        z.writestr("reuse.txt", content)
    return buf.getvalue()


def _parse_workflow_paths(workflow_path, event_name):
    """Parse `on.<event_name>.paths` list items from a workflow YAML file (stdlib only)."""
    lines = Path(workflow_path).read_text().splitlines()
    in_on = False
    in_event = False
    in_paths = False
    paths_indent = None
    items = []
    for line in lines:
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        indent = len(line) - len(line.lstrip(" "))
        if indent == 0:
            in_on = (stripped == "on:")
            in_event = False
            in_paths = False
            continue
        if not in_on:
            continue
        if indent == 2:
            in_event = (stripped == f"{event_name}:")
            in_paths = False
            continue
        if not in_event:
            continue
        if indent == 4 and stripped == "paths:":
            in_paths = True
            paths_indent = 4
            continue
        if in_paths:
            if indent <= paths_indent:
                in_paths = False
                continue
            if stripped.startswith("- "):
                val = stripped[2:].strip()
                if len(val) >= 2 and val[0] == val[-1] and val[0] in ("'", '"'):
                    val = val[1:-1]
                items.append(val)
    if not items:
        raise AssertionError(f"no paths found for {event_name} in {workflow_path}")
    return items


def _gha_glob_to_regex(pattern):
    """Convert a GitHub Actions path filter glob (positive part) to a regex."""
    out = ["^"]
    i = 0
    n = len(pattern)
    while i < n:
        if pattern.startswith("**/", i):
            out.append("(?:.*/)?")
            i += 3
        elif pattern.startswith("/**", i) and i + 3 == n:
            out.append("/.*")
            i += 3
        elif pattern.startswith("**", i):
            out.append(".*")
            i += 2
        elif pattern[i] == "*":
            out.append("[^/]*")
            i += 1
        else:
            out.append(re.escape(pattern[i]))
            i += 1
    out.append("$")
    return re.compile("".join(out))


def _gha_paths_match(patterns, path):
    """Evaluate GitHub Actions ordered positive/negative path filters."""
    matched = False
    for raw in patterns:
        negated = raw.startswith("!")
        pat = raw[1:] if negated else raw
        if _gha_glob_to_regex(pat).match(path):
            matched = not negated
    return matched


class ScopeHash(unittest.TestCase):
    def _init_repo(self, tmp, files):
        subprocess.run(["git", "-C", tmp, "init", "-q"], check=True)
        subprocess.run(["git", "-C", tmp, "config", "user.email", "t@example.com"], check=True)
        subprocess.run(["git", "-C", tmp, "config", "user.name", "t"], check=True)
        for rel, data in files.items():
            full = Path(tmp) / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            full.write_text(data)
        subprocess.run(["git", "-C", tmp, "add", "-A"], check=True)
        subprocess.run(["git", "-C", tmp, "commit", "-q", "-m", "init"], check=True)

    def _scope_in(self, tmp, scope, rev="HEAD"):
        script = str(Path(__file__).with_name("main_reuse.py"))
        return subprocess.check_output(
            ["python3", "-B", script, "--scope", scope, rev],
            cwd=tmp, text=True,
        ).strip()

    def test_scope_rules(self):
        # ci-linux keeps the workflows checked by test_main_reuse.py and excludes only ffmpeg-oldest/ffmpeg-text/whisper/tag/prune-tmp-branches.
        self.assertTrue(m.in_scope("ci-linux", "brand_new_dir/file.txt"))
        for kept in (
            ".github/workflows/ci.yml",
            ".github/workflows/ffmpeg-macos.yml",
            ".github/workflows/ffmpeg-devices-macos.yml",
            ".github/workflows/ffmpeg-web.yml",
            ".github/workflows/ffmpeg-windows.yml",
        ):
            self.assertTrue(m.in_scope("ci-linux", kept), kept)
        for excluded in (
            ".github/workflows/ffmpeg-oldest.yml",
            ".github/workflows/ffmpeg-text.yml",
            ".github/workflows/whisper.yml",
            ".github/workflows/tag.yml",
            ".github/workflows/prune-tmp-branches.yml",
        ):
            self.assertFalse(m.in_scope("ci-linux", excluded), excluded)
        self.assertFalse(m.in_scope("ci-macos", ".github/workflows/prune-tmp-branches.yml"))
        self.assertFalse(m.in_scope("ci-windows", ".github/workflows/prune-tmp-branches.yml"))

        # ci-macos keeps whisper/native, aio/audio_out markdown, and unknown paths.
        self.assertTrue(m.in_scope("ci-macos", "future_pkg/src/main.pion"))
        self.assertTrue(m.in_scope("ci-macos", "packages/whisper/native/pion_whisper_test.c"))
        self.assertFalse(m.in_scope("ci-macos", "packages/whisper/src/whisper.pion"))
        self.assertTrue(m.in_scope("ci-macos", "packages/aio/README.md"))
        self.assertTrue(m.in_scope("ci-macos", "packages/audio_out/README.zh.md"))
        self.assertFalse(m.in_scope("ci-macos", "README.md"))
        self.assertFalse(m.in_scope("ci-macos", "packages/sqlite/README.md"))
        self.assertFalse(m.in_scope("ci-macos", "packages/ffmpeg/native/pion_ffmpeg.c"))
        self.assertFalse(m.in_scope("ci-macos", "packages/ffmpeg_player/src/main.pion"))
        self.assertFalse(m.in_scope("ci-macos", "packages/ffmpeg_stream/src/main.pion"))
        self.assertFalse(m.in_scope("ci-macos", "packages/ffmpeg_devices/native/a.c"))
        self.assertFalse(m.in_scope("ci-macos", "examples/player/src/main.pion"))
        self.assertFalse(m.in_scope("ci-macos", "index/ffmpeg.toml"))
        self.assertFalse(m.in_scope("ci-macos", "index/whisper.toml"))
        self.assertFalse(m.in_scope("ci-macos", "scripts/ci-apt.sh"))
        self.assertTrue(m.in_scope("ci-linux", "scripts/ci-c-suite-linux.sh"))
        self.assertFalse(m.in_scope("ci-macos", "scripts/ci-c-suite-linux.sh"))
        self.assertFalse(m.in_scope("ci-windows", "scripts/ci-c-suite-linux.sh"))
        for path in ("scripts/ci-cc.sh", "scripts/ci-cc-test.sh", "scripts/ci-cc/cc"):
            self.assertTrue(Path(__file__).parent.parent.joinpath(path).is_file(), path)
            self.assertTrue(m.in_scope("ci-linux", path), path)
            self.assertFalse(m.in_scope("ci-macos", path), path)
            self.assertFalse(m.in_scope("ci-windows", path), path)
        self.assertFalse(m.in_scope("ci-macos", "scripts/ci-windows.sh"))
        self.assertFalse(m.in_scope("ci-macos", "scripts/ci-windows-msvc.cmd"))
        self.assertFalse(m.in_scope("ci-macos", "scripts/devices-test.sh"))
        self.assertFalse(m.in_scope("ci-macos", "scripts/web-check.sh"))
        self.assertFalse(m.in_scope("ci-macos", "scripts/web-check/run.sh"))
        self.assertFalse(m.in_scope("ci-macos", "scripts/release-tags.sh"))
        self.assertFalse(m.in_scope("ci-macos", "scripts/release-tags-test.sh"))
        self.assertFalse(m.in_scope("ci-macos", "scripts/changes.py"))
        self.assertFalse(m.in_scope("ci-macos", "scripts/test_changes.py"))
        for path in ("scripts/prune_tmp_branches.py", "scripts/test_prune_tmp_branches.py"):
            self.assertTrue(m.in_scope("ci-linux", path), path)
            self.assertFalse(m.in_scope("ci-macos", path), path)
            self.assertFalse(m.in_scope("ci-windows", path), path)
        self.assertFalse(m.in_scope("ci-macos", "packages/ffmpeg/changes/a.md"))
        self.assertTrue(m.in_scope("ci-macos", "scripts/c-suite.sh"))
        self.assertTrue(m.in_scope("ci-macos", "scripts/ci-tests.sh"))
        self.assertTrue(m.in_scope("ci-macos", "scripts/main_reuse.py"))

        # ci-windows excludes whisper/native, c-suite.sh, ci-tests.sh, and all markdown.
        self.assertTrue(m.in_scope("ci-windows", "future_pkg/src/main.pion"))
        self.assertFalse(m.in_scope("ci-windows", "packages/whisper/native/pion_whisper.c"))
        self.assertFalse(m.in_scope("ci-windows", "scripts/c-suite.sh"))
        self.assertFalse(m.in_scope("ci-windows", "scripts/ci-tests.sh"))
        self.assertFalse(m.in_scope("ci-windows", "packages/aio/README.md"))
        self.assertFalse(m.in_scope("ci-windows", "packages/audio_out/README.md"))
        self.assertTrue(m.in_scope("ci-windows", "scripts/ci-windows.sh"))
        self.assertTrue(m.in_scope("ci-windows", "scripts/ci-windows-msvc.cmd"))
        self.assertTrue(m.in_scope("ci-windows", "scripts/c-passes.sh"))
        self.assertTrue(m.in_scope("ci-windows", "scripts/main_reuse.py"))
        self.assertTrue(m.in_scope("ci-windows", ".github/workflows/ci.yml"))
        self.assertTrue(m.in_scope("ci-windows", "pion.toml"))
        self.assertTrue(m.in_scope("ci-windows", "pion.lock"))

        # ffmpeg-macos includes direct deps audio_out and fs_ops (excluding markdown).
        self.assertTrue(m.in_scope("ffmpeg-macos", "packages/ffmpeg/src/ffmpeg.pion"))
        self.assertTrue(m.in_scope("ffmpeg-macos", "packages/ffmpeg_player/src/a.pion"))
        self.assertTrue(m.in_scope("ffmpeg-macos", "packages/ffmpeg_stream/src/a.pion"))
        self.assertTrue(m.in_scope("ffmpeg-macos", "packages/ffmpeg_devices/native/a.c"))
        self.assertTrue(m.in_scope("ffmpeg-macos", "packages/audio_out/src/audio_out.pion"))
        self.assertTrue(m.in_scope("ffmpeg-macos", "packages/fs_ops/src/fs_ops.pion"))
        self.assertTrue(m.in_scope("ffmpeg-macos", "pion.lock"))
        self.assertTrue(m.in_scope("ffmpeg-macos", ".github/workflows/ffmpeg-macos.yml"))
        self.assertTrue(m.in_scope("ffmpeg-macos", "scripts/main_reuse.py"))
        self.assertFalse(m.in_scope("ffmpeg-macos", "packages/ffmpeg/web/src/a.js"))
        self.assertFalse(m.in_scope("ffmpeg-macos", "packages/ffmpeg/bench/a.py"))
        self.assertFalse(m.in_scope("ffmpeg-macos", "packages/ffmpeg/README.md"))
        self.assertFalse(m.in_scope("ffmpeg-macos", "packages/ffmpeg_player/README.md"))
        self.assertFalse(m.in_scope("ffmpeg-macos", "packages/audio_out/README.md"))
        self.assertFalse(m.in_scope("ffmpeg-macos", "packages/fs_ops/README.md"))
        self.assertFalse(m.in_scope("ffmpeg-macos", "packages/sqlite/src/sqlite.pion"))

        # ffmpeg-devices-macos includes pion_ffmpeg.c and all 13+ production headers (excludes *_test.h & fake.h).
        self.assertTrue(m.in_scope("ffmpeg-devices-macos", "packages/ffmpeg_devices/native/pion_ffmpeg_devices_mac.m"))
        self.assertTrue(m.in_scope("ffmpeg-devices-macos", "packages/ffmpeg/native/pion_ffmpeg.c"))
        self.assertTrue(m.in_scope("ffmpeg-devices-macos", "packages/ffmpeg/native/pion_ffmpeg_clock.h"))
        self.assertTrue(m.in_scope("ffmpeg-devices-macos", "packages/ffmpeg/native/pion_ffmpeg_rgba.h"))
        self.assertTrue(m.in_scope("ffmpeg-devices-macos", "packages/ffmpeg/native/pion_ffmpeg_transcode.h"))
        self.assertTrue(m.in_scope("ffmpeg-devices-macos", "packages/ffmpeg/bundled/prebuilt.tsv"))
        self.assertTrue(m.in_scope("ffmpeg-devices-macos", ".github/workflows/ffmpeg-devices-macos.yml"))
        self.assertTrue(m.in_scope("ffmpeg-devices-macos", "scripts/main_reuse.py"))
        self.assertFalse(m.in_scope("ffmpeg-devices-macos", "packages/ffmpeg/native/pion_ffmpeg_test.c"))
        self.assertFalse(m.in_scope("ffmpeg-devices-macos", "packages/ffmpeg/native/pion_ffmpeg_rgba_test.h"))
        self.assertFalse(m.in_scope("ffmpeg-devices-macos", "packages/ffmpeg/native/pion_ffmpeg_fake.h"))
        self.assertFalse(m.in_scope("ffmpeg-devices-macos", "packages/ffmpeg_devices/src/a.pion"))

        # ffmpeg-web keeps root LICENSE, web/README.md, and prod headers; excludes *_test.h and fake.h.
        self.assertTrue(m.in_scope("ffmpeg-web", "LICENSE"))
        self.assertTrue(m.in_scope("ffmpeg-web", "packages/ffmpeg/web/README.md"))
        self.assertTrue(m.in_scope("ffmpeg-web", "packages/ffmpeg/web/src/index.mjs"))
        self.assertTrue(m.in_scope("ffmpeg-web", "packages/ffmpeg/native/pion_ffmpeg.c"))
        self.assertTrue(m.in_scope("ffmpeg-web", "packages/ffmpeg/native/pion_ffmpeg.h"))
        self.assertTrue(m.in_scope("ffmpeg-web", ".github/workflows/ffmpeg-web.yml"))
        self.assertTrue(m.in_scope("ffmpeg-web", "scripts/main_reuse.py"))
        self.assertFalse(m.in_scope("ffmpeg-web", "packages/ffmpeg/native/pion_ffmpeg_rgba_test.h"))
        self.assertFalse(m.in_scope("ffmpeg-web", "packages/ffmpeg/native/pion_ffmpeg_fake.h"))
        self.assertFalse(m.in_scope("ffmpeg-web", "packages/ffmpeg/native/sub/a.h"))

    def test_workflow_paths_match_scopes(self):
        prod_headers = [
            "packages/ffmpeg/native/pion_ffmpeg.h",
            "packages/ffmpeg/native/pion_ffmpeg_build.h",
            "packages/ffmpeg/native/pion_ffmpeg_system.h",
            "packages/ffmpeg/native/pion_ffmpeg_device.h",
            "packages/ffmpeg/native/pion_ffmpeg_clock.h",
            "packages/ffmpeg/native/pion_ffmpeg_rgba.h",
            "packages/ffmpeg/native/pion_ffmpeg_bsf.h",
            "packages/ffmpeg/native/pion_ffmpeg_captions.h",
            "packages/ffmpeg/native/pion_ffmpeg_command.h",
            "packages/ffmpeg/native/pion_ffmpeg_pieces.h",
            "packages/ffmpeg/native/pion_ffmpeg_streams.h",
            "packages/ffmpeg/native/pion_ffmpeg_input.h",
            "packages/ffmpeg/native/pion_ffmpeg_cut.h",
            "packages/ffmpeg/native/pion_ffmpeg_subs.h",
            "packages/ffmpeg/native/pion_ffmpeg_outlet.h",
            "packages/ffmpeg/native/pion_ffmpeg_live.h",
            "packages/ffmpeg/native/pion_ffmpeg_packets.h",
            "packages/ffmpeg/native/pion_ffmpeg_transcode.h",
        ]
        # ffmpeg-macos.yml
        for ev in ("push", "pull_request"):
            pats = _parse_workflow_paths(".github/workflows/ffmpeg-macos.yml", ev)
            for p in (
                "packages/ffmpeg/src/ffmpeg.pion",
                "packages/ffmpeg_player/src/main.pion",
                "packages/ffmpeg_stream/src/main.pion",
                "packages/ffmpeg_devices/native/pion_ffmpeg_devices.c",
                "packages/audio_out/src/audio_out.pion",
                "packages/audio_out/native/pion_audio_out.c",
                "packages/fs_ops/src/fs_ops.pion",
                "packages/fs_ops/native/pion_fs_ops.c",
                ".github/workflows/ffmpeg-macos.yml",
            ):
                self.assertTrue(_gha_paths_match(pats, p), f"ffmpeg-macos {ev} missed {p}")
                self.assertTrue(m.in_scope("ffmpeg-macos", p), f"ffmpeg-macos scope missed {p}")
            for p in (
                "packages/ffmpeg/web/README.md",
                "packages/ffmpeg/web/src/edit.js",
                "packages/ffmpeg/bench/against.sh",
                "packages/audio_out/README.md",
                "packages/fs_ops/README.md",
                "README.md",
            ):
                self.assertFalse(_gha_paths_match(pats, p), f"ffmpeg-macos {ev} should ignore {p}")
                self.assertFalse(m.in_scope("ffmpeg-macos", p), f"ffmpeg-macos scope should ignore {p}")

        # ffmpeg-devices-macos.yml
        for ev in ("push", "pull_request"):
            pats = _parse_workflow_paths(".github/workflows/ffmpeg-devices-macos.yml", ev)
            for p in [
                "packages/ffmpeg_devices/native/pion_ffmpeg_devices.c",
                "packages/ffmpeg_devices/native/pion_ffmpeg_devices_mac.m",
                "packages/ffmpeg/native/pion_ffmpeg.c",
                "packages/ffmpeg/bundled/fetch.sh",
                "packages/ffmpeg/bundled/prebuilt.tsv",
                ".github/workflows/ffmpeg-devices-macos.yml",
                *prod_headers,
            ]:
                self.assertTrue(_gha_paths_match(pats, p), f"ffmpeg-devices-macos {ev} missed {p}")
                self.assertTrue(m.in_scope("ffmpeg-devices-macos", p), f"ffmpeg-devices-macos scope missed {p}")
            for p in (
                "packages/ffmpeg/native/pion_ffmpeg_rgba_test.h",
                "packages/ffmpeg/native/pion_ffmpeg_fake.h",
            ):
                self.assertFalse(_gha_paths_match(pats, p), f"ffmpeg-devices-macos {ev} should ignore {p}")
                self.assertFalse(m.in_scope("ffmpeg-devices-macos", p), f"ffmpeg-devices-macos scope should ignore {p}")

        # ffmpeg-web.yml
        for ev in ("push", "pull_request"):
            pats = _parse_workflow_paths(".github/workflows/ffmpeg-web.yml", ev)
            for p in [
                "LICENSE",
                "packages/ffmpeg/web/README.md",
                "packages/ffmpeg/web/package.json",
                "packages/ffmpeg/web/src/edit.js",
                "packages/ffmpeg/native/pion_ffmpeg.c",
                ".github/workflows/ffmpeg-web.yml",
                *prod_headers,
            ]:
                self.assertTrue(_gha_paths_match(pats, p), f"ffmpeg-web {ev} missed {p}")
                self.assertTrue(m.in_scope("ffmpeg-web", p), f"ffmpeg-web scope missed {p}")
            for p in (
                "packages/ffmpeg/native/pion_ffmpeg_rgba_test.h",
                "packages/ffmpeg/native/pion_ffmpeg_fake.h",
            ):
                self.assertFalse(_gha_paths_match(pats, p), f"ffmpeg-web {ev} should ignore {p}")
                self.assertFalse(m.in_scope("ffmpeg-web", p), f"ffmpeg-web scope should ignore {p}")

        # ffmpeg-windows.yml must keep *_test.h because pion_ffmpeg_test.c includes all 13 of them.
        for ev in ("push", "pull_request"):
            pats = _parse_workflow_paths(".github/workflows/ffmpeg-windows.yml", ev)
            for p in (
                "packages/ffmpeg/native/pion_ffmpeg_rgba_test.h",
                "packages/ffmpeg/native/pion_ffmpeg_av1_test.h",
                "packages/ffmpeg/native/pion_ffmpeg_test.c",
                "packages/ffmpeg/native/pion_ffmpeg_device_test.c",
                "packages/ffmpeg/native/pion_ffmpeg.c",
                "packages/ffmpeg_devices/native/pion_ffmpeg_devices.c",
                "packages/ffmpeg/bundled/prebuilt.tsv",
                ".github/workflows/ffmpeg-windows.yml",
            ):
                self.assertTrue(_gha_paths_match(pats, p), f"ffmpeg-windows {ev} missed {p}")
            for p in (
                "packages/ffmpeg/native/pion_ffmpeg_cuda_test.c",
                "packages/ffmpeg/native/pion_ffmpeg_driver_fake.c",
                "packages/ffmpeg/native/pion_ffmpeg_driver_test.c",
                "packages/ffmpeg/native/pion_ffmpeg_net_test.c",
                "packages/ffmpeg/native/pion_ffmpeg_version_test.c",
                "packages/ffmpeg_devices/native/pion_ffmpeg_devices_mac.m",
                "packages/ffmpeg_devices/native/pion_ffmpeg_devices_test_mac.m",
            ):
                self.assertFalse(_gha_paths_match(pats, p), f"ffmpeg-windows {ev} should ignore {p}")

    def test_scope_hash_cli_and_sensitivity(self):
        with tempfile.TemporaryDirectory() as tmp:
            self._init_repo(tmp, {
                "packages/sqlite/src/a.pion": "v1\n",
                "packages/whisper/native/a.c": "v1\n",
                "packages/whisper/src/a.pion": "v1\n",
                "packages/ffmpeg/web/README.md": "v1\n",
                "packages/ffmpeg/native/pion_ffmpeg_av1_test.h": "v1\n",
            })
            base_macos = self._scope_in(tmp, "ci-macos")
            base_win = self._scope_in(tmp, "ci-windows")
            base_web = self._scope_in(tmp, "ffmpeg-web")
            self.assertRegex(base_macos, r"^[0-9a-f]{64}$")

            # Editing whisper/src does not change ci-macos; editing whisper/native does.
            (Path(tmp) / "packages/whisper/src/a.pion").write_text("v2\n")
            subprocess.run(["git", "-C", tmp, "commit", "-q", "-am", "whisper src"], check=True)
            self.assertEqual(self._scope_in(tmp, "ci-macos"), base_macos)

            (Path(tmp) / "packages/whisper/native/a.c").write_text("v2\n")
            subprocess.run(["git", "-C", tmp, "commit", "-q", "-am", "whisper native"], check=True)
            self.assertNotEqual(self._scope_in(tmp, "ci-macos"), base_macos)
            self.assertEqual(self._scope_in(tmp, "ci-windows"), base_win)

            # Editing ffmpeg/native/*_test.h does not change ffmpeg-web; editing web/README.md does.
            (Path(tmp) / "packages/ffmpeg/native/pion_ffmpeg_av1_test.h").write_text("v2\n")
            subprocess.run(["git", "-C", tmp, "commit", "-q", "-am", "test header"], check=True)
            self.assertEqual(self._scope_in(tmp, "ffmpeg-web"), base_web)

            (Path(tmp) / "packages/ffmpeg/web/README.md").write_text("v2\n")
            subprocess.run(["git", "-C", tmp, "commit", "-q", "-am", "web readme"], check=True)
            self.assertNotEqual(self._scope_in(tmp, "ffmpeg-web"), base_web)

            # Adding an unknown file changes ci-macos and ci-windows (fail-open).
            prev_macos = self._scope_in(tmp, "ci-macos")
            (Path(tmp) / "new_top_level/foo.txt").parent.mkdir(parents=True)
            (Path(tmp) / "new_top_level/foo.txt").write_text("hello\n")
            subprocess.run(["git", "-C", tmp, "add", "-A"], check=True)
            subprocess.run(["git", "-C", tmp, "commit", "-q", "-m", "unknown path"], check=True)
            self.assertNotEqual(self._scope_in(tmp, "ci-macos"), prev_macos)
            self.assertNotEqual(self._scope_in(tmp, "ci-windows"), base_win)


class Reuse(unittest.TestCase):
    def setUp(self):
        self.now = datetime(2026, 12, 26, 5, tzinfo=timezone.utc)
        self.tree = "c" * 40
        self.parent = "9" * 40
        self.scopes = {
            "ci-linux": "1" * 64,
            "ci-macos": "2" * 64,
            "ci-windows": "3" * 64,
            "ffmpeg-macos": "4" * 64,
            "ffmpeg-devices-macos": "5" * 64,
            "ffmpeg-web": "6" * 64,
        }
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
            os_name = name.split()[0]
            key = f"c-suite-passed-v1-{os_name}-0123456789abcdef"
            self.keys.append(key)
            cas = git = ""
            if platform != "windows":
                arch, target = ("X64", "linux-x64") if i == 0 else ("ARM64", "darwin-arm64")
                cas = f"pion-native-cas-{platform}-{target}-" + "abc1234567890123-"*3 + "2026-12-26-h04"
                git = f"pion-native-git-{target}-abc1234567890123"
                self.keys.extend([cas, git, f"pionc-prebuilt-{os_name}-{arch}-{'d'*40}-v1"])
            self.files.append(dict(id=i, name=f"c-suite-passed-pr7-{os_name}", expired=False, size_in_bytes=99))
            self.proofs[str(i)] = [self.tree, key, cas, git]
        self.keys.append("cc-v1-Linux-0123456789abcdef")
        self.proofs["0"].append(self.keys[-1])
        self.created = self.now
        self.accessed = self.now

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
                     last_accessed_at=self.accessed.isoformat()) for k in self.keys]))
        return _make_zip("\n".join(self.proofs[path.split("/")[2]]) + "\n")

    def skipped(self, parent_fn=lambda: None, scope_fn=None):
        if scope_fn is None:
            scope_fn = lambda scope, rev: self.scopes[scope]
        return m.decide(self.env, self.tree, self.fetch, self.now,
                        scope_fn=scope_fn, parent_fn=parent_fn)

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

    def test_five_line_scoped_reuse_and_four_line_compat(self):
        # Concurrent merge changed HEAD^{tree}, but ci-macos scope hash matches.
        self.proofs["1"] = ["e" * 40, self.proofs["1"][1], self.proofs["1"][2],
                            self.proofs["1"][3], self.scopes["ci-macos"]]
        # ci-windows has mismatched 5-line scope hash -> must NOT reuse.
        self.proofs["2"] = [self.tree, self.proofs["2"][1], "", "", "f" * 64]
        # ci-linux keeps 4-line legacy format matching self.tree -> must reuse.
        self.assertEqual(self.skipped(), {"linux", "macos"})
        # Invalid hex in 5th line rejected.
        self.proofs["1"][4] = "not-a-hex"
        self.assertEqual(self.skipped(), {"linux"})

    def test_new_compiled_c_is_stored(self):
        for line in ("", "cc-v1-Linux-" + "a" * 16, "cc-v1-macOS-0123456789abcdef"):
            self.proofs["0"][-1] = line
            self.assertEqual(self.skipped(), {"macos", "windows"})
        self.proofs["0"].pop()  # a run from before there was such a line
        self.assertEqual(self.skipped(), {"macos", "windows"})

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
        for event, ref in (("workflow_dispatch", m.MAIN), ("push", "refs/heads/dev")):
            self.env.update(GITHUB_EVENT_NAME=event, GITHUB_REF=ref)
            fetch = Mock()
            self.assertFalse(m.reuse(self.env, self.tree, fetch))
            fetch.assert_not_called()

    def test_pr_scope_skip_and_ci_macos_label(self):
        env = dict(GITHUB_EVENT_NAME="pull_request", GITHUB_REF="refs/pull/9/merge",
                   GITHUB_REPOSITORY="example/native", PR_NUMBER="9", PR_FORCE_MACOS="false")
        scope_same = lambda scope, rev: "a" * 64
        no_label = lambda path: json.dumps({"labels": [{"name": "docs"}]})
        with_label = lambda path: json.dumps({"labels": [{"name": "ci:macos"}]})

        # Unchanged scopes skip macos and windows, never linux.
        self.assertEqual(
            m.decide(env, self.tree, no_label, self.now, resolve_base=lambda e: "HEAD^1", scope_fn=scope_same),
            {"macos", "windows"},
        )
        # Live API ci:macos label forces macos to run (still skips windows).
        self.assertEqual(
            m.decide(env, self.tree, with_label, self.now, resolve_base=lambda e: "HEAD^1", scope_fn=scope_same),
            {"windows"},
        )
        # PR_FORCE_MACOS=true forces macos without calling API.
        env_force = dict(env, PR_FORCE_MACOS="true")
        fetch = Mock()
        self.assertEqual(
            m.decide(env_force, self.tree, fetch, self.now, resolve_base=lambda e: "HEAD^1", scope_fn=scope_same),
            {"windows"},
        )
        fetch.assert_not_called()
        # API error fails open for macos (keeps windows skipped).
        self.assertEqual(
            m.decide(env, self.tree, Mock(side_effect=RuntimeError), self.now,
                     resolve_base=lambda e: "HEAD^1", scope_fn=scope_same),
            {"windows"},
        )
        # Changed scope does not skip.
        scope_diff = lambda scope, rev: ("a" * 64 if rev == "HEAD" else "b" * 64) if scope == "ci-macos" else "a" * 64
        self.assertEqual(
            m.decide(env, self.tree, no_label, self.now, resolve_base=lambda e: "HEAD^1", scope_fn=scope_diff),
            {"windows"},
        )
        # Missing base fails open.
        self.assertEqual(
            m.decide(env, self.tree, no_label, self.now, resolve_base=lambda e: None, scope_fn=scope_same),
            set(),
        )

    def test_baseline_caches_fresh_pairing_and_order(self):
        rev = "d" * 40
        prebuilt = f"pionc-prebuilt-macOS-ARM64-{rev}-v1"
        c_pass = "c-suite-passed-v1-macOS-0123456789abcdef"
        cas = "pion-native-cas-macos-darwin-arm64-" + "1"*16 + "-" + "2"*16 + "-" + "3"*16 + "-2026-12-26-h04"
        git_ok = "pion-native-git-darwin-arm64-" + "3"*16
        git_bad = "pion-native-git-darwin-arm64-" + "4"*16

        t0 = self.now - timedelta(hours=2)
        t1 = self.now - timedelta(hours=1)
        caches = {prebuilt: t0, c_pass: t1, cas: t1, git_ok: t0}
        accessed = {prebuilt: t1, c_pass: t1, cas: t1, git_ok: t1}
        self.assertTrue(m._baseline_caches_fresh("macos", rev, caches, accessed, self.now))

        # Mismatched CAS/git lock hash rejected.
        self.assertFalse(m._baseline_caches_fresh(
            "macos", rev,
            {prebuilt: t0, c_pass: t1, cas: t1, git_bad: t0},
            {prebuilt: t1, c_pass: t1, cas: t1, git_bad: t1},
            self.now,
        ))
        # CAS created earlier than prebuilt rejected (e.g. after PION_REV bump).
        self.assertFalse(m._baseline_caches_fresh(
            "macos", rev,
            {prebuilt: t1, c_pass: t1, cas: t0, git_ok: t0},
            accessed,
            self.now,
        ))
        # Stale (>5d) git cache rejected.
        self.assertFalse(m._baseline_caches_fresh(
            "macos", rev,
            caches,
            dict(accessed, **{git_ok: self.now - timedelta(days=5, minutes=1)}),
            self.now,
        ))

    def test_has_fresh_main_cache_rejects_bad_key(self):
        fetch = Mock()
        self.assertFalse(m._has_fresh_main_cache(fetch, self.now, "bad&key=1"))
        self.assertFalse(m._has_fresh_main_cache(fetch, self.now, "has space"))
        self.assertFalse(m._has_fresh_main_cache(fetch, self.now, ""))
        fetch.assert_not_called()

    def test_main_parent_skip_cache_starvation_and_induction(self):
        repo = self.env["GITHUB_REPOSITORY"]
        parent_jobs = [
            dict(name="main-reuse", head_sha=self.parent, run_attempt=2, status="completed", conclusion="success"),
            dict(name="macOS ARM64", head_sha=self.parent, run_attempt=2, status="completed", conclusion="skipped"),
            dict(name="Windows x86_64", head_sha=self.parent, run_attempt=2, status="completed", conclusion="success"),
        ]
        parent_run = dict(
            id=77, event="push", head_branch="main", head_repository=dict(full_name=repo),
            path=".github/workflows/ci.yml", head_sha=self.parent, run_attempt=2,
            status="completed", conclusion="success", created_at="2026-12-26T04:00:00Z",
        )
        seen_paths = []

        def fetch(path):
            seen_paths.append(path)
            if path == f"actions/workflows/ci.yml/runs?event=push&branch=main&head_sha={self.parent}":
                return json.dumps(dict(workflow_runs=[parent_run], total_count=1))
            if path == "actions/runs/77/attempts/2/jobs":
                return json.dumps(dict(jobs=parent_jobs, total_count=len(parent_jobs)))
            if path.startswith("commits/"):
                return json.dumps([])  # isolate Path A from Path B
            return self.fetch(path)

        scope_same = lambda scope, rev: self.scopes[scope]
        # Inductive skip on macos (skipped + main-reuse success) and direct skip on windows.
        self.assertEqual(
            m.decide(self.env, self.tree, fetch, self.now, scope_fn=scope_same, parent_fn=lambda: self.parent),
            {"macos", "windows"},
        )
        self.assertIn(f"actions/workflows/ci.yml/runs?event=push&branch=main&head_sha={self.parent}", seen_paths)

        # Non-main branch, fork repo, and non-completed/non-success parent run must all be rejected.
        for field, bad_val in (
            ("head_branch", "feature/x"),
            ("head_repository", {"full_name": "fork/native"}),
            ("status", "in_progress"),
            ("conclusion", "cancelled"),
            ("conclusion", "failure"),
        ):
            orig = parent_run[field]
            parent_run[field] = bad_val
            self.assertEqual(
                m.decide(self.env, self.tree, fetch, self.now, scope_fn=scope_same, parent_fn=lambda: self.parent),
                set(),
                f"{field}={bad_val}",
            )
            parent_run[field] = orig

        # Parent macOS skipped without successful main-reuse -> cannot skip macos.
        parent_jobs[0]["conclusion"] = "failure"
        self.assertEqual(
            m.decide(self.env, self.tree, fetch, self.now, scope_fn=scope_same, parent_fn=lambda: self.parent),
            {"windows"},
        )
        parent_jobs[0]["conclusion"] = "success"
        # Parent Windows failed or incomplete -> cannot skip windows.
        parent_jobs[2]["conclusion"] = "failure"
        self.assertEqual(
            m.decide(self.env, self.tree, fetch, self.now, scope_fn=scope_same, parent_fn=lambda: self.parent),
            {"macos"},
        )
        parent_jobs[2]["conclusion"] = "success"
        parent_jobs[2]["status"] = "in_progress"
        self.assertEqual(
            m.decide(self.env, self.tree, fetch, self.now, scope_fn=scope_same, parent_fn=lambda: self.parent),
            {"macos"},
        )
        parent_jobs[2]["status"] = "completed"
        # Cache older than 5 days -> anti-starvation disables Path A.
        self.accessed = self.now - timedelta(days=5, minutes=1)
        self.assertEqual(
            m.decide(self.env, self.tree, fetch, self.now, scope_fn=scope_same, parent_fn=lambda: self.parent),
            set(),
        )

    def test_workflow_reuse_modes(self):
        repo = self.env["GITHUB_REPOSITORY"]
        for wf_file, job_name, art_name, scope in (
            ("ffmpeg-macos.yml", "FFmpeg on macOS ARM64", "reuse-ffmpeg-macos-pr7", "ffmpeg-macos"),
            ("ffmpeg-devices-macos.yml", "Screen and microphone through AVFoundation",
             "reuse-ffmpeg-devices-macos-pr7", "ffmpeg-devices-macos"),
        ):
            with self.subTest(workflow=wf_file):
                run = dict(self.run, path=f".github/workflows/{wf_file}")
                jobs = [dict(head_sha="b"*40, run_attempt=1, status="completed", conclusion="success", name=job_name)]
                arts = [dict(id=42, name=art_name, expired=False, size_in_bytes=65)]
                proof = self.scopes[scope] + "\n"

                def fetch(path, run=run, jobs=jobs, arts=arts, proof=proof, wf_file=wf_file):
                    if path.startswith("commits/"):
                        return json.dumps([self.pr])
                    if path == f"actions/workflows/{wf_file}/runs?event=pull_request&head_sha={'b'*40}":
                        return json.dumps(dict(workflow_runs=[run], total_count=1))
                    if path == "actions/runs/8/attempts/1/jobs":
                        return json.dumps(dict(jobs=jobs, total_count=1))
                    if path == "actions/runs/8/artifacts":
                        return json.dumps(dict(artifacts=arts, total_count=1))
                    if path == "actions/artifacts/42/zip":
                        return _make_zip(proof)
                    raise AssertionError(path)

                self.assertTrue(m.decide_workflow_reuse(
                    self.env, wf_file, job_name, art_name.replace("7", "{number}"), scope, fetch,
                    scope_fn=lambda s, r: self.scopes[s],
                ))
                self.assertFalse(m.decide_workflow_reuse(
                    self.env, wf_file, job_name, art_name.replace("7", "{number}"), scope, fetch,
                    scope_fn=lambda s, r: "0" * 64,
                ))
                self.assertEqual(repo, self.pr["head"]["repo"]["full_name"])

    def test_ffmpeg_web_safari_gate(self):
        npm_key = "ffmpeg-web-npm-macOS-deadbeef"
        pr_env = dict(GITHUB_EVENT_NAME="pull_request", GITHUB_REF="refs/pull/9/merge",
                      GITHUB_REPOSITORY="example/native", PR_NUMBER="9", PR_FORCE_MACOS="false")
        no_label = lambda path: json.dumps({"labels": []})
        with_label = lambda path: json.dumps({"labels": [{"name": "ci:macos"}]})
        # PR touching only pion_ffmpeg.c without label skips Safari.
        self.assertFalse(m.decide_ffmpeg_web(
            pr_env, no_label, self.now, resolve_base=lambda e: "HEAD^1", diff_fn=lambda b, p: "",
        ))
        # PR with ci:macos label runs Safari.
        self.assertTrue(m.decide_ffmpeg_web(
            pr_env, with_label, self.now, resolve_base=lambda e: "HEAD^1", diff_fn=lambda b, p: "",
        ))
        # PR touching packages/ffmpeg/web runs Safari.
        self.assertTrue(m.decide_ffmpeg_web(
            pr_env, no_label, self.now, resolve_base=lambda e: "HEAD^1",
            diff_fn=lambda b, p: "packages/ffmpeg/web/README.md",
        ))

        main_env = dict(self.env, NPM_CACHE_KEY=npm_key)
        run = dict(self.run, path=".github/workflows/ffmpeg-web.yml")
        jobs = [dict(head_sha="b"*40, run_attempt=1, status="completed", conclusion="success",
                     name="The README in safari")]
        arts = [dict(id=55, name="reuse-ffmpeg-web-pr7-safari", expired=False, size_in_bytes=65)]
        cache_age = timedelta(days=1)
        version = "0.5.0"
        release_resp = {"tag_name": f"ffmpeg_web-v{version}"}
        release_err = None

        def fetch(path):
            if path == f"releases/tags/ffmpeg_web-v{version}":
                if release_err is not None:
                    raise release_err
                return json.dumps(release_resp)
            if path.startswith("actions/caches?"):
                return json.dumps(dict(total_count=1, actions_caches=[dict(
                    key=npm_key, ref=m.MAIN, size_in_bytes=1234,
                    created_at=(self.now - cache_age).isoformat(),
                    last_accessed_at=(self.now - cache_age).isoformat(),
                )]))
            if path.startswith("commits/"):
                return json.dumps([self.pr])
            if path == f"actions/workflows/ffmpeg-web.yml/runs?event=pull_request&head_sha={'b'*40}":
                return json.dumps(dict(workflow_runs=[run], total_count=1))
            if path == "actions/runs/8/attempts/1/jobs":
                return json.dumps(dict(jobs=jobs, total_count=1))
            if path == "actions/runs/8/artifacts":
                return json.dumps(dict(artifacts=arts, total_count=1))
            if path == "actions/artifacts/55/zip":
                return _make_zip(self.scopes["ffmpeg-web"] + "\n")
            raise AssertionError(path)

        # Release already exists + warm npm cache + matching PR artifact -> skip Safari.
        self.assertFalse(m.decide_ffmpeg_web(
            main_env, fetch, self.now,
            scope_fn=lambda s, r: self.scopes[s],
            diff_fn=lambda b, p: "",
            version_fn=lambda: version,
        ))
        # Previous release failed / not yet published (404), even when only pion_ffmpeg.c changed -> must run Safari.
        release_err = subprocess.CalledProcessError(1, "gh", output=b"Not Found")
        self.assertTrue(m.decide_ffmpeg_web(
            main_env, fetch, self.now,
            scope_fn=lambda s, r: self.scopes[s],
            diff_fn=lambda b, p: "",
            version_fn=lambda: version,
        ))
        # API error checking release -> must run Safari.
        release_err = TimeoutError()
        self.assertTrue(m.decide_ffmpeg_web(
            main_env, fetch, self.now,
            scope_fn=lambda s, r: self.scopes[s],
            diff_fn=lambda b, p: "",
            version_fn=lambda: version,
        ))
        release_err = None
        # Mismatched release tag_name -> must run Safari.
        release_resp = {"tag_name": "ffmpeg_web-v0.4.9"}
        self.assertTrue(m.decide_ffmpeg_web(
            main_env, fetch, self.now,
            scope_fn=lambda s, r: self.scopes[s],
            diff_fn=lambda b, p: "",
            version_fn=lambda: version,
        ))
        release_resp = {"tag_name": f"ffmpeg_web-v{version}"}
        # Invalid version string -> must run Safari without hitting API.
        self.assertTrue(m.decide_ffmpeg_web(
            main_env, Mock(), self.now,
            scope_fn=lambda s, r: self.scopes[s],
            diff_fn=lambda b, p: "",
            version_fn=lambda: "0.5.0/../evil",
        ))
        # Stale npm cache (> 5d) -> must run Safari to re-warm cache.
        cache_age = timedelta(days=6)
        self.assertTrue(m.decide_ffmpeg_web(
            main_env, fetch, self.now,
            scope_fn=lambda s, r: self.scopes[s],
            diff_fn=lambda b, p: "",
            version_fn=lambda: version,
        ))
        # workflow_dispatch always runs Safari.
        self.assertTrue(m.decide_ffmpeg_web(dict(main_env, GITHUB_EVENT_NAME="workflow_dispatch"), Mock(), self.now))

    def test_workflow_fallback(self):
        ci = Path(".github/workflows/ci.yml").read_text()
        self.assertIn(
            "  main-reuse:\n    if: (github.event_name == 'push' && github.ref == 'refs/heads/main') || github.event_name == 'pull_request'",
            ci,
        )
        for job in m.JOBS:
            self.assertIn(f"  {job}:\n    needs: main-reuse\n    if: " + "${{ !cancelled() && "
                          "(needs.main-reuse.result != 'success' || needs.main-reuse.outputs.skip_"
                          + job + " != 'true') }}", ci)
        self.assertIn("  ci-policy:\n    uses:", ci)
        self.assertIn("--scope ci-linux", ci)
        self.assertIn("--scope ci-macos", ci)
        self.assertIn("--scope ci-windows", ci)
        self.assertIn('if [ -n "$SCOPE" ]; then', ci)

        ff_mac = Path(".github/workflows/ffmpeg-macos.yml").read_text()
        self.assertIn("--workflow ffmpeg-macos", ff_mac)
        self.assertIn("mode: restore", ff_mac)
        self.assertIn("reuse-ffmpeg-macos-pr", ff_mac)
        self.assertNotIn("PION_CACHE_DIR:", ff_mac)
        self.assertIn('"packages/audio_out/**"', ff_mac)
        self.assertIn('"packages/fs_ops/**"', ff_mac)
        self.assertIn('!packages/ffmpeg/web/**', ff_mac)
        self.assertIn('!packages/ffmpeg/bench/**', ff_mac)
        self.assertIn('!**/*.md', ff_mac)

        ff_dev = Path(".github/workflows/ffmpeg-devices-macos.yml").read_text()
        self.assertIn("--workflow ffmpeg-devices-macos", ff_dev)
        self.assertIn("fetch.sh macos-arm64 full", ff_dev)
        self.assertIn("reuse-ffmpeg-devices-macos-pr", ff_dev)
        self.assertNotIn("brew install", ff_dev)

        ff_win = Path(".github/workflows/ffmpeg-windows.yml").read_text()
        self.assertNotIn("devices-macos:", ff_win)
        self.assertNotIn("!packages/ffmpeg/native/*_test.h", ff_win)
        self.assertIn("!packages/ffmpeg_devices/native/*_mac.*", ff_win)

        ff_web = Path(".github/workflows/ffmpeg-web.yml").read_text()
        self.assertIn("--workflow ffmpeg-web", ff_web)
        self.assertIn("readme-chrome:", ff_web)
        self.assertIn("readme-safari:", ff_web)
        self.assertNotIn("early", ff_web)
        self.assertIn('"LICENSE"', ff_web)
        self.assertIn("!packages/ffmpeg/native/*_test.h", ff_web)
        self.assertIn("!packages/ffmpeg/native/pion_ffmpeg_fake.h", ff_web)
        self.assertIn(
            "needs.readme-chrome.result == 'success' && needs.readme-safari.result == 'success'",
            ff_web,
        )
        self.assertNotIn("needs.readme-safari.result == 'skipped'", ff_web)

        ci_tests = Path("scripts/ci-tests.sh").read_text()
        self.assertNotIn("ffmpeg_missing()", ci_tests)


if __name__ == "__main__":
    unittest.main(verbosity=2)
