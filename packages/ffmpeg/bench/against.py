#!/usr/bin/env python3
"""Runs each job of `against.sh` with the `ffmpeg` command and with the library, in turn, and prints one table."""
import argparse
import http.server
import json
import multiprocessing
import os
import random
import re
import shlex
import shutil
import statistics
import subprocess
import sys
import threading
import time

FF = ["ffmpeg", "-hide_banner", "-v", "error", "-nostdin", "-y"]
WIDE = "1920x1080"
FLAG = 1.2


def run(cmd, **more):
    done = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, **more)
    if done.returncode != 0:
        raise RuntimeError("%s: %s" % (" ".join(cmd)[:300], done.stderr.decode(errors="replace")[-600:]))
    return done.stdout.decode(errors="replace")


# ---- the films ----

class Films:
    """Made from FILM the first time a job asks for one."""

    def __init__(self, film, out):
        self.film, self.dir = os.path.abspath(film), os.path.join(out, "films")
        os.makedirs(self.dir, exist_ok=True)

    def make(self, name, *args):
        path = os.path.join(self.dir, name)
        if not os.path.exists(path):
            part = os.path.join(self.dir, "part-" + name)
            run(FF + list(args) + [part])
            os.rename(part, path)
        return path

    def raw(self, name, frames, fmt, size=WIDE):
        w, h = size.split("x")
        return self.make(name, "-ss", "60", "-i", self.film, "-frames:v", str(frames), "-vf",
                         "scale=%s:%s:in_color_matrix=bt709:out_color_matrix=bt709" % (w, h), "-pix_fmt", fmt, "-f", "rawvideo")

    def __getattr__(self, name):
        path = getattr(type(self), "f_" + name)(self)
        setattr(self, name, path)
        return path

    def f_ten(self):  # the film, with one stereo track
        return self.make("ten.mp4", "-i", self.film, "-map", "0:v:0", "-map", "0:a:0", "-c:v", "copy", "-c:a", "aac",
                         "-ac", "2", "-b:a", "160k", "-t", "600", "-movflags", "+faststart")

    def f_ten_mkv(self):
        return self.make("ten.mkv", "-i", self.ten, "-c", "copy")

    def f_small(self):
        return self.make("small.mp4", "-i", self.ten, "-vf", "scale=640:360", "-c:v", "libx264", "-preset", "veryfast",
                         "-crf", "26", "-c:a", "copy")

    def f_two_hours(self):
        names = os.path.join(self.dir, "twelve.txt")
        with open(names, "w") as f:
            f.write("file '%s'\n" % self.small.replace("'", "'\\''") * 12)
        return self.make("two-hours.mp4", "-f", "concat", "-safe", "0", "-i", names, "-c", "copy")

    def thrice(self, film):  # for FFmpeg's `concat`
        path = film + ".thrice.txt"
        with open(path, "w") as f:
            f.write("file '%s'\n" % film.replace("'", "'\\''") * 3)
        return path

    def f_clip(self):  # ten seconds that say what their colours are
        return self.make("clip.mp4", "-ss", "60", "-i", self.ten, "-t", "10", "-c:v", "libx264", "-preset", "medium",
                         "-crf", "18", "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709",
                         "-color_range", "tv", "-c:a", "aac")

    def f_phone(self):  # HEVC with 10 bits, held upright
        flat = self.make("flat.mp4", "-ss", "60", "-i", self.ten, "-t", "6", "-c:v", "libx265", "-preset", "veryfast",
                         "-crf", "20", "-x265-params", "log-level=0", "-pix_fmt", "yuv420p10le", "-colorspace", "bt709",
                         "-color_primaries", "bt709", "-color_trc", "bt709", "-color_range", "tv", "-tag:v", "hvc1", "-c:a", "aac")
        return self.make("phone.mp4", "-display_rotation", "90", "-i", flat, "-c", "copy")

    def f_rgba(self):
        return self.raw("wide.rgba", 60, "rgba")

    def f_rgba_small(self):
        return self.raw("small.rgba", 90, "rgba", "480x270")

    def f_rgba_half(self):
        return self.raw("half.rgba", 60, "rgba", "960x540")

    def f_yuv(self):
        return self.raw("wide.yuv", 150, "yuv420p")

    def f_wav(self):
        return self.make("ten.wav", "-i", self.ten, "-vn", "-c:a", "pcm_s16le")

    def f_music(self):
        return self.make("music.m4a", "-i", self.wav, "-c:a", "aac", "-b:a", "128k")

    def f_subs(self):
        path = os.path.join(self.dir, "subs.srt")
        if not os.path.exists(path):
            at = lambda s: "%02d:%02d:%02d,000" % (s // 3600, s // 60 % 60, s % 60)
            with open(path, "w") as f:
                for n in range(3600):
                    f.write("%d\n%s --> %s\nLine %d of the film, <i>said</i> aloud\n\n" % (n + 1, at(2 * n), at(2 * n + 1), n + 1))
        return path

    def f_subbed(self):
        return self.make("subbed.mkv", "-i", self.two_hours, "-i", self.subs, "-map", "0", "-map", "1", "-c", "copy", "-c:s", "srt")

    def f_shots(self):
        path = os.path.join(self.dir, "shots")
        if not os.path.isdir(path):
            os.makedirs(path + ".part", exist_ok=True)
            run(FF + rgba_in(self.rgba) + ["-frames:v", "30", path + ".part/shot%04d.png"])
            os.rename(path + ".part", path)
        return path + "/shot%04d.png"


def rgba_in(path, size=WIDE, loops=1):
    loop = ["-stream_loop", str(loops - 1)] if loops > 1 else []
    return loop + ["-f", "rawvideo", "-pix_fmt", "rgba", "-s", size, "-r", "30", "-i", path]


# ---- the jobs ----

class Job:
    def __init__(self, name, what, cli, ours, check, note="", fine=None):
        """`cli` and `ours`: lists of commands, given the folder to write to. `check`: how to compare what they made.
        `fine`: the command that converts colours with the library's flags, for a second look at pictures that differ."""
        self.name, self.what, self.cli, self.ours, self.check, self.note, self.fine = name, what, cli, ours, check, note, fine


def jobs(f, n, me, port):
    """`f`: the films, `n`: threads as text."""
    out = []
    raw = ["-fps_mode", "passthrough", "-f", "rawvideo", "pipe:1"]
    pcm = ["-c:a", "pcm_s16le", "-f", "s16le", "pipe:1"]
    to_rgba = "scale=in_color_matrix=bt709,format=rgba"
    best = "bicubic+accurate_rnd+full_chroma_int"
    finer = lambda cmds: [[a.replace("in_color_matrix=bt709", "in_color_matrix=bt709:flags=" + best) for a in c] for c in cmds]

    def add(name, what, cli, ours, check, note="", fine=None):
        many = lambda c: c if isinstance(c[0], list) else [c]
        fill = lambda c, d: [[a.replace("{o}", d) for a in cmd] for cmd in c]
        out.append(Job(name, what, lambda d: fill(many(cli()), d), lambda d: fill([[me] + c for c in many(ours())], d), check, note,
                       fine and (lambda d: fill(fine(many(cli())), d))))

    # Looking
    add("show", "what is in a file of two hours, 20 times",
        lambda: [["ffprobe", "-v", "error", "-show_format", "-show_streams", f.two_hours]] * 20,
        lambda: [["show", f.two_hours]] * 20, ("none",))
    add("packets", "every packet of two hours",
        lambda: ["ffprobe", "-v", "error", "-show_entries", "packet=stream_index,pts_time,dts_time,size,pos,flags", "-of", "csv=p=0", f.two_hours],
        lambda: ["packets", f.two_hours], ("packet-list",))

    # Decoding
    add("sound", "10 min of AAC to 16-bit samples",
        lambda: FF + ["-i", f.ten, "-map", "0:a:0"] + pcm, lambda: ["sound", f.ten], ("stream", "s16"))
    add("look", "1080p H.264 decoded, pictures not taken",
        lambda: FF + ["-threads", n, "-i", f.clip, "-map", "0:v:0", "-f", "null", "-"], lambda: ["look", f.clip, n], ("none",))
    add("yuv", "1080p H.264 to a raw YUV file",
        lambda: FF + ["-threads", n, "-i", f.clip, "-map", "0:v:0", "-f", "rawvideo", "-pix_fmt", "yuv420p", "{o}/a.yuv"],
        lambda: ["raw", f.clip, "{o}/a.yuv", "yuv420p", n], ("files", "a.yuv", "u8"))
    add("rgba", "1080p H.264 to RGBA",
        lambda: FF + ["-threads", n, "-filter_threads", n, "-i", f.clip, "-map", "0:v:0", "-vf", to_rgba] + raw,
        lambda: ["rgba", f.clip, n], ("stream", "rgba"), fine=finer)
    add("phone", "HEVC of 10 bits, turned, to RGBA",
        lambda: FF + ["-threads", n, "-filter_threads", n, "-i", f.phone, "-map", "0:v:0", "-vf", to_rgba] + raw,
        lambda: ["upright", f.phone, n], ("stream", "rgba"), fine=finer)

    # Single pictures: frame k is shown from k/30 s on. `-ss` gives the first one that is not before its time.
    dice = random.Random(7)
    picks = [dice.randrange(300, 17000) for _ in range(50)]
    rows = [90 + 170 * i for i in range(100)]
    at = lambda ks, by: ",".join(str(round(k * 1000 / 30) + by) for k in ks)

    def shots(ks, chain):
        return [FF + ["-threads", n, "-ss", "%.3f" % (k / 30 - 0.005), "-i", f.ten, "-map", "0:v:0", "-frames:v", "1", "-vf", chain] + raw for k in ks]
    add("pick", "50 pictures from anywhere in 10 min, one reader", lambda: shots(picks, to_rgba),
        lambda: ["pick", f.ten, n, at(picks, 5)], ("stream", "rgba"), "the command starts 50 times", finer)
    add("pick-each", "the same, opening the file for each", lambda: shots(picks, to_rgba),
        lambda: ["each", f.ten, at(picks, 5)], ("stream", "rgba"), "threads of the library: automatic; the command starts 50 times", finer)
    add("thumbs", "100 thumbnails of 10 min, 160 wide", lambda: shots(rows, "scale=160:-2:in_color_matrix=bt709,format=rgba"),
        lambda: ["thumbs", f.ten, n, at(rows, 5), "160"], ("stream", "rgba"), "the command starts 100 times", finer)

    # Filters, from RGBA to RGBA
    def picture_filter(name, what, graph, size, paths, loops, file="-"):
        many = lambda: ["-filter_complex", re.sub(r"\[in(\d)\]", r"[\1:v]", graph()) + ",format=rgba"]
        add(name, what,
            lambda: FF + ["-filter_threads", n, "-filter_complex_threads", n] + sum((rgba_in(p, size, loops) for p in paths()), []) + many() + raw,
            lambda: ["filter", graph(), size, str(loops), n, file if file == "-" else f.subs] + paths(), ("stream", "rgba"),
            fine=lambda cmds: [[("sws_flags=%s+full_chroma_inp;" % best + a) if a.startswith("[") else a for a in c] for c in cmds])
    picture_filter("scale", "scale 1080p to 720p", lambda: "[in0]scale=1280:720", WIDE, lambda: [f.rgba], 3)
    picture_filter("overlay", "crop, and a small picture over a large one",
                   lambda: "[in1]crop=480:270:100:100[s];[in0][s]overlay=40:40", WIDE, lambda: [f.rgba, f.rgba], 2)
    picture_filter("subtitles", "subtitles burnt in", lambda: "[in0]subtitles=" + f.subs, WIDE, lambda: [f.rgba], 3, "srt")
    picture_filter("four", "four films side by side",
                   lambda: "[in0][in1][in2][in3]xstack=inputs=4:layout=0_0|w0_0|0_h0|w0_h0", "960x540", lambda: [f.rgba_half] * 4, 3)

    def sound_filter(name, what, graph):
        add(name, what, lambda: FF + ["-filter_threads", n, "-i", f.wav, "-af", graph] + pcm, lambda: ["sound-filter", graph, f.wav, n], ("stream", "s16"))
    sound_filter("tempo", "10 min of sound, 1.25 times as fast", "atempo=1.25")
    sound_filter("loudness", "10 min of sound to -16 LUFS", "loudnorm=I=-16:TP=-1.5:LRA=11,aresample=48000")

    # Writing
    yuv_in = lambda: ["-f", "rawvideo", "-pix_fmt", "yuv420p", "-s", WIDE, "-r", "30", "-i", f.yuv]
    x264, x264_ours = ["-c:v", "libx264", "-preset", "veryfast", "-crf", "20", "-threads", n], "preset=veryfast:crf=20"
    av1, av1_ours = ["-c:v", "libsvtav1", "-preset", "10", "-crf", "35", "-threads", n], "preset=10:crf=35"
    tags = ["-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709", "-color_range", "tv"]
    to_yuv = ["-filter_threads", n, "-vf", "scale=out_color_matrix=bt709:out_range=tv,format=yuv420p"]
    for name, words, theirs, own in (("h264", "H.264", x264, x264_ours), ("av1", "AV1", av1, av1_ours)):
        add(name + "-yuv", "raw YUV 1080p to " + words, lambda theirs=theirs: FF + yuv_in() + theirs + ["{o}/a.mp4"],
            lambda own=own, theirs=theirs: ["encode", f.yuv, "yuv420p", WIDE, "{o}/a.mp4", theirs[1], own, n], ("packets", "a.mp4"))
        add(name + "-rgba", "raw RGBA 1080p to " + words,
            lambda theirs=theirs: FF + rgba_in(f.rgba) + to_yuv + tags + theirs + ["{o}/a.mp4"],
            lambda own=own, theirs=theirs: ["write", f.rgba, WIDE, "{o}/a.mp4", "", theirs[1], own, "", n], ("pictures", "a.mp4", lambda: f.rgba))
    add("aac", "10 min of samples to AAC", lambda: FF + ["-i", f.wav, "-c:a", "aac", "-b:a", "160k", "{o}/a.m4a"],
        lambda: ["write-sound", f.wav, "{o}/a.m4a", "aac", "160000"], ("packets", "a.m4a"))
    add("opus", "10 min of samples to Opus", lambda: FF + ["-i", f.wav, "-c:a", "libopus", "-b:a", "96k", "{o}/a.opus"],
        lambda: ["write-sound", f.wav, "{o}/a.opus", "libopus", "96000"], ("packets", "a.opus"))
    add("transcode", "1080p film to 720p, H.264 and AAC",
        lambda: FF + ["-threads", n, "-filter_threads", n, "-i", f.clip, "-vf", "scale=-2:720"] + x264 + ["-c:a", "aac", "-b:a", "128k", "{o}/a.mp4"],
        lambda: ["transcode", f.clip, "{o}/a.mp4", "scale=-2:720", "libx264", x264_ours, "128000", n], ("packets", "a.mp4"))

    # Copying
    def copies(tail, words, film):
        copy = ["-c", "copy"]
        add("copy" + tail, "%s to Matroska" % words, lambda: FF + ["-i", film(), "-map", "0"] + copy + ["{o}/a.mkv"],
            lambda: ["copy", "all", film(), "{o}/a.mkv"], ("packets", "a.mkv"))
        end = "400" if tail == "" else "5000"
        add("cut" + tail, "a piece of %s" % words, lambda: FF + ["-ss", "100", "-to", end, "-i", film(), "-map", "0"] + copy + ["{o}/a.mp4"],
            lambda: ["copy", "cut", film(), "{o}/a.mp4", "100000," + end + "000"], ("packets", "a.mp4"))
        add("join" + tail, "%s three times over" % words,
            lambda: FF + ["-f", "concat", "-safe", "0", "-i", f.thrice(film()), "-map", "0"] + copy + ["{o}/a.mp4"],
            lambda: ["copy", "join", film(), "{o}/a.mp4"], ("packets", "a.mp4"))
        add("take-sound" + tail, "the sound of %s" % words, lambda: FF + ["-i", film(), "-vn"] + copy + ["{o}/a.m4a"],
            lambda: ["copy", "sound", film(), "{o}/a.m4a"], ("packets", "a.m4a"))
        if tail == "":
            add("swap-sound", "other sound for %s" % words,
                lambda: FF + ["-i", film(), "-i", f.music, "-map", "0:v", "-map", "1:a"] + copy + ["{o}/a.mp4"],
                lambda: ["copy", "swap", film(), "{o}/a.mp4", f.music], ("packets", "a.mp4"))
    copies("", "10 min of 1080p", lambda: f.ten)
    copies("-2h", "two hours", lambda: f.two_hours)

    # Pieces and pictures
    fast, fast_ours = ["-c:v", "libx264", "-preset", "ultrafast", "-g", "30", "-threads", n], "preset=ultrafast:g=30"
    add("hls", "raw RGBA 1080p to HLS",
        lambda: FF + rgba_in(f.rgba) + to_yuv + tags + fast + ["-f", "hls", "-hls_time", "1", "-hls_playlist_type", "vod", "-hls_segment_filename", "{o}/a%03d.ts", "{o}/a.m3u8"],
        lambda: ["write", f.rgba, WIDE, "{o}/a.m3u8", "hls", "libx264", fast_ours, "hls_time=1:hls_playlist_type=vod:hls_segment_filename={o}/a%03d.ts", n],
        ("pictures", "a.m3u8", lambda: f.rgba))
    add("gif", "480x270 to GIF, colours for each picture",
        lambda: FF + ["-filter_complex_threads", n] + rgba_in(f.rgba_small, "480x270") + ["-filter_complex", "split[a][b];[a]palettegen=stats_mode=single[p];[b][p]paletteuse=new=1", "{o}/a.gif"],
        lambda: ["write", f.rgba_small, "480x270", "{o}/a.gif", "gif", "", "", "", n], ("pictures", "a.gif", lambda: f.rgba_small))
    add("shots-in", "30 numbered PNG of 1080p to RGBA",
        lambda: FF + ["-threads", n, "-framerate", "30", "-i", f.shots, "-pix_fmt", "rgba"] + raw, lambda: ["shots", f.shots, n], ("stream", "rgba"))
    add("shots-out", "RGBA 1080p to 60 numbered PNG",
        lambda: FF + rgba_in(f.rgba) + ["-c:v", "png", "-threads", n, "{o}/a%04d.png"],
        lambda: ["write", f.rgba, WIDE, "{o}/a%04d.png", "image2", "png", "", "", n], ("pictures", "a%04d.png", lambda: f.rgba))

    # Other ways in. 270 MB of Matroska, of which the sound is decoded.
    file_in = lambda name: FF + ["-i", name, "-map", "0:a:0"] + pcm
    url = "http://127.0.0.1:%d/ten.mkv" % port
    add("from-file", "sound of a 270 MB file", lambda: file_in(f.ten_mkv), lambda: ["sound", f.ten_mkv], ("stream", "s16"))
    add("from-memory", "the same out of memory", lambda: file_in(f.ten_mkv), lambda: ["memory", f.ten_mkv], ("stream", "s16"), "the command reads the file")
    add("from-feed", "the same out of a `Feed`", lambda: file_in(f.ten_mkv), lambda: ["feed", f.ten_mkv], ("stream", "s16"), "the command reads the file")
    add("from-http", "the same from a server on this machine", lambda: (f.ten_mkv, file_in(url))[1], lambda: ["url", url], ("stream", "s16"))
    add("take-subtitles", "3600 subtitles out of two hours",
        lambda: FF + ["-i", f.subbed, "-map", "0:s:0", "{o}/a.srt"], lambda: ["subtitles", f.subbed, "{o}/a.srt"], ("text", "a.srt"))
    return out


# ---- measuring ----

def fresh(path):
    shutil.rmtree(path, ignore_errors=True)
    os.makedirs(path)


def measure(cmds, log):
    """Processor seconds, seconds on the clock and the most memory (MB) of the commands, one after the other."""
    cpu = most = 0.0
    began = time.monotonic()
    with open(os.devnull, "wb") as null, open(log, "ab") as err:
        for cmd in cmds:
            err.write((shlex.join(cmd) + "\n").encode())
            err.flush()
            p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=null, stderr=err)
            _, status, use = os.wait4(p.pid, 0)
            p.returncode = os.waitstatus_to_exitcode(status)
            if p.returncode != 0:
                raise RuntimeError("exit %d: %s" % (p.returncode, " ".join(cmd)[:400]))
            cpu += use.ru_utime + use.ru_stime
            most = max(most, use.ru_maxrss / (1024 if sys.platform != "darwin" else 1048576))
    return cpu, time.monotonic() - began, most


