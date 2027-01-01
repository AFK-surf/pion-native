"""Exercise a built publisher against a loopback HTTP server."""
import base64
from concurrent.futures import ThreadPoolExecutor
import gzip
import hashlib
import io
import json
import os
import random
import stat
import struct
import tarfile
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Thread
import time
import zipfile
from urllib.parse import parse_qs, unquote, urlsplit
from urllib.request import urlopen


# Ed25519 test keys from RFC 8032, section 7.1.
SEED = bytes.fromhex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60")
PUBLIC_KEY = bytes.fromhex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
NEW_SEED = bytes.fromhex("4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb")
NEW_KEY = bytes.fromhex("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c")
THIRD_SEED = bytes.fromhex("c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7")
THIRD_KEY = bytes.fromhex("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025")
PREV = ("--prev-pubkey", base64.b64encode(PUBLIC_KEY).decode())
UNTRUSTED = "untrusted signing key id"
LATEST = "latest-linux-x64.json"


class Storage(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def reply(self, status, body=b"", headers=()):
        self.send_response(status)
        for name, value in headers:
            self.send_header(name, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def do_GET(self):
        state = self.server.state
        namespace, name = self.path.lstrip("/").split("/", 1)
        public = namespace == "public"
        state["events"].append((self.command, namespace, name))
        if public:
            assert self.headers.get("User-Agent") == "pion-release/0.1", self.headers.get("User-Agent")
        if public and name.endswith(".delta") and state.get("missing_delta"):
            return self.reply(404)
        if not public and name.startswith("history-") and name.endswith(".json"):
            if state.get("slow_history"):
                time.sleep(1.5)
                try:
                    stored = state["objects"].get(name)
                    if stored is None:
                        self.reply(404)
                    else:
                        self.reply(200, stored[0], [("etag", stored[1])])
                except ConnectionError:
                    pass
                return
            if state.get("history_get_status"):
                return self.reply(state["history_get_status"])
            if "history_etag_override" in state:
                stored = state["objects"].get(name)
                if stored is None:
                    return self.reply(404)
                override = state["history_etag_override"]
                headers = [] if override is None else [("etag", override)]
                return self.reply(200, stored[0], headers)
        if public and state["public_script"]:
            status, body = state["public_script"].pop(0)
            return self.reply(status, body)
        if public and state["bad_public"]:
            return self.reply(200, state["bad_public"])
        stored = state["objects"].get(name)
        if stored is None:
            return self.reply(404)
        data, etag = stored
        if public and name == state.get("slow_baseline"):
            time.sleep(1.5)
            try:
                self.reply(200, data, [("etag", etag)])
            except ConnectionError:
                pass
            return
        self.reply(200, data, [("etag", etag)])

    def do_PUT(self):
        state = self.server.state
        namespace, name = self.path.lstrip("/").split("/", 1)
        state["events"].append(("PUT", namespace, name))
        data = self.rfile.read(int(self.headers["Content-Length"]))
        auth = self.headers.get("Authorization", "")
        if self.headers.get("X-Amz-Security-Token") != "example-session-token" or "x-amz-security-token" not in auth:
            return self.reply(403)
        current = state["objects"].get(name)
        if name.startswith("latest-") and name.endswith(".json"):
            if self.headers.get("Cache-Control") != "no-store":
                return self.reply(400)
            if current is None:
                if self.headers.get("If-None-Match") != "*" or "if-none-match" not in auth:
                    return self.reply(428)
            elif self.headers.get("If-Match") != current[1] or "if-match" not in auth:
                return self.reply(412)
            if state["conflict"]:
                return self.reply(412)
        elif name.startswith("history-") and name.endswith(".json"):
            if self.headers.get("Cache-Control") != "no-cache, max-age=0":
                return self.reply(400)
            inm = self.headers.get("If-None-Match")
            im = self.headers.get("If-Match")
            has_inm = inm == "*" and "if-none-match" in auth
            has_im = bool(im) and "if-match" in auth
            # History sidecar writes must NEVER be unconditional PUTs.
            if not (has_inm or has_im):
                return self.reply(428)
            if state.get("history_put_status"):
                # Verify conditional precondition header was sent before simulating failure.
                if current is not None and not has_im:
                    return self.reply(428)
                return self.reply(state["history_put_status"])
            if current is None:
                if not has_inm:
                    return self.reply(428)
            else:
                if has_inm:
                    return self.reply(412)
                if not has_im or im != current[1]:
                    return self.reply(412)
        else:
            if self.headers.get("Cache-Control") != "public, max-age=31536000, immutable":
                return self.reply(400)
            if self.headers.get("If-None-Match") != "*" or "if-none-match" not in auth:
                return self.reply(428)
            if current is not None:
                return self.reply(412)
        digest = hashlib.sha256(data).hexdigest()
        state["objects"][name] = (data, '"' + digest + '"')
        self.reply(200)


def check_s3(binary, directory, server):
    state = server.state
    origin = f"http://127.0.0.1:{server.server_port}"
    config = directory / "config.json"
    config.write_text(json.dumps({
        "backend": "s3", "public_base": origin + "/public", "endpoint": origin,
        "kind": "example-desktop", "channel": "stable", "region": "us-east-1",
        "bucket": "example", "allow_http": True,
    }))
    metadata = directory / "metadata.json"
    archive = directory / "archive.zip"
    archive.write_bytes(b"example archive")
    environment = dict(os.environ, AWS_ACCESS_KEY_ID="test", AWS_SECRET_ACCESS_KEY="test",
                       AWS_SESSION_TOKEN="example-session-token")
    objects = state["objects"]

    def run(build, *flags, key=PUBLIC_KEY, seed=SEED, error=None):
        state["events"].clear()
        result = publish(binary, config, metadata, archive, environment, build, flags, key=key, seed=seed)
        output = result.stdout + result.stderr
        if error is None:
            assert result.returncode == 0, output
            assert state["events"][-1] == ("GET", "public", LATEST), state["events"]
        else:
            assert result.returncode != 0 and error in output, (result.returncode, output)
        return list(state["events"])

    def payload():
        return signed_payload(objects[LATEST][0])

    assert run(1, "--delta-mode", "unknown", error="invalid --delta-mode") == []
    assert run(1, "--delta-mode", "linux-tar-gz", error="--delta-installed-file is required") == []
    assert run(1, "--initial", key=bytes(32), error="does not match") == []
    assert run(1, error="use --initial only") == [("GET", "example", LATEST)]
    events = run(1, "--initial")
    assert events == [
        ("GET", "example", LATEST), ("PUT", "example", "linux-x64-1-example.zip"),
        ("PUT", "example", LATEST), ("GET", "public", LATEST),
    ], events
    assert payload() == {
        "kind": "example-desktop", "channel": "stable", "version": "1.0.1", "build": 1,
        "file": "linux-x64-1-example.zip", "sha256": hashlib.sha256(archive.read_bytes()).hexdigest(),
        "size": len(archive.read_bytes()), "min_os": "10.15", "notes_url": "https://example.com/notes",
    }, payload()
    portable = publish(binary, config, metadata, archive, environment, 2,
                       ["--delta-mode", "binary"], os_name="windows")
    assert portable.returncode != 0 and "Windows portable ZIP deltas are unsupported" in portable.stdout
    previous = objects[LATEST][0]
    check_summary(previous)
    # Capture from v0.1.4 (643d027b190a) with this fixture and RFC 8032 test key.
    assert hashlib.sha256(previous).hexdigest() == "59fcda257b638dd30bd068f3dd5e64aecaf09216d48f2bc128a7e2222de1bd31"
    assert run(1) == [("GET", "example", LATEST), ("GET", "public", LATEST)]
    archive.write_bytes(b"changed archive same build")
    assert run(1, error="already live with a different manifest") == [("GET", "example", LATEST)]
    archive.write_bytes(b"example archive")
    assert run(1, "--initial") == [("GET", "example", LATEST), ("GET", "public", LATEST)]
    assert run(2, "--initial", error="requires a missing live manifest") == [("GET", "example", LATEST)]

    state["conflict"] = True
    run(2, error="conditional manifest upload returned HTTP 412")
    assert payload()["build"] == 1
    original = objects["linux-x64-2-example.zip"]
    state["conflict"] = False
    archive.write_bytes(b"changed archive")
    run(2, error="immutable archive already exists with different bytes")
    assert objects["linux-x64-2-example.zip"] == original
    assert payload()["build"] == 1
    archive.write_bytes(original[0])
    run(2)
    assert payload()["build"] == 2
    assert run(1, error="greater than live build") == [("GET", "example", LATEST)]

    state["public_script"] = [(404, b""), (200, previous)]
    run(3)
    assert state["public_script"] == []
    assert payload()["build"] == 3
    state["bad_public"] = False
    state["public_script"] = [(403, b"")]
    t0 = time.monotonic()
    run(4, error="public manifest verification returned HTTP 403")
    assert time.monotonic() - t0 < 5.0, "permanent 403 should fail without retrying"
    assert state["public_script"] == []
    assert payload()["build"] == 4
    state["public_script"] = [(200, previous)]
    run(5)
    assert state["public_script"] == []
    assert payload()["build"] == 5
    state["bad_public"] = b'{"signed":{}}'
    run(6, error="signed envelope missing key")
    assert payload()["build"] == 6
    print("PASS S3: first publish, key/build checks, immutable collision, ETag conflict, retry, idempotent rerun, public verification")

    state["bad_public"] = False
    run(42)
    old = objects[LATEST]
    for flags, message in (
        (("--prev-pubkey",), "requires a base64 value"),
        (("--prev-pubkey", "???"), "invalid base64 --prev-pubkey"),
        (("--prev-pubkey", "AA=="), "must decode to 32 bytes"),
        (PREV + PREV, "duplicate --prev-pubkey"),
        (("--prev-pubkey", base64.b64encode(NEW_KEY).decode()), "must differ from --expected-pubkey"),
    ):
        assert run(43, *flags, key=NEW_KEY, seed=NEW_SEED, error=message) == []
    assert run(43, *PREV, key=NEW_KEY, error="does not match") == []
    read_live = [("GET", "example", LATEST)]
    assert run(43, key=NEW_KEY, seed=NEW_SEED, error=UNTRUSTED) == read_live
    assert objects[LATEST] == old

    del objects[LATEST]
    run(42, "--initial", key=THIRD_KEY, seed=THIRD_SEED)
    third = objects[LATEST]
    assert run(43, *PREV, key=NEW_KEY, seed=NEW_SEED, error=UNTRUSTED) == read_live
    assert objects[LATEST] == third

    objects[LATEST] = old
    run(43, *PREV, key=NEW_KEY, seed=NEW_SEED)
    assert payload()["build"] == 43
    assert run(43, key=NEW_KEY, seed=NEW_SEED) == [("GET", "example", LATEST), ("GET", "public", LATEST)]
    state["bad_public"] = old[0]
    run(44, *PREV, key=NEW_KEY, seed=NEW_SEED, error=UNTRUSTED)
    print("PASS S3 rotation: 42 → 43, idempotent rerun, invalid flags and keys rejected, old-key readback rejected")


def publish(binary, config, metadata, archive, environment, build, flags, *, os_name="linux", arch="x64", key=PUBLIC_KEY, seed=SEED, filename="example.zip"):
    metadata.write_text(json.dumps({
        "version": f"1.0.{build}", "build": build, "file": filename,
        "min_os": "10.15", "notes_url": "https://example.com/notes",
    }))
    args = [binary, "publish", str(config), os_name, arch, str(metadata),
            "--expected-pubkey", base64.b64encode(key).decode(),
            "--archive", str(archive), *flags]
    return subprocess.run(args, env=dict(environment, PION_RELEASE_ED25519_SEED=base64.b64encode(seed).decode()),
                          capture_output=True, text=True, timeout=45)


def signed_payload(data):
    return json.loads(base64.b64decode(json.loads(data)["signed"]["release"]))


def check_summary(data):
    outer = json.loads(data)
    words = signed_payload(data)
    for field in ("version", "file", "sha256", "size"):
        assert outer[field] == words[field], (field, outer, words)
    assert outer["versionCode"] == words["build"], (outer, words)


class GitHub(Storage):
    API = "/api/repos/publisher/updates/releases"
    UPLOAD = "/upload/repos/publisher/updates/releases"
    DOWNLOAD = "/download/publisher/updates/releases/download"

    def json_reply(self, status, value):
        self.reply(status, json.dumps(value).encode())

    def do_GET(self):
        state = self.server.state
        url = urlsplit(self.path)
        if url.path.startswith(self.DOWNLOAD + "/"):
            assert self.headers.get("Authorization") is None
            assert self.headers.get("User-Agent") == "pion-release/0.1", self.headers.get("User-Agent")
            tag, name = unquote(url.path[len(self.DOWNLOAD) + 1:]).split("/")
            state["events"].append(("download", tag, name))
            if name.endswith(".delta") and state.get("missing_delta"):
                return self.reply(404)
            if name == LATEST and state["initial_verify_fails"] > 0 and len(state["events"]) > 1 and state["events"][-2][0] == "upload" and state["events"][-2][2] == LATEST:
                state["initial_verify_fails"] -= 1
                return self.reply(404)
            if name == LATEST and state["reread_fails"] > 0 and len(state["events"]) > 1 and state["events"][-2][0] in ("upload", "download") and state["events"][-2][2].endswith(".build-2"):
                state["reread_fails"] -= 1
                return self.reply(404)
            if name == LATEST and state["public_script"]:
                status, body = state["public_script"].pop(0)
                return self.reply(status, body)
            asset = state["assets"][state["tags"][tag]].get(name)
            if asset is None:
                return self.reply(404)
            if state["bad_public"] and name == LATEST and any(e[0] == "rename" for e in state["events"]):
                return self.reply(200, state["bad_public"])
            if state.get("stale_public") and name == LATEST and any(e[0] == "rename" for e in state["events"]):
                return self.reply(200, state["stale_public"])
            return self.reply(200, asset[1])
        if url.path.startswith("/asset-blob/"):
            assert self.headers.get("Authorization") is None, "GH_TOKEN leaked on asset redirect"
            assert self.headers.get("Accept") == "application/octet-stream", self.headers.get("Accept")
            asset_id = int(url.path.split("/")[-1])
            for release_assets in state["assets"].values():
                for aid, body in release_assets.values():
                    if aid == asset_id:
                        state["events"].append(("asset-blob", asset_id))
                        return self.reply(200, body)
            return self.reply(404)
        assert self.headers.get("Authorization") == "Bearer example-github-token"
        if url.path.startswith(self.API + "/tags/"):
            tag = unquote(url.path[len(self.API + "/tags/"):])
            if tag not in state["tags"]:
                return self.reply(404)
            return self.json_reply(200, {
                "id": state["tags"][tag], "draft": False, "assets": state.get("tag_assets", []),
            })
        if url.path.startswith(self.API + "/assets/"):
            assert self.headers.get("Accept") == "application/octet-stream", self.headers.get("Accept")
            asset_id = int(url.path.split("/")[-1])
            state["events"].append(("api-asset", asset_id))
            loc = f"http://127.0.0.1:{self.server.server_port}/asset-blob/{asset_id}"
            return self.reply(302, b"", [("Location", loc)])
        assert url.path.startswith(self.API + "/") and url.path.endswith("/assets")
        release_id = int(url.path.split("/")[-2])
        items = [{"name": name, "id": asset[0]} for name, asset in state["assets"][release_id].items()]
        page = int(parse_qs(url.query).get("page", ["1"])[0])
        return self.json_reply(200, items[(page - 1) * 100:page * 100])

    def do_POST(self):
        assert self.headers.get("Authorization") == "Bearer example-github-token"
        state = self.server.state
        url = urlsplit(self.path)
        assert url.path.startswith(self.UPLOAD + "/") and url.path.endswith("/assets")
        release_id = int(url.path.split("/")[-2])
        name, = parse_qs(url.query)["name"]
        state["events"].append(("upload", release_id, name))
        body = self.rfile.read(int(self.headers["Content-Length"]))
        assets = state["assets"][release_id]
        if name in assets:
            return self.reply(422)
        asset_id = state["next_id"]
        state["next_id"] += 1
        assets[name] = (asset_id, body)
        self.json_reply(201, {"id": asset_id, "name": name})

    def do_PATCH(self):
        assert self.headers.get("Authorization") == "Bearer example-github-token"
        assert self.path.startswith(self.API + "/assets/")
        state = self.server.state
        asset_id = int(self.path.split("/")[-1])
        name = json.loads(self.rfile.read(int(self.headers["Content-Length"])))["name"]
        for release_id, assets in state["assets"].items():
            for old, asset in assets.items():
                if asset[0] != asset_id:
                    continue
                state["events"].append(("rename", release_id, old, name))
                if name in assets or (state["fail_switch"] and old.endswith(".build-2")):
                    return self.reply(422)
                assets[name] = assets.pop(old)
                return self.json_reply(200, {"id": asset_id, "name": name})
        self.reply(404)


def check_github(binary, directory, server):
    state = server.state
    origin = f"http://127.0.0.1:{server.server_port}"
    config = directory / "github.json"
    metadata = directory / "metadata.json"
    archive = directory / "archive.zip"
    archive.write_bytes(b"example archive")
    environment = dict(os.environ, GH_TOKEN="example-github-token")
    options = {
        "backend": "github", "owner": "publisher", "repo": "updates",
        "kind": "example-linux-x64", "channel": "stable", "allow_http": True,
        "api_base": origin + "/api", "upload_base": origin + "/upload",
        "download_base": origin + "/download",
    }
    stable, beta = state["assets"][10], state["assets"][20]

    def run(build, *flags, key=PUBLIC_KEY, seed=SEED, error=None, os_name="linux", arch="x64"):
        config.write_text(json.dumps(options))
        state["events"].clear()
        result = publish(binary, config, metadata, archive, environment, build, flags, os_name=os_name, arch=arch, key=key, seed=seed)
        output = result.stdout + result.stderr
        if error is None:
            assert result.returncode == 0, output
        else:
            assert result.returncode != 0 and error in output, (result.returncode, output)
        return list(state["events"])

    state["initial_verify_fails"] = 1
    assert run(1, "--initial") == [
        ("download", "latest-stable", LATEST),
        ("upload", 10, "linux-x64-1-example.zip"),
        ("upload", 10, LATEST),
        ("download", "latest-stable", LATEST),
        ("download", "latest-stable", LATEST),
    ]
    assert state["initial_verify_fails"] == 0
    check_summary(stable[LATEST][1])
    original = stable[LATEST]
    assert run(1, "--initial") == [
        ("download", "latest-stable", LATEST),
        ("download", "latest-stable", LATEST),
    ]
    options["kind"] = "example-macos-arm64"
    run(1, "--initial", os_name="macos", arch="arm64")
    macos = stable["latest-macos-arm64.json"]
    options.update(channel="beta", release_tag="preview", kind="example-linux-x64")
    run(1, "--initial")
    assert signed_payload(beta[LATEST][1])["channel"] == "beta"
    options["channel"] = "stable"
    del options["release_tag"]
    state["fail_switch"] = True
    run(2, error="previous GitHub manifest restored")
    assert stable[LATEST] == original
    state["fail_switch"] = False
    archive.write_bytes(b"changed archive")
    run(2, error="GitHub asset name is occupied")
    assert stable[LATEST] == original
    archive.write_bytes(b"example archive")
    state["public_script"] = [(404, b"")]
    state["reread_fails"] = 1
    events = run(2)
    assert state["public_script"] == []
    assert state["reread_fails"] == 0
    assert ("rename", 10, LATEST, LATEST + ".previous-1") in events
    assert events[-2:] == [
        ("rename", 10, LATEST + ".build-2", LATEST),
        ("download", "latest-stable", LATEST),
    ]
    assert events[0:2] == [("download", "latest-stable", LATEST), ("download", "latest-stable", LATEST)]
    assert signed_payload(stable[LATEST][1])["build"] == 2
    assert stable["latest-macos-arm64.json"] == macos
    assert signed_payload(beta[LATEST][1])["build"] == 1
    live = stable[LATEST][1]
    # Initial lookup and the pre-swap recheck still see build 2. The first
    # post-swap verification sees cached build 1, then the real build 3.
    state["public_script"] = [(200, live), (200, live), (200, original[1])]
    run(3)
    assert state["public_script"] == []
    assert signed_payload(stable[LATEST][1])["build"] == 3
    options["allow_http"] = False
    assert run(4, error="overrides require allow_http") == []
    print("PASS GitHub: shared platform tag, alternate channel tag, asset ordering, rename recovery, immutable collision, retry, idempotent rerun, public verification")

    options["allow_http"] = True
    state["bad_public"] = False
    run(42)
    old = stable[LATEST]
    read_live = [("download", "latest-stable", LATEST)]
    assert run(43, key=NEW_KEY, seed=NEW_SEED, error=UNTRUSTED) == read_live
    assert stable[LATEST] == old
    events = run(43, *PREV, key=NEW_KEY, seed=NEW_SEED)
    assert events[-2:] == [("rename", 10, LATEST + ".build-43", LATEST), *read_live]
    assert stable[LATEST + ".previous-42"] == old
    assert signed_payload(stable[LATEST][1])["build"] == 43
    assert run(43, key=NEW_KEY, seed=NEW_SEED) == read_live + read_live
    archive.write_bytes(b"different archive")
    assert run(43, key=NEW_KEY, seed=NEW_SEED, error="already live with a different manifest") == read_live
    archive.write_bytes(b"example archive")
    state["bad_public"] = old[1]
    run(44, *PREV, key=NEW_KEY, seed=NEW_SEED, error=UNTRUSTED)
    print("PASS GitHub rotation: 42 → 43, idempotent rerun, old-key readback rejected")

    # Persistent stale 200 redirect past the short window falls back to the
    # strongly-consistent GitHub API and follows the 302 without Authorization.
    stale_43 = stable[LATEST][1]
    state["bad_public"] = False
    state["stale_public"] = stale_43
    state["events"].clear()
    config.write_text(json.dumps(options))
    result = publish(binary, config, metadata, archive, environment, 45, (), key=NEW_KEY, seed=NEW_SEED)
    state["stale_public"] = False
    assert result.returncode == 0, result.stdout + result.stderr
    assert "verified live asset id" in result.stderr, result.stderr
    events = list(state["events"])
    staged_id = stable[LATEST][0]
    assert ("api-asset", staged_id) in events, events
    assert ("asset-blob", staged_id) in events, events
    print("PASS GitHub stale redirect fallback: 302 followed without Authorization")


def compile_replayer(directory):
    header = directory / "update_delta.h"
    invar_commit = "d09a02e29b81bb38a03c377c94ec2b076de1a20f"
    header_url = f"https://raw.githubusercontent.com/AFK-surf/invar/{invar_commit}/packages/host/native/update_delta.h"
    local_header = os.environ.get("PION_RELEASE_INVAR_DELTA_HEADER")
    if local_header:
        data = Path(local_header).read_bytes()
    else:
        with urlopen(header_url, timeout=10) as response:
            data = response.read(65537)
    assert hashlib.sha256(data).hexdigest() == "63a5328e56a5276407780d87848f0c59726fd2bd42c794ec68604c80c9b9b164"
    header.write_bytes(data)
    replay = directory / "replay"
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-I", str(directory), str(Path(__file__).with_name("replay.c")),
                    "-o", str(replay)], check=True, timeout=15)
    return replay


