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
from urllib.parse import parse_qs, unquote, urlsplit


SEED = bytes.fromhex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60")
PUBLIC_KEY = bytes.fromhex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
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
                       AWS_SESSION_TOKEN="example-session-token",
                       PION_RELEASE_ED25519_SEED=base64.b64encode(SEED).decode())
    objects = state["objects"]

    def run(build, *flags, key=PUBLIC_KEY, error=None):
        state["events"].clear()
        result = publish(binary, config, metadata, archive, environment, build, flags, key=key)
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
    assert run(1, error="greater than live build") == [("GET", "example", LATEST)]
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

    state["bad_public"] = previous
    run(3, error="differs from the just-published manifest")
    assert payload()["build"] == 3
    state["bad_public"] = b'{"signed":{}}'
    run(4, error="signed envelope missing key")
    assert payload()["build"] == 4
    print("PASS S3: first publish, key/build checks, immutable collision, ETag conflict, retry, public verification failure")


def publish(binary, config, metadata, archive, environment, build, flags, *, os_name="linux", arch="x64", key=PUBLIC_KEY):
    metadata.write_text(json.dumps({
        "version": f"1.0.{build}", "build": build, "file": "example.zip",
        "min_os": "10.15", "notes_url": "https://example.com/notes",
    }))
    args = [binary, "publish", str(config), os_name, arch, str(metadata),
            "--expected-pubkey", base64.b64encode(key).decode(),
            "--archive", str(archive), *flags]
    return subprocess.run(args, env=environment, capture_output=True, text=True, timeout=15)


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
            tag, name = unquote(url.path[len(self.DOWNLOAD) + 1:]).split("/")
            state["events"].append(("download", tag, name))
            asset = state["assets"][state["tags"][tag]].get(name)
            if asset is None:
                return self.reply(404)
            if state["bad_public"] and name == LATEST and len(state["events"]) > 1 and state["events"][-2][0] == "rename":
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
    environment = dict(os.environ, GH_TOKEN="example-github-token",
                       PION_RELEASE_ED25519_SEED=base64.b64encode(SEED).decode())
    options = {
        "backend": "github", "owner": "publisher", "repo": "updates",
        "kind": "example-linux-x64", "channel": "stable", "allow_http": True,
        "api_base": origin + "/api", "upload_base": origin + "/upload",
        "download_base": origin + "/download",
    }
    stable, beta = state["assets"][10], state["assets"][20]

    def run(build, *flags, error=None, os_name="linux", arch="x64"):
        config.write_text(json.dumps(options))
        state["events"].clear()
        result = publish(binary, config, metadata, archive, environment, build, flags, os_name=os_name, arch=arch)
        output = result.stdout + result.stderr
        if error is None:
            assert result.returncode == 0, output
        else:
            assert result.returncode != 0 and error in output, (result.returncode, output)
        return list(state["events"])

    assert run(1, "--initial") == [
        ("download", "latest-stable", LATEST),
        ("upload", 10, "linux-x64-1-example.zip"),
        ("upload", 10, LATEST),
        ("download", "latest-stable", LATEST),
    ]
    check_summary(stable[LATEST][1])
    original = stable[LATEST]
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
    events = run(2)
    assert ("rename", 10, LATEST, LATEST + ".previous-1") in events
    assert events[-2:] == [
        ("rename", 10, LATEST + ".build-2", LATEST),
        ("download", "latest-stable", LATEST),
    ]
    assert signed_payload(stable[LATEST][1])["build"] == 2
    assert stable["latest-macos-arm64.json"] == macos
    assert signed_payload(beta[LATEST][1])["build"] == 1
    state["bad_public"] = original[1]
    run(3, error="differs from the just-published manifest")
    assert signed_payload(stable[LATEST][1])["build"] == 3
    options["allow_http"] = False
    assert run(4, error="overrides require allow_http") == []
    print("PASS GitHub: shared platform tag, alternate channel tag, asset ordering, rename recovery, immutable collision, public verification failure")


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
        run_server(Storage, {"objects": {}, "events": [], "conflict": False, "bad_public": False},
                   check_s3, binary, Path(directory))
        run_server(GitHub, {"assets": {10: {}, 20: {}}, "tags": {"latest-stable": 10, "preview": 20},
                            "next_id": 100, "events": [], "fail_switch": False, "bad_public": False},
                   check_github, binary, Path(directory))