class Meter:
    """Runs `measure` in a small process made at the start: Linux counts what the parent held at the fork as the child's."""

    def __init__(self):
        self.end, end = multiprocessing.Pipe()
        multiprocessing.Process(target=self.serve, args=(end,), daemon=True).start()

    @staticmethod
    def serve(end):
        while True:
            try:
                end.send(measure(*end.recv()))
            except (RuntimeError, OSError) as e:
                end.send(e)

    def __call__(self, cmds, log):
        self.end.send((cmds, log))
        got = self.end.recv()
        if isinstance(got, Exception):
            raise got
        return got


def far(diff, a, b, fmt):
    """What `diff` says of the output of two lists of commands."""
    ends, threads, bad = [], [], []

    def feed(cmds, to):
        try:
            for cmd in cmds:
                p = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=to, stderr=subprocess.PIPE)
                if p.returncode != 0:
                    bad.append(p.stderr.decode(errors="replace")[-400:])
        finally:
            os.close(to)
    for cmds in (a, b):
        r, w = os.pipe()
        ends.append(r)
        threads.append(threading.Thread(target=feed, args=(cmds, w)))
    p = subprocess.Popen([diff] + ["/dev/fd/%d" % r for r in ends] + (["u8", "4"] if fmt == "rgba" else [fmt]),
                         stdout=subprocess.PIPE, pass_fds=ends)
    for r in ends:
        os.close(r)
    for t in threads:
        t.start()
    said = p.communicate()[0].decode().split()
    for t in threads:
        t.join()
    if bad:
        raise RuntimeError(bad[0])
    if p.returncode != 0 or len(said) != 5:
        raise RuntimeError("diff: exit %d" % p.returncode)
    return int(said[0]), int(said[1]), float(said[2]), int(said[3]), int(said[4])


