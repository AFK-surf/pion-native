#!/usr/bin/env python3
"""Summarizes differential container harness outputs from `compare.sh`."""
import glob
import os
import sys
from collections import defaultdict


def load_side(side_dir):
    desc = {}
    recs = {}
    wps = {}
    byt = {}
    ends = set()
    files = sorted(glob.glob(os.path.join(side_dir, "*.tsv")))
    malformed = 0
    for path in files:
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            for raw in fh:
                line = raw.rstrip("\n")
                if not line:
                    continue
                parts = line.split("\t")
                tag = parts[0]
                if tag == "DESC" and len(parts) >= 4:
                    desc[(parts[1], parts[2])] = parts[3]
                elif tag == "REC" and len(parts) >= 7:
                    recs[(parts[1], parts[2], parts[3], parts[4])] = (parts[5], parts[6])
                elif tag == "WP" and len(parts) >= 5:
                    wps[(parts[1], parts[2])] = (parts[3], parts[4])
                elif tag == "BYTES" and len(parts) >= 6:
                    byt[(parts[1], parts[2], parts[3])] = (int(parts[4]), int(parts[5]))
                elif tag == "END" and len(parts) >= 3:
                    ends.add((parts[1], parts[2]))
                else:
                    malformed += 1
    return {
        "files": len(files),
        "ends": ends,
        "desc": desc,
        "recs": recs,
        "wps": wps,
        "bytes": byt,
        "malformed": malformed,
    }


def fmt_mb(n):
    return f"{n / 1e6:.2f} MB"