class DescriptorZIP(io.BytesIO):
    def seek(self, *_):
        raise io.UnsupportedOperation("streaming ZIP fixture")


MAC_RESOURCE = "Example.app/Contents/Resources/é and icon@2x.png"
MAC_RESOURCE_DATA = bytes(32768)


def delta_fixture(mode, entry, data, compression=zipfile.ZIP_DEFLATED):
    output = DescriptorZIP() if mode == "mac-zip" and compression == zipfile.ZIP_DEFLATED else io.BytesIO()
    if mode == "linux-tar-gz":
        with tarfile.open(fileobj=output, mode="w", format=tarfile.USTAR_FORMAT) as tar:
            root = tarfile.TarInfo("example-app")
            root.type = tarfile.DIRTYPE
            tar.addfile(root)
            info = tarfile.TarInfo(entry)
            info.mode = 0o755
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
            # This artifact is not present next to the installed executable.
            for name, content in [("install.sh", b"#!/bin/sh\nexit 0\n"), ("distribution-only", b"docs")]:
                info = tarfile.TarInfo("example-app/" + name)
                info.size = len(content)
                tar.addfile(info, io.BytesIO(content))
        return gzip.compress(output.getvalue(), mtime=0)
    with zipfile.ZipFile(output, mode="w") as archive:
        for name, content, mode_bits in [
            (entry, data, stat.S_IFREG | 0o755),
            (MAC_RESOURCE, MAC_RESOURCE_DATA, stat.S_IFREG | 0o644),
            ("Example.app/Contents/MacOS/alias", b"program", stat.S_IFLNK | 0o777),
        ]:
            info = zipfile.ZipInfo(name)
            info.create_system = 3
            info.external_attr = mode_bits << 16
            info.compress_type = compression
            info.extra = struct.pack("<HH4s", 0xCAFE, 4, b"meta")
            info.comment = b"entry comment"
            archive.writestr(info, content)
        archive.comment = b"archive comment"
    return output.getvalue()