def whole(got):
    """Whether there is something, as much of it on both sides, and as transparent."""
    a, b, _, _, alpha = got
    return a == b > 0 and alpha == 0


def words(got):
    """(what to print, whether it is worth a look)"""
    a, b, psnr, most, alpha = got
    if a == 0 and b == 0:
        return "NOTHING CAME OUT", True
    if a != b:
        said = "LENGTHS DIFFER: %d and %d bytes, %.1f dB" % (a, b, psnr)
    else:
        said = "same" if psnr == float("inf") else "%.1f dB, at most %d apart" % (psnr, most)
    if alpha != 0:
        said = ("colours " if said == "same" else "") + said + ", ALPHA up to %d apart" % alpha
    return said, not whole(got) or psnr < 60


def compare(job, diff, out):
    c, p = os.path.join(out, "cli"), os.path.join(out, "ours")
    kind = job.check[0]
    fresh(c), fresh(p)
    if kind == "none":
        return "not compared", False
    if kind == "stream":
        said, bad = words(far(diff, job.cli(c), job.ours(p), job.check[1]))
        if bad and job.fine:
            again, bad = words(far(diff, job.fine(c), job.ours(p), job.check[1]))
            said += "; to the command with the library's flags for colours: " + again
        return said, bad
    if kind == "packet-list":
        a, b = (run(x(d)[0]).split("\n") for x, d in ((job.cli, c), (job.ours, p)))
        a, b = [packet_line(x, 1e6) for x in a if x], [packet_line(x, 1) for x in b if x]
        b = [x if near(x, y) else y for x, y in zip(a, b)] + b[len(a):]
        return compare_lists(a, b)
    logs = os.path.join(out, "check.log")
    measure(job.cli(c), logs), measure(job.ours(p), logs)
    pair = [os.path.join(d, job.check[1]) for d in (c, p)]
    if kind == "files":
        return words(far(diff, [["cat", pair[0]]], [["cat", pair[1]]], job.check[2]))
    if kind == "text":
        a, b = (open(x).read().strip().splitlines() for x in pair)
        return compare_lists(a, b)
    if kind == "packets":
        a, b = (run(FF + ["-i", x, "-map", "0", "-c", "copy", "-f", "framecrc", "-"]).split("\n") for x in pair)
        streams = [[x for x in y if x.startswith("#")] for y in (a, b)]
        said, bad = compare_lists(*([x for x in y if x and x[0] != "#"] for y in (a, b)))
        if bad:
            said, bad = shifted(a, b, said)
        return (said, bad) if streams[0] == streams[1] else (said + "; STREAMS DESCRIBED OTHERWISE", True)
    decode = lambda x: [FF + (["-allowed_extensions", "ALL"] if x.endswith("m3u8") else []) + ["-i", x, "-vf", "scale=in_color_matrix=bt709,format=rgba", "-fps_mode", "passthrough", "-f", "rawvideo", "pipe:1"]]
    if pair[0].endswith((".gif", ".png")):
        decode = lambda x: [FF + ["-i", x, "-pix_fmt", "rgba", "-fps_mode", "passthrough", "-f", "rawvideo", "pipe:1"]]
    got = far(diff, decode(pair[0]), decode(pair[1]), "rgba")
    said, bad = words(got)
    source = [["cat", job.check[2]()]]
    own = [far(diff, source, decode(x), "rgba") for x in pair]
    size = [sum(os.path.getsize(os.path.join(d, x)) for x in os.listdir(d)) / 1024 for d in (c, p)]
    for name, x in zip(("command", "library"), own):
        if not whole(x):
            said += "; THE %s'S FILE AND THE SOURCE: %s" % (name.upper(), words(x)[0])
    return "%s; to the source: command %.2f dB, library %.2f dB; %.0f KB and %.0f KB" % (said, own[0][2], own[1][2], size[0], size[1]), \
        not all(map(whole, [got] + own)) or bad and own[1][2] < own[0][2] - 0.3


