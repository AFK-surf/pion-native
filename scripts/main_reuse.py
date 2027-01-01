"""Reuse only a tested tree whose main run has no caches to publish."""
import hashlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import zipfile
from datetime import datetime, timedelta, timezone

MAIN = "refs/heads/main"
JOBS = {"linux": "Linux x86_64", "macos": "macOS ARM64", "windows": "Windows x86_64"}
CACHE_FRESH = timedelta(days=5)
CACHE_SEEN = timedelta(days=14)
HEX40 = re.compile("[0-9a-f]{40}")
HEX64 = re.compile("[0-9a-f]{64}")
CC_KEY = re.compile("cc-v1-Linux-[0-9a-f]{16}")

CI_LINUX_EXCLUDED_WORKFLOWS = frozenset({
    ".github/workflows/tag.yml",
    ".github/workflows/prune-tmp-branches.yml",
    ".github/workflows/ci-cache-prune.yml",
})
FFMPEG_WORKFLOWS = frozenset({
    ".github/workflows/aio-kernels.yml",
    ".github/workflows/ffmpeg-macos.yml",
    ".github/workflows/ffmpeg-devices-macos.yml",
    ".github/workflows/ffmpeg-web.yml",
    ".github/workflows/ffmpeg-windows.yml",
    ".github/workflows/ffmpeg-oldest.yml",
    ".github/workflows/ffmpeg-text.yml",
    ".github/workflows/whisper.yml",
    ".github/workflows/ocr.yml",
}) | CI_LINUX_EXCLUDED_WORKFLOWS
FFMPEG_WINDOWS_EXCLUDED_NATIVE = frozenset({
    "packages/ffmpeg/native/pion_ffmpeg_cuda_test.c",
    "packages/ffmpeg/native/pion_ffmpeg_net_test.c",
    "packages/ffmpeg/native/pion_ffmpeg_version_test.c",
})
MACOS_EXCLUDED_PREFIXES = (
    "packages/ffmpeg/",
    "packages/ffmpeg_player/",
    "packages/ffmpeg_stream/",
    "packages/ffmpeg_devices/",
    "examples/player/",
)
# The macOS job runs their C tests, and nothing else of them.
MACOS_NATIVE_ALONE = ("packages/whisper/", "packages/audio_stems/")
MACOS_EXCLUDED_FILES = frozenset({
    "index/audio_stems.toml",
    "index/ffmpeg.toml",
    "index/ffmpeg_player.toml",
    "index/ffmpeg_stream.toml",
    "index/ffmpeg_devices.toml",
    "index/whisper.toml",
    "scripts/aio-kernels.sh",
    "scripts/aio-models.sh",
    "scripts/ci-apt.sh",
    "scripts/ci-c-suite-linux.sh",
    "scripts/ci-cc.sh",
    "scripts/ci-cc-test.sh",
    "scripts/ci-cc/cc",
    "scripts/ci-windows.sh",
    "scripts/ci-windows-msvc.cmd",
    "scripts/devices-test.sh",
    "scripts/web-check.sh",
    "scripts/release-tags.sh",
    "scripts/release-tags-test.sh",
    "scripts/changes.py",
    "scripts/test_changes.py",
    "scripts/prune_tmp_branches.py",
    "scripts/test_prune_tmp_branches.py",
    "scripts/prune_actions_cache.py",
    "scripts/test_prune_actions_cache.py",
    "scripts/test_main_reuse.py",
    "scripts/test_c_passes.py",
}) | FFMPEG_WORKFLOWS
CAS_MACOS_RE = re.compile(
    r"pion-native-cas-macos-darwin-arm64-[0-9a-f]{16}-[0-9a-f]{16}-"
    r"([0-9a-f]{16})-\d{4}-\d{2}-\d{2}"
)
FFMPEG_MACOS_C_PASS_PREFIX = "ffmpeg-macos-c-passed-v2-macOS-"
C_PASS_PREFIX = {
    "linux": "c-suite-passed-v1-Linux-",
    "macos": "c-suite-passed-v2-macOS-",
    "windows": "c-suite-passed-v2-Windows-",
}
CAS_FFMPEG_MACOS_FMT = (
    r"pion-native-cas-ffmpeg-macos-darwin-arm64-[0-9a-f]{{16}}-[0-9a-f]{{16}}-"
    r"([0-9a-f]{{16}})-{bucket}"
)
CACHE_KEY_RE = re.compile(r"[A-Za-z0-9._-]+")
VERSION_RE = re.compile(r"[0-9A-Za-z._-]+")
PASS_NAME_RE = re.compile(r"[a-z0-9_]+-[0-9a-f]{64}")
MAX_PASSED_TAR_BYTES = 8 * 1024 * 1024
MAX_PASSED_FILES = 4096
MAX_PASSED_FILE_BYTES = 4096
STAGEABLE_PLATFORMS = frozenset({"macos", "windows"})


def _is_ffmpeg_prod_header(path):
    return (
        path.startswith("packages/ffmpeg/native/")
        and path.count("/") == 3
        and path.endswith(".h")
        and not path.endswith("_test.h")
        and path != "packages/ffmpeg/native/pion_ffmpeg_fake.h"
    )


def _in_ffmpeg_text_pkg(path):
    return (
        path.startswith("packages/ffmpeg/")
        and not path.startswith(("packages/ffmpeg/web/", "packages/ffmpeg/bench/"))
        and not path.endswith(".md")
    )


def _macos_excluded(path):
    if path.startswith(MACOS_EXCLUDED_PREFIXES) or path.startswith("scripts/web-check/"):
        return True
    for package in MACOS_NATIVE_ALONE:
        if path.startswith(package) and not path.startswith(package + "native/"):
            return True
    return path in MACOS_EXCLUDED_FILES or path.endswith(".md")


