"""Exercise a built publisher against a loopback HTTP server."""
import base64
import hashlib
import json
import os
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Thread
import time
from urllib.parse import parse_qs, unquote, urlsplit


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
        if public and state["public_script"]:
            status, body = state["public_script"].pop(0)
            return self.reply(status, body)
        if public and state["bad_public"]:
            return self.reply(200, state["bad_public"])
        stored = state["objects"].get(name)
        if stored is None:
            return self.reply(404)
        data, etag = stored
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
        if name == LATEST:
            if self.headers.get("Cache-Control") != "no-store":
                return self.reply(400)
            if current is None:
                if self.headers.get("If-None-Match") != "*" or "if-none-match" not in auth:
                    return self.reply(428)
            elif self.headers.get("If-Match") != current[1] or "if-match" not in auth:
                return self.reply(412)
            if state["conflict"]:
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
    previous = objects[LATEST][0]
    check_summary(previous)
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
    state["bad_public"] = previous
    run(5, error="differs from the just-published manifest")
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


def publish(binary, config, metadata, archive, environment, build, flags, *, os_name="linux", arch="x64", key=PUBLIC_KEY, seed=SEED):
    metadata.write_text(json.dumps({
        "version": f"1.0.{build}", "build": build, "file": "example.zip",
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
            return self.reply(200, asset[1])
        assert self.headers.get("Authorization") == "Bearer example-github-token"
        if url.path.startswith(self.API + "/tags/"):
            tag = unquote(url.path[len(self.API + "/tags/"):])
            if tag not in state["tags"]:
                return self.reply(404)
            return self.json_reply(200, {"id": state["tags"][tag], "draft": False})
        assert url.path.startswith(self.API + "/") and url.path.endswith("/assets")
        release_id = int(url.path.split("/")[-2])
        return self.json_reply(200, [
            {"name": name, "id": asset[0]} for name, asset in state["assets"][release_id].items()
        ])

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
    state["bad_public"] = original[1]
    run(3, error="differs from the just-published manifest")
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


if __name__ == "__main__":
    binary = str(Path(sys.argv[1]).resolve())
    with TemporaryDirectory() as directory:
        run_server(Storage, {"objects": {}, "events": [], "conflict": False, "bad_public": False, "public_script": []},
                   check_s3, binary, Path(directory))
        run_server(GitHub, {"assets": {10: {}, 20: {}}, "tags": {"latest-stable": 10, "preview": 20},
                            "next_id": 100, "events": [], "fail_switch": False, "bad_public": False,
                            "public_script": [], "initial_verify_fails": 0, "reread_fails": 0},
                   check_github, binary, Path(directory))