def packet_line(line, scale):
    stream, pts, dts, size, pos, flags = line.split(",")[:6]
    us = lambda t: t if t == "N/A" else str(round(float(t) * scale))
    return ",".join((stream, us(pts), us(dts), size, pos, flags[0]))


def shifted(a, b, said):
    """A second look at two outputs of `framecrc`: whether each stream has the same packets, only all of them later, or
    with some more at one end."""
    rows = [{}, {}]
    for lines, row in zip((a, b), rows):
        for x in lines:
            if x and x[0] != "#":
                f = [y.strip() for y in x.split(",")]
                row.setdefault(f[0], []).append((int(f[1]), int(f[2]), int(f[3]), tuple(f[4:])))
    if not rows[0] or rows[0].keys() != rows[1].keys():
        return said, True
    told, bad = [], False
    for k in sorted(rows[0]):
        x, y = rows[0][k], rows[1][k]
        # Where the one begins within the other, by size and checksum: whichever way more of the packets are the same.
        starts = [(0, 0)] + [(0, i) for i, p in enumerate(y) if p[3][:2] == x[0][3][:2]][:20] + \
            [(i, 0) for i, p in enumerate(x) if p[3][:2] == y[0][3][:2]][:20]
        i, j = max(starts, key=lambda s: sum(p[3] == q[3] for p, q in zip(x[s[0]:], y[s[1]:])))
        pairs = list(zip(x[i:], y[j:]))
        by = pairs[0][1][0] - pairs[0][0][0]
        parts = []
        for count, what in ((sum(p[3][:2] != q[3][:2] for p, q in pairs), "OF OTHER DATA"),
                            (sum(p[3][2:] != q[3][2:] for p, q in pairs), "WITH OTHER FLAGS OR SIDE DATA"),
                            (sum((p[0] + by, p[1] + by) != q[:2] for p, q in pairs), "AT OTHER TIMES"),
                            (sum(p[2] != q[2] for p, q in pairs), "OF OTHER DURATIONS")):
            if count:
                parts.append("%d %s" % (count, what))
        ends = [(i, "the command", "before"), (j, "the library", "before"),
                (len(x) - i - len(pairs), "the command", "behind"), (len(y) - j - len(pairs), "the library", "behind")]
        parts += ["%d MORE OF %s %s" % (n, who.upper(), where.upper()) for n, who, where in ends if n]
        bad |= parts != []
        told.append("stream %s: %d and %d packets, %s%s" % (
            k, len(x), len(y), ", ".join(parts) or "the same", ", all %+d ticks" % by if by else ""))
    return "; ".join(told), bad


