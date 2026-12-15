#!/usr/bin/env python3
"""Per-unit attribution from `pionc run --profile` reports (`bench/shell_e2e`).

Allocation and reference-count numbers come from two `--profile=alloc,rc` (or `cpu,alloc,rc`)
reports of the same command that differ only in how many units of work they do (`--base`: 0
units, `--run`: `--units`); their difference divided by the units is the exact per-unit cost,
with the process start, the TLS configurations and the handshake cancelled out. CPU shares come
from a separate `--profile=cpu` report (`--cpu`), because `--profile=rc` builds with out-of-line
RC operations and every profiled event costs CPU of its own (the `pion_prof_*` frames, left out
of the shares below).

usage: profile_attr.py --base B.json --run R.json --units N --unit "DATAGRAM echo" [--cpu C.json]
"""

import argparse
import json
import re


def load(p):
    with open(p) as f:
        return json.load(f)


def pkg(f):
    p = re.sub(r"__[0-9a-f]{8}$", "", f.get("pkg") or "")
    return p or f.get("category", "?")


def per_unit(run, base, units, get):
    return (get(run) - get(base)) / units


def by_key(report, key_fn, field):
    out = {}
    for f in report.get("top_functions", []):
        k = key_fn(f)
        out[k] = out.get(k, 0) + (f.get(field) or 0)
    return out


def rc_total(r):
    rc = r["rc"]
    return rc["inc"] + rc["dec"] + rc["atomic_inc"] + rc["atomic_dec"]


# CPU classes, by function name (first match wins); Pion functions not matched here are
# attributed to their package. `compress` is `crypto_accel`'s portable SHA-256 block function before
# 0.1.8 (`sha256_portable` since); its SHA-NI / ARMv8 and, since 0.1.8, AVX2 / SSSE3 kernels appear
# under their own names when the CPU has them. `fe64_*` / `x25519_fe64` are the radix-2^64 BMI2 + ADX
# X25519 of 0.1.11, `tail_and_lengths` and `finish_fused_tag` (0.1.15) its AES-GCM tail,
# and `wide_seal` / `wide_open` / `use_wide` its
# VAES AES-GCM, counted with Curve25519 and AES-GCM; `ge64_*` / `ed64_*` / `fe51_to_fe64` /
# `ed25519_base_fe64` / `x25519_base_fe64` are the radix-2^64 Ed25519 (and fixed-base X25519) of
# 0.1.12, counted with Curve25519. Only C functions (`external`) count as Curve25519 and AES-GCM:
# the Pion `aes_*` / `aes_backend_*` wrappers in `crypto` / `crypto_accel` stay with their package.
EXTERNAL_IO = ("[external]", "recv_mmsg", "fill_tx", "prepare_msg.isra.0", "make_sockaddr.constprop.0",
               "acquire", "release", "pion_udp_send", "pion_udp_recv", "enc_push", "wr_i32", "wr_u32")
SHA256_KERNELS = ("compress", "sha256_portable", "sha256_ni", "sha256_armv8", "sha256_avx2", "sha256_ssse3")
CPU_CLASSES = [
    ("profiler (excluded)", lambda f: f["name"].startswith("pion_prof_")),
    ("SHA-256 / HMAC / HKDF (C)", lambda f: f["name"] in SHA256_KERNELS
        or f["name"].startswith(("pion_crypto_accel_sha256", "pion_crypto_accel_hmac", "pion_crypto_accel_expand",
                                 "ctx_"))),
    ("Curve25519: X25519 + Ed25519 (C)", lambda f: f.get("category") == "external" and re.match(
        r"(ge_|ge64_|fe_|fe64_|fe51_to_fe64|x25519_|ed25519_base_fe64|precomp_|ed_|ed64_|sc_|wnaf|sha512|"
        r"pion_crypto_accel_(x25519|ed25519|sha512))", f["name"])),
    ("ML-KEM-768 (C)", lambda f: re.match(
        r"(keccak|rej_uniform|poly|kpke|basemul|ntt|invntt|pion_crypto_accel_mlkem)", f["name"])),
    ("AES-128-GCM + header protection (C)", lambda f: f.get("category") == "external" and re.match(
        r"(pion_crypto_accel_(seal|open|encrypt_block)|ghash|aes|wide_seal|wide_open|use_wide|tail_and_lengths|finish_fused_tag)",
        f["name"])),
    ("kernel / libc / udp bridge", lambda f: f["name"] in EXTERNAL_IO),
    ("RC inc/dec/destroy (#811)", lambda f: f["name"] in ("pion_rc_inc", "pion_rc_dec") or f.get("category") == "runtime_rc"),
    ("StringBuilder push_byte (#812)", lambda f: f["name"].startswith("pion_strbuf_push")),
    ("allocator", lambda f: f.get("category") == "runtime_mem"),
    ("other runtime / C", lambda f: f.get("category") in ("runtime_std", "external")),
]