def in_scope(scope, path):
    """Return True if repo-relative POSIX path belongs to the named scope."""
    if scope == "ci-linux":
        return path not in CI_LINUX_EXCLUDED_WORKFLOWS
    if scope == "ci-macos":
        return not _macos_excluded(path)
    if scope == "ci-windows":
        if path in ("scripts/ci-windows.sh", "scripts/ci-windows-msvc.cmd"):
            return True
        if _macos_excluded(path):
            return False
        if path.startswith(MACOS_NATIVE_ALONE):
            return False
        return path not in ("scripts/c-suite.sh", "scripts/ci-tests.sh")
    if scope == "ffmpeg-macos":
        if path in (
            "pion.lock",
            ".github/workflows/ffmpeg-macos.yml",
            "scripts/main_reuse.py",
            "scripts/ffmpeg-macos-c-test.sh",
            "scripts/c-passes.sh",
        ):
            return True
        if path.endswith(".md"):
            return False
        if path.startswith("packages/ffmpeg/"):
            return not path.startswith(("packages/ffmpeg/web/", "packages/ffmpeg/bench/"))
        return path.startswith((
            "packages/ffmpeg_player/",
            "packages/ffmpeg_stream/",
            "packages/ffmpeg_devices/",
            "packages/audio_out/",
            "packages/fs_ops/",
        ))
    if scope == "ffmpeg-devices-macos":
        return (
            path.startswith("packages/ffmpeg_devices/native/")
            or path == "packages/ffmpeg/native/pion_ffmpeg.c"
            or _is_ffmpeg_prod_header(path)
            or path.startswith("packages/ffmpeg/bundled/")
            or path in (".github/workflows/ffmpeg-devices-macos.yml", "scripts/main_reuse.py")
        )
    if scope == "ffmpeg-web":
        if path.startswith("packages/ffmpeg/web/"):
            return True
        if path in (
            "LICENSE",
            "packages/ffmpeg/native/pion_ffmpeg.c",
            ".github/workflows/ffmpeg-web.yml",
            "scripts/main_reuse.py",
        ):
            return True
        return _is_ffmpeg_prod_header(path)
    if scope == "ffmpeg-text":
        if path in (
            ".github/workflows/ffmpeg-text.yml",
            "scripts/main_reuse.py",
            "pion.lock",
            "pion.toml",
        ):
            return True
        return _in_ffmpeg_text_pkg(path)
    if scope == "ffmpeg-windows":
        if path in (".github/workflows/ffmpeg-windows.yml", "scripts/main_reuse.py"):
            return True
        if path.startswith("packages/ffmpeg/bundled/"):
            return True
        if path.startswith("packages/ffmpeg/native/"):
            if path in FFMPEG_WINDOWS_EXCLUDED_NATIVE:
                return False
            if (
                path.count("/") == 3
                and path.startswith("packages/ffmpeg/native/pion_ffmpeg_driver_")
                and path.endswith(".c")
            ):
                return False
            return True
        if path.startswith("packages/ffmpeg_devices/native/"):
            if path.count("/") == 3 and "_mac." in path.rsplit("/", 1)[1]:
                return False
            return True
        return False
    if scope == "ffmpeg-oldest":
        return (
            path in (".github/workflows/ffmpeg-oldest.yml", "scripts/main_reuse.py")
            or path.startswith("packages/ffmpeg/native/")
        )
    if scope == "aio-kernels":
        return (
            path in (
                ".github/workflows/aio-kernels.yml",
                "packages/aio/bench/rt.c",
                "scripts/aio-kernels.sh",
                "scripts/aio-models.sh",
                "scripts/c-suite.sh",
                "scripts/ci-apt.sh",
                "scripts/main_reuse.py",
            )
            or path.startswith("packages/aio/native/")
        )
    if scope == "whisper":
        return (
            path in (
                ".github/workflows/whisper.yml",
                "scripts/main_reuse.py",
                "pion.lock",
                "pion.toml",
            )
            or path.startswith("packages/whisper/")
            or _in_ffmpeg_text_pkg(path)
        )
    if scope == "seep-blind-interop":
        if path in (
            ".github/workflows/seep-blind-interop.yml",
            "scripts/main_reuse.py",
            "pion.lock",
            "pion.toml",
        ):
            return True
        if path.startswith("scripts/seep-blind-interop") and path.count("/") == 1:
            return True
        return path.startswith((
            "packages/seep_blind_host/",
            "packages/seep_runtime/",
            "packages/sqlite/",
            "packages/fs_ops/",
            "packages/netwatch/",
            "packages/udp/",
        ))
    raise ValueError(f"unknown scope: {scope}")


def scope_tree_hash(scope, rev="HEAD"):
    """Compute a deterministic SHA-256 over git ls-tree entries in scope."""
    in_scope(scope, "")  # validate scope name even if repo is empty
    raw = subprocess.check_output(["git", "ls-tree", "-r", "-z", rev], timeout=20)
    matched = []
    for entry in raw.split(b"\0"):
        if not entry:
            continue
        _, path_bytes = entry.split(b"\t", 1)
        path = path_bytes.decode("utf-8", "surrogateescape")
        if in_scope(scope, path):
            matched.append((path_bytes, entry))
    matched.sort(key=lambda item: item[0])
    digest = hashlib.sha256()
    for _, entry in matched:
        digest.update(entry)
        digest.update(b"\0")
    return digest.hexdigest()


def api(path):
    return subprocess.check_output(
        ["gh", "api", f"repos/{os.environ['GITHUB_REPOSITORY']}/{path}"], timeout=6)


def first_success(item, sha):
    return (item["head_sha"] == sha and type(item["run_attempt"]) is int
            and item["run_attempt"] == 1 and item["status"] == "completed"
            and item["conclusion"] == "success")


def _parse_ts(value):
    return datetime.fromisoformat(value.replace("Z", "+00:00"))


def _fresh(seen, now, window=CACHE_FRESH):
    return seen is not None and timedelta() <= now - seen < window