def near(a, b):
    """Whether two lines are the same but for the last digit of a time: half a microsecond is rounded either way."""
    a, b = a.split(","), b.split(",")
    return a[0] == b[0] and a[3:] == b[3:] and all(
        x == y or "N/A" not in (x, y) and abs(int(x) - int(y)) <= 1 for x, y in zip(a[1:3], b[1:3]))


def compare_lists(a, b):
    if not a and not b:
        return "NOTHING CAME OUT", True
    if a == b:
        return "same (%d)" % len(a), False
    first = next((i for i, (x, y) in enumerate(zip(a, b)) if x != y), min(len(a), len(b)))
    other = sum(x != y for x, y in zip(a, b)) + abs(len(a) - len(b))
    show = lambda x: x[first] if first < len(x) else "(end)"
    return "%d of %d LINES DIFFER, first `%s` and `%s`" % (other, max(len(a), len(b)), show(a), show(b)), True


# ---- a server ----

class Ranges(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    root = ""

    def do_GET(self):
        path = os.path.join(self.root, os.path.basename(self.path))
        size = os.path.getsize(path)
        m = re.match(r"bytes=(\d+)-(\d*)", self.headers.get("Range", ""))
        first, last = (int(m[1]), int(m[2] or size - 1)) if m else (0, size - 1)
        last = min(last, size - 1)
        self.send_response(206 if m else 200)
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(last - first + 1))
        if m:
            self.send_header("Content-Range", "bytes %d-%d/%d" % (first, last, size))
        self.end_headers()
        try:
            with open(path, "rb") as f:
                f.seek(first)
                self.wfile.flush()
                while first <= last:
                    first += os.sendfile(self.connection.fileno(), f.fileno(), first, min(last - first + 1, 1 << 20))
        except OSError:
            self.close_connection = True

    def log_message(self, *_):
        pass