def check_deltas(binary, directory, server, replay):
    state = server.state
    github = issubclass(server.RequestHandlerClass, GitHub)
    origin = f"http://127.0.0.1:{server.server_port}"
    config = directory / "delta-config.json"
    metadata = directory / "delta-metadata.json"
    archive = directory / "delta-archive"
    common = {"kind": "example-desktop", "channel": "stable", "allow_http": True}
    if github:
        config.write_text(json.dumps(dict(common, backend="github", owner="publisher", repo="updates",
                                          api_base=origin + "/api", upload_base=origin + "/upload",
                                          download_base=origin + "/download")))
        state["tag_assets"] = [{"id": i, "label": "asset" * 355} for i in range(624)]
        assert 1048576 < len(json.dumps(state["tag_assets"])) < 4194304
        assets = state["assets"][10]
        objects = lambda name: assets[name][1]
        corrupt = lambda name: assets.__setitem__(name, (assets[name][0], b"damaged"))
        mode, os_name, filename = "mac-zip", "macos", "example.zip"
        entry, relative = "Example.app/Contents/MacOS/program", "Contents/MacOS/program"
    else:
        config.write_text(json.dumps(dict(common, backend="s3", public_base=origin + "/public",
                                          endpoint=origin, region="us-east-1", bucket="example")))
        stored = state["objects"]
        objects = lambda name: stored[name][0]
        corrupt = lambda name: stored.__setitem__(name, (b"damaged", stored[name][1]))
        mode, os_name, filename = "linux-tar-gz", "linux", "example-x64-linux.tar.gz"
        entry, relative = "example-app/program", "program"
    latest = f"latest-{os_name}-x64.json"
    flags = ["--delta-mode", mode]
    if mode == "linux-tar-gz":
        flags += ["--delta-installed-file", relative]
    old_data = random.Random(42).randbytes(64 * 1024)
    new_data = old_data[:12000] + b"update!" + old_data[12007:]
    old = delta_fixture(mode, entry, old_data)
    new = delta_fixture(mode, entry, new_data)
    if mode == "mac-zip":
        with zipfile.ZipFile(io.BytesIO(new)) as zipped:
            assert all(info.flag_bits & 8 for info in zipped.infolist())
            icon = zipped.getinfo(MAC_RESOURCE)
            assert icon.file_size > 100 * icon.compress_size

    def run(build, data, args=flags, warning=None):
        state["events"].clear()
        archive.write_bytes(data)
        result = publish(binary, config, metadata, archive,
                         dict(os.environ, GH_TOKEN="example-github-token", AWS_ACCESS_KEY_ID="test",
                              AWS_SECRET_ACCESS_KEY="test", AWS_SESSION_TOKEN="example-session-token"),
                         build, args, os_name=os_name, filename=filename)
        assert result.returncode == 0, result.stdout + result.stderr
        if warning:
            assert warning in result.stderr, result.stderr
        else:
            assert not result.stderr, result.stderr
        return objects(latest)

    first = run(1, old, ["--initial"])
    assert "raw" not in signed_payload(first)
    second = run(2, new)
    summary, payload = json.loads(second), signed_payload(second)
    assert summary["raw"] == payload["raw"]
    assert summary["deltas"] == payload["deltas"]
    delta, = payload["deltas"]
    assert delta["from"] == 1 and delta["file"].endswith(delta["sha256"][:12] + ".delta")
    patch = objects(delta["file"])
    assert hashlib.sha256(patch).hexdigest() == delta["sha256"]
    assert len(patch) == delta["size"] < len(new) * 0.8
    events = state["events"]
    writes = [i for i,e in enumerate(events) if e[0] in ("PUT", "upload") and e[2] in
              (payload["file"], delta["file"])]
    assert len(writes) == 2 and events[writes[0]][2] == payload["file"]
    public = next(i for i,e in enumerate(events) if e[0] in ("GET", "download") and e[2] == delta["file"])
    assert writes[1] < public
    assert not any(e[0] in ("PUT", "upload", "rename") and
                   (e[2] == latest or e[2].startswith(latest + ".build-"))
                   for e in events[:public])
    assert run(2, new, []) == second
    assert all(e[0] in ("GET", "download") and e[2] == latest for e in state["events"])

    installed = directory / mode / "installed"
    installed_file = installed / relative
    if mode == "mac-zip" and sys.platform == "darwin":
        old_zip = installed.parent / "old.zip"
        old_zip.parent.mkdir(parents=True)
        old_zip.write_bytes(old)
        subprocess.run(["ditto", "-x", "-k", str(old_zip), str(installed.parent)],
                       check=True, timeout=15)
        installed = installed.parent / "Example.app"
        assert (installed / relative).read_bytes() == old_data
    else:
        installed_file.parent.mkdir(parents=True)
        installed_file.write_bytes(old_data)
        if mode == "mac-zip":
            resource = installed / MAC_RESOURCE.removeprefix("Example.app/")
            resource.parent.mkdir(parents=True)
            resource.write_bytes(MAC_RESOURCE_DATA)
    patch_path, made_path = installed.parent / "patch", installed.parent / "made"
    patch_path.write_bytes(patch)
    subprocess.run([str(replay), str(installed), str(patch_path), str(made_path),
                    str(payload["raw"]["size"])], check=True, timeout=15)
    made = made_path.read_bytes()
    expected = gzip.decompress(new) if mode == "linux-tar-gz" else delta_fixture(mode, entry, new_data, zipfile.ZIP_STORED)
    assert made == expected
    if mode == "mac-zip":
        with zipfile.ZipFile(io.BytesIO(made)) as zipped:
            assert all(not (info.flag_bits & 8) for info in zipped.infolist())
            assert zipped.read(MAC_RESOURCE) == MAC_RESOURCE_DATA
    assert len(made) == payload["raw"]["size"]
    assert hashlib.sha256(made).hexdigest() == payload["raw"]["sha256"]
    if mode == "mac-zip" and sys.platform == "darwin":
        extracted = installed.parent / "ditto"
        subprocess.run(["ditto", "-x", "-k", str(made_path), str(extracted)], check=True, timeout=15)
        assert (extracted / entry).read_bytes() == new_data
        assert stat.S_IMODE((extracted / entry).stat().st_mode) == 0o755
        assert os.readlink(extracted / "Example.app/Contents/MacOS/alias") == "program"
        print("PASS ditto: STORE ZIP with data descriptors removed, executable permissions, and symlink target")

    state["missing_delta"] = True
    third = run(3, old, warning="delta public readback returned HTTP 404")
    state["missing_delta"] = False
    assert "raw" not in json.loads(third) and "deltas" not in signed_payload(third)
    unrelated = delta_fixture(mode, entry, random.Random(43).randbytes(64 * 1024))
    fourth = run(4, unrelated, [*flags, "--delta-max-ratio", "1"], warning="delta exceeds configured size ratio")
    assert "raw" not in json.loads(fourth) and "deltas" not in signed_payload(fourth)
    corrupt(signed_payload(fourth)["file"])
    fifth = run(5, old, warning="baseline archive does not match its signed size and SHA-256")
    if github:
        assert "raw" not in json.loads(fifth) and "deltas" not in signed_payload(fifth)
    else:
        # Multi-base S3 skips the corrupted build-4 baseline and still emits deltas from builds 3, 2, 1.
        fifth_froms = [d["from"] for d in signed_payload(fifth)["deltas"]]
        assert fifth_froms == [3, 2, 1], fifth_froms
    if not github:
        state["slow_baseline"] = signed_payload(fifth)["file"]
        sixth = run(6, new, [*flags, "--delta-deadline-sec", "1"], warning="skipping delta: timeout during GET")
        assert "raw" not in json.loads(sixth) and "deltas" not in signed_payload(sixth)
        assert signed_payload(sixth)["build"] == 6 and state["events"][-1] == ("GET", "public", latest)
        print("PASS S3: delta deadline expires and the full manifest still publishes and verifies")
    print(f"PASS {mode}: published replay matches all {len(made)} raw bytes and SHA-256; same-build rerun, 404, ratio and corrupt baseline")


