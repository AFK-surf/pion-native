#!/usr/bin/env python3
"""Reproducible PP-OCRv5 Mobile -> ncnn FP16 -> .pocr single-pack converter.

Fetches official PaddlePaddle/PP-OCRv5_mobile_det and PaddlePaddle/PP-OCRv5_mobile_rec
from Hugging Face, extracts the UTF-8 character dictionary from inference.yml, converts
both Paddle models to ONNX (paddle2onnx) and then to FP16 ncnn via pnnx, and packs all
5 artifacts into a single deterministic POCR0001 bundle with SHA-256 and exact byte count.

Requirements (e.g. inside an isolated uv venv with Python 3.10+):
  pip install paddlepaddle paddle2onnx pnnx numpy packaging pyyaml
"""

import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import urllib.request

import yaml

# Pinned upstream Hugging Face revisions for reproducible conversion.
DET_REV = "0d63e78e2b680928f6b1747d76a08db6e645efb7"
REC_REV = "682f20538d8c086cb2128e5cfac775e6c4904e85"
DET_BASE = f"https://huggingface.co/PaddlePaddle/PP-OCRv5_mobile_det/resolve/{DET_REV}"
REC_BASE = f"https://huggingface.co/PaddlePaddle/PP-OCRv5_mobile_rec/resolve/{REC_REV}"


def download(url: str, dst: str) -> None:
    if os.path.exists(dst):
        return
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    tmp = dst + ".part"
    print(f"Downloading {url} -> {dst}")
    urllib.request.urlretrieve(url, tmp)
    os.replace(tmp, dst)


def extract_dict_from_yml(yml_path: str, dict_out: str) -> int:
    """Extracts PostProcess.character_dict from PP-OCRv5_mobile_rec/inference.yml using YAML parser."""
    with open(yml_path, "r", encoding="utf-8") as f:
        cfg = yaml.safe_load(f)
    chars = (cfg or {}).get("PostProcess", {}).get("character_dict")
    if not isinstance(chars, list) or not chars:
        raise RuntimeError(f"PostProcess.character_dict not found in {yml_path}")
    with open(dict_out, "w", encoding="utf-8", newline="\n") as f:
        for ch in chars:
            s = str(ch)
            if "\n" in s or "\r" in s:
                raise RuntimeError(f"unexpected newline in dictionary entry: {s!r}")
            f.write(s + "\n")
    return len(chars)


def pack_pocr(det_param: str, det_bin: str, rec_param: str, rec_bin: str, dict_txt: str, out_path: str) -> None:
    parts = [open(p, "rb").read() for p in (det_param, det_bin, rec_param, rec_bin, dict_txt)]
    hdr = b"POCR0001" + struct.pack("<5Q", *(len(p) for p in parts))
    tmp = out_path + ".part"
    with open(tmp, "wb") as f:
        f.write(hdr)
        for p in parts:
            f.write(p)
    os.replace(tmp, out_path)
    data = open(out_path, "rb").read()
    sha = hashlib.sha256(data).hexdigest()
    print(f"Packed {out_path}: bytes={len(data)} sha256={sha}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", required=True, help="working directory for downloads and intermediates")
    ap.add_argument("--out", required=True, help="output .pocr file path")
    ap.add_argument("--pack-only", action="store_true", help="only pack existing det/rec ncnn files + dict in --work")
    args = ap.parse_args()

    work = os.path.abspath(args.work)
    os.makedirs(work, exist_ok=True)

    if args.pack_only:
        pack_pocr(
            os.path.join(work, "det.ncnn.param"),
            os.path.join(work, "det.ncnn.bin"),
            os.path.join(work, "rec.ncnn.param"),
            os.path.join(work, "rec.ncnn.bin"),
            os.path.join(work, "dict.txt"),
            args.out,
        )
        return 0

    for name in ("inference.json", "inference.pdiparams", "inference.yml"):
        download(f"{DET_BASE}/{name}", os.path.join(work, "det", name))
        download(f"{REC_BASE}/{name}", os.path.join(work, "rec", name))

    dict_path = os.path.join(work, "dict.txt")
    nchars = extract_dict_from_yml(os.path.join(work, "rec", "inference.yml"), dict_path)
    print(f"Extracted {nchars} dictionary entries to {dict_path}")

    p2o = shutil.which("paddle2onnx")
    pnnx = shutil.which("pnnx")
    if not p2o or not pnnx:
        print("Missing converter tools (need paddle2onnx and pnnx on PATH).", file=sys.stderr)
        return 2

    subprocess.check_call([
        p2o,
        "--model_dir", os.path.join(work, "det"),
        "--model_filename", "inference.json",
        "--params_filename", "inference.pdiparams",
        "--save_file", os.path.join(work, "det.onnx"),
        "--opset_version", "14",
    ])
    subprocess.check_call([
        p2o,
        "--model_dir", os.path.join(work, "rec"),
        "--model_filename", "inference.json",
        "--params_filename", "inference.pdiparams",
        "--save_file", os.path.join(work, "rec.onnx"),
        "--opset_version", "14",
    ])
    subprocess.check_call([
        pnnx, os.path.join(work, "det.onnx"),
        "inputshape=[1,3,640,640]", "inputshape2=[1,3,960,960]", "fp16=1",
    ], cwd=work)
    subprocess.check_call([
        pnnx, os.path.join(work, "rec.onnx"),
        "inputshape=[1,3,48,320]", "inputshape2=[1,3,48,1600]", "fp16=1",
    ], cwd=work)

    pack_pocr(
        os.path.join(work, "det.ncnn.param"),
        os.path.join(work, "det.ncnn.bin"),
        os.path.join(work, "rec.ncnn.param"),
        os.path.join(work, "rec.ncnn.bin"),
        dict_path,
        args.out,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