def cpu_table(c, top):
    listed = sum(f.get("self_cpu_samples", 0) for f in c["top_functions"])
    total = c.get("total_cpu_samples") or listed
    classes = {}
    users = []
    for f in c["top_functions"]:
        s = f.get("self_cpu_samples", 0)
        if not s:
            continue
        for name, pred in CPU_CLASSES:
            if pred(f):
                classes[name] = classes.get(name, 0) + s
                break
        else:
            k = "Pion code: " + pkg(f)
            classes[k] = classes.get(k, 0) + s
            users.append(f)
    prof = classes.pop("profiler (excluded)", 0)
    # Denominator: every sample of the process except the profiler's own frames; samples of
    # functions outside the report's function list are a row of their own, never dropped.
    denom = total - prof
    rest = total - listed
    if rest > 0:
        classes["outside the reported function list"] = rest
    lines = [f"CPU: {total} samples, {denom} outside the profiler ({prof} in `pion_prof_*` left out; "
             f"{len(c['top_functions'])} functions listed, {rest} samples outside them; "
             f"{c.get('wall_ms', 0):.0f} ms wall, interval {c.get('observed_cpu_interval_us')} µs)", "",
             "| class | self samples | share |", "| --- | ---: | ---: |"]
    for k, v in sorted(classes.items(), key=lambda kv: -kv[1]):
        lines.append(f"| {k} | {v} | {100 * v / denom:.1f}% |")
    lines += ["", "| top functions (self CPU, profiler excluded) | package | share |", "| --- | --- | ---: |"]
    fs = [f for f in c["top_functions"] if f.get("self_cpu_samples") and not f["name"].startswith("pion_prof_")]
    for f in sorted(fs, key=lambda f: -f["self_cpu_samples"])[:top]:
        lines.append(f"| `{f['name']}` | {pkg(f)} | {100 * f['self_cpu_samples'] / denom:.1f}% |")
    return lines


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--base", required=True)
    ap.add_argument("--run", required=True)
    ap.add_argument("--units", type=int, required=True)
    ap.add_argument("--unit", default="unit")
    ap.add_argument("--cpu")
    ap.add_argument("--top", type=int, default=12)
    a = ap.parse_args()
    b, r, n = load(a.base), load(a.run), a.units
    lines = [f"Per {a.unit} (difference of {n:,} units and 0 units):", "",
             "| measure | per " + a.unit + " |", "| --- | ---: |"]
    lines.append(f"| managed heap objects allocated | {per_unit(r, b, n, lambda x: x['managed']['alloc_count']):.2f} |")
    lines.append(f"| managed bytes allocated | {per_unit(r, b, n, lambda x: x['managed']['alloc_bytes']):.0f} B |")
    lines.append(f"| backing (payload) allocations | {per_unit(r, b, n, lambda x: x['backing']['alloc_count']):.2f} |")
    lines.append(f"| RC operations (inc + dec) | {per_unit(r, b, n, rc_total):.1f} |")
    lines.append(f"| RC inc / dec | {per_unit(r, b, n, lambda x: x['rc']['inc']):.1f} / "
                 f"{per_unit(r, b, n, lambda x: x['rc']['dec']):.1f} |")
    reasons = sorted({x["reason"] for x in r["alloc_reasons"]})
    rb = {x["reason"]: x["count"] for x in b["alloc_reasons"]}
    rr = {x["reason"]: x["count"] for x in r["alloc_reasons"]}
    lines += ["", "| allocation reason | per " + a.unit + " |", "| --- | ---: |"]
    for k in sorted(reasons, key=lambda k: -(rr.get(k, 0) - rb.get(k, 0))):
        v = (rr.get(k, 0) - rb.get(k, 0)) / n
        if abs(v) >= 0.005:
            tag = " (#813)" if k in ("alloc:result", "alloc:option", "alloc:scalar_tuple") else ""
            lines.append(f"| `{k}`{tag} | {v:.2f} |")
    totals = {"alloc_count": per_unit(r, b, n, lambda x: x["managed"]["alloc_count"]),
              "rc_ops": per_unit(r, b, n, rc_total)}
    for field, title in (("alloc_count", "heap objects"), ("rc_ops", "RC ops")):
        kb, kr = by_key(b, pkg, field), by_key(r, pkg, field)
        listed = (sum(kr.values()) - sum(kb.values())) / n
        lines += ["", f"{title} per {a.unit}: {totals[field]:.2f} in all, {listed:.2f} attributed to the "
                      f"{len(r['top_functions'])} listed functions, {totals[field] - listed:.2f} outside them "
                      "(not in the list, or with no Pion frame to attribute to)",
                  "", f"| package | {title} per {a.unit} |", "| --- | ---: |"]
        for k in sorted(kr, key=lambda k: -(kr[k] - kb.get(k, 0))):
            v = (kr[k] - kb.get(k, 0)) / n
            if v >= 0.05:
                lines.append(f"| {k} | {v:.2f} |")
        fb = by_key(b, lambda f: (f["name"], pkg(f)), field)
        fr = by_key(r, lambda f: (f["name"], pkg(f)), field)
        lines += ["", f"| function | package | {title} per {a.unit} |", "| --- | --- | ---: |"]
        for k in sorted(fr, key=lambda k: -(fr[k] - fb.get(k, 0)))[:a.top]:
            v = (fr[k] - fb.get(k, 0)) / n
            if v >= 0.05:
                lines.append(f"| `{k[0]}` | {k[1]} | {v:.2f} |")
    if a.cpu:
        lines += [""] + cpu_table(load(a.cpu), a.top)
    print("\n".join(lines))


if __name__ == "__main__":
    main()