def check_multi_base_deltas(binary, directory, server, replay):
    state = server.state
    origin = f"http://127.0.0.1:{server.server_port}"
    config = directory / "multi-config.json"
    config.write_text(json.dumps({
        "backend": "s3", "public_base": origin + "/public", "endpoint": origin,
        "kind": "example-desktop", "channel": "stable", "region": "us-east-1",
        "bucket": "example", "allow_http": True,
    }))
    metadata = directory / "multi-metadata.json"
    archive = directory / "multi-archive"
    env = dict(os.environ, AWS_ACCESS_KEY_ID="test", AWS_SECRET_ACCESS_KEY="test",
               AWS_SESSION_TOKEN="example-session-token")
    objects = state["objects"]

    # CLI --delta-window validation.
    archive.write_bytes(b"cli-check")
    for bad_flags, err in (
        (["--delta-window", "4"], "require --delta-mode"),
        (["--delta-mode", "binary", "--delta-window", "0"], "must be positive"),
        (["--delta-mode", "binary", "--delta-window", "17"], "exceeds its maximum"),
        (["--delta-mode", "binary", "--delta-window", "4", "--delta-window", "4"], "pion-release publish"),
    ):
        res = publish(binary, config, metadata, archive, env, 1, bad_flags, os_name="linux", arch="x64", filename="app.bin")
        assert res.returncode != 0 and err in (res.stdout + res.stderr), (bad_flags, res.returncode, res.stdout, res.stderr)

    # 1. mac-zip multi-base (S3): builds 1 -> 2 -> 3 -> 4, cross-3-version SFDELTA1 replay,
    #    tampered history degradation, 404 older baseline skip, --delta-window 1, history PUT failure fail-open.
    mac_latest = "latest-macos-x64.json"
    mac_history = "history-macos-x64.json"
    entry = "Example.app/Contents/MacOS/program"
    relative = "Contents/MacOS/program"
    base_data = random.Random(101).randbytes(64 * 1024)
    v_data = [
        base_data,
        base_data[:8000] + b"BUILD-02" + base_data[8008:],
        base_data[:8000] + b"BUILD-03" + base_data[8008:20000] + b"PATCH-03" + base_data[20008:],
        base_data[:8000] + b"BUILD-04" + base_data[8008:20000] + b"PATCH-04" + base_data[20008:40000] + b"END-04" + base_data[40006:],
        base_data[:8000] + b"BUILD-05" + base_data[8008:40000] + b"END-05" + base_data[40006:],
        base_data[:8000] + b"BUILD-06" + base_data[8008:40000] + b"END-06" + base_data[40006:],
        base_data[:8000] + b"BUILD-07" + base_data[8008:40000] + b"END-07" + base_data[40006:],
        base_data[:8000] + b"BUILD-08" + base_data[8008:40000] + b"END-08" + base_data[40006:],
        base_data[:8000] + b"BUILD-09" + base_data[8008:40000] + b"END-09" + base_data[40006:],
    ]
    zips = [delta_fixture("mac-zip", entry, d) for d in v_data]

    def run_mac(build, data, extra_flags, warning=None):
        state["events"].clear()
        archive.write_bytes(data)
        res = publish(binary, config, metadata, archive, env, build,
                      ["--delta-mode", "mac-zip", *extra_flags],
                      os_name="macos", arch="x64", filename="example.zip")
        assert res.returncode == 0, res.stdout + res.stderr
        if warning:
            assert warning in res.stderr, res.stderr
        else:
            assert not res.stderr, res.stderr
        return objects[mac_latest][0]

    # Build 1 (--initial) creates signed history-macos-x64.json.
    run_mac(1, zips[0], ["--initial"])
    assert mac_history in objects
    hist1 = signed_payload(objects[mac_history][0])
    assert hist1["schema"] == "pion-release-history-v1"
    assert [e["build"] for e in hist1["entries"]] == [1]

    # Builds 2, 3, 4 accumulate multi-base deltas.
    run_mac(2, zips[1], [])
    run_mac(3, zips[2], [])
    m4 = run_mac(4, zips[3], [])
    p4 = signed_payload(m4)
    assert [d["from"] for d in p4["deltas"]] == [3, 2, 1], p4["deltas"]

    # Real SFDELTA1 replay from build 1 -> build 4 (across 3 versions)!
    d1_to_4 = next(d for d in p4["deltas"] if d["from"] == 1)
    patch_1_4 = objects[d1_to_4["file"]][0]
    assert hashlib.sha256(patch_1_4).hexdigest() == d1_to_4["sha256"]
    inst_dir = directory / "multi-mac-v1" / "installed"
    (inst_dir / relative).parent.mkdir(parents=True)
    (inst_dir / relative).write_bytes(v_data[0])
    res_path = inst_dir / MAC_RESOURCE.removeprefix("Example.app/")
    res_path.parent.mkdir(parents=True)
    res_path.write_bytes(MAC_RESOURCE_DATA)
    patch_path = inst_dir.parent / "v1-to-v4.delta"
    made_path = inst_dir.parent / "v4.made"
    patch_path.write_bytes(patch_1_4)
    t0 = time.monotonic()
    subprocess.run([str(replay), str(inst_dir), str(patch_path), str(made_path),
                    str(p4["raw"]["size"])], check=True, timeout=15)
    replay_ms = (time.monotonic() - t0) * 1000.0
    made_v4 = made_path.read_bytes()
    expected_v4 = delta_fixture("mac-zip", entry, v_data[3], zipfile.ZIP_STORED)
    assert made_v4 == expected_v4
    assert len(made_v4) == p4["raw"]["size"]
    assert hashlib.sha256(made_v4).hexdigest() == p4["raw"]["sha256"]

    # Tampered history signature -> warning logged, safely degrades to live (from: 4) only, and does NOT overwrite remote history.
    good_hist_4 = objects[mac_history]
    bad_hist = good_hist_4[0].replace(b'"signature":"', b'"signature":"AAAA')
    objects[mac_history] = (bad_hist, '"tampered"')
    m5 = run_mac(5, zips[4], [], warning=f"ignoring {mac_history}")
    assert [d["from"] for d in signed_payload(m5)["deltas"]] == [4]
    assert objects[mac_history] == (bad_hist, '"tampered"'), "failed history load must not overwrite remote history"
    assert not any(e[0] == "PUT" and e[2] == mac_history for e in state["events"])

    # Restore valid history from build 4, then verify history GET 500 degrades to live and does NOT overwrite good history.
    objects[mac_history] = good_hist_4
    state["history_get_status"] = 500
    m6 = run_mac(6, zips[5], [], warning=f"ignoring {mac_history}: history read returned HTTP 500")
    state["history_get_status"] = 0
    assert [d["from"] for d in signed_payload(m6)["deltas"]] == [5]
    assert objects[mac_history] == good_hist_4, "500 on history GET must not overwrite existing good history"
    assert not any(e[0] == "PUT" and e[2] == mac_history for e in state["events"])

    # Slow history GET exceeding --delta-deadline-sec: live (N-1) delta is still produced and published, history not overwritten.
    state["slow_history"] = True
    t0_slow = time.monotonic()
    m7 = run_mac(7, zips[6], ["--delta-deadline-sec", "1"], warning=f"ignoring {mac_history}: timeout during GET")
    elapsed_slow = time.monotonic() - t0_slow
    state["slow_history"] = False
    assert elapsed_slow < 5.0, f"slow history GET should respect delta deadline, took {elapsed_slow:.2f}s"
    assert [d["from"] for d in signed_payload(m7)["deltas"]] == [6]
    assert objects[mac_history] == good_hist_4, "timed-out history GET must not overwrite existing good history"

    # Normal publish build 8 merges history [8, 7, 4, 3, 2, 1]; delete build 4 archive (404) -> build 9 skips 4 and keeps [8, 7, 3, 2, 1].
    m8 = run_mac(8, zips[7], [])
    assert [d["from"] for d in signed_payload(m8)["deltas"]] == [7, 4, 3, 2, 1]
    del objects[signed_payload(m4)["file"]]
    m9 = run_mac(9, zips[8], [], warning="skipping delta from build 4: baseline download returned HTTP 404")
    assert [d["from"] for d in signed_payload(m9)["deltas"]] == [8, 7, 3, 2, 1]

    # --delta-window 1 produces only 1 delta (from: 9) and neither reads nor writes history.
    m10 = run_mac(10, zips[0], ["--delta-window", "1"])
    assert [d["from"] for d in signed_payload(m10)["deltas"]] == [9]
    assert not any(e[2] == mac_history for e in state["events"]), state["events"]

    # History PUT CAS conflict (412) verifies If-Match was sent, logs warning with recovery hint, and does NOT fail.
    state["history_put_status"] = 412
    m11 = run_mac(11, zips[1], [], warning="--prev-pubkey")
    state["history_put_status"] = 0
    assert signed_payload(m11)["build"] == 11
    assert [d["from"] for d in signed_payload(m11)["deltas"]] == [10, 9, 8, 7, 3, 2, 1]

    # Missing ETag or weak ETag on history GET: multi-base deltas still publish, and NO unconditional PUT is sent.
    hist_before_etag = objects[mac_history]
    for override in (None, 'W/"weak-etag"'):
        state["history_etag_override"] = override
        b = 12 if override is None else 13
        m_etag = run_mac(b, zips[b % len(zips)], [], warning="missing or weak ETag")
        del state["history_etag_override"]
        assert len(signed_payload(m_etag)["deltas"]) >= 2, signed_payload(m_etag)["deltas"]
        assert not any(e[0] == "PUT" and e[2] == mac_history for e in state["events"]), state["events"]
        assert objects[mac_history] == hist_before_etag

    # Deadline reached on an older baseline preserves already-produced N-1 delta.
    state["slow_baseline"] = signed_payload(m9)["file"]
    m14 = run_mac(14, zips[2], ["--delta-deadline-sec", "1"], warning="stopping older baselines")
    state["slow_baseline"] = None
    assert signed_payload(m14)["build"] == 14
    assert [d["from"] for d in signed_payload(m14)["deltas"]] == [13]

    # 3. Key rotation recovery with sidecar PUT failure:
    #    Key A publishes v1 & v2 -> rotate to Key B with --prev-pubkey A on v3 while history PUT returns 412 ->
    #    keep --prev-pubkey A on v4 so history is re-signed by Key B -> drop --prev-pubkey on v5 with Key B alone.
    rot_latest = "latest-macos-arm64.json"
    rot_history = "history-macos-arm64.json"

    def run_rot(build, data, extra_flags, *, key=PUBLIC_KEY, seed=SEED, warning=None):
        state["events"].clear()
        archive.write_bytes(data)
        res = publish(binary, config, metadata, archive, env, build,
                      ["--delta-mode", "mac-zip", *extra_flags],
                      os_name="macos", arch="arm64", filename="example.zip", key=key, seed=seed)
        assert res.returncode == 0, res.stdout + res.stderr
        if warning:
            assert warning in res.stderr, res.stderr
        else:
            assert not res.stderr, res.stderr
        return objects[rot_latest][0]

    run_rot(1, zips[0], ["--initial"])
    run_rot(2, zips[1], [])
    hist_key_a = objects[rot_history]
    # v3: rotate to Key B with --prev-pubkey A, simulate 412 on history PUT -> latest under B, history stays under A.
    state["history_put_status"] = 412
    r3 = run_rot(3, zips[2], list(PREV), key=NEW_KEY, seed=NEW_SEED, warning="--prev-pubkey")
    state["history_put_status"] = 0
    assert [d["from"] for d in signed_payload(r3)["deltas"]] == [2, 1]
    assert objects[rot_history] == hist_key_a
    # v4: keep --prev-pubkey A -> reads A-signed history, emits [3, 2, 1], re-signs history under Key B.
    r4 = run_rot(4, zips[3], list(PREV), key=NEW_KEY, seed=NEW_SEED)
    assert [d["from"] for d in signed_payload(r4)["deltas"]] == [3, 2, 1]
    assert objects[rot_history] != hist_key_a
    # v5: drop --prev-pubkey, Key B alone verifies B-signed history and emits [4, 3, 2, 1].
    r5 = run_rot(5, zips[4], [], key=NEW_KEY, seed=NEW_SEED)
    assert [d["from"] for d in signed_payload(r5)["deltas"]] == [4, 3, 2, 1]

    # 2. binary multi-base (S3): build 1 without --delta-mode (upgrade bootstrap), builds 2 -> 3 -> 4.
    bin_latest = "latest-linux-x64.json"
    bin_history = "history-linux-x64.json"
    bin_base = random.Random(202).randbytes(64 * 1024)
    bins = [
        bin_base,
        bin_base[:4000] + b"BIN-02" + bin_base[4006:],
        bin_base[:4000] + b"BIN-03" + bin_base[4006:30000] + b"MID-03" + bin_base[30006:],
        bin_base[:4000] + b"BIN-04" + bin_base[4006:30000] + b"MID-04" + bin_base[30006:],
    ]

    def run_bin(build, data, flags):
        state["events"].clear()
        archive.write_bytes(data)
        res = publish(binary, config, metadata, archive, env, build, flags,
                      os_name="linux", arch="x64", filename="app.bin")
        assert res.returncode == 0, res.stdout + res.stderr
        assert not res.stderr, res.stderr
        return objects[bin_latest][0]

    # Build 1 without --delta-mode -> no history yet.
    run_bin(1, bins[0], ["--initial"])
    assert bin_history not in objects
    # Build 2 with --delta-mode binary -> auto-bootstraps history [2, 1].
    bm2 = run_bin(2, bins[1], ["--delta-mode", "binary"])
    assert [d["from"] for d in signed_payload(bm2)["deltas"]] == [1]
    assert [e["build"] for e in signed_payload(objects[bin_history][0])["entries"]] == [2, 1]
    # Build 3 & 4 -> multi-base deltas [2, 1] and [3, 2, 1].
    bm3 = run_bin(3, bins[2], ["--delta-mode", "binary"])
    assert [d["from"] for d in signed_payload(bm3)["deltas"]] == [2, 1]
    bm4 = run_bin(4, bins[3], ["--delta-mode", "binary"])
    bp4 = signed_payload(bm4)
    assert [d["from"] for d in bp4["deltas"]] == [3, 2, 1]
    bd1_to_4 = next(d for d in bp4["deltas"] if d["from"] == 1)
    bin_patch = objects[bd1_to_4["file"]][0]
    assert bin_patch[:8] == b"SFDELTA1"
    assert len(bin_patch) == bd1_to_4["size"] < len(bins[3]) * 0.8
    assert hashlib.sha256(bin_patch).hexdigest() == bd1_to_4["sha256"]

    print(
        f"PASS multi-base deltas: mac-zip 1->4 SFDELTA1 replay byte-exact ({len(made_v4)} B, patch {len(patch_1_4)} B, {replay_ms:.1f} ms); "
        f"binary 1->4 ({len(bins[3])} B, patch {len(bin_patch)} B); tampered history, 404 skip, window=1, history PUT fail-open"
    )