def main():
    if len(sys.argv) < 7:
        sys.stderr.write("usage: summarize.py <out_dir> <old_label> <new_label> <elapsed_s> <kinds> <run_rc>\n")
        return 2

    out_dir, old_lbl, new_lbl, elapsed_s, kinds_csv, run_rc_s = sys.argv[1:7]
    run_rc = int(run_rc_s)
    show = int(os.environ.get("SHOW", "5"))
    max_growth_pct = float(os.environ.get("MAX_BYTE_GROWTH_PCT", "10"))
    # `pion_ffmpeg`'s seekable feed prefetches up to FEED_MOST (2 MiB) asynchronously; one in-flight
    # prefetch racing `feed_close` can add up to 2 MiB to a single film, so per-film checks use a
    # 2 MiB floor while the per-kind aggregate catches smaller systematic byte growth.
    feed_most = 2 * 1024 * 1024

    old = load_side(os.path.join(out_dir, "old"))
    new = load_side(os.path.join(out_dir, "new"))

    fail = run_rc != 0
    if old["files"] == 0 or new["files"] == 0 or len(old["ends"]) != old["files"] or len(new["ends"]) != new["files"]:
        fail = True
    if old["ends"] != new["ends"] or old["malformed"] > 0 or new["malformed"] > 0:
        fail = True

    # Aggregate stats by (kind, subcat)
    stats = defaultdict(lambda: {"total": 0, "same": 0, "improved": 0, "regress": 0})
    both_bad = defaultdict(int)
    examples = defaultdict(list)

    # 1. Standard REC records
    all_rec_keys = sorted(set(old["recs"]) | set(new["recs"]))
    for key in all_rec_keys:
        kind, subcat, cid, check = key
        st = stats[(kind, subcat)]
        st["total"] += 1
        ov = old["recs"].get(key)
        nv = new["recs"].get(key)
        if ov is None or nv is None:
            st["regress"] += 1
            examples[(kind, subcat)].append((cid, check, f"old={ov}", f"new={nv}", old["desc"].get((kind, cid), "")))
            continue
        ot, oval = ov
        nt, nval = nv
        if ot == "BAD" and nt == "BAD":
            both_bad[(kind, subcat)] += 1
        if ot == nt and oval == nval:
            st["same"] += 1
        elif ot == "BAD" and nt == "OK":
            st["improved"] += 1
        else:
            st["regress"] += 1
            examples[(kind, subcat)].append(
                (cid, check, f"[{ot}] {oval}", f"[{nt}] {nval}", new["desc"].get((kind, cid), old["desc"].get((kind, cid), "")))
            )

    # 2. AVI W vs P parity records
    all_wp_keys = sorted(set(old["wps"]) | set(new["wps"]))
    for key in all_wp_keys:
        cid, sub = key
        group = ("avi", "W_vs_P")
        st = stats[group]
        st["total"] += 1
        ov = old["wps"].get(key)
        nv = new["wps"].get(key)
        if ov is None or nv is None:
            st["regress"] += 1
            examples[group].append((cid, sub, f"old={ov}", f"new={nv}", old["desc"].get(("avi", cid), "")))
            continue
        ow, op = ov
        nw, np_ = nv
        if ow != op and nw != np_:
            both_bad[group] += 1
        if ow == nw and op == np_:
            st["same"] += 1
        elif (ow != op) and (nw == np_) and (op == np_):
            st["improved"] += 1
        else:
            st["regress"] += 1
            examples[group].append(
                (cid, sub, f"W=({ow}) P=({op})", f"W=({nw}) P=({np_})", new["desc"].get(("avi", cid), ""))
            )

    # 3. Seekable feed open-read bytes
    byte_totals = defaultdict(lambda: [0, 0])  # kind -> [old_sum, new_sum]
    all_byte_keys = sorted(set(old["bytes"]) | set(new["bytes"]))
    for key in all_byte_keys:
        kind, cid, label = key
        group = (kind, "feed_bytes")
        st = stats[group]
        st["total"] += 1
        ov = old["bytes"].get(key)
        nv = new["bytes"].get(key)
        if ov is None or nv is None:
            st["regress"] += 1
            examples[group].append((cid, label, f"old={ov}", f"new={nv}", old["desc"].get((kind, cid), "")))
            continue
        osent, ofile = ov
        nsent, nfile = nv
        byte_totals[kind][0] += osent
        byte_totals[kind][1] += nsent
        delta = nsent - osent
        pct = (delta * 100.0 / osent) if osent > 0 else (100.0 if delta > 0 else 0.0)
        if delta > feed_most and pct > max_growth_pct:
            st["regress"] += 1
            examples[group].append(
                (cid, label, f"{osent} / {ofile} B", f"{nsent} / {nfile} B (+{delta} B, +{pct:.1f}%)", new["desc"].get((kind, cid), ""))
            )
        elif delta < -feed_most and (-delta * 100.0 / max(osent, 1)) > max_growth_pct:
            st["improved"] += 1
        else:
            st["same"] += 1

    for kind in sorted(byte_totals):
        ob, nb = byte_totals[kind]
        delta = nb - ob
        pct = (delta * 100.0 / ob) if ob > 0 else 0.0
        if delta > feed_most and pct > max_growth_pct:
            group = (kind, "feed_bytes")
            st = stats[group]
            st["total"] += 1
            st["regress"] += 1
            examples[group].append(
                ("TOTAL", "feed_sum", f"{ob} B ({fmt_mb(ob)})", f"{nb} B ({fmt_mb(nb)}, +{delta} B, +{pct:.1f}%)", "")
            )

    # Print clean summary table
    print(f"Container diff: old={old_lbl} vs new={new_lbl} | kinds={kinds_csv} | wall={elapsed_s}s")
    print(
        f"Workers: old={len(old['ends'])}/{old['files']} new={len(new['ends'])}/{new['files']} "
        f"| films: old={len(old['desc'])} new={len(new['desc'])}"
    )
    print()
    print(f"{'kind':<6} {'category':<14} {'checks':>7} {'same':>7} {'impr':>6} {'regress':>8}")
    print("-" * 54)

    tot_checks = tot_same = tot_impr = tot_reg = 0
    for kind, subcat in sorted(stats.keys()):
        st = stats[(kind, subcat)]
        tot_checks += st["total"]
        tot_same += st["same"]
        tot_impr += st["improved"]
        tot_reg += st["regress"]
        print(f"{kind:<6} {subcat:<14} {st['total']:>7} {st['same']:>7} {st['improved']:>6} {st['regress']:>8}")
    print("-" * 54)
    print(f"{'TOTAL':<21} {tot_checks:>7} {tot_same:>7} {tot_impr:>6} {tot_reg:>8}")

    tot_both_bad = sum(both_bad.values())
    if tot_both_bad > 0:
        cats = ", ".join(f"{k}/{s}: {n}" for (k, s), n in sorted(both_bad.items()))
        print(f"\nBAD in both states: {tot_both_bad} ({cats})")
    else:
        print("\nBAD in both states: 0")

    if byte_totals:
        print()
        print("Feed open-read bytes (seekable):")
        for kind in sorted(byte_totals):
            ob, nb = byte_totals[kind]
            diff = nb - ob
            pct = (diff * 100.0 / ob) if ob > 0 else 0.0
            print(f"  {kind:<4}: old {fmt_mb(ob)} -> new {fmt_mb(nb)} ({diff:+d} B, {pct:+.1f}%)")

    if tot_reg > 0:
        fail = True
        print()
        print("Regressions / diffs:")
        for group in sorted(examples):
            items = examples[group]
            if not items:
                continue
            print(f"  [{group[0]}/{group[1]}] {len(items)} issue(s):")
            for cid, check, ov, nv, dsc in items[:show]:
                print(f"    - {cid} {check}:")
                print(f"        old: {ov}")
                print(f"        new: {nv}")
                if dsc:
                    print(f"        film: {dsc}")
            if len(items) > show:
                print(f"    ... and {len(items) - show} more (raise SHOW to see all)")

    if fail:
        print("\nRESULT: FAIL")
        return 1
    print("\nRESULT: PASS (0 regressions)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
