"""Packs what `build.sh` made and what stands around it into the two files of a release:

    python3 pack.py <directory>

`ffmpeg-web-<version>.tgz` is for `npm install`, `ffmpeg-web-<version>.zip` holds the same, and `SHA256SUMS` stands beside
them. The same input always gives the same bytes."""

import gzip
import hashlib
import io
import json
import sys
import tarfile
import zipfile
from pathlib import Path

here = Path(__file__).resolve().parent
out = Path(sys.argv[1])
about = json.loads((here / "package.json").read_text())
name = f"{about['name']}-{about['version']}"

files = {"LICENSE": (here / "../../../LICENSE").read_bytes()}
for wanted in ["package.json", "README.md", *about["files"]]:
    path = here / wanted
    found = [path] if path.is_file() else sorted(p for p in path.rglob("*") if p.is_file())
    if not found:
        sys.exit(f"there is no {wanted}" + (": run `sh build.sh` first" if wanted == "dist" else ""))
    files |= {p.relative_to(here).as_posix(): p.read_bytes() for p in found}
if not {
    "dist/ffmpeg-core.mjs",
    "dist/ffmpeg-core.wasm",
    "dist/rnnoise.wasm",
    "dist/licenses/ffmpeg-LGPL-2.1.txt",
    "dist/licenses/rnnoise-BSD-3.txt",
} <= files.keys():
    sys.exit("dist/ is not whole: run `sh build.sh link`")


def sums(of):
    return "".join(f"{hashlib.sha256(data).hexdigest()}  {path}\n" for path, data in sorted(of.items())).encode()


files["SHA256SUMS"] = sums(files)

tar = io.BytesIO()
with tarfile.open(fileobj=tar, mode="w", format=tarfile.USTAR_FORMAT) as archive:
    for path, data in sorted(files.items()):
        entry = tarfile.TarInfo(f"package/{path}")  # the name that npm asks for
        entry.size, entry.mode, entry.mtime = len(data), 0o644, 499162500  # 1985, as `npm pack` has it
        archive.addfile(entry, io.BytesIO(data))
zipped = io.BytesIO()
with zipfile.ZipFile(zipped, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
    for path, data in sorted(files.items()):
        entry = zipfile.ZipInfo(f"{name}/{path}", (1985, 10, 26, 8, 15, 0))
        entry.compress_type, entry.external_attr, entry.create_system = zipfile.ZIP_DEFLATED, 0o100644 << 16, 3
        archive.writestr(entry, data)

made = {f"{name}.tgz": gzip.compress(tar.getvalue(), 9, mtime=0), f"{name}.zip": zipped.getvalue()}
out.mkdir(parents=True, exist_ok=True)
for path, data in (made | {"SHA256SUMS": sums(made)}).items():
    (out / path).write_bytes(data)
    print(f"{len(data):>10} {out / path}")