def check_android_apk_delta(binary, directory, server):
    state = server.state
    origin = f"http://127.0.0.1:{server.server_port}"
    config = directory / "apk-config.json"
    config.write_text(json.dumps({
        "backend": "s3", "public_base": origin + "/public", "endpoint": origin,
        "kind": "example-android-arm64", "channel": "stable", "region": "us-east-1",
        "bucket": "example", "allow_http": True,
    }))
    metadata = directory / "apk-metadata.json"
    archive = directory / "app.apk"
    env = dict(os.environ, AWS_ACCESS_KEY_ID="test", AWS_SECRET_ACCESS_KEY="test",
               AWS_SESSION_TOKEN="example-session-token")

    rng = random.Random(99)
    dex1 = rng.randbytes(48 * 1024)
    dex2 = dex1[:12000] + b"ANDROID_APK_V2" + dex1[12014:]
    dex3 = dex2[:18000] + b"ANDROID_APK_V3" + dex2[18014:]
    unchanged = rng.randbytes(16 * 1024)

    def make_apk(dex_bytes, stored_bytes):
        buf = io.BytesIO()
        with zipfile.ZipFile(buf, "w") as zf:
            zi_s = zipfile.ZipInfo("resources.arsc", date_time=(2026, 12, 29, 0, 0, 0))
            zf.writestr(zi_s, stored_bytes, compress_type=zipfile.ZIP_STORED)
            zi_u = zipfile.ZipInfo("assets/unchanged.bin", date_time=(2026, 12, 29, 0, 0, 0))
            zf.writestr(zi_u, unchanged, compress_type=zipfile.ZIP_DEFLATED)
            zi_d = zipfile.ZipInfo("classes.dex", date_time=(2026, 12, 29, 0, 0, 0))
            zf.writestr(zi_d, dex_bytes, compress_type=zipfile.ZIP_DEFLATED)
        return buf.getvalue()

    apk1 = make_apk(dex1, b"arsc-v1")
    apk2 = make_apk(dex2, b"arsc-v2")
    apk3 = make_apk(dex3, b"arsc-v3")
    expected_path = directory / "expected.apk"
    helper = directory / "apk_verifier.py"
    helper.write_text(
        "import os, struct, sys\n"
        "from pathlib import Path\n"
        "for secret in ('PION_RELEASE_ED25519_SEED', 'AWS_ACCESS_KEY_ID', 'AWS_SECRET_ACCESS_KEY', 'AWS_SESSION_TOKEN', 'GITHUB_TOKEN', 'GH_TOKEN'):\n"
        "    assert secret not in os.environ, f'leaked env {secret}'\n"
        "mode, exp, old_p, patch_p, out_p = sys.argv[1:6]\n"
        "patch = Path(patch_p).read_bytes()\n"
        "assert patch[:8] == b'SFDELTA1'\n"
        "n_files, n_inflate = struct.unpack_from('<II', patch, 8)\n"
        "assert n_files == 0 and n_inflate == 1\n"
        "n_deflate, = struct.unpack_from('<I', patch, 16 + n_inflate * 16 + 40)\n"
        "assert n_deflate == 1\n"
        "if mode == 'match':\n"
        "    Path(out_p).write_bytes(Path(exp).read_bytes())\n"
        "else:\n"
        "    Path(out_p).write_bytes(Path(exp).read_bytes() + b'MISMATCH')\n"
    )

    def run_apk(build, data, extra, warning=None):
        state["events"].clear()
        archive.write_bytes(data)
        result = publish(binary, config, metadata, archive, env, build, extra,
                         os_name="android", arch="arm64", filename="app.apk")
        assert result.returncode == 0, result.stdout + result.stderr
        if warning:
            assert warning in result.stderr, result.stderr
        else:
            assert not result.stderr, result.stderr
        return state["objects"]["latest-android-arm64.json"][0]

    # Missing --delta-apk-verify-arg is rejected by CLI.
    archive.write_bytes(apk1)
    bad = publish(binary, config, metadata, archive, env, 1,
                  ["--initial", "--delta-mode", "android-apk"],
                  os_name="android", arch="arm64", filename="app.apk")
    assert bad.returncode != 0 and "--delta-apk-verify-arg" in bad.stdout + bad.stderr

    # Initial publish (build 1).
    first = run_apk(1, apk1, ["--initial"])
    assert "raw" not in signed_payload(first)

    # Matching verifier reproduces signed APK -> delta and raw (signed APK hash/size) published.
    expected_path.write_bytes(apk2)
    match_flags = [
        "--delta-mode", "android-apk",
        "--delta-apk-verify-arg", sys.executable,
        "--delta-apk-verify-arg", str(helper),
        "--delta-apk-verify-arg", "match",
        "--delta-apk-verify-arg", str(expected_path),
    ]
    second = run_apk(2, apk2, match_flags)
    summary2, payload2 = json.loads(second), signed_payload(second)
    assert summary2["raw"] == payload2["raw"]
    assert payload2["raw"]["size"] == len(apk2)
    assert payload2["raw"]["sha256"] == hashlib.sha256(apk2).hexdigest()
    assert len(payload2["deltas"]) == 1

    # Mismatching verifier -> delta is NOT uploaded, full APK manifest still publishes with exit 0.
    expected_path.write_bytes(apk3)
    mismatch_flags = [
        "--delta-mode", "android-apk",
        "--delta-apk-verify-arg", sys.executable,
        "--delta-apk-verify-arg", str(helper),
        "--delta-apk-verify-arg", "mismatch",
        "--delta-apk-verify-arg", str(expected_path),
    ]
    third = run_apk(3, apk3, mismatch_flags, warning="APK delta applier did not reproduce the signed APK")
    assert "raw" not in json.loads(third) and "deltas" not in signed_payload(third)
    assert not any(e[0] == "PUT" and e[2].endswith(".delta") for e in state["events"])
    print("PASS android-apk: verified delta publishes signed APK raw metadata; mismatch falls back to full APK without uploading delta")

