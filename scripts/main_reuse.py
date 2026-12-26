"""Reuse only a tested tree whose main run has no caches to publish."""
import io
import json
import os
import re
import subprocess
import zipfile
from datetime import datetime, timedelta, timezone

MAIN = "refs/heads/main"
JOBS = {"linux": "Linux x86_64", "macos": "macOS ARM64", "windows": "Windows x86_64"}


def api(path):
    return subprocess.check_output(
        ["gh", "api", f"repos/{os.environ['GITHUB_REPOSITORY']}/{path}"], timeout=6)


def first_success(item, sha):
    return (item["head_sha"] == sha and type(item["run_attempt"]) is int
            and item["run_attempt"] == 1 and item["status"] == "completed"
            and item["conclusion"] == "success")


def warm(platform, proof, tree, rev, deb, caches, now):
    # The PR packs these alongside passed.tar. In particular, a new C pass
    # changes the final key: let main import and publish it as usual.
    tested, passed, cas, git = proof.splitlines()
    system = JOBS[platform].split()[0]
    prefix = f"c-suite-passed-v1-{system}-"
    if tested != tree:
        print(platform, "tested tree differs from main")
        return False
    if not re.fullmatch(prefix + "[0-9a-f]{16}", passed):
        print(platform, "invalid C pass key")
        return False
    if next((k for k in caches if k.startswith(prefix)), None) != passed:
        print(platform, "newest C pass cache missing or different")
        return False
    if platform == "windows":
        return True
    if platform == "linux" and (not deb.startswith("apt-v1-") or deb not in caches):
        print(platform, "apt cache unavailable")
        return False
    arch, target = ("X64", "linux-x64") if platform == "linux" else ("ARM64", "darwin-arm64")
    bucket = now.replace(hour=now.hour // 4 * 4).strftime("%Y-%m-%d-h%H")
    match = re.fullmatch(f"pion-native-cas-{platform}-{target}-[0-9a-f]{{16}}-"
                         f"[0-9a-f]{{16}}-([0-9a-f]{{16}})-{bucket}", cas)
    ready = (bool(match) and cas in caches and git in caches
             and git == f"pion-native-git-{target}-{match[1]}"
             and f"pionc-prebuilt-{system}-{arch}-{rev}-v1" in caches
             and timedelta() <= now - caches[cas] < timedelta(hours=4))
    if not ready:
        print(platform, "toolchain, git cache or current CAS bucket missing or stale")
    return ready


def listing(body, key):
    data = json.loads(body)
    if type(data["total_count"]) is not int or data["total_count"] != len(data[key]):
        raise ValueError("incomplete list")
    return data[key]


def decide(env, tree, fetch, now):
    if env["GITHUB_EVENT_NAME"] != "push" or env["GITHUB_REF"] != MAIN:
        print("not a main push")
        return set()
    repo, sha = env["GITHUB_REPOSITORY"], env["GITHUB_SHA"]
    if not all(re.fullmatch("[0-9a-f]{40}", value) for value in (sha, tree, env["PION_REV"])):
        print("invalid revision")
        return set()
    prs = json.loads(fetch(f"commits/{sha}/pulls"))
    matches = [p for p in prs if p["merge_commit_sha"] == sha and p["merged_at"]
               and p["base"]["ref"] == "main" and p["head"]["repo"]["full_name"] == repo]
    if len(matches) != 1:
        print("no unique merged same-repository PR")
        return set()
    pr = matches[0]
    head = pr["head"]["sha"]
    if not re.fullmatch("[0-9a-f]{40}", head):
        print("invalid PR head")
        return set()
    runs = fetch(f"actions/workflows/ci.yml/runs?event=pull_request&head_sha={head}")
    candidates = listing(runs, "workflow_runs")
    if len(candidates) != 1:
        print("no unique PR workflow run for head")
        return set()
    run = candidates[0]
    # The head identifies the PR run. Its jobs test refs/pull/N/merge,
    # so compare main with each actual checkout in warm(), not the head tree.
    if not (run["event"] == "pull_request"
            and run["path"] == ".github/workflows/ci.yml" and first_success(run, head)
            and run["head_repository"]["full_name"] == repo
            and run["head_commit"]["id"] == head):
        print("PR workflow identity or first attempt did not match")
        return set()
    base = f"actions/runs/{run['id']}"
    jobs = listing(fetch(base + "/attempts/1/jobs"), "jobs")
    artifacts = listing(fetch(base + "/artifacts"), "artifacts")
    # C restores take the newest key for the OS. Long-lived immutable
    # toolchains can fall off that page, so check recent accesses too.
    caches = {}
    for order in ("created_at", "last_accessed_at"):
        path = f"actions/caches?ref={MAIN}&sort={order}&direction=desc&per_page=100"
        page = json.loads(fetch(path))
        if type(page["total_count"]) is not int or min(100, page["total_count"]) != len(page["actions_caches"]):
            print("incomplete cache page")
            return set()
        for c in page["actions_caches"]:
            if c["key"].startswith("c-suite-passed-") != (order == "created_at"):
                continue
            created = datetime.fromisoformat(c["created_at"].replace("Z", "+00:00"))
            seen = datetime.fromisoformat(c[order].replace("Z", "+00:00"))
            if c["ref"] != MAIN or type(c["size_in_bytes"]) is not int or c["size_in_bytes"] <= 0:
                print("invalid main cache entry")
                return set()
            if now - timedelta(days=14) < seen <= now and created <= now:
                caches[c["key"]] = created
    skip = set()
    for platform, name in JOBS.items():
        matches = [j for j in jobs if j["name"] == name]
        if len(matches) != 1 or not first_success(matches[0], head):
            print(platform, "no unique successful first-attempt job")
            continue
        label = f"c-suite-passed-pr{pr['number']}-{name.split()[0]}"
        files = [a for a in artifacts if a["name"] == label and a["expired"] is False]
        if len(files) != 1 or not 0 < files[0]["size_in_bytes"] < 2**20:
            print(platform, "missing or invalid PR artifact")
            continue
        # Read only the small metadata entry, never extract or execute PR files.
        with zipfile.ZipFile(io.BytesIO(fetch(f"actions/artifacts/{files[0]['id']}/zip"))) as z:
            if z.namelist().count("reuse.txt") != 1 or z.getinfo("reuse.txt").file_size > 512:
                print(platform, "missing or invalid reuse.txt")
                continue
            proof = z.read("reuse.txt").decode("ascii")
        if warm(platform, proof, tree, env["PION_REV"], env["DEB_KEY"], caches, now):
            skip.add(platform)
    return skip


def reuse(env, tree, fetch=api):
    try:
        return decide(env, tree, fetch, datetime.now(timezone.utc))
    except Exception as error:
        print(f"Run all jobs: incomplete reuse evidence ({type(error).__name__})")
        return set()


if __name__ == "__main__":
    tree = subprocess.check_output(["git", "rev-parse", "HEAD^{tree}"], text=True).strip()
    skip = reuse(os.environ, tree)
    with open(os.environ["GITHUB_OUTPUT"], "a") as output:
        for platform in JOBS:
            print(platform, "reuse" if platform in skip else "run")
            print(f"skip_{platform}={str(platform in skip).lower()}", file=output)