# ---- all of it ----

def libraries(program):
    tool = ["otool", "-L"] if sys.platform == "darwin" else ["ldd"]
    found = {}
    for path in re.findall(r"(/\S*lib(?:av|sw)\w+\.\S+)", run(tool + [program])):
        real = os.path.realpath(path)
        found[re.match(r"lib[a-z]+", os.path.basename(real))[0]] = real
    return found


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("film")
    ap.add_argument("--out", required=True)
    ap.add_argument("--only", default="", help="names of jobs, with commas between them")
    ap.add_argument("--rounds", type=int, default=6, help="how often each side runs, in the order A B B A A B B A ...")
    ap.add_argument("--threads", type=int, default=4)
    ap.add_argument("--cores", default="", help="processors to stay on, such as 4-7 (Linux)")
    ap.add_argument("--list", action="store_true")
    a = ap.parse_args()
    a.out = os.path.abspath(a.out)
    me, diff = os.path.join(a.out, "against"), os.path.join(a.out, "diff")
    ours, theirs = libraries(me), libraries(shutil.which("ffmpeg"))
    if not ours or any(theirs.get(k) != v for k, v in ours.items()):
        sys.exit("the program and `ffmpeg` use different libraries:\n%s\n%s" % (ours, theirs))
    films = Films(a.film, a.out)
    Ranges.root = films.dir
    if a.cores:  # before `Meter`, whose process keeps what this one has by then
        os.sched_setaffinity(0, set(sum((list(range(int(x.split("-")[0]), int(x.split("-")[-1]) + 1)) for x in a.cores.split(",")), [])))
    meter = Meter()  # before there is a second thread
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Ranges)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    todo = jobs(films, str(a.threads), me, server.server_port)
    if a.list:
        for j in todo:
            print("%-16s %s" % (j.name, j.what))
        return
    only = [x for x in a.only.split(",") if x]
    unknown = set(only) - {j.name for j in todo}
    if unknown:
        sys.exit("no such job: " + ", ".join(sorted(unknown)))
    log = os.path.join(a.out, "commands.log")
    ratio = lambda ours, theirs: ours / max(theirs, 0.001)
    mark = lambda r: ("**%.2f**" if r >= FLAG else "%.2f") % r
    head = "FFmpeg %s, %d threads, processors %s, load %s" % (run([me, "version"]).strip(), a.threads, a.cores or "all", "%.1f %.1f %.1f" % os.getloadavg())
    print(head + "\n", flush=True)
    print("| Job | What | CPU s: command | library | ratio | Clock s: command | library | ratio | MB: command | library | Result |")
    print("|---|---|---|---|---|---|---|---|---|---|---|", flush=True)
    kept, failed = [], 0
    for job in todo:
        if only and job.name not in only:
            continue
        try:
            said, odd = compare(job, diff, a.out)  # makes the films too, before the clock runs
            sides = {"cli": [], "ours": []}
            for i in range(a.rounds):
                for side in (("cli", "ours"), ("ours", "cli"))[i % 2]:
                    where = os.path.join(a.out, side)
                    fresh(where)
                    cmds = (job.cli if side == "cli" else job.ours)(where)
                    sides[side].append(meter(cmds, log))
            (cc, cw, cm), (oc, ow, om) = ([statistics.median(x[k] for x in sides[s]) for k in range(3)] for s in ("cli", "ours"))
            more = ratio(om, cm) >= FLAG and om - cm > 20
            bold = ratio(oc, cc) >= FLAG or ratio(ow, cw) >= FLAG or odd or more
            row = "| %s | %s | %.2f | %.2f | %s | %.2f | %.2f | %s | %.0f | %s | %s |" % (
                ("**%s**" if bold else "%s") % job.name, job.what + (" (%s)" % job.note if job.note else ""), cc, oc, mark(ratio(oc, cc)),
                cw, ow, mark(ratio(ow, cw)), cm, ("**%.0f**" if more else "%.0f") % om, said.replace("|", "\\|"))
            kept.append({"job": job.name, "what": job.what, "note": job.note, "result": said, "odd": odd, "runs": sides,
                         "load": os.getloadavg(), "command": [shlex.join(x) for x in job.cli("OUT")[:2]], "library": [shlex.join(x) for x in job.ours("OUT")[:2]]})
        except (RuntimeError, OSError, ValueError) as e:
            failed += 1
            row = "| **%s** | %s |%s FAILED: %s |" % (job.name, job.what, " |" * 8, str(e).replace("\n", " ").replace("|", "\\|")[:700])
            kept.append({"job": job.name, "what": job.what, "failed": str(e)})
        print(row, flush=True)
        for side in ("cli", "ours"):
            fresh(os.path.join(a.out, side))
        with open(os.path.join(a.out, "runs%s.json" % ("-" + "-".join(only)[:60] if only else "")), "w") as f:
            json.dump({"head": head, "jobs": kept}, f, indent=1)
    print("\nload at the end %.1f %.1f %.1f" % os.getloadavg())
    if failed:
        sys.exit("%d of %d jobs failed" % (failed, len(kept)))


if __name__ == "__main__":
    main()