def check_large_build_delta(binary, directory, server):
    state = server.state
    origin = f"http://127.0.0.1:{server.server_port}"
    config = directory / "large-build-config.json"
    config.write_text(json.dumps({
        "backend": "s3", "public_base": origin + "/public", "endpoint": origin,
        "kind": "example-desktop", "channel": "stable", "region": "us-east-1",
        "bucket": "example", "allow_http": True,
    }))
    metadata = directory / "large-build-metadata.json"
    archive = directory / "app.bin"
    env = dict(os.environ, AWS_ACCESS_KEY_ID="test", AWS_SECRET_ACCESS_KEY="test",
               AWS_SESSION_TOKEN="example-session-token")

    old_bin = random.Random(77).randbytes(64 * 1024)
    new_bin = old_bin[:16000] + b"BUILD64" + old_bin[16007:]

    def run_bin(build, data, extra):
        state["events"].clear()
        archive.write_bytes(data)
        result = publish(binary, config, metadata, archive, env, build, extra,
                         os_name="linux", arch="x64", filename="app.bin")
        assert result.returncode == 0, result.stdout + result.stderr
        assert not result.stderr, result.stderr
        return state["objects"][LATEST][0]

    first = run_bin(10_000_000_069, old_bin, ["--initial"])
    assert signed_payload(first)["build"] == 10_000_000_069
    assert "raw" not in signed_payload(first)

    second = run_bin(10_000_000_070, new_bin, ["--delta-mode", "binary"])
    summary, payload = json.loads(second), signed_payload(second)
    assert payload["build"] == 10_000_000_070
    assert summary["raw"] == payload["raw"]
    assert summary["deltas"] == payload["deltas"]
    assert payload["raw"]["size"] == len(new_bin)
    assert payload["raw"]["sha256"] == hashlib.sha256(new_bin).hexdigest()
    delta, = payload["deltas"]
    assert delta["from"] == 10_000_000_069
    patch = state["objects"][delta["file"]][0]
    assert patch[:8] == b"SFDELTA1"
    assert len(patch) == delta["size"] < len(new_bin) * 0.8
    assert hashlib.sha256(patch).hexdigest() == delta["sha256"]
    print("PASS large-build binary delta: 10000000069 → 10000000070 emits signed raw and .delta")


