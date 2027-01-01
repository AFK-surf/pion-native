import io
import json
import re
import shutil
import subprocess
import tarfile
import tempfile
import unittest
import zipfile
from datetime import datetime, timedelta, timezone
from pathlib import Path
from unittest.mock import Mock, patch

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
        # ci-linux keeps the workflows checked by test_main_reuse.py and excludes release and scheduled maintenance workflows.
        self.assertTrue(m.in_scope("ci-linux", "brand_new_dir/file.txt"))
        for kept in (
            ".github/workflows/ci.yml",
            ".github/workflows/ffmpeg-macos.yml",
            ".github/workflows/ffmpeg-devices-macos.yml",
            ".github/workflows/ffmpeg-web.yml",
            ".github/workflows/ffmpeg-windows.yml",
            ".github/workflows/ffmpeg-oldest.yml",
            ".github/workflows/ffmpeg-text.yml",
            ".github/workflows/whisper.yml",
            ".github/workflows/aio-kernels.yml",
        ):
            self.assertTrue(m.in_scope("ci-linux", kept), kept)
        for excluded in (
            ".github/workflows/tag.yml",
            ".github/workflows/prune-tmp-branches.yml",
            ".github/workflows/ci-cache-prune.yml",
        ):
            self.assertFalse(m.in_scope("ci-linux", excluded), excluded)
        for mac_win_excluded in (
            ".github/workflows/aio-kernels.yml",
            "scripts/aio-kernels.sh",
            "scripts/aio-models.sh",
            ".github/workflows/ffmpeg-oldest.yml",
            ".github/workflows/ffmpeg-text.yml",
            ".github/workflows/whisper.yml",
            ".github/workflows/prune-tmp-branches.yml",
            ".github/workflows/ci-cache-prune.yml",
        ):
            self.assertFalse(m.in_scope("ci-macos", mac_win_excluded), mac_win_excluded)
            self.assertFalse(m.in_scope("ci-windows", mac_win_excluded), mac_win_excluded)

        # ci-macos keeps whisper/native, audio_stems/native and unknown paths. Linux alone reads the documents.
        self.assertTrue(m.in_scope("ci-macos", "future_pkg/src/main.pion"))
        self.assertTrue(m.in_scope("ci-macos", "packages/whisper/native/pion_whisper_test.c"))
        self.assertFalse(m.in_scope("ci-macos", "packages/whisper/src/whisper.pion"))
        self.assertTrue(m.in_scope("ci-macos", "packages/audio_stems/native/pion_audio_stems_test.c"))
        for path in ("src/audio_stems.pion", "engine/leap.cpp", "examples/stems/src/main.pion"):
            self.assertTrue(m.in_scope("ci-linux", "packages/audio_stems/" + path), path)
            self.assertFalse(m.in_scope("ci-macos", "packages/audio_stems/" + path), path)
            self.assertFalse(m.in_scope("ci-windows", "packages/audio_stems/" + path), path)
        for path in ("packages/aio/README.md", "packages/audio_out/README.zh.md", "packages/aio/changes/a.md"):
            self.assertTrue(m.in_scope("ci-linux", path), path)
            self.assertFalse(m.in_scope("ci-macos", path), path)
        self.assertFalse(m.in_scope("ci-macos", "README.md"))
        self.assertFalse(m.in_scope("ci-macos", "packages/sqlite/README.md"))
        self.assertFalse(m.in_scope("ci-macos", "packages/ffmpeg/native/pion_ffmpeg.c"))
        self.assertFalse(m.in_scope("ci-macos", "packages/ffmpeg_player/src/main.pion"))
        self.assertFalse(m.in_scope("ci-macos", "packages/ffmpeg_stream/src/main.pion"))
        self.assertFalse(m.in_scope("ci-macos", "packages/ffmpeg_devices/native/a.c"))
        self.assertFalse(m.in_scope("ci-macos", "examples/player/src/main.pion"))
        self.assertFalse(m.in_scope("ci-macos", "index/ffmpeg.toml"))
        self.assertFalse(m.in_scope("ci-macos", "index/whisper.toml"))
        self.assertFalse(m.in_scope("ci-macos", "index/audio_stems.toml"))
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
        for path in (
            "scripts/prune_tmp_branches.py",
            "scripts/test_prune_tmp_branches.py",
            "scripts/prune_actions_cache.py",
            "scripts/test_prune_actions_cache.py",
            "scripts/test_main_reuse.py",
            "scripts/test_c_passes.py",
        ):
            self.assertTrue(m.in_scope("ci-linux", path), path)
            self.assertFalse(m.in_scope("ci-macos", path), path)
            self.assertFalse(m.in_scope("ci-windows", path), path)
        self.assertFalse(m.in_scope("ci-macos", "packages/ffmpeg/changes/a.md"))
        self.assertTrue(m.in_scope("ci-macos", "scripts/c-suite.sh"))
        self.assertTrue(m.in_scope("ci-macos", "scripts/ci-tests.sh"))
        self.assertTrue(m.in_scope("ci-macos", "scripts/c-passes.sh"))
        self.assertTrue(m.in_scope("ci-macos", "scripts/main_reuse.py"))

        # ci-windows excludes whisper/native, audio_stems/native, c-suite.sh, ci-tests.sh, and all markdown.
        self.assertTrue(m.in_scope("ci-windows", "future_pkg/src/main.pion"))
        self.assertFalse(m.in_scope("ci-windows", "packages/whisper/native/pion_whisper.c"))
        self.assertFalse(m.in_scope("ci-windows", "packages/audio_stems/native/pion_audio_stems.c"))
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
        self.assertTrue(m.in_scope("ffmpeg-macos", "scripts/ffmpeg-macos-c-test.sh"))
        self.assertTrue(m.in_scope("ffmpeg-macos", "scripts/c-passes.sh"))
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

        # ffmpeg-text covers packages/ffmpeg (excluding web/, bench/, *.md) plus locks/workflow/script.
        for hit in (
            ".github/workflows/ffmpeg-text.yml",
            "scripts/main_reuse.py",
            "pion.lock",
            "pion.toml",
            "packages/ffmpeg/pion.toml",
            "packages/ffmpeg/bundled/prebuilt.tsv",
            "packages/ffmpeg/e2e/text/src/main.pion",
            "packages/ffmpeg/src/ffmpeg.pion",
            "packages/ffmpeg/native/pion_ffmpeg.c",
        ):
            self.assertTrue(m.in_scope("ffmpeg-text", hit), hit)
        for miss in (
            "packages/ffmpeg/web/src/index.mjs",
            "packages/ffmpeg/web/README.md",
            "packages/ffmpeg/bench/against.sh",
            "packages/ffmpeg/README.md",
            "packages/ffmpeg/e2e/text/README.md",
            # Documentation only; not used by the build or subtitle test.
            "packages/ffmpeg/bundled/README.md",
            "packages/whisper/src/whisper.pion",
            "README.md",
        ):
            self.assertFalse(m.in_scope("ffmpeg-text", miss), miss)

        # ffmpeg-windows matches ffmpeg-windows.yml paths plus main_reuse.py.
        for hit in (
            ".github/workflows/ffmpeg-windows.yml",
            "scripts/main_reuse.py",
            "packages/ffmpeg/bundled/prebuilt.tsv",
            "packages/ffmpeg/native/pion_ffmpeg.c",
            "packages/ffmpeg/native/pion_ffmpeg_test.c",
            "packages/ffmpeg/native/pion_ffmpeg_device_test.c",
            "packages/ffmpeg/native/pion_ffmpeg_rgba_test.h",
            "packages/ffmpeg/native/pion_ffmpeg_av1_test.h",
            "packages/ffmpeg/native/sub/pion_ffmpeg_driver_foo.c",
            "packages/ffmpeg_devices/native/pion_ffmpeg_devices.c",
            "packages/ffmpeg_devices/native/pion_ffmpeg_devices_test.c",
            "packages/ffmpeg_devices/native/sub/foo_mac.m",
            "packages/ffmpeg_devices/native/foo_mac_test.c",
        ):
            self.assertTrue(m.in_scope("ffmpeg-windows", hit), hit)
        for miss in (
            "packages/ffmpeg/native/pion_ffmpeg_cuda_test.c",
            "packages/ffmpeg/native/pion_ffmpeg_driver_fake.c",
            "packages/ffmpeg/native/pion_ffmpeg_driver_test.c",
            "packages/ffmpeg/native/pion_ffmpeg_net_test.c",
            "packages/ffmpeg/native/pion_ffmpeg_version_test.c",
            "packages/ffmpeg_devices/native/pion_ffmpeg_devices_mac.m",
            "packages/ffmpeg_devices/native/pion_ffmpeg_devices_test_mac.m",
            "packages/ffmpeg_devices/native/pion_ffmpeg_devices_test_mac.h",
            "packages/ffmpeg/src/ffmpeg.pion",
            "pion.lock",
        ):
            self.assertFalse(m.in_scope("ffmpeg-windows", miss), miss)

        # ffmpeg-oldest covers only packages/ffmpeg/native/**, workflow, and main_reuse.py.
        for hit in (
            ".github/workflows/ffmpeg-oldest.yml",
            "scripts/main_reuse.py",
            "packages/ffmpeg/native/pion_ffmpeg.c",
            "packages/ffmpeg/native/pion_ffmpeg_net_test.c",
        ):
            self.assertTrue(m.in_scope("ffmpeg-oldest", hit), hit)
        for miss in (
            "packages/ffmpeg/bundled/prebuilt.tsv",
            "packages/ffmpeg/src/ffmpeg.pion",
            "packages/ffmpeg_devices/native/pion_ffmpeg_devices.c",
            "pion.lock",
        ):
            self.assertFalse(m.in_scope("ffmpeg-oldest", miss), miss)

        # aio-kernels covers packages/aio/native/**, the workflow, what it runs, and main_reuse.py.
        for hit in (
            ".github/workflows/aio-kernels.yml",
            "scripts/aio-kernels.sh",
            "scripts/aio-models.sh",
            "scripts/c-suite.sh",
            "scripts/ci-apt.sh",
            "scripts/main_reuse.py",
            "packages/aio/bench/rt.c",
            "packages/aio/native/pion_aio.c",
            "packages/aio/native/pion_aio_held_test.h",
        ):
            self.assertTrue(m.in_scope("aio-kernels", hit), hit)
        for miss in ("packages/aio/src/aio.pion", "packages/aio/AGENTS.md", "scripts/ci-c-suite-linux.sh", "pion.lock"):
            self.assertFalse(m.in_scope("aio-kernels", miss), miss)

        # whisper covers packages/whisper/**, ffmpeg (excluding web/, bench/, *.md), locks, workflow, and main_reuse.py.
        for hit in (
            ".github/workflows/whisper.yml",
            "scripts/main_reuse.py",
            "pion.lock",
            "pion.toml",
            "packages/whisper/src/whisper.pion",
            "packages/whisper/native/pion_whisper.c",
            "packages/whisper/engine/prebuilt.tsv",
            "packages/whisper/README.md",
            "packages/ffmpeg/pion.toml",
            "packages/ffmpeg/bundled/prebuilt.tsv",
            "packages/ffmpeg/src/ffmpeg.pion",
            "packages/ffmpeg/native/pion_ffmpeg.c",
        ):
            self.assertTrue(m.in_scope("whisper", hit), hit)
        for miss in (
            "packages/ffmpeg/web/src/index.mjs",
            "packages/ffmpeg/bench/against.sh",
            "packages/ffmpeg/README.md",
            "packages/aio/src/aio.pion",
            "scripts/c-suite.sh",
            "README.md",
        ):
            self.assertFalse(m.in_scope("whisper", miss), miss)

        # seep-blind-interop covers its 6 packages, locks, scripts/seep-blind-interop*, workflow, and main_reuse.py.
        for hit in (
            ".github/workflows/seep-blind-interop.yml",
            "scripts/main_reuse.py",
            "pion.lock",
            "pion.toml",
            "scripts/seep-blind-interop.sh",
            "scripts/seep-blind-interop-helper.py",
            "packages/seep_blind_host/src/main.pion",
            "packages/seep_runtime/src/lib.pion",
            "packages/sqlite/native/pion_sqlite.c",
            "packages/fs_ops/src/fs_ops.pion",
            "packages/netwatch/pion.toml",
            "packages/netwatch/src/netwatch.pion",
            "packages/netwatch/native/pion_netwatch.c",
            "packages/udp/pion.toml",
            "packages/udp/src/udp.pion",
            "packages/udp/native/pion_udp.c",
        ):
            self.assertTrue(m.in_scope("seep-blind-interop", hit), hit)
        for miss in (
            "scripts/seep-blind-interop/nested.sh",
            "scripts/seep-other.sh",
            "packages/ffmpeg/src/ffmpeg.pion",
            "packages/whisper/src/whisper.pion",
            "packages/aio/src/aio.pion",
            "README.md",
        ):
            self.assertFalse(m.in_scope("seep-blind-interop", miss), miss)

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
                "scripts/ffmpeg-macos-c-test.sh",
                "scripts/c-passes.sh",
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
                self.assertTrue(m.in_scope("ffmpeg-windows", p), f"ffmpeg-windows scope missed {p}")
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
                self.assertFalse(m.in_scope("ffmpeg-windows", p), f"ffmpeg-windows scope should ignore {p}")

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
            key = f"{m.C_PASS_PREFIX[platform]}0123456789abcdef"
            self.keys.append(key)
            cas = git = ""
            if platform != "windows":
                arch, target = ("X64", "linux-x64") if i == 0 else ("ARM64", "darwin-arm64")
                cas = f"pion-native-cas-{platform}-{target}-" + "abc1234567890123-"*3 + "2026-12-26"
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
            key_match = re.search(r"[?&]key=([^&]+)", path)
            per_match = re.search(r"[?&]per_page=(\d+)", path)
            items = [k for k in self.keys if not key_match or k.startswith(key_match.group(1))]
            limit = int(per_match.group(1)) if per_match else len(items)
            return json.dumps(dict(total_count=len(items), actions_caches=[
                dict(key=k, ref=m.MAIN, size_in_bytes=42, created_at=self.created.isoformat(),
                     last_accessed_at=self.accessed.isoformat()) for k in items[:limit]]))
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
        self.keys.insert(0, "c-suite-passed-v2-Windows-" + "a"*16)
        self.files[0]["expired"] = True
        self.assertEqual(self.skipped(), {"macos"})

    def test_refresh_age_and_utc_boundary(self):
        self.created -= timedelta(hours=24)
        self.assertEqual(self.skipped(), {"windows"})
        self.created = self.now
        self.now += timedelta(hours=19)
        self.assertEqual(self.skipped(), {"windows"})

    def test_c_pass_beyond_global_created_page(self):
        # Simulate >100 newer caches pushing macOS/Windows C passes off the global created_at page.
        mac_pass = self.proofs["1"][1]
        win_pass = self.proofs["2"][1]
        old_created = self.now - timedelta(days=2)
        recent_access = self.now - timedelta(hours=1)
        stale_access = self.now - timedelta(days=5, minutes=1)

        # Global page has Linux C pass + non-C-pass caches, omitting macOS and Windows C passes.
        global_keys = [k for k in self.keys if k not in (mac_pass, win_pass)]
        targeted = {
            "c-suite-passed-v2-macOS-": [
                dict(key=mac_pass, ref=m.MAIN, size_in_bytes=42,
                     created_at=old_created.isoformat(), last_accessed_at=recent_access.isoformat()),
                dict(key="c-suite-passed-v2-macOS-" + "0" * 16, ref=m.MAIN, size_in_bytes=42,
                     created_at=(old_created - timedelta(days=1)).isoformat(),
                     last_accessed_at=recent_access.isoformat()),
            ],
            "c-suite-passed-v2-Windows-": [
                dict(key=win_pass, ref=m.MAIN, size_in_bytes=42,
                     created_at=old_created.isoformat(), last_accessed_at=recent_access.isoformat()),
            ],
        }
        seen_cache_paths = []

        def fetch(path):
            if path.startswith("actions/caches?"):
                seen_cache_paths.append(path)
                key_match = re.search(r"[?&]key=([^&]+)", path)
                if key_match:
                    entries = targeted.get(key_match.group(1), [])
                    return json.dumps(dict(total_count=len(entries), actions_caches=entries))
                return json.dumps(dict(total_count=len(global_keys), actions_caches=[
                    dict(key=k, ref=m.MAIN, size_in_bytes=42,
                         created_at=self.created.isoformat(), last_accessed_at=self.accessed.isoformat())
                    for k in global_keys
                ]))
            return self.fetch(path)

        # Path B: targeted lookup finds macOS and Windows newest passes (without extra Linux query).
        self.assertEqual(
            m.decide(self.env, self.tree, fetch, self.now,
                     scope_fn=lambda scope, rev: self.scopes[scope], parent_fn=lambda: None),
            set(m.JOBS),
        )
        self.assertTrue(any("key=c-suite-passed-v2-macOS-" in p for p in seen_cache_paths))
        self.assertTrue(any("key=c-suite-passed-v2-Windows-" in p for p in seen_cache_paths))
        self.assertFalse(any("key=c-suite-passed-v1-Linux-" in p for p in seen_cache_paths))

        # Path B: superseded pass rejected when targeted query has a newer creation timestamp.
        targeted["c-suite-passed-v2-Windows-"].append(
            dict(key="c-suite-passed-v2-Windows-" + "f" * 16, ref=m.MAIN, size_in_bytes=42,
                 created_at=(old_created + timedelta(hours=1)).isoformat(),
                 last_accessed_at=recent_access.isoformat()),
        )
        self.assertEqual(
            m.decide(self.env, self.tree, fetch, self.now,
                     scope_fn=lambda scope, rev: self.scopes[scope], parent_fn=lambda: None),
            {"linux", "macos"},
        )
        targeted["c-suite-passed-v2-Windows-"].pop()

        # Path A: warm 5d-accessed pass beyond global page skips; >5d stale access runs.
        repo = self.env["GITHUB_REPOSITORY"]
        parent_jobs = [
            dict(name="main-reuse", head_sha=self.parent, run_attempt=1, status="completed", conclusion="success"),
            dict(name="macOS ARM64", head_sha=self.parent, run_attempt=1, status="completed", conclusion="success"),
            dict(name="Windows x86_64", head_sha=self.parent, run_attempt=1, status="completed", conclusion="success"),
        ]
        parent_run = dict(
            id=88, event="push", head_branch="main", head_repository=dict(full_name=repo),
            path=".github/workflows/ci.yml", head_sha=self.parent, run_attempt=1,
            status="completed", conclusion="success", created_at="2026-12-26T04:00:00Z",
        )

        def fetch_parent(path):
            if path == f"actions/workflows/ci.yml/runs?event=push&branch=main&head_sha={self.parent}":
                return json.dumps(dict(workflow_runs=[parent_run], total_count=1))
            if path == "actions/runs/88/attempts/1/jobs":
                return json.dumps(dict(jobs=parent_jobs, total_count=len(parent_jobs)))
            if path.startswith("commits/"):
                return json.dumps([])
            return fetch(path)

        self.assertEqual(
            m.decide(self.env, self.tree, fetch_parent, self.now,
                     scope_fn=lambda scope, rev: self.scopes[scope], parent_fn=lambda: self.parent),
            {"macos", "windows"},
        )
        targeted["c-suite-passed-v2-macOS-"][0]["last_accessed_at"] = stale_access.isoformat()
        targeted["c-suite-passed-v2-macOS-"][1]["last_accessed_at"] = stale_access.isoformat()
        self.assertEqual(
            m.decide(self.env, self.tree, fetch_parent, self.now,
                     scope_fn=lambda scope, rev: self.scopes[scope], parent_fn=lambda: self.parent),
            {"windows"},
        )
        # Restore fresh access for macOS before boundary regressions below.
        targeted["c-suite-passed-v2-macOS-"][0]["last_accessed_at"] = recent_access.isoformat()
        targeted["c-suite-passed-v2-macOS-"][1]["last_accessed_at"] = recent_access.isoformat()

        # P1 regression: targeted fallback must enforce the same 14-day created_at bound as the
        # global page (strictly younger than CACHE_SEEN), never reviving an expired C pass.
        targeted["c-suite-passed-v2-Windows-"][0]["created_at"] = (self.now - m.CACHE_SEEN).isoformat()
        targeted["c-suite-passed-v2-Windows-"][0]["last_accessed_at"] = recent_access.isoformat()
        self.assertEqual(
            m.decide(self.env, self.tree, fetch, self.now,
                     scope_fn=lambda scope, rev: self.scopes[scope], parent_fn=lambda: None),
            {"linux", "macos"},
        )
        self.assertEqual(
            m.decide(self.env, self.tree, fetch_parent, self.now,
                     scope_fn=lambda scope, rev: self.scopes[scope], parent_fn=lambda: self.parent),
            {"macos"},
        )
        # 13d 23:59:59 is still within CACHE_SEEN and accepted by both Path B and Path A.
        targeted["c-suite-passed-v2-Windows-"][0]["created_at"] = (
            self.now - m.CACHE_SEEN + timedelta(seconds=1)
        ).isoformat()
        self.assertEqual(
            m.decide(self.env, self.tree, fetch, self.now,
                     scope_fn=lambda scope, rev: self.scopes[scope], parent_fn=lambda: None),
            set(m.JOBS),
        )
        self.assertEqual(
            m.decide(self.env, self.tree, fetch_parent, self.now,
                     scope_fn=lambda scope, rev: self.scopes[scope], parent_fn=lambda: self.parent),
            {"macos", "windows"},
        )

        # P2 regression: a newer C pass accessed 1s after `now` must not be dropped from targeted
        # lookup, or Path B would falsely accept an older superseded PR key.
        targeted["c-suite-passed-v2-Windows-"] = [
            dict(key="c-suite-passed-v2-Windows-" + "f" * 16, ref=m.MAIN, size_in_bytes=42,
                 created_at=(self.now - timedelta(days=1)).isoformat(),
                 last_accessed_at=(self.now + timedelta(seconds=1)).isoformat()),
            dict(key=win_pass, ref=m.MAIN, size_in_bytes=42,
                 created_at=(self.now - timedelta(days=2)).isoformat(),
                 last_accessed_at=recent_access.isoformat()),
        ]
        self.assertEqual(
            m.decide(self.env, self.tree, fetch, self.now,
                     scope_fn=lambda scope, rev: self.scopes[scope], parent_fn=lambda: None),
            {"linux", "macos"},
        )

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
        c_pass = "c-suite-passed-v2-macOS-0123456789abcdef"
        cas = "pion-native-cas-macos-darwin-arm64-" + "1"*16 + "-" + "2"*16 + "-" + "3"*16 + "-2026-12-26"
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

    def test_ffmpeg_macos_reuse_requires_warm_caches(self):
        rev = self.env["PION_REV"]
        bucket = self.now.strftime("%Y-%m-%d")
        locks = "abc1234567890123"
        passed = "ffmpeg-macos-c-passed-v2-macOS-0123456789abcdef"
        cas = f"pion-native-cas-ffmpeg-macos-darwin-arm64-{'1' * 16}-{'2' * 16}-{locks}-{bucket}"
        git = f"pion-native-git-darwin-arm64-{locks}"
        prebuilt = f"pionc-prebuilt-macOS-ARM64-{rev}-v1"
        scope = self.scopes["ffmpeg-macos"]

        run = dict(self.run, path=".github/workflows/ffmpeg-macos.yml")
        final_run = dict(run, head_commit=dict(run["head_commit"]), head_repository=dict(run["head_repository"]))
        jobs = [dict(
            head_sha="b" * 40, run_attempt=1, status="completed", conclusion="success",
            name="FFmpeg on macOS ARM64",
        )]
        arts = [dict(id=42, name="reuse-ffmpeg-macos-pr7", expired=False, size_in_bytes=200)]
        proof_lines = [self.tree, passed, cas, git, scope]

        def cache_entry(key, created=self.now, accessed=self.now, size=1234, ref=m.MAIN):
            return dict(
                key=key, ref=ref, size_in_bytes=size,
                created_at=created.isoformat(), last_accessed_at=accessed.isoformat(),
            )

        cache_entries = {
            m.FFMPEG_MACOS_C_PASS_PREFIX: [cache_entry(passed)],
            cas: [cache_entry(cas)],
            git: [cache_entry(git)],
            prebuilt: [cache_entry(prebuilt)],
        }

        def fetch(path):
            if path.startswith("commits/"):
                return json.dumps([self.pr])
            if path == f"actions/workflows/ffmpeg-macos.yml/runs?event=pull_request&head_sha={'b' * 40}":
                return json.dumps(dict(workflow_runs=[run], total_count=1))
            if path == "actions/runs/8":
                return json.dumps(final_run)
            if path == "actions/runs/8/attempts/1/jobs":
                return json.dumps(dict(jobs=jobs, total_count=1))
            if path == "actions/runs/8/artifacts":
                return json.dumps(dict(artifacts=arts, total_count=1))
            if path == "actions/artifacts/42/zip":
                return _make_zip("\n".join(proof_lines) + "\n")
            for key_prefix, items in cache_entries.items():
                if path.startswith(f"actions/caches?ref={m.MAIN}&key={key_prefix}&"):
                    return json.dumps(dict(total_count=len(items), actions_caches=items))
            if path.startswith(f"actions/caches?ref={m.MAIN}&key="):
                return json.dumps(dict(total_count=0, actions_caches=[]))
            raise AssertionError(path)

        # All caches warm + matching scope/proof -> skip_macos=True.
        self.assertTrue(m.decide_ffmpeg_macos_reuse(
            self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s],
        ))
        self.assertEqual(
            m.workflow_output("ffmpeg-macos", self.env, fetch, self.now),
            [("skip_macos", False)],  # real HEAD scope differs from fake self.scopes["ffmpeg-macos"]
        )

        # Missing or stale each required cache -> False.
        for key in (m.FFMPEG_MACOS_C_PASS_PREFIX, cas, git, prebuilt):
            with self.subTest(missing=key):
                saved = cache_entries[key]
                cache_entries[key] = []
                self.assertFalse(m.decide_ffmpeg_macos_reuse(
                    self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s],
                ))
                cache_entries[key] = saved

        # Newer C-pass cache on main with a different hash -> False.
        cache_entries[m.FFMPEG_MACOS_C_PASS_PREFIX] = [
            cache_entry(passed, created=self.now - timedelta(hours=2)),
            cache_entry("ffmpeg-macos-c-passed-v2-macOS-" + "f" * 16, created=self.now - timedelta(minutes=5)),
        ]
        self.assertFalse(m.decide_ffmpeg_macos_reuse(
            self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s],
        ))
        # Stale C-pass access (>5d) -> False.
        cache_entries[m.FFMPEG_MACOS_C_PASS_PREFIX] = [
            cache_entry(passed, created=self.now - timedelta(days=6), accessed=self.now - timedelta(days=6)),
        ]
        self.assertFalse(m.decide_ffmpeg_macos_reuse(
            self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s],
        ))
        cache_entries[m.FFMPEG_MACOS_C_PASS_PREFIX] = [cache_entry(passed)]

        # CAS older than 24h or wrong UTC day -> False.
        cache_entries[cas] = [cache_entry(cas, created=self.now - timedelta(hours=24))]
        self.assertFalse(m.decide_ffmpeg_macos_reuse(
            self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s],
        ))
        cache_entries[cas] = [cache_entry(cas)]
        old_cas = f"pion-native-cas-ffmpeg-macos-darwin-arm64-{'1' * 16}-{'2' * 16}-{locks}-2026-12-25"
        proof_lines[2] = old_cas
        self.assertFalse(m.decide_ffmpeg_macos_reuse(
            self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s],
        ))
        proof_lines[2] = cas

        # Mismatched git lock hash -> False.
        proof_lines[3] = "pion-native-git-darwin-arm64-" + "9" * 16
        self.assertFalse(m.decide_ffmpeg_macos_reuse(
            self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s],
        ))
        proof_lines[3] = git

        # Legacy 1-line or truncated proof -> False.
        saved_proof = proof_lines[:]
        proof_lines[:] = [scope]
        self.assertFalse(m.decide_ffmpeg_macos_reuse(
            self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s],
        ))
        proof_lines[:] = saved_proof

        # Stale git or prebuilt cache (>5d) -> False.
        cache_entries[git] = [cache_entry(git, accessed=self.now - timedelta(days=5, minutes=1))]
        self.assertFalse(m.decide_ffmpeg_macos_reuse(
            self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s],
        ))
        cache_entries[git] = [cache_entry(git)]
        cache_entries[prebuilt] = [cache_entry(prebuilt, accessed=self.now - timedelta(days=5, minutes=1))]
        self.assertFalse(m.decide_ffmpeg_macos_reuse(
            self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s],
        ))
        cache_entries[prebuilt] = [cache_entry(prebuilt)]

        # Rerun, non-main push, changed PR run, missing PION_REV, API error -> False.
        self.assertFalse(m.decide_ffmpeg_macos_reuse(
            dict(self.env, GITHUB_RUN_ATTEMPT="2"), Mock(), self.now,
        ))
        self.assertFalse(m.decide_ffmpeg_macos_reuse(
            dict(self.env, GITHUB_EVENT_NAME="pull_request"), Mock(), self.now,
        ))
        self.assertFalse(m.decide_ffmpeg_macos_reuse(
            dict(self.env, PION_REV="bad"), Mock(), self.now,
        ))
        final_run["run_attempt"] = 2
        self.assertFalse(m.decide_ffmpeg_macos_reuse(
            self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s],
        ))
        final_run["run_attempt"] = 1
        self.assertEqual(
            m.workflow_output("ffmpeg-macos", self.env, Mock(side_effect=TimeoutError), self.now),
            [("skip_macos", False)],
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

    def test_multi_job_and_oldest_workflow_outputs(self):
        scopes = {
            name: m.scope_tree_hash(name, "HEAD")
            for name in ("ffmpeg-text", "ffmpeg-windows", "ffmpeg-oldest", "aio-kernels", "whisper", "seep-blind-interop")
        }

        def make_fetch(wf_file, job_names, art_proofs):
            run = dict(self.run, path=f".github/workflows/{wf_file}")
            final_run = dict(run, head_commit=dict(run["head_commit"]), head_repository=dict(run["head_repository"]))
            jobs = [
                dict(head_sha="b" * 40, run_attempt=1, status="completed", conclusion="success", name=name)
                for name in job_names
            ]
            arts = [
                dict(id=100 + i, name=name, expired=False, size_in_bytes=len(body) or 1)
                for i, (name, body) in enumerate(art_proofs.items())
            ]
            by_id = {100 + i: body for i, (_, body) in enumerate(art_proofs.items())}

            def fetch(path):
                if path.startswith("commits/"):
                    return json.dumps([self.pr])
                if path == f"actions/workflows/{wf_file}/runs?event=pull_request&head_sha={'b'*40}":
                    return json.dumps(dict(workflow_runs=[run], total_count=1))
                if path == "actions/runs/8":
                    return json.dumps(final_run)
                if path == "actions/runs/8/attempts/1/jobs":
                    return json.dumps(dict(jobs=jobs, total_count=len(jobs)))
                if path == "actions/runs/8/artifacts":
                    return json.dumps(dict(artifacts=arts, total_count=len(arts)))
                if path.startswith("actions/artifacts/") and path.endswith("/zip"):
                    return _make_zip(by_id[int(path.split("/")[2])])
                raise AssertionError(path)

            return fetch, run, final_run, jobs, arts, by_id

        specs = [
            (
                "ffmpeg-text",
                "ffmpeg-text.yml",
                [f"Subtitles on {o}" for o in ("ubuntu-latest", "macos-15", "macos-26", "windows-2022")],
                [f"reuse-ffmpeg-text-pr7-{o}" for o in ("ubuntu-latest", "macos-15", "macos-26", "windows-2022")],
            ),
            (
                "ffmpeg-windows",
                "ffmpeg-windows.yml",
                ["H.264 through Media Foundation", "Screen through gdigrab"],
                ["reuse-ffmpeg-windows-pr7-h264", "reuse-ffmpeg-windows-pr7-devices"],
            ),
            (
                "aio-kernels",
                "aio-kernels.yml",
                ["Linux 5.4 to 6.12", "Models and machine code", "C suite"],
                ["reuse-aio-kernels-pr7", "reuse-aio-kernels-pr7-models", "reuse-aio-kernels-pr7-suite"],
            ),
            (
                "whisper",
                "whisper.yml",
                [f"Hear on {t}" for t in ("linux-x86_64", "linux-arm64", "macos-arm64", "windows-x86_64")],
                [f"reuse-whisper-pr7-{t}" for t in ("linux-x86_64", "linux-arm64", "macos-arm64", "windows-x86_64")],
            ),
            (
                "seep-blind-interop",
                "seep-blind-interop.yml",
                ["interop"],
                ["reuse-seep-blind-interop-pr7"],
            ),
        ]

        for name, wf_file, job_names, art_names in specs:
            with self.subTest(workflow=name):
                proof = scopes[name] + "\n"
                art_proofs = {a: proof for a in art_names}
                fetch, run, final_run, jobs, arts, by_id = make_fetch(wf_file, job_names, art_proofs)

                # All jobs green and all proofs matching -> skip=True.
                self.assertEqual(m.workflow_output(name, self.env, fetch, self.now), [("skip", True)])

                # Non-main push or rerun on main -> skip=False without API calls.
                no_fetch = Mock()
                self.assertEqual(
                    m.workflow_output(name, dict(self.env, GITHUB_REF="refs/heads/dev"), no_fetch, self.now),
                    [("skip", False)],
                )
                self.assertEqual(
                    m.workflow_output(name, dict(self.env, GITHUB_RUN_ATTEMPT="2"), no_fetch, self.now),
                    [("skip", False)],
                )
                no_fetch.assert_not_called()

                # PR run changed (retried / in_progress) during verification -> skip=False.
                final_run["run_attempt"] = 2
                self.assertEqual(m.workflow_output(name, self.env, fetch, self.now), [("skip", False)])
                final_run["run_attempt"] = 1
                final_run["status"] = "in_progress"
                self.assertEqual(m.workflow_output(name, self.env, fetch, self.now), [("skip", False)])
                final_run["status"] = "completed"

                # API exception fails closed to skip=False.
                self.assertEqual(
                    m.workflow_output(name, self.env, Mock(side_effect=TimeoutError), self.now),
                    [("skip", False)],
                )

                # Concurrent scope change on main -> False.
                pairs = [(jn, an.replace("7", "{number}")) for jn, an in zip(job_names, art_names)]
                self.assertFalse(m.decide_multi_job_workflow_reuse(
                    self.env, wf_file, pairs, name, fetch, scope_fn=lambda s, r="HEAD": "f" * 64,
                ))

                # Any single job missing, failed, or retried -> skip=False.
                saved_job = jobs[0].copy()
                jobs[0]["conclusion"] = "failure"
                self.assertEqual(m.workflow_output(name, self.env, fetch, self.now), [("skip", False)])
                jobs[0]["conclusion"] = "success"
                jobs[0]["run_attempt"] = 2
                self.assertEqual(m.workflow_output(name, self.env, fetch, self.now), [("skip", False)])
                jobs.pop(0)
                self.assertEqual(m.workflow_output(name, self.env, fetch, self.now), [("skip", False)])
                jobs.insert(0, saved_job)

                # Any single artifact missing, tampered, empty, or multi-line -> skip=False.
                saved_art = arts[-1].copy()
                arts.pop()
                self.assertEqual(m.workflow_output(name, self.env, fetch, self.now), [("skip", False)])
                arts.append(saved_art)
                last_id = saved_art["id"]
                saved_body = by_id[last_id]
                for bad_body in ("0" * 64 + "\n", "not-hex\n", "", f"{proof}extra\n", f"{proof}\n"):
                    by_id[last_id] = bad_body
                    self.assertEqual(m.workflow_output(name, self.env, fetch, self.now), [("skip", False)], repr(bad_body))
                by_id[last_id] = saved_body

        # ffmpeg-oldest: debian:12 oldest (HEX40) + ubuntu between (HEX40 + HEX64).
        sha = "b" * 40
        other_sha = "c" * 40
        scope_hash = scopes["ffmpeg-oldest"]
        oldest_art = "reuse-ffmpeg-oldest-pr7-oldest"
        between_art = "reuse-ffmpeg-oldest-pr7-between"
        fetch, run, final_run, jobs, arts, by_id = make_fetch(
            "ffmpeg-oldest.yml",
            ["FFmpeg 5.1", "FFmpeg 6.0 to 9.1, compiled only"],
            {oldest_art: f"{sha}\n", between_art: f"{sha}\n{scope_hash}\n"},
        )
        self.assertEqual(m.workflow_output("ffmpeg-oldest", self.env, fetch, self.now), [("skip", True)])

        # PR run changed (retried / in_progress) during verification -> skip=False.
        final_run["run_attempt"] = 2
        self.assertEqual(m.workflow_output("ffmpeg-oldest", self.env, fetch, self.now), [("skip", False)])
        final_run["run_attempt"] = 1
        final_run["status"] = "in_progress"
        self.assertEqual(m.workflow_output("ffmpeg-oldest", self.env, fetch, self.now), [("skip", False)])
        final_run["status"] = "completed"

        # Rerun on main -> skip=False without API calls.
        no_fetch = Mock()
        self.assertEqual(
            m.workflow_output("ffmpeg-oldest", dict(self.env, GITHUB_RUN_ATTEMPT="2"), no_fetch, self.now),
            [("skip", False)],
        )
        no_fetch.assert_not_called()

        # Concurrent scope change on main -> False.
        self.assertFalse(m.decide_ffmpeg_oldest_reuse(
            self.env, fetch, scope_fn=lambda s, r="HEAD": "f" * 64,
        ))

        # Mismatched GITHUB_SHA between oldest and between -> skip=False.
        by_id[100] = f"{other_sha}\n"
        self.assertEqual(m.workflow_output("ffmpeg-oldest", self.env, fetch, self.now), [("skip", False)])
        # Extra or invalid line in oldest -> skip=False.
        by_id[100] = f"{sha}\n{scope_hash}\n"
        self.assertEqual(m.workflow_output("ffmpeg-oldest", self.env, fetch, self.now), [("skip", False)])
        by_id[100] = "badsha\n"
        self.assertEqual(m.workflow_output("ffmpeg-oldest", self.env, fetch, self.now), [("skip", False)])
        by_id[100] = f"{sha}\n"

        # Invalid or truncated between proof -> skip=False.
        by_id[101] = f"{sha}\n"
        self.assertEqual(m.workflow_output("ffmpeg-oldest", self.env, fetch, self.now), [("skip", False)])
        by_id[101] = f"{sha}\n{'0'*64}\n"
        self.assertEqual(m.workflow_output("ffmpeg-oldest", self.env, fetch, self.now), [("skip", False)])
        by_id[101] = f"{sha}\n{scope_hash}\nextra\n"
        self.assertEqual(m.workflow_output("ffmpeg-oldest", self.env, fetch, self.now), [("skip", False)])
        by_id[101] = f"{sha}\n{scope_hash}\n"

        # Failed or retried job -> skip=False.
        jobs[1]["run_attempt"] = 2
        self.assertEqual(m.workflow_output("ffmpeg-oldest", self.env, fetch, self.now), [("skip", False)])
        jobs[1]["run_attempt"] = 1
        jobs[0]["conclusion"] = "failure"
        self.assertEqual(m.workflow_output("ffmpeg-oldest", self.env, fetch, self.now), [("skip", False)])
        jobs[0]["conclusion"] = "success"

        # Non-main push and API error -> skip=False.
        self.assertEqual(
            m.workflow_output("ffmpeg-oldest", dict(self.env, GITHUB_EVENT_NAME="pull_request"), Mock(), self.now),
            [("skip", False)],
        )
        self.assertEqual(
            m.workflow_output("ffmpeg-oldest", self.env, Mock(side_effect=RuntimeError), self.now),
            [("skip", False)],
        )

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
        self.assertGreaterEqual(ci.count("refresh-hours: '24'"), 3)

        ff_mac = Path(".github/workflows/ffmpeg-macos.yml").read_text()
        self.assertIn("--workflow ffmpeg-macos", ff_mac)
        self.assertIn("mode: restore", ff_mac)
        self.assertIn("mode: save", ff_mac)
        self.assertIn("slot: ffmpeg-macos", ff_mac)
        self.assertIn("refresh-hours: '24'", ff_mac)
        self.assertIn("ffmpeg-macos-c-passed-v2-", ff_mac)
        self.assertIn("ffmpeg-macos-c-passed-pr", ff_mac)
        self.assertIn("scripts/ffmpeg-macos-c-test.sh", ff_mac)
        self.assertIn("scripts/c-passes.sh", ff_mac)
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

        skip_if = "${{ !cancelled() && (needs.main-reuse.result != 'success' || needs.main-reuse.outputs.skip != 'true') }}"
        for wf_name, wf_jobs, needs_cr, art_checks in (
            (
                "ffmpeg-text",
                ["text"],
                True,
                ["reuse-ffmpeg-text-pr${{ github.event.pull_request.number }}-${{ matrix.os }}"],
            ),
            (
                "ffmpeg-windows",
                ["h264", "devices"],
                True,
                [
                    "reuse-ffmpeg-windows-pr${{ github.event.pull_request.number }}-h264",
                    "reuse-ffmpeg-windows-pr${{ github.event.pull_request.number }}-devices",
                ],
            ),
            (
                "ffmpeg-oldest",
                ["oldest", "between"],
                False,
                [
                    "reuse-ffmpeg-oldest-pr${{ github.event.pull_request.number }}-oldest",
                    "reuse-ffmpeg-oldest-pr${{ github.event.pull_request.number }}-between",
                ],
            ),
            (
                "aio-kernels",
                ["kernels", "models", "suite"],
                False,
                [
                    "reuse-aio-kernels-pr${{ github.event.pull_request.number }}\n",
                    "reuse-aio-kernels-pr${{ github.event.pull_request.number }}-models\n",
                    "reuse-aio-kernels-pr${{ github.event.pull_request.number }}-suite\n",
                ],
            ),
            (
                "whisper",
                ["hear"],
                True,
                ["reuse-whisper-pr${{ github.event.pull_request.number }}-${{ matrix.target }}"],
            ),
            (
                "seep-blind-interop",
                ["interop"],
                False,
                ["reuse-seep-blind-interop-pr${{ github.event.pull_request.number }}"],
            ),
        ):
            with self.subTest(workflow=wf_name):
                text = Path(f".github/workflows/{wf_name}.yml").read_text()
                self.assertIn(
                    "  main-reuse:\n    if: github.event_name == 'push' && github.ref == 'refs/heads/main'",
                    text,
                )
                self.assertIn("outputs:\n      skip: ${{ steps.reuse.outputs.skip }}", text)
                self.assertIn(f"timeout 40s python3 -B scripts/main_reuse.py --workflow {wf_name}", text)
                self.assertIn(f"--scope {wf_name}", text)
                self.assertIn("actions/upload-artifact@cf430e030ddbb5b0abf93d22962f4752f3646cd9 # v7.0.2", text)
                self.assertEqual(
                    text.count("id: reuse_proof"),
                    len(wf_jobs),
                )
                self.assertEqual(
                    text.count("if: \"github.event_name == 'pull_request' && github.event.pull_request.head.repo.full_name == github.repository && github.run_attempt == 1\""),
                    len(wf_jobs),
                )
                self.assertEqual(
                    text.count("if: \"github.event_name == 'pull_request' && github.event.pull_request.head.repo.full_name == github.repository && github.run_attempt == 1 && steps.reuse_proof.outputs.ready == 'true'\""),
                    len(wf_jobs),
                )
                self.assertEqual(text.count('if [ "$ELAPSED" -gt 130 ]; then'), len(wf_jobs))
                self.assertEqual(text.count('echo "ready=true" >> "$GITHUB_OUTPUT"'), len(wf_jobs))
                for job in wf_jobs:
                    self.assertIn(f"  {job}:\n    needs: main-reuse\n    if: {skip_if}", text)
                for art in art_checks:
                    self.assertIn(f"name: {art}", text)
                if needs_cr:
                    self.assertIn("tr -d '\\r'", text)
                if wf_name == "ffmpeg-oldest":
                    self.assertIn("printf '%s\\n' \"$GITHUB_SHA\" > \"$RUNNER_TEMP/reuse.txt\"", text)
                    self.assertIn("printf '%s\\n%s\\n' \"$GITHUB_SHA\" \"$SCOPE\" > \"$RUNNER_TEMP/reuse.txt\"", text)
                if wf_name == "aio-kernels":
                    self.assertIn("    name: Linux 5.4 to 6.12\n", text)
                    self.assertIn("    name: Models and machine code\n", text)
                    self.assertIn("    name: C suite\n", text)
                if wf_name == "whisper":
                    self.assertIn("target: macos-arm64", text)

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


def _build_tar(entries):
    """Build an uncompressed tar archive from (name, kind, payload) tuples."""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:") as tf:
        for name, kind, payload in entries:
            info = tarfile.TarInfo(name=name)
            if kind == "dir":
                info.type = tarfile.DIRTYPE
                info.mode = 0o755
                tf.addfile(info)
            elif kind == "file":
                info.type = tarfile.REGTYPE
                info.mode = 0o644
                info.size = len(payload)
                tf.addfile(info, io.BytesIO(payload))
            elif kind == "symlink":
                info.type = tarfile.SYMTYPE
                info.linkname = payload
                tf.addfile(info)
            elif kind == "hardlink":
                info.type = tarfile.LNKTYPE
                info.linkname = payload
                tf.addfile(info)
            elif kind == "fifo":
                info.type = tarfile.FIFOTYPE
                tf.addfile(info)
            else:
                raise ValueError(kind)
    return buf.getvalue()


def _make_zip_files(entries):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as z:
        for name, data in entries.items():
            z.writestr(name, data)
    return buf.getvalue()


def _assert_all_cache_saves_gated(test_case, workflow_text):
    lines = workflow_text.splitlines()
    in_main_reuse = False
    for idx, line in enumerate(lines):
        if re.match(r"^  [A-Za-z0-9_-]+:$", line):
            in_main_reuse = (line == "  main-reuse:")
        if "uses: actions/cache/save@" in line:
            # Look backwards within the current step block for `if:`.
            step_start = idx
            while step_start > 0 and not lines[step_start].lstrip().startswith("- "):
                step_start -= 1
            block = "\n".join(lines[step_start:idx + 1])
            test_case.assertIn("github.ref == 'refs/heads/main'", block,
                               f"ungated cache save near line {idx + 1}:\n{block}")
            if in_main_reuse:
                test_case.assertIn("github.event_name == 'push'", block,
                                   f"main-reuse cache save missing push gate near line {idx + 1}:\n{block}")


class CPassStaging(unittest.TestCase):
    def setUp(self):
        self.now = datetime(2026, 12, 30, 12, tzinfo=timezone.utc)
        self.tree = "c" * 40
        self.repo = "example/native"
        self.env = dict(
            GITHUB_EVENT_NAME="push",
            GITHUB_REF=m.MAIN,
            GITHUB_SHA="a" * 40,
            GITHUB_REPOSITORY=self.repo,
            PION_REV="d" * 40,
            DEB_KEY="apt-v1-image",
        )
        self.pr = dict(
            number=7, merged_at="today", merge_commit_sha="a" * 40, base=dict(ref="main"),
            head=dict(sha="b" * 40, repo=dict(full_name=self.repo)),
        )
        self.scopes = {
            "ci-linux": "1" * 64,
            "ci-macos": "2" * 64,
            "ci-windows": "3" * 64,
            "ffmpeg-macos": "4" * 64,
        }
        self.pass_name_a = "aio-" + "1" * 64
        self.pass_name_b = "sqlite-" + "2" * 64
        self.pass_data_a = f"{self.pass_name_a} 1798640000 run 12345\n".encode("ascii")
        self.pass_data_b = f"{self.pass_name_b} 1798640001 run 12345\n".encode("ascii")
        self.files_map = {
            self.pass_name_a: self.pass_data_a,
            self.pass_name_b: self.pass_data_b,
        }
        self.valid_tar = _build_tar([
            (".", "dir", None),
            (f"./{self.pass_name_a}", "file", self.pass_data_a),
            (f"./{self.pass_name_b}", "file", self.pass_data_b),
        ])

    def test_key_matches_shell_formula(self):
        prefix = "c-suite-passed-v2-macOS-"
        expected = m._compute_c_passes_key(prefix, self.files_map)
        hash_cmd = "shasum -a 256" if shutil.which("shasum") else "sha256sum"
        with tempfile.TemporaryDirectory() as tmp:
            for name, data in self.files_map.items():
                (Path(tmp) / name).write_bytes(data)
            shell_hash = subprocess.check_output(
                ["sh", "-c", f"grep -r . . | LC_ALL=C sort | {hash_cmd} | cut -c 1-16"],
                cwd=tmp, text=True,
            ).strip()
        self.assertEqual(expected, prefix + shell_hash)

    def test_extract_valid_and_reject_unsafe_tar_members(self):
        prefix = "c-suite-passed-v2-macOS-"
        key = m._compute_c_passes_key(prefix, self.files_map)
        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp) / "stage" / "macos"
            m._extract_and_verify_passed_tar(self.valid_tar, key, prefix, str(dest))
            self.assertEqual(sorted(p.name for p in dest.iterdir()), sorted(self.files_map))
            self.assertEqual((dest / self.pass_name_a).read_bytes(), self.pass_data_a)

            bad_cases = {
                "empty_bytes": (b"", key),
                "corrupt_bytes": (b"not a tar archive", key),
                "only_root_dir": (_build_tar([(".", "dir", None)]), key),
                "traversal": (_build_tar([(f"../{self.pass_name_a}", "file", self.pass_data_a)]), key),
                "dot_traversal": (_build_tar([(f"./../{self.pass_name_a}", "file", self.pass_data_a)]), key),
                "absolute_path": (_build_tar([(f"/tmp/{self.pass_name_a}", "file", self.pass_data_a)]), key),
                "nested_dir": (_build_tar([(f"sub/{self.pass_name_a}", "file", self.pass_data_a)]), key),
                "backslash": (_build_tar([(f"sub\\{self.pass_name_a}", "file", self.pass_data_a)]), key),
                "bad_name": (_build_tar([("aio-short", "file", self.pass_data_a)]), key),
                "symlink": (_build_tar([
                    (self.pass_name_a, "symlink", "/etc/passwd"),
                ]), key),
                "hardlink": (_build_tar([
                    (self.pass_name_a, "file", self.pass_data_a),
                    (self.pass_name_b, "hardlink", self.pass_name_a),
                ]), key),
                "fifo": (_build_tar([(self.pass_name_a, "fifo", None)]), key),
                "duplicate": (_build_tar([
                    (self.pass_name_a, "file", self.pass_data_a),
                    (f"./{self.pass_name_a}", "file", self.pass_data_a),
                ]), key),
                "oversized_file": (_build_tar([(self.pass_name_a, "file", b"x" * 5000)]), key),
                "crlf_content": (_build_tar([(self.pass_name_a, "file", self.pass_data_a.replace(b"\n", b"\r\n"))]), key),
                "nul_byte": (_build_tar([(self.pass_name_a, "file", self.pass_data_a + b"\x00")]), key),
                "non_ascii": (_build_tar([(self.pass_name_a, "file", b"ok \x80\n")]), key),
                "key_mismatch": (self.valid_tar, prefix + "0" * 16),
                "bad_key_format": (self.valid_tar, "wrong-prefix-0123456789abcdef"),
            }
            for label, (tar_bytes, expected_key) in bad_cases.items():
                with self.subTest(case=label):
                    bad_dest = Path(tmp) / "bad" / label
                    with self.assertRaises((ValueError, tarfile.TarError)):
                        m._extract_and_verify_passed_tar(tar_bytes, expected_key, prefix, str(bad_dest))
                    self.assertFalse(bad_dest.exists())

    def test_extract_realistic_650_files_and_file_limit(self):
        self.assertEqual(m.MAX_PASSED_FILES, 4096)
        self.assertEqual(m.MAX_PASSED_TAR_BYTES, 8 * 1024 * 1024)
        prefix = "c-suite-passed-v2-macOS-"
        files_map = {}
        tar_entries = [(".", "dir", None)]
        for i in range(650):
            name = f"aio-{i:064x}"
            data = f"{name} 1798640000 run 12345\n".encode("ascii")
            files_map[name] = data
            tar_entries.append((f"./{name}", "file", data))
        tar_bytes = _build_tar(tar_entries)
        key = m._compute_c_passes_key(prefix, files_map)
        with tempfile.TemporaryDirectory() as tmp:
            ok_dest = Path(tmp) / "ok650"
            m._extract_and_verify_passed_tar(tar_bytes, key, prefix, str(ok_dest))
            self.assertEqual(len(list(ok_dest.iterdir())), 650)

            over_dest = Path(tmp) / "over_limit"
            with patch.object(m, "MAX_PASSED_FILES", 649):
                with self.assertRaises(ValueError):
                    m._extract_and_verify_passed_tar(tar_bytes, key, prefix, str(over_dest))
            self.assertFalse(over_dest.exists())

    def test_ci_yml_stage_macos_and_windows_and_fail_closed(self):
        success = dict(head_sha="b" * 40, run_attempt=1, status="completed", conclusion="success")
        run = dict(success, id=8, event="pull_request", path=".github/workflows/ci.yml",
                   head_repository=dict(full_name=self.repo), head_commit=dict(id="b" * 40, tree_id=self.tree))
        final_run = dict(run)
        jobs = [dict(success, name=name) for name in m.JOBS.values()]
        linux_pass = m._compute_c_passes_key("c-suite-passed-v1-Linux-", self.files_map)
        mac_pass = m._compute_c_passes_key("c-suite-passed-v2-macOS-", self.files_map)
        win_pass = m._compute_c_passes_key("c-suite-passed-v2-Windows-", self.files_map)
        linux_cas = "pion-native-cas-linux-linux-x64-" + "abc1234567890123-" * 3 + "2026-12-30"
        linux_git = "pion-native-git-linux-x64-abc1234567890123"
        mac_cas = "pion-native-cas-macos-darwin-arm64-" + "abc1234567890123-" * 3 + "2026-12-30"
        mac_git = "pion-native-git-darwin-arm64-abc1234567890123"
        cc_key = "cc-v1-Linux-0123456789abcdef"

        # Main has stale/different macOS & Windows C pass keys, but warm CAS/git/toolchain.
        keys = [
            "apt-v1-image", linux_pass, linux_cas, linux_git,
            f"pionc-prebuilt-Linux-X64-{'d' * 40}-v1", cc_key,
            "c-suite-passed-v2-macOS-" + "f" * 16, mac_cas, mac_git,
            f"pionc-prebuilt-macOS-ARM64-{'d' * 40}-v1",
            "c-suite-passed-v2-Windows-" + "f" * 16,
        ]
        arts = [
            dict(id=0, name="c-suite-passed-pr7-Linux", expired=False, size_in_bytes=len(self.valid_tar) + 200),
            dict(id=1, name="c-suite-passed-pr7-macOS", expired=False, size_in_bytes=len(self.valid_tar) + 200),
            dict(id=2, name="c-suite-passed-pr7-Windows", expired=False, size_in_bytes=len(self.valid_tar) + 200),
        ]
        proofs = {
            "0": [self.tree, linux_pass, linux_cas, linux_git, self.scopes["ci-linux"], cc_key],
            "1": [self.tree, mac_pass, mac_cas, mac_git, self.scopes["ci-macos"]],
            "2": [self.tree, win_pass, "", "", self.scopes["ci-windows"]],
        }
        tars = {"0": self.valid_tar, "1": self.valid_tar, "2": self.valid_tar}

        def fetch(path):
            if path.startswith("commits/"):
                return json.dumps([self.pr])
            if path.startswith("actions/workflows/"):
                return json.dumps(dict(workflow_runs=[run], total_count=1))
            if path == "actions/runs/8":
                return json.dumps(final_run)
            if path == "actions/runs/8/attempts/1/jobs":
                return json.dumps(dict(jobs=jobs, total_count=len(jobs)))
            if path == "actions/runs/8/artifacts":
                return json.dumps(dict(artifacts=arts, total_count=len(arts)))
            if path.startswith("actions/caches?"):
                key_match = re.search(r"[?&]key=([^&]+)", path)
                per_match = re.search(r"[?&]per_page=(\d+)", path)
                items = [k for k in keys if not key_match or k.startswith(key_match.group(1))]
                limit = int(per_match.group(1)) if per_match else len(items)
                return json.dumps(dict(total_count=len(items), actions_caches=[
                    dict(key=k, ref=m.MAIN, size_in_bytes=42, created_at=self.now.isoformat(),
                         last_accessed_at=self.now.isoformat()) for k in items[:limit]]))
            if path.startswith("actions/artifacts/") and path.endswith("/zip"):
                aid = path.split("/")[2]
                entries = {"reuse.txt": "\n".join(proofs[aid]) + "\n"}
                if tars[aid] is not None:
                    entries["passed.tar"] = tars[aid]
                return _make_zip_files(entries)
            raise AssertionError(path)

        with tempfile.TemporaryDirectory() as tmp:
            # Normal staging: linux skips directly; macOS & Windows staged for save.
            skip, staged = m.decide_with_staging(
                self.env, self.tree, fetch, self.now,
                scope_fn=lambda s, r="HEAD": self.scopes[s], parent_fn=lambda: None, stage_dir=tmp,
            )
            self.assertEqual(skip, {"linux"})
            self.assertEqual(staged, {"macos": mac_pass, "windows": win_pass})
            self.assertTrue((Path(tmp) / "macos" / self.pass_name_a).is_file())
            self.assertTrue((Path(tmp) / "windows" / self.pass_name_b).is_file())

            # Without stage_dir, macOS & Windows are not skipped or staged.
            self.assertEqual(
                m.decide(self.env, self.tree, fetch, self.now,
                         scope_fn=lambda s, r="HEAD": self.scopes[s], parent_fn=lambda: None),
                {"linux"},
            )

            # Missing macOS CAS rejects staging for macOS while Windows still stages.
            keys.remove(mac_cas)
            skip, staged = m.decide_with_staging(
                self.env, self.tree, fetch, self.now,
                scope_fn=lambda s, r="HEAD": self.scopes[s], parent_fn=lambda: None, stage_dir=tmp,
            )
            self.assertEqual(skip, {"linux"})
            self.assertEqual(staged, {"windows": win_pass})
            keys.append(mac_cas)

            # Scope mismatch rejects staging.
            proofs["1"][4] = "9" * 64
            skip, staged = m.decide_with_staging(
                self.env, self.tree, fetch, self.now,
                scope_fn=lambda s, r="HEAD": self.scopes[s], parent_fn=lambda: None, stage_dir=tmp,
            )
            self.assertEqual(staged, {"windows": win_pass})
            proofs["1"][4] = self.scopes["ci-macos"]

            # Missing / corrupt / traversal passed.tar -> fail-closed.
            for bad_tar in (None, b"bad", _build_tar([(f"../{self.pass_name_a}", "file", self.pass_data_a)])):
                tars["1"] = bad_tar
                skip, staged = m.decide_with_staging(
                    self.env, self.tree, fetch, self.now,
                    scope_fn=lambda s, r="HEAD": self.scopes[s], parent_fn=lambda: None, stage_dir=tmp,
                )
                self.assertEqual(staged, {"windows": win_pass})
                self.assertFalse((Path(tmp) / "macos").exists())
            tars["1"] = self.valid_tar

            # Changed final_run drops all staged caches and cleans directories.
            final_run["run_attempt"] = 2
            skip, staged = m.decide_with_staging(
                self.env, self.tree, fetch, self.now,
                scope_fn=lambda s, r="HEAD": self.scopes[s], parent_fn=lambda: None, stage_dir=tmp,
            )
            self.assertEqual(skip, {"linux"})
            self.assertEqual(staged, {})
            self.assertFalse((Path(tmp) / "macos").exists())
            self.assertFalse((Path(tmp) / "windows").exists())
            final_run["run_attempt"] = 1

            # Non-main / pull_request never stages.
            pr_env = dict(self.env, GITHUB_EVENT_NAME="pull_request", GITHUB_REF="refs/pull/7/merge")
            _, pr_staged = m.decide_with_staging(
                pr_env, self.tree, fetch, self.now,
                resolve_base=lambda e: "HEAD^1",
                scope_fn=lambda s, r="HEAD": self.scopes[s], parent_fn=lambda: None, stage_dir=tmp,
            )
            self.assertEqual(pr_staged, {})

    def test_ffmpeg_macos_stage_and_fail_closed(self):
        locks = "3" * 16
        passed = m._compute_c_passes_key(m.FFMPEG_MACOS_C_PASS_PREFIX, self.files_map)
        cas = f"pion-native-cas-ffmpeg-macos-darwin-arm64-{'1' * 16}-{'2' * 16}-{locks}-2026-12-30"
        git = f"pion-native-git-darwin-arm64-{locks}"
        prebuilt = f"pionc-prebuilt-macOS-ARM64-{'d' * 40}-v1"
        run = dict(
            id=8, event="pull_request", path=".github/workflows/ffmpeg-macos.yml",
            head_sha="b" * 40, run_attempt=1, status="completed", conclusion="success",
            head_repository=dict(full_name=self.repo), head_commit=dict(id="b" * 40, tree_id=self.tree),
        )
        final_run = dict(run)
        jobs = [dict(head_sha="b" * 40, run_attempt=1, status="completed", conclusion="success",
                     name="FFmpeg on macOS ARM64")]
        arts = [
            dict(id=42, name="reuse-ffmpeg-macos-pr7", expired=False, size_in_bytes=200),
            dict(id=43, name="ffmpeg-macos-c-passed-pr7-macOS", expired=False, size_in_bytes=len(self.valid_tar) + 200),
        ]
        proof_lines = [self.tree, passed, cas, git, self.scopes["ffmpeg-macos"]]
        tar_state = {"bytes": self.valid_tar}
        tar_downloads = []

        def cache_entry(key, created=None, accessed=None):
            return dict(
                key=key, ref=m.MAIN, size_in_bytes=1234,
                created_at=(created or self.now).isoformat(),
                last_accessed_at=(accessed or self.now).isoformat(),
            )

        cache_entries = {
            m.FFMPEG_MACOS_C_PASS_PREFIX: [],
            cas: [cache_entry(cas)],
            git: [cache_entry(git)],
            prebuilt: [cache_entry(prebuilt)],
        }

        def fetch(path):
            if path.startswith("commits/"):
                return json.dumps([self.pr])
            if path == f"actions/workflows/ffmpeg-macos.yml/runs?event=pull_request&head_sha={'b' * 40}":
                return json.dumps(dict(workflow_runs=[run], total_count=1))
            if path == "actions/runs/8":
                return json.dumps(final_run)
            if path == "actions/runs/8/attempts/1/jobs":
                return json.dumps(dict(jobs=jobs, total_count=1))
            if path == "actions/runs/8/artifacts":
                return json.dumps(dict(artifacts=arts, total_count=len(arts)))
            if path == "actions/artifacts/42/zip":
                return _make_zip("\n".join(proof_lines) + "\n")
            if path == "actions/artifacts/43/zip":
                tar_downloads.append(path)
                return _make_zip_files({"passed.tar": tar_state["bytes"]})
            for key_prefix, items in cache_entries.items():
                if path.startswith(f"actions/caches?ref={m.MAIN}&key={key_prefix}&"):
                    return json.dumps(dict(total_count=len(items), actions_caches=items))
            if path.startswith(f"actions/caches?ref={m.MAIN}&key="):
                return json.dumps(dict(total_count=0, actions_caches=[]))
            raise AssertionError(path)

        with tempfile.TemporaryDirectory() as tmp:
            # Missing C-pass cache -> stage & return staged key.
            skip, staged_key = m.decide_ffmpeg_macos_reuse_with_staging(
                self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s], stage_dir=tmp,
            )
            self.assertFalse(skip)
            self.assertEqual(staged_key, passed)
            self.assertTrue((Path(tmp) / "ffmpeg-macos" / self.pass_name_a).is_file())
            self.assertEqual(len(tar_downloads), 1)

            # Different newest C-pass cache -> stage.
            cache_entries[m.FFMPEG_MACOS_C_PASS_PREFIX] = [
                cache_entry(m.FFMPEG_MACOS_C_PASS_PREFIX + "f" * 16),
            ]
            skip, staged_key = m.decide_ffmpeg_macos_reuse_with_staging(
                self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s], stage_dir=tmp,
            )
            self.assertFalse(skip)
            self.assertEqual(staged_key, passed)

            # CAS missing -> must NOT download passed.tar or stage.
            tar_downloads.clear()
            saved_cas = cache_entries[cas]
            cache_entries[cas] = []
            skip, staged_key = m.decide_ffmpeg_macos_reuse_with_staging(
                self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s], stage_dir=tmp,
            )
            self.assertEqual((skip, staged_key), (False, None))
            self.assertEqual(tar_downloads, [])
            cache_entries[cas] = saved_cas

            # Scope mismatch -> must NOT download passed.tar or stage.
            skip, staged_key = m.decide_ffmpeg_macos_reuse_with_staging(
                self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": "9" * 64, stage_dir=tmp,
            )
            self.assertEqual((skip, staged_key), (False, None))
            self.assertEqual(tar_downloads, [])

            # Corrupt passed.tar -> fail-closed & cleanup.
            tar_state["bytes"] = b"corrupt"
            skip, staged_key = m.decide_ffmpeg_macos_reuse_with_staging(
                self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s], stage_dir=tmp,
            )
            self.assertEqual((skip, staged_key), (False, None))
            self.assertFalse((Path(tmp) / "ffmpeg-macos").exists())
            tar_state["bytes"] = self.valid_tar

            # final_run changed -> fail-closed & cleanup.
            final_run["run_attempt"] = 2
            skip, staged_key = m.decide_ffmpeg_macos_reuse_with_staging(
                self.env, fetch, self.now, scope_fn=lambda s, r="HEAD": self.scopes[s], stage_dir=tmp,
            )
            self.assertEqual((skip, staged_key), (False, None))
            self.assertFalse((Path(tmp) / "ffmpeg-macos").exists())
            final_run["run_attempt"] = 1

            # Non-main workflow_output ignores C_PASS_STAGE_DIR.
            pr_env = dict(self.env, GITHUB_EVENT_NAME="pull_request", GITHUB_REF="refs/pull/7/merge",
                          C_PASS_STAGE_DIR=tmp)
            self.assertEqual(m.workflow_output("ffmpeg-macos", pr_env, Mock(), self.now), [("skip_macos", False)])

    def test_workflow_save_gates_and_cross_os_cache_paths(self):
        ci = Path(".github/workflows/ci.yml").read_text()
        ff_mac = Path(".github/workflows/ffmpeg-macos.yml").read_text()
        _assert_all_cache_saves_gated(self, ci)
        _assert_all_cache_saves_gated(self, ff_mac)

        self.assertIn("skip_macos: ${{ steps.finalize.outputs.skip_macos }}", ci)
        self.assertIn("skip_windows: ${{ steps.finalize.outputs.skip_windows }}", ci)
        self.assertIn("PREP_MACOS_OUTCOME: ${{ steps.prep_macos_c_pass.outcome }}", ci)
        self.assertIn("SAVE_MACOS_OUTCOME: ${{ steps.save_macos_c_pass.outcome }}", ci)
        self.assertIn("PREP_WINDOWS_OUTCOME: ${{ steps.prep_windows_c_pass.outcome }}", ci)
        self.assertIn("SAVE_WINDOWS_OUTCOME: ${{ steps.save_windows_c_pass.outcome }}", ci)
        self.assertEqual(ci.count("path: .c-suite-passed"), 6)
        self.assertEqual(ci.count("enableCrossOsArchive: true"), 6)

        self.assertIn("skip_macos: ${{ steps.finalize.outputs.skip_macos }}", ff_mac)
        self.assertIn("PREP_MACOS_OUTCOME: ${{ steps.prep_macos_c_pass.outcome }}", ff_mac)
        self.assertIn("SAVE_MACOS_OUTCOME: ${{ steps.save_macos_c_pass.outcome }}", ff_mac)
        self.assertEqual(ff_mac.count("path: .c-suite-passed"), 3)
        self.assertEqual(ff_mac.count("enableCrossOsArchive: true"), 3)

        # Cross-OS cache prefixes must be v2; Linux stays v1.
        self.assertEqual(m.C_PASS_PREFIX["linux"], "c-suite-passed-v1-Linux-")
        self.assertEqual(m.C_PASS_PREFIX["macos"], "c-suite-passed-v2-macOS-")
        self.assertEqual(m.C_PASS_PREFIX["windows"], "c-suite-passed-v2-Windows-")
        self.assertEqual(m.FFMPEG_MACOS_C_PASS_PREFIX, "ffmpeg-macos-c-passed-v2-macOS-")
        self.assertEqual(ci.count("c-suite-passed-v1-"), 3)  # linux restore/restore-keys/name only
        self.assertEqual(ci.count("c-suite-passed-v2-"), 6)  # macos + windows restore/restore-keys/name
        self.assertNotIn("ffmpeg-macos-c-passed-v1-", ff_mac)
        self.assertEqual(ff_mac.count("ffmpeg-macos-c-passed-v2-"), 3)
        self.assertIn("  main-reuse:\n    if: (github.event_name == 'push' && github.ref == 'refs/heads/main') || github.event_name == 'pull_request'\n    runs-on: ubuntu-latest\n    timeout-minutes: 2", ci)
        self.assertIn("  main-reuse:\n    if: github.event_name == 'push' && github.ref == 'refs/heads/main'\n    runs-on: ubuntu-latest\n    timeout-minutes: 2", ff_mac)
        self.assertIn("main-reuse took ${ELAPSED}s (target <= 60s, hard timeout 120s)", ci)
        self.assertIn("main-reuse took ${ELAPSED}s (target <= 60s, hard timeout 120s)", ff_mac)


if __name__ == "__main__":
    unittest.main(verbosity=2)