def _resolve_pr_base(env):
    """Return a local git ref for the PR base commit, or None to fail open."""
    if subprocess.run(
        ["git", "rev-parse", "--verify", "-q", "HEAD^2"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10,
    ).returncode == 0:
        return "HEAD^1"
    base_sha = env.get("PR_BASE_SHA", "")
    if not HEX40.fullmatch(base_sha):
        return None
    if subprocess.run(
        ["git", "fetch", "--no-tags", "--depth=1", "--filter=blob:none", "origin", base_sha],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=20,
    ).returncode != 0:
        return None
    return "FETCH_HEAD"


def _parent_sha():
    res = subprocess.run(
        ["git", "rev-parse", "--verify", "-q", "HEAD~1"],
        capture_output=True, text=True, timeout=10,
    )
    sha = res.stdout.strip()
    if res.returncode == 0 and HEX40.fullmatch(sha):
        return sha
    return None


def _diff_names(base, paths):
    return subprocess.check_output(
        ["git", "diff", "--name-only", base, "HEAD", "--", *paths],
        text=True, timeout=20,
    ).strip()


def _has_macos_label(env, fetch):
    """Return True if PR carries ci:macos label (or if state cannot be verified)."""
    if env.get("PR_FORCE_MACOS") == "true":
        return True
    pr_number = env.get("PR_NUMBER", "")
    if not re.fullmatch("[1-9][0-9]*", pr_number):
        print("missing PR_NUMBER; keep macOS running")
        return True
    try:
        pr = json.loads(fetch(f"pulls/{pr_number}"))
        labels = pr["labels"]
        if not isinstance(labels, list):
            raise TypeError("labels is not a list")
        return any(isinstance(label, dict) and label.get("name") == "ci:macos" for label in labels)
    except Exception as error:
        print(f"failed to check ci:macos label ({type(error).__name__}); keep macOS running")
        return True


def _load_main_caches(fetch, now):
    """Read main caches across created_at and last_accessed_at pages."""
    caches = {}
    accessed = {}
    for order in ("created_at", "last_accessed_at"):
        path = f"actions/caches?ref={MAIN}&sort={order}&direction=desc&per_page=100"
        page = json.loads(fetch(path))
        if type(page["total_count"]) is not int or min(100, page["total_count"]) != len(page["actions_caches"]):
            print("incomplete cache page")
            return None, None
        for c in page["actions_caches"]:
            if c["key"].startswith("c-suite-passed-") != (order == "created_at"):
                continue
            created = _parse_ts(c["created_at"])
            seen = _parse_ts(c[order])
            last_accessed = _parse_ts(c["last_accessed_at"])
            if c["ref"] != MAIN or type(c["size_in_bytes"]) is not int or c["size_in_bytes"] <= 0:
                print("invalid main cache entry")
                return None, None
            if now - CACHE_SEEN < seen <= now and created <= now:
                caches[c["key"]] = created
                accessed[c["key"]] = last_accessed
    # Main can hold >100 caches across all families, pushing an unchanged OS's newest C pass
    # past the global created_at page; look up any missing OS prefix directly so neither Path A
    # nor Path B loses track of warm C-suite passes.
    for platform, prefix in C_PASS_PREFIX.items():
        if any(k.startswith(prefix) for k in caches):
            continue
        path = f"actions/caches?ref={MAIN}&key={prefix}&sort=created_at&direction=desc&per_page=10"
        page = json.loads(fetch(path))
        if type(page["total_count"]) is not int or min(10, page["total_count"]) != len(page["actions_caches"]):
            print("incomplete cache page")
            return None, None
        entries = []
        for c in page["actions_caches"]:
            if not c["key"].startswith(prefix):
                continue
            created = _parse_ts(c["created_at"])
            last_accessed = _parse_ts(c["last_accessed_at"])
            if c["ref"] != MAIN or type(c["size_in_bytes"]) is not int or c["size_in_bytes"] <= 0:
                print("invalid main cache entry")
                return None, None
            if now - CACHE_SEEN < created <= now:
                entries.append((c["key"], created, last_accessed))
        entries.sort(key=lambda item: item[1], reverse=True)
        for key, created, last_accessed in entries:
            caches[key] = created
            accessed[key] = last_accessed
    return caches, accessed


def _read_web_version():
    with open("packages/ffmpeg/web/package.json", encoding="utf-8") as f:
        return json.load(f)["version"]


def _has_fresh_main_cache(fetch, now, key, window=CACHE_FRESH):
    """Return True if exact key exists on main and was accessed within window."""
    if not key or not CACHE_KEY_RE.fullmatch(key):
        return False
    path = f"actions/caches?ref={MAIN}&key={key}&sort=last_accessed_at&direction=desc&per_page=10"
    page = json.loads(fetch(path))
    if type(page["total_count"]) is not int or min(10, page["total_count"]) != len(page["actions_caches"]):
        return False
    for c in page["actions_caches"]:
        if c["key"] != key or c["ref"] != MAIN:
            continue
        if type(c["size_in_bytes"]) is not int or c["size_in_bytes"] <= 0:
            continue
        last_accessed = _parse_ts(c["last_accessed_at"])
        created = _parse_ts(c["created_at"])
        if created <= now and _fresh(last_accessed, now, window):
            return True
    return False


def _baseline_caches_fresh(platform, rev, caches, accessed, now):
    if platform == "windows":
        return any(
            k.startswith(C_PASS_PREFIX["windows"]) and _fresh(seen, now)
            for k, seen in accessed.items()
        )
    if platform == "macos":
        prebuilt_key = f"pionc-prebuilt-macOS-ARM64-{rev}-v1"
        if prebuilt_key not in caches or not _fresh(accessed.get(prebuilt_key), now):
            return False
        if not any(k.startswith(C_PASS_PREFIX["macos"]) and _fresh(seen, now)
                   for k, seen in accessed.items()):
            return False
        prebuilt_created = caches[prebuilt_key]
        for k, seen in accessed.items():
            match = CAS_MACOS_RE.fullmatch(k)
            if not match or not _fresh(seen, now):
                continue
            if k not in caches or caches[k] < prebuilt_created:
                continue
            git_key = f"pion-native-git-darwin-arm64-{match[1]}"
            if _fresh(accessed.get(git_key), now):
                return True
        return False
    return False


def _parent_run_allows_skip(parent_sha, candidates, repo, fetch):
    """Return subset of candidates proven clean or validly skipped on HEAD~1."""
    if not candidates:
        return set()
    data = listing(
        fetch(f"actions/workflows/ci.yml/runs?event=push&branch=main&head_sha={parent_sha}"),
        "workflow_runs",
    )
    runs = [
        r for r in data
        if r.get("event") == "push"
        and r.get("head_branch") == "main"
        and r.get("head_repository", {}).get("full_name") == repo
        and r.get("path") == ".github/workflows/ci.yml"
        and r.get("head_sha") == parent_sha
    ]
    if not runs:
        print("no push ci.yml run on main for HEAD~1")
        return set()
    latest = max(runs, key=lambda r: (r.get("created_at", ""), r["id"]))
    if latest.get("status") != "completed" or latest.get("conclusion") != "success":
        print("HEAD~1 ci.yml run is not completed successfully")
        return set()
    attempt = latest.get("run_attempt")
    if type(attempt) is not int or attempt < 1:
        print("invalid run_attempt for HEAD~1 ci.yml run")
        return set()
    jobs = listing(fetch(f"actions/runs/{latest['id']}/attempts/{attempt}/jobs"), "jobs")
    reuse_jobs = [j for j in jobs if j["name"] == "main-reuse"]
    reuse_ok = (
        len(reuse_jobs) == 1
        and reuse_jobs[0]["head_sha"] == parent_sha
        and reuse_jobs[0]["run_attempt"] == attempt
        and reuse_jobs[0]["status"] == "completed"
        and reuse_jobs[0]["conclusion"] == "success"
    )
    allowed = set()
    for platform in candidates:
        matches = [j for j in jobs if j["name"] == JOBS[platform]]
        if len(matches) != 1:
            print(platform, "no unique HEAD~1 job")
            continue
        job = matches[0]
        if (job["head_sha"] != parent_sha or job["run_attempt"] != attempt
                or job["status"] != "completed"):
            print(platform, "HEAD~1 job not completed")
            continue
        if job["conclusion"] == "success":
            allowed.add(platform)
        elif job["conclusion"] == "skipped" and reuse_ok:
            allowed.add(platform)
        else:
            print(platform, "HEAD~1 job conclusion does not allow skip:", job["conclusion"])
    return allowed


def _compute_c_passes_key(prefix, files_map):
    """Mirror `grep -r . . | LC_ALL=C sort | shasum -a 256 | cut -c 1-16`."""
    lines = []
    for name, data in files_map.items():
        text = data.decode("ascii")
        for line in text.splitlines():
            if line:
                lines.append(f"./{name}:{line}")
    if not lines:
        raise ValueError("empty C pass records")
    lines.sort()
    payload = ("\n".join(lines) + "\n").encode("ascii")
    return prefix + hashlib.sha256(payload).hexdigest()[:16]


def _extract_and_verify_passed_tar(tar_bytes, expected_key, prefix, dest_dir):
    """Strictly verify a passed.tar archive and atomically stage it to dest_dir."""
    if not re.fullmatch(prefix + r"[0-9a-f]{16}", expected_key):
        raise ValueError("invalid expected C pass key")
    if not 0 < len(tar_bytes) <= MAX_PASSED_TAR_BYTES:
        raise ValueError("invalid passed.tar size")
    files_map = {}
    with tarfile.open(fileobj=io.BytesIO(tar_bytes), mode="r:") as tf:
        for member in tf.getmembers():
            raw_name = member.name
            if raw_name.startswith("./"):
                name = raw_name[2:]
            else:
                name = raw_name
            if name in ("", ".") and member.isdir():
                continue
            if not member.isfile():
                raise ValueError(f"disallowed tar member type: {raw_name}")
            if (
                not name
                or "/" in name
                or "\\" in name
                or "\x00" in name
                or ".." in name
                or not PASS_NAME_RE.fullmatch(name)
            ):
                raise ValueError(f"disallowed tar member name: {raw_name}")
            if name in files_map:
                raise ValueError(f"duplicate tar member: {name}")
            if len(files_map) >= MAX_PASSED_FILES:
                raise ValueError("too many C pass files")
            if not 0 < member.size <= MAX_PASSED_FILE_BYTES:
                raise ValueError(f"invalid C pass file size: {name}")
            stream = tf.extractfile(member)
            if stream is None:
                raise ValueError(f"unreadable tar member: {name}")
            data = stream.read(MAX_PASSED_FILE_BYTES + 1)
            if len(data) != member.size:
                raise ValueError(f"size mismatch in tar member: {name}")
            if any(not (b == 0x0A or 0x20 <= b <= 0x7E) for b in data):
                raise ValueError(f"disallowed byte in C pass file: {name}")
            files_map[name] = data
    if not files_map:
        raise ValueError("no C pass files in passed.tar")
    computed = _compute_c_passes_key(prefix, files_map)
    if computed != expected_key:
        raise ValueError(f"C pass key mismatch: {computed} != {expected_key}")
    parent = os.path.dirname(os.path.abspath(dest_dir))
    os.makedirs(parent, exist_ok=True)
    tmp_dir = tempfile.mkdtemp(prefix=".c-pass-stage.", dir=parent)
    try:
        os.chmod(tmp_dir, 0o755)
        for name, data in files_map.items():
            out_path = os.path.join(tmp_dir, name)
            with open(out_path, "wb") as f:
                f.write(data)
            os.chmod(out_path, 0o644)
        if os.path.exists(dest_dir):
            shutil.rmtree(dest_dir)
        os.replace(tmp_dir, dest_dir)
    except Exception:
        shutil.rmtree(tmp_dir, ignore_errors=True)
        raise


def _check_warm(platform, proof, tree, rev, deb, caches, now, scope_hash=None):
    """Return ('warm' | 'stage_c_pass' | 'cold', passed_key_or_none)."""
    # The PR packs these alongside passed.tar. In particular, a new C pass
    # changes the final key: on main, macos/windows may stage passed.tar into
    # the main cache on Ubuntu before skipping; linux also requires cc cache.
    lines = proof.splitlines()
    if platform == "linux":
        # The last line names the compiled C that the PR ended with (scripts/ci-cc.sh). What it had to compile is stored by
        # a run of main alone.
        cc = lines.pop() if lines else ""
        if not CC_KEY.fullmatch(cc) or cc not in caches:
            print(platform, "main has not stored all of the compiled C")
            return "cold", None
    if len(lines) == 4:
        tested, passed, cas, git = lines
        if tested != tree:
            print(platform, "tested tree differs from main")
            return "cold", None
    elif len(lines) == 5:
        tested, passed, cas, git, tested_scope = lines
        if not HEX40.fullmatch(tested) or not HEX64.fullmatch(tested_scope):
            print(platform, "invalid scoped reuse proof")
            return "cold", None
        if tested_scope != scope_hash:
            print(platform, "tested scope differs from main")
            return "cold", None
    else:
        print(platform, "invalid reuse.txt line count")
        return "cold", None
    system = JOBS[platform].split()[0]
    prefix = C_PASS_PREFIX[platform]
    if not re.fullmatch(prefix + "[0-9a-f]{16}", passed):
        print(platform, "invalid C pass key")
        return "cold", None
    c_pass_warm = next((k for k in caches if k.startswith(prefix)), None) == passed
    if platform == "windows":
        if c_pass_warm:
            return "warm", passed
        print(platform, "newest C pass cache missing or different")
        return "stage_c_pass", passed
    if platform == "linux":
        if not c_pass_warm:
            print(platform, "newest C pass cache missing or different")
            return "cold", None
        if not deb.startswith("apt-v1-") or deb not in caches:
            print(platform, "apt cache unavailable")
            return "cold", None
    arch, target = ("X64", "linux-x64") if platform == "linux" else ("ARM64", "darwin-arm64")
    bucket = now.strftime("%Y-%m-%d")
    match = re.fullmatch(f"pion-native-cas-{platform}-{target}-[0-9a-f]{{16}}-"
                         f"[0-9a-f]{{16}}-([0-9a-f]{{16}})-{bucket}", cas)
    ready = (bool(match) and cas in caches and git in caches
             and git == f"pion-native-git-{target}-{match[1]}"
             and f"pionc-prebuilt-{system}-{arch}-{rev}-v1" in caches
             and timedelta() <= now - caches[cas] < timedelta(hours=24))
    if not ready:
        print(platform, "toolchain, git cache or current CAS bucket missing or stale")
        return "cold", None
    if c_pass_warm:
        return "warm", passed
    print(platform, "newest C pass cache missing or different")
    return "stage_c_pass", passed


def warm(platform, proof, tree, rev, deb, caches, now, scope_hash=None):
    return _check_warm(platform, proof, tree, rev, deb, caches, now, scope_hash)[0] == "warm"


def listing(body, key):
    data = json.loads(body)
    if type(data["total_count"]) is not int or data["total_count"] != len(data[key]):
        raise ValueError("incomplete list")
    return data[key]


def _decide_pr(env, fetch, resolve_base, scope_fn):
    base = resolve_base(env)
    if not base:
        print("cannot resolve PR base; run all jobs")
        return set()
    skip = set()
    for platform in ("macos", "windows"):
        scope = f"ci-{platform}"
        if scope_fn(scope, "HEAD") != scope_fn(scope, base):
            continue
        if platform == "macos" and _has_macos_label(env, fetch):
            print("macos forced by ci:macos label")
            continue
        skip.add(platform)
    return skip


def _find_merged_pr_run(env, workflow_file, fetch):
    """Validate unique merged same-repo PR and its unique first-attempt workflow run."""
    repo, sha = env["GITHUB_REPOSITORY"], env["GITHUB_SHA"]
    prs = json.loads(fetch(f"commits/{sha}/pulls"))
    matches = [p for p in prs if p["merge_commit_sha"] == sha and p["merged_at"]
               and p["base"]["ref"] == "main" and p["head"]["repo"]["full_name"] == repo]
    if len(matches) != 1:
        print("no unique merged same-repository PR")
        return None, None
    pr = matches[0]
    head = pr["head"]["sha"]
    if not HEX40.fullmatch(head):
        print("invalid PR head")
        return None, None
    runs = fetch(f"actions/workflows/{workflow_file}/runs?event=pull_request&head_sha={head}")
    candidates = listing(runs, "workflow_runs")
    if len(candidates) != 1:
        print("no unique PR workflow run for head")
        return None, None
    run = candidates[0]
    if not (run["event"] == "pull_request"
            and run["path"] == f".github/workflows/{workflow_file}" and first_success(run, head)
            and run["head_repository"]["full_name"] == repo
            and run["head_commit"]["id"] == head):
        print("PR workflow identity or first attempt did not match")
        return None, None
    return pr, run


def _read_artifact_entries(artifacts, label, fetch, need_tar=False):
    files = [a for a in artifacts if a["name"] == label and a["expired"] is False]
    if len(files) != 1 or not 0 < files[0]["size_in_bytes"] <= MAX_PASSED_TAR_BYTES:
        return None, None
    # Read only bounded entries in memory; passed.tar is separately validated before staging.
    with zipfile.ZipFile(io.BytesIO(fetch(f"actions/artifacts/{files[0]['id']}/zip"))) as z:
        if z.namelist().count("reuse.txt") != 1 or z.getinfo("reuse.txt").file_size > 512:
            return None, None
        proof = z.read("reuse.txt").decode("ascii")
        tar_bytes = None
        if need_tar:
            if z.namelist().count("passed.tar") != 1:
                return proof, None
            info = z.getinfo("passed.tar")
            if 0 < info.file_size <= MAX_PASSED_TAR_BYTES:
                tar_bytes = z.read("passed.tar")
        return proof, tar_bytes


def _read_artifact_proof(artifacts, label, fetch):
    return _read_artifact_entries(artifacts, label, fetch, need_tar=False)[0]


def _read_passed_tar_artifact(artifacts, label, fetch):
    files = [a for a in artifacts if a["name"] == label and a["expired"] is False]
    if len(files) != 1 or not 0 < files[0]["size_in_bytes"] <= MAX_PASSED_TAR_BYTES:
        return None
    with zipfile.ZipFile(io.BytesIO(fetch(f"actions/artifacts/{files[0]['id']}/zip"))) as z:
        if z.namelist().count("passed.tar") != 1:
            return None
        info = z.getinfo("passed.tar")
        if not 0 < info.file_size <= MAX_PASSED_TAR_BYTES:
            return None
        return z.read("passed.tar")


def _pr_run_matches(run, workflow_file, repo, head):
    return (run["event"] == "pull_request"
            and run["path"] == f".github/workflows/{workflow_file}"
            and first_success(run, head)
            and run["head_repository"]["full_name"] == repo
            and run["head_commit"]["id"] == head)


def decide_with_staging(env, tree, fetch, now, resolve_base=_resolve_pr_base,
                        scope_fn=scope_tree_hash, parent_fn=_parent_sha, stage_dir=""):
    event = env["GITHUB_EVENT_NAME"]
    if event == "pull_request":
        return _decide_pr(env, fetch, resolve_base, scope_fn), {}
    if event != "push" or env["GITHUB_REF"] != MAIN:
        print("not a main push")
        return set(), {}
    sha = env["GITHUB_SHA"]
    if not all(HEX40.fullmatch(value) for value in (sha, tree, env["PION_REV"])):
        print("invalid revision")
        return set(), {}
    caches, accessed = _load_main_caches(fetch, now)
    if caches is None:
        return set(), {}

    skip = set()
    # Path A: skip macos/windows when unchanged relative to HEAD~1 and baseline caches are warm.
    try:
        parent = parent_fn()
        if parent:
            candidates = []
            for platform in ("macos", "windows"):
                scope = f"ci-{platform}"
                if scope_fn(scope, "HEAD") != scope_fn(scope, parent):
                    continue
                if not _baseline_caches_fresh(platform, env["PION_REV"], caches, accessed, now):
                    print(platform, "HEAD~1 baseline caches missing or stale")
                    continue
                candidates.append(platform)
            skip.update(_parent_run_allows_skip(parent, candidates, env["GITHUB_REPOSITORY"], fetch))
    except Exception as error:
        print(f"HEAD~1 skip check failed ({type(error).__name__}); falling back to PR reuse")

    remaining = [platform for platform in JOBS if platform not in skip]
    if not remaining:
        return skip, {}

    # Path B: reuse a merged PR's verified artifacts and warm caches.
    pr, run = _find_merged_pr_run(env, "ci.yml", fetch)
    if pr is None:
        return skip, {}
    head = pr["head"]["sha"]
    base = f"actions/runs/{run['id']}"
    jobs = listing(fetch(base + "/attempts/1/jobs"), "jobs")
    artifacts = listing(fetch(base + "/artifacts"), "artifacts")
    staged = {}
    for platform in remaining:
        name = JOBS[platform]
        matches = [j for j in jobs if j["name"] == name]
        if len(matches) != 1 or not first_success(matches[0], head):
            print(platform, "no unique successful first-attempt job")
            continue
        os_name = name.split()[0]
        label = f"c-suite-passed-pr{pr['number']}-{os_name}"
        want_tar = bool(stage_dir) and platform in STAGEABLE_PLATFORMS
        proof, tar_bytes = _read_artifact_entries(artifacts, label, fetch, need_tar=want_tar)
        if proof is None:
            print(platform, "missing or invalid PR artifact")
            continue
        current_scope = scope_fn(f"ci-{platform}", "HEAD")
        status, passed_key = _check_warm(
            platform, proof, tree, env["PION_REV"], env["DEB_KEY"], caches, now, current_scope,
        )
        if status == "warm":
            skip.add(platform)
        elif status == "stage_c_pass" and want_tar:
            dest = os.path.join(stage_dir, platform)
            try:
                if tar_bytes is None:
                    raise ValueError("missing passed.tar in artifact")
                prefix = C_PASS_PREFIX[platform]
                _extract_and_verify_passed_tar(tar_bytes, passed_key, prefix, dest)
                staged[platform] = passed_key
                print(platform, f"staged C pass cache {passed_key}")
            except Exception as error:
                shutil.rmtree(dest, ignore_errors=True)
                print(platform, f"failed to stage C pass cache ({type(error).__name__}: {error})")
    if staged:
        try:
            final_run = json.loads(fetch(base))
            if not _pr_run_matches(final_run, "ci.yml", env["GITHUB_REPOSITORY"], head):
                print("PR workflow run changed during verification; dropping staged caches")
                for platform in staged:
                    shutil.rmtree(os.path.join(stage_dir, platform), ignore_errors=True)
                staged = {}
        except Exception as error:
            print(f"failed to re-verify PR workflow run ({type(error).__name__}); dropping staged caches")
            for platform in staged:
                shutil.rmtree(os.path.join(stage_dir, platform), ignore_errors=True)
            staged = {}
    return skip, staged


def decide(env, tree, fetch, now, resolve_base=_resolve_pr_base,
           scope_fn=scope_tree_hash, parent_fn=_parent_sha):
    return decide_with_staging(
        env, tree, fetch, now, resolve_base=resolve_base, scope_fn=scope_fn, parent_fn=parent_fn,
    )[0]


def _check_ffmpeg_macos_caches_warm(fetch, now, rev, passed, cas, git):
    """Return 'warm' | 'stage_c_pass' | 'cold' for ffmpeg-macos main caches."""
    if not HEX40.fullmatch(rev):
        print("ffmpeg-macos invalid PION_REV")
        return "cold"
    if not re.fullmatch(FFMPEG_MACOS_C_PASS_PREFIX + "[0-9a-f]{16}", passed):
        print("ffmpeg-macos invalid C pass key")
        return "cold"
    bucket = now.strftime("%Y-%m-%d")
    match = re.fullmatch(CAS_FFMPEG_MACOS_FMT.format(bucket=bucket), cas)
    if not match or git != f"pion-native-git-darwin-arm64-{match[1]}":
        print("ffmpeg-macos invalid or wrong-bucket CAS/git key")
        return "cold"

    cas_page = json.loads(fetch(
        f"actions/caches?ref={MAIN}&key={cas}&sort=last_accessed_at&direction=desc&per_page=10"
    ))
    if type(cas_page["total_count"]) is not int or min(10, cas_page["total_count"]) != len(cas_page["actions_caches"]):
        print("ffmpeg-macos incomplete CAS cache page")
        return "cold"
    cas_warm = False
    for c in cas_page["actions_caches"]:
        if c["key"] != cas or c["ref"] != MAIN:
            continue
        if type(c["size_in_bytes"]) is not int or c["size_in_bytes"] <= 0:
            continue
        created = _parse_ts(c["created_at"])
        accessed = _parse_ts(c["last_accessed_at"])
        if timedelta() <= now - created < timedelta(hours=24) and _fresh(accessed, now, CACHE_SEEN):
            cas_warm = True
            break
    if not cas_warm:
        print("ffmpeg-macos current 24h CAS bucket missing or stale")
        return "cold"

    prebuilt = f"pionc-prebuilt-macOS-ARM64-{rev}-v1"
    if not _has_fresh_main_cache(fetch, now, git, window=CACHE_FRESH):
        print("ffmpeg-macos git cache missing or stale")
        return "cold"
    if not _has_fresh_main_cache(fetch, now, prebuilt, window=CACHE_FRESH):
        print("ffmpeg-macos prebuilt toolchain cache missing or stale")
        return "cold"

    c_page = json.loads(fetch(
        f"actions/caches?ref={MAIN}&key={FFMPEG_MACOS_C_PASS_PREFIX}"
        "&sort=created_at&direction=desc&per_page=10"
    ))
    if type(c_page["total_count"]) is not int or min(10, c_page["total_count"]) != len(c_page["actions_caches"]):
        print("ffmpeg-macos incomplete C pass cache page")
        return "cold"
    c_entries = [c for c in c_page["actions_caches"] if c["key"].startswith(FFMPEG_MACOS_C_PASS_PREFIX)]
    if not c_entries:
        print("ffmpeg-macos newest C pass cache missing")
        return "stage_c_pass"
    newest = max(c_entries, key=lambda c: _parse_ts(c["created_at"]))
    c_created = _parse_ts(newest["created_at"])
    c_accessed = _parse_ts(newest["last_accessed_at"])
    if (
        newest["key"] != passed
        or newest["ref"] != MAIN
        or type(newest["size_in_bytes"]) is not int
        or newest["size_in_bytes"] <= 0
        or not (now - CACHE_SEEN < c_created <= now)
        or not _fresh(c_accessed, now, CACHE_FRESH)
    ):
        print("ffmpeg-macos newest C pass cache missing, stale or different")
        return "stage_c_pass"
    return "warm"


def _ffmpeg_macos_caches_warm(fetch, now, rev, passed, cas, git):
    return _check_ffmpeg_macos_caches_warm(fetch, now, rev, passed, cas, git) == "warm"


def decide_ffmpeg_macos_reuse_with_staging(env, fetch, now, scope_fn=scope_tree_hash, stage_dir=""):
    """Return (skip_bool, staged_c_pass_key_or_none) for a main push of ffmpeg-macos."""
    if env["GITHUB_EVENT_NAME"] != "push" or env["GITHUB_REF"] != MAIN:
        print("not a main push")
        return False, None
    if env.get("GITHUB_RUN_ATTEMPT", "1") != "1":
        print("not a first attempt")
        return False, None
    if not HEX40.fullmatch(env["GITHUB_SHA"]):
        print("invalid revision")
        return False, None
    rev = env.get("PION_REV", "")
    if not HEX40.fullmatch(rev):
        print("invalid PION_REV")
        return False, None
    pr, run = _find_merged_pr_run(env, "ffmpeg-macos.yml", fetch)
    if pr is None:
        return False, None
    head = pr["head"]["sha"]
    base = f"actions/runs/{run['id']}"
    jobs = listing(fetch(base + "/attempts/1/jobs"), "jobs")
    matches = [j for j in jobs if j["name"] == "FFmpeg on macOS ARM64"]
    if len(matches) != 1 or not first_success(matches[0], head):
        print("ffmpeg-macos no unique successful first-attempt job")
        return False, None
    artifacts = listing(fetch(base + "/artifacts"), "artifacts")
    proof = _read_artifact_proof(artifacts, f"reuse-ffmpeg-macos-pr{pr['number']}", fetch)
    if proof is None:
        print("ffmpeg-macos missing or invalid PR artifact")
        return False, None
    lines = proof.splitlines()
    if len(lines) != 5:
        print("ffmpeg-macos invalid reuse.txt line count")
        return False, None
    tested_tree, passed, cas, git, tested_scope = lines
    if not HEX40.fullmatch(tested_tree) or not HEX64.fullmatch(tested_scope):
        print("ffmpeg-macos invalid scoped reuse proof")
        return False, None
    if tested_scope != scope_fn("ffmpeg-macos", "HEAD"):
        print("ffmpeg-macos tested scope differs from main")
        return False, None
    cache_status = _check_ffmpeg_macos_caches_warm(fetch, now, rev, passed, cas, git)
    if cache_status == "cold":
        return False, None
    staged_key = None
    if cache_status == "stage_c_pass":
        if not stage_dir:
            return False, None
        dest = os.path.join(stage_dir, "ffmpeg-macos")
        try:
            tar_bytes = _read_passed_tar_artifact(
                artifacts, f"ffmpeg-macos-c-passed-pr{pr['number']}-macOS", fetch,
            )
            if tar_bytes is None:
                raise ValueError("missing or invalid C pass artifact")
            _extract_and_verify_passed_tar(tar_bytes, passed, FFMPEG_MACOS_C_PASS_PREFIX, dest)
            staged_key = passed
            print(f"ffmpeg-macos staged C pass cache {passed}")
        except Exception as error:
            shutil.rmtree(dest, ignore_errors=True)
            print(f"ffmpeg-macos failed to stage C pass cache ({type(error).__name__}: {error})")
            return False, None
    final_run = json.loads(fetch(base))
    if not _pr_run_matches(final_run, "ffmpeg-macos.yml", env["GITHUB_REPOSITORY"], head):
        if staged_key:
            shutil.rmtree(os.path.join(stage_dir, "ffmpeg-macos"), ignore_errors=True)
        print("ffmpeg-macos PR workflow run changed during verification")
        return False, None
    if staged_key:
        return False, staged_key
    return True, None


def decide_ffmpeg_macos_reuse(env, fetch, now, scope_fn=scope_tree_hash):
    return decide_ffmpeg_macos_reuse_with_staging(env, fetch, now, scope_fn=scope_fn)[0]


def decide_workflow_reuse(env, workflow_file, job_name, artifact_fmt, scope, fetch,
                          scope_fn=scope_tree_hash):
    """Return True if a main push can reuse the merged PR's verified run."""
    if env["GITHUB_EVENT_NAME"] != "push" or env["GITHUB_REF"] != MAIN:
        print("not a main push")
        return False
    if not HEX40.fullmatch(env["GITHUB_SHA"]):
        print("invalid revision")
        return False
    pr, run = _find_merged_pr_run(env, workflow_file, fetch)
    if pr is None:
        return False
    head = pr["head"]["sha"]
    base = f"actions/runs/{run['id']}"
    jobs = listing(fetch(base + "/attempts/1/jobs"), "jobs")
    matches = [j for j in jobs if j["name"] == job_name]
    if len(matches) != 1 or not first_success(matches[0], head):
        print(scope, "no unique successful first-attempt job")
        return False
    artifacts = listing(fetch(base + "/artifacts"), "artifacts")
    label = artifact_fmt.format(number=pr["number"])
    proof = _read_artifact_proof(artifacts, label, fetch)
    if proof is None:
        print(scope, "missing or invalid PR artifact")
        return False
    lines = proof.splitlines()
    if not lines or not HEX64.fullmatch(lines[0]):
        print(scope, "invalid reuse.txt")
        return False
    expected = scope_fn(scope, "HEAD")
    if lines[0] != expected:
        print(scope, "tested scope differs from main")
        return False
    return True


def decide_multi_job_workflow_reuse(env, workflow_file, jobs_and_artifacts, scope, fetch,
                                    scope_fn=scope_tree_hash):
    """Return True if a main push can reuse every job of a merged PR's verified run."""
    if env["GITHUB_EVENT_NAME"] != "push" or env["GITHUB_REF"] != MAIN:
        print("not a main push")
        return False
    if env.get("GITHUB_RUN_ATTEMPT", "1") != "1":
        print("not a first attempt")
        return False
    if not HEX40.fullmatch(env["GITHUB_SHA"]):
        print("invalid revision")
        return False
    if not jobs_and_artifacts:
        print(scope, "no jobs configured")
        return False
    pr, run = _find_merged_pr_run(env, workflow_file, fetch)
    if pr is None:
        return False
    head = pr["head"]["sha"]
    base = f"actions/runs/{run['id']}"
    jobs = listing(fetch(base + "/attempts/1/jobs"), "jobs")
    artifacts = listing(fetch(base + "/artifacts"), "artifacts")
    expected = scope_fn(scope, "HEAD")
    if not HEX64.fullmatch(expected):
        print(scope, "invalid expected scope hash")
        return False
    for job_name, artifact_fmt in jobs_and_artifacts:
        matches = [j for j in jobs if j["name"] == job_name]
        if len(matches) != 1 or not first_success(matches[0], head):
            print(scope, job_name, "no unique successful first-attempt job")
            return False
        label = artifact_fmt.format(number=pr["number"])
        proof = _read_artifact_proof(artifacts, label, fetch)
        if proof is None:
            print(scope, job_name, "missing or invalid PR artifact")
            return False
        lines = proof.splitlines()
        if len(lines) != 1 or not HEX64.fullmatch(lines[0]):
            print(scope, job_name, "invalid reuse.txt")
            return False
        if lines[0] != expected:
            print(scope, job_name, "tested scope differs from main")
            return False
    final_run = json.loads(fetch(base))
    if not (final_run["event"] == "pull_request"
            and final_run["path"] == f".github/workflows/{workflow_file}"
            and first_success(final_run, head)
            and final_run["head_repository"]["full_name"] == env["GITHUB_REPOSITORY"]
            and final_run["head_commit"]["id"] == head):
        print(scope, "PR workflow run changed during verification")
        return False
    return True


def decide_ffmpeg_oldest_reuse(env, fetch, scope_fn=scope_tree_hash):
    """Return True if a main push can reuse ffmpeg-oldest (debian:12 oldest + ubuntu between)."""
    if env["GITHUB_EVENT_NAME"] != "push" or env["GITHUB_REF"] != MAIN:
        print("not a main push")
        return False
    if env.get("GITHUB_RUN_ATTEMPT", "1") != "1":
        print("not a first attempt")
        return False
    if not HEX40.fullmatch(env["GITHUB_SHA"]):
        print("invalid revision")
        return False
    pr, run = _find_merged_pr_run(env, "ffmpeg-oldest.yml", fetch)
    if pr is None:
        return False
    head = pr["head"]["sha"]
    base = f"actions/runs/{run['id']}"
    jobs = listing(fetch(base + "/attempts/1/jobs"), "jobs")
    artifacts = listing(fetch(base + "/artifacts"), "artifacts")
    for job_name in ("FFmpeg 5.1", "FFmpeg 6.0 to 9.1, compiled only"):
        matches = [j for j in jobs if j["name"] == job_name]
        if len(matches) != 1 or not first_success(matches[0], head):
            print("ffmpeg-oldest", job_name, "no unique successful first-attempt job")
            return False
    oldest_proof = _read_artifact_proof(
        artifacts, f"reuse-ffmpeg-oldest-pr{pr['number']}-oldest", fetch,
    )
    between_proof = _read_artifact_proof(
        artifacts, f"reuse-ffmpeg-oldest-pr{pr['number']}-between", fetch,
    )
    if oldest_proof is None or between_proof is None:
        print("ffmpeg-oldest missing or invalid PR artifact")
        return False
    oldest_lines = oldest_proof.splitlines()
    between_lines = between_proof.splitlines()
    if len(oldest_lines) != 1 or not HEX40.fullmatch(oldest_lines[0]):
        print("ffmpeg-oldest invalid oldest reuse.txt")
        return False
    if (len(between_lines) != 2
            or not HEX40.fullmatch(between_lines[0])
            or not HEX64.fullmatch(between_lines[1])):
        print("ffmpeg-oldest invalid between reuse.txt")
        return False
    if oldest_lines[0] != between_lines[0]:
        print("ffmpeg-oldest oldest and between tested different commits")
        return False
    expected = scope_fn("ffmpeg-oldest", "HEAD")
    if not HEX64.fullmatch(expected) or between_lines[1] != expected:
        print("ffmpeg-oldest tested scope differs from main")
        return False
    final_run = json.loads(fetch(base))
    if not (final_run["event"] == "pull_request"
            and final_run["path"] == ".github/workflows/ffmpeg-oldest.yml"
            and first_success(final_run, head)
            and final_run["head_repository"]["full_name"] == env["GITHUB_REPOSITORY"]
            and final_run["head_commit"]["id"] == head):
        print("ffmpeg-oldest PR workflow run changed during verification")
        return False
    return True


def decide_ffmpeg_web(env, fetch, now, resolve_base=_resolve_pr_base,
                      scope_fn=scope_tree_hash, diff_fn=_diff_names,
                      version_fn=_read_web_version):
    """Return True if Safari must run for ffmpeg-web (fail-open True)."""
    event = env.get("GITHUB_EVENT_NAME", "")
    if event == "pull_request":
        base = resolve_base(env)
        if not base:
            print("cannot resolve PR base; run safari")
            return True
        changed = diff_fn(base, ("packages/ffmpeg/web", ".github/workflows/ffmpeg-web.yml"))
        if changed:
            print("ffmpeg-web PR touched web/ or workflow; run safari")
            return True
        if _has_macos_label(env, fetch):
            print("safari forced by ci:macos label")
            return True
        return False
    if event == "push" and env.get("GITHUB_REF") == MAIN:
        try:
            version = version_fn()
        except Exception as error:
            print(f"cannot read web package version ({type(error).__name__}); run safari")
            return True
        if not isinstance(version, str) or not VERSION_RE.fullmatch(version):
            print("invalid web package version; run safari")
            return True
        tag = f"ffmpeg_web-v{version}"
        try:
            release = json.loads(fetch(f"releases/tags/{tag}"))
        except Exception as error:
            print(f"release {tag} not confirmed ({type(error).__name__}); run safari")
            return True
        if not isinstance(release, dict) or release.get("tag_name") != tag:
            print(f"release {tag} missing; run safari")
            return True
        npm_key = env.get("NPM_CACHE_KEY", "")
        if not _has_fresh_main_cache(fetch, now, npm_key):
            print("npm cache missing or stale on main; run safari")
            return True
        reused = decide_workflow_reuse(
            env,
            "ffmpeg-web.yml",
            "The README in safari",
            "reuse-ffmpeg-web-pr{number}-safari",
            "ffmpeg-web",
            fetch,
            scope_fn=scope_fn,
        )
        return not reused
    print("other event; run safari")
    return True


def reuse_with_staging(env, tree, fetch=api, stage_dir=""):
    try:
        return decide_with_staging(
            env, tree, fetch, datetime.now(timezone.utc), stage_dir=stage_dir,
        )
    except Exception as error:
        print(f"Run all jobs: incomplete reuse evidence ({type(error).__name__})")
        if stage_dir:
            for platform in STAGEABLE_PLATFORMS:
                shutil.rmtree(os.path.join(stage_dir, platform), ignore_errors=True)
        return set(), {}


def reuse(env, tree, fetch=api):
    return reuse_with_staging(env, tree, fetch=fetch)[0]


def workflow_output(name, env, fetch=api, now=None):
    if now is None:
        now = datetime.now(timezone.utc)
    if name == "ffmpeg-macos":
        stage_dir = env.get("C_PASS_STAGE_DIR", "")
        if env.get("GITHUB_EVENT_NAME") != "push" or env.get("GITHUB_REF") != MAIN:
            stage_dir = ""
        try:
            skip, staged_key = decide_ffmpeg_macos_reuse_with_staging(
                env, fetch, now, stage_dir=stage_dir,
            )
        except Exception as error:
            print(f"Run macos: incomplete reuse evidence ({type(error).__name__})")
            if stage_dir:
                shutil.rmtree(os.path.join(stage_dir, "ffmpeg-macos"), ignore_errors=True)
            skip, staged_key = False, None
        if stage_dir:
            return [
                ("skip_macos", skip),
                ("stage_macos", bool(staged_key)),
                ("c_pass_key_macos", staged_key or ""),
            ]
        return [("skip_macos", skip)]
    if name == "ffmpeg-devices-macos":
        try:
            skip = decide_workflow_reuse(
                env, "ffmpeg-devices-macos.yml", "Screen and microphone through AVFoundation",
                "reuse-ffmpeg-devices-macos-pr{number}", "ffmpeg-devices-macos", fetch,
            )
        except Exception as error:
            print(f"Run devices-macos: incomplete reuse evidence ({type(error).__name__})")
            skip = False
        return [("skip_macos", skip)]
    if name == "ffmpeg-web":
        try:
            run_safari = decide_ffmpeg_web(env, fetch, now)
        except Exception as error:
            print(f"Run safari: incomplete reuse evidence ({type(error).__name__})")
            run_safari = True
        return [("run_safari", run_safari)]
    if name == "ffmpeg-text":
        try:
            skip = decide_multi_job_workflow_reuse(
                env, "ffmpeg-text.yml",
                [
                    (f"Subtitles on {os_name}", f"reuse-ffmpeg-text-pr{{number}}-{os_name}")
                    for os_name in ("ubuntu-latest", "macos-15", "macos-26", "windows-2022")
                ],
                "ffmpeg-text", fetch,
            )
        except Exception as error:
            print(f"Run ffmpeg-text: incomplete reuse evidence ({type(error).__name__})")
            skip = False
        return [("skip", skip)]
    if name == "ffmpeg-windows":
        try:
            skip = decide_multi_job_workflow_reuse(
                env, "ffmpeg-windows.yml",
                [
                    ("H.264 through Media Foundation", "reuse-ffmpeg-windows-pr{number}-h264"),
                    ("Screen through gdigrab", "reuse-ffmpeg-windows-pr{number}-devices"),
                ],
                "ffmpeg-windows", fetch,
            )
        except Exception as error:
            print(f"Run ffmpeg-windows: incomplete reuse evidence ({type(error).__name__})")
            skip = False
        return [("skip", skip)]
    if name == "ffmpeg-oldest":
        try:
            skip = decide_ffmpeg_oldest_reuse(env, fetch)
        except Exception as error:
            print(f"Run ffmpeg-oldest: incomplete reuse evidence ({type(error).__name__})")
            skip = False
        return [("skip", skip)]
    if name == "aio-kernels":
        try:
            skip = decide_multi_job_workflow_reuse(
                env, "aio-kernels.yml",
                [
                    ("Linux 5.4 to 6.12", "reuse-aio-kernels-pr{number}"),
                    ("Models and machine code", "reuse-aio-kernels-pr{number}-models"),
                    ("C suite", "reuse-aio-kernels-pr{number}-suite"),
                ],
                "aio-kernels", fetch,
            )
        except Exception as error:
            print(f"Run aio-kernels: incomplete reuse evidence ({type(error).__name__})")
            skip = False
        return [("skip", skip)]
    if name == "whisper":
        try:
            skip = decide_multi_job_workflow_reuse(
                env, "whisper.yml",
                [
                    (f"Hear on {target}", f"reuse-whisper-pr{{number}}-{target}")
                    for target in ("linux-x86_64", "linux-arm64", "macos-arm64", "windows-x86_64")
                ],
                "whisper", fetch,
            )
        except Exception as error:
            print(f"Run whisper: incomplete reuse evidence ({type(error).__name__})")
            skip = False
        return [("skip", skip)]
    if name == "seep-blind-interop":
        try:
            skip = decide_multi_job_workflow_reuse(
                env, "seep-blind-interop.yml",
                [("interop", "reuse-seep-blind-interop-pr{number}")],
                "seep-blind-interop", fetch,
            )
        except Exception as error:
            print(f"Run seep-blind-interop: incomplete reuse evidence ({type(error).__name__})")
            skip = False
        return [("skip", skip)]
    raise ValueError(f"unknown workflow: {name}")


def _write_outputs(pairs):
    with open(os.environ["GITHUB_OUTPUT"], "a") as output:
        for key, value in pairs:
            text = value if isinstance(value, str) else str(value).lower()
            print(f"{key}={text}")
            print(f"{key}={text}", file=output)


def main(argv):
    if len(argv) >= 2 and argv[0] == "--scope":
        if len(argv) > 3:
            raise SystemExit("usage: main_reuse.py --scope <scope> [rev]")
        rev = argv[2] if len(argv) == 3 else "HEAD"
        print(scope_tree_hash(argv[1], rev))
        return
    if len(argv) == 2 and argv[0] == "--workflow":
        _write_outputs(workflow_output(argv[1], os.environ))
        return
    if argv:
        raise SystemExit("usage: main_reuse.py [--scope <scope> [rev] | --workflow <name>]")
    tree = subprocess.check_output(["git", "rev-parse", "HEAD^{tree}"], text=True).strip()
    stage_dir = os.environ.get("C_PASS_STAGE_DIR", "")
    if os.environ.get("GITHUB_EVENT_NAME") != "push" or os.environ.get("GITHUB_REF") != MAIN:
        stage_dir = ""
    skip, staged = reuse_with_staging(os.environ, tree, stage_dir=stage_dir)
    outputs = [(f"skip_{platform}", platform in skip) for platform in JOBS]
    if stage_dir:
        for platform in ("macos", "windows"):
            key = staged.get(platform, "")
            outputs.append((f"stage_{platform}", bool(key)))
            outputs.append((f"c_pass_key_{platform}", key))
    _write_outputs(outputs)


if __name__ == "__main__":
    main(sys.argv[1:])