def check_optional_fields_and_expires(binary, directory, server):
    state = server.state
    origin = f"http://127.0.0.1:{server.server_port}"
    config = directory / "opt-config.json"
    config.write_text(json.dumps({
        "backend": "s3", "public_base": origin + "/public", "endpoint": origin,
        "kind": "example-desktop", "channel": "stable", "region": "us-east-1",
        "bucket": "example", "allow_http": True,
    }))
    metadata = directory / "opt-metadata.json"
    archive = directory / "app.bin"
    archive.write_bytes(b"optional fields payload")
    env = dict(os.environ, AWS_ACCESS_KEY_ID="test", AWS_SECRET_ACCESS_KEY="test",
               AWS_SESSION_TOKEN="example-session-token",
               PION_RELEASE_ED25519_SEED=base64.b64encode(SEED).decode())

    def run_meta(meta, *flags, error=None):
        metadata.write_text(json.dumps(meta))
        args = [binary, "publish", str(config), "linux", "x64", str(metadata),
                "--expected-pubkey", base64.b64encode(PUBLIC_KEY).decode(),
                "--archive", str(archive), *flags]
        result = subprocess.run(args, env=env, capture_output=True, text=True, timeout=45)
        output = result.stdout + result.stderr
        if error is None:
            assert result.returncode == 0, output
            return state["objects"][LATEST][0]
        assert result.returncode != 0 and error in output, (result.returncode, output)
        return None

    # 1. Empty min_os/notes_url omitted, no expires.
    raw1 = run_meta({"version": "1.0.1", "build": 1, "file": "app.bin", "min_os": "", "notes_url": ""}, "--initial")
    outer1, payload1 = json.loads(raw1), signed_payload(raw1)
    assert "min_os" not in payload1 and "notes_url" not in payload1
    assert "expires" not in payload1 and "expires" not in outer1

    # 2. build.json expires written to both signed payload and outer JSON.
    raw2 = run_meta({"version": "1.0.2", "build": 2, "file": "app.bin", "expires": 1893456000})
    outer2, payload2 = json.loads(raw2), signed_payload(raw2)
    assert payload2["expires"] == 1893456000 and outer2["expires"] == 1893456000
    assert "min_os" not in payload2 and "notes_url" not in payload2

    # 3. --expires-sec TTL computes now + N and cross-second rerun stays AlreadyLive.
    before = int(time.time())
    raw3 = run_meta({"version": "1.0.3", "build": 3, "file": "app.bin"}, "--expires-sec", "3600")
    after = int(time.time())
    outer3, payload3 = json.loads(raw3), signed_payload(raw3)
    assert before + 3600 <= payload3["expires"] <= after + 3600, (before, payload3["expires"], after)
    assert outer3["expires"] == payload3["expires"]
    time.sleep(1.2)
    raw3_rerun = run_meta({"version": "1.0.3", "build": 3, "file": "app.bin"}, "--expires-sec", "3600")
    assert raw3_rerun == raw3, "S3 --expires-sec cross-second rerun must reuse live expires"

    # 3b. --initial + --expires-sec cross-second rerun stays AlreadyLive on a new feed.
    metadata.write_text(json.dumps({"version": "1.0.1", "build": 1, "file": "app.bin"}))
    init_args = [binary, "publish", str(config), "macos", "arm64", str(metadata),
                 "--expected-pubkey", base64.b64encode(PUBLIC_KEY).decode(),
                 "--archive", str(archive), "--initial", "--expires-sec", "3600"]
    res_init1 = subprocess.run(init_args, env=env, capture_output=True, text=True, timeout=45)
    assert res_init1.returncode == 0, res_init1.stdout + res_init1.stderr
    mac_raw1 = state["objects"]["latest-macos-arm64.json"][0]
    time.sleep(1.2)
    res_init2 = subprocess.run(init_args, env=env, capture_output=True, text=True, timeout=45)
    assert res_init2.returncode == 0, res_init2.stdout + res_init2.stderr
    assert state["objects"]["latest-macos-arm64.json"][0] == mac_raw1, "S3 --initial --expires-sec cross-second rerun must reuse live expires"

    # 4. Conflict and invalid expires rejected.
    run_meta({"version": "1.0.4", "build": 4, "file": "app.bin", "expires": 1893456000}, "--expires-sec", "60", error="both")
    run_meta({"version": "1.0.4", "build": 4, "file": "app.bin", "expires": 0}, error="positive safe integer")
    run_meta({"version": "1.0.4", "build": 4, "file": "app.bin"}, "--expires-sec", "0", error="positive")
    print("PASS optional fields & expires: empty omitted, build.json expires, --expires-sec TTL, conflict/invalid rejected")


def check_github_expires(binary, directory, server):
    state = server.state
    origin = f"http://127.0.0.1:{server.server_port}"
    config = directory / "gh-exp-config.json"
    config.write_text(json.dumps({
        "backend": "github", "owner": "publisher", "repo": "updates",
        "kind": "example-linux-x64", "channel": "stable", "allow_http": True,
        "api_base": origin + "/api", "upload_base": origin + "/upload",
        "download_base": origin + "/download",
    }))
    metadata = directory / "gh-exp-metadata.json"
    archive = directory / "archive.zip"
    archive.write_bytes(b"github expires archive")
    env = dict(os.environ, GH_TOKEN="example-github-token",
               PION_RELEASE_ED25519_SEED=base64.b64encode(SEED).decode())
    stable = state["assets"][10]

    def run_gh(build, *flags, error=None):
        state["events"].clear()
        metadata.write_text(json.dumps({"version": f"1.0.{build}", "build": build, "file": "example.zip"}))
        args = [binary, "publish", str(config), "linux", "x64", str(metadata),
                "--expected-pubkey", base64.b64encode(PUBLIC_KEY).decode(),
                "--archive", str(archive), *flags]
        res = subprocess.run(args, env=env, capture_output=True, text=True, timeout=45)
        output = res.stdout + res.stderr
        if error is None:
            assert res.returncode == 0, output
        else:
            assert res.returncode != 0 and error in output, (res.returncode, output)
        return list(state["events"])

    # Initial publish with --expires-sec, then cross-second --initial rerun -> AlreadyLive.
    run_gh(1, "--initial", "--expires-sec", "3600")
    live1 = stable[LATEST][1]
    time.sleep(1.2)
    assert run_gh(1, "--initial", "--expires-sec", "3600") == [
        ("download", "latest-stable", LATEST),
        ("download", "latest-stable", LATEST),
    ]
    assert stable[LATEST][1] == live1

    # Stage .build-2 with --expires-sec, fail rename so .build-2 stays uploaded, then retry across seconds -> 422 recovery.
    state["fail_switch"] = True
    run_gh(2, "--expires-sec", "3600", error="previous GitHub manifest restored")
    staged_name = LATEST + ".build-2"
    assert staged_name in stable
    staged_body = stable[staged_name][1]
    state["fail_switch"] = False
    time.sleep(1.2)
    events = run_gh(2, "--expires-sec", "3600")
    assert ("upload", 10, staged_name) in events
    assert events[-2:] == [("rename", 10, staged_name, LATEST), ("download", "latest-stable", LATEST)]
    assert stable[LATEST][1] == staged_body, "GitHub .build-2 422 cross-second recovery must keep staged expires"

    # Cross-second normal rerun of build 2 with --expires-sec -> AlreadyLive.
    time.sleep(1.2)
    assert run_gh(2, "--expires-sec", "3600") == [
        ("download", "latest-stable", LATEST),
        ("download", "latest-stable", LATEST),
    ]
    assert stable[LATEST][1] == staged_body
    print("PASS GitHub expires: cross-second --initial & normal AlreadyLive, .build-2 422 recovery")


def run_server(handler, state, check, binary, directory):
    with HTTPServer(("127.0.0.1", 0), handler) as server:
        server.state = state
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            check(binary, directory, server)
        finally:
            server.shutdown()
            thread.join()


def _run_in_temp(handler, state, check, binary):
    with TemporaryDirectory() as directory:
        run_server(handler, state, check, binary, Path(directory))


if __name__ == "__main__":
    binary = str(Path(sys.argv[1]).resolve())
    with TemporaryDirectory() as replay_dir, ThreadPoolExecutor(max_workers=3) as pool:
        s3_future = pool.submit(
            _run_in_temp,
            Storage,
            {"objects": {}, "events": [], "conflict": False, "bad_public": False, "public_script": []},
            check_s3,
            binary,
        )
        gh_future = pool.submit(
            _run_in_temp,
            GitHub,
            {"assets": {10: {}, 20: {}}, "tags": {"latest-stable": 10, "preview": 20},
             "next_id": 100, "events": [], "fail_switch": False, "bad_public": False,
             "public_script": [], "initial_verify_fails": 0, "reread_fails": 0},
            check_github,
            binary,
        )
        replay = pool.submit(compile_replayer, Path(replay_dir)).result()
        delta_s3_future = pool.submit(
            _run_in_temp,
            Storage,
            {"objects": {}, "events": [], "conflict": False, "bad_public": False, "public_script": []},
            lambda b, d, s: check_deltas(b, d, s, replay),
            binary,
        )
        multi_delta_future = pool.submit(
            _run_in_temp,
            Storage,
            {"objects": {}, "events": [], "conflict": False, "bad_public": False, "public_script": []},
            lambda b, d, s: check_multi_base_deltas(b, d, s, replay),
            binary,
        )
        delta_gh_future = pool.submit(
            _run_in_temp,
            GitHub,
            {"assets": {10: {}}, "tags": {"latest-stable": 10}, "next_id": 100,
             "events": [], "fail_switch": False, "bad_public": False,
             "public_script": [], "initial_verify_fails": 0, "reread_fails": 0},
            lambda b, d, s: check_deltas(b, d, s, replay),
            binary,
        )
        delta_apk_future = pool.submit(
            _run_in_temp,
            Storage,
            {"objects": {}, "events": [], "conflict": False, "bad_public": False, "public_script": []},
            check_android_apk_delta,
            binary,
        )
        delta_large_future = pool.submit(
            _run_in_temp,
            Storage,
            {"objects": {}, "events": [], "conflict": False, "bad_public": False, "public_script": []},
            check_large_build_delta,
            binary,
        )
        opt_future = pool.submit(
            _run_in_temp,
            Storage,
            {"objects": {}, "events": [], "conflict": False, "bad_public": False, "public_script": []},
            check_optional_fields_and_expires,
            binary,
        )
        gh_exp_future = pool.submit(
            _run_in_temp,
            GitHub,
            {"assets": {10: {}}, "tags": {"latest-stable": 10}, "next_id": 100,
             "events": [], "fail_switch": False, "bad_public": False,
             "public_script": [], "initial_verify_fails": 0, "reread_fails": 0},
            check_github_expires,
            binary,
        )
        for future in (s3_future, gh_future, delta_s3_future, multi_delta_future, delta_gh_future, delta_apk_future, delta_large_future, opt_future, gh_exp_future):
            future.result()
