# /// script
# requires-python = "==3.12.*"
# dependencies = [
#   "beartype", "einops", "huggingface-hub", "librosa", "numpy", "omegaconf", "packaging", "pyyaml",
#   "rotary-embedding-torch==0.6.5", "safetensors", "scipy", "soundfile", "soxr", "torch", "tqdm",
# ]
# [tool.uv]
# exclude-newer = "2026-12-29T00:00:00Z"
# ///
"""Holds both models against their authors' own programs, on a Mac with one of Apple's processors:

    uv run against.py WORK block [leap|subroformer] [plain]        one block through the engine alone, and its time
    uv run against.py WORK files [leap|subroformer] [CASE ...]     whole files through the program examples/stems

WORK is a folder for what this loads down (0.8 GB) and for what the authors' programs made, which calculate with 64 bits and
with 32 on the processor: 15 minutes for the blocks and some hours for the files, but only once. A CASE is one of those in
`sounds`, or a WAV file at the rate of the model. `plain` leaves the matrix units of M5 and later out, as on older processors.
It ends with 1 when a stem is farther from the one with 64 bits than 0.1 % of it, and than a millionth of full scale."""
import ctypes
import hashlib
import os
import statistics
import subprocess
import sys
import tarfile
import time
import urllib.request
import warnings

import numpy as np
import soundfile
import torch

warnings.simplefilter("ignore", FutureWarning)  # what the authors' programs call goes by new names
HERE = os.path.dirname(os.path.abspath(__file__))
LEAP = "https://huggingface.co/pcunwa/BS-Roformer-Leap/resolve/4e47d6662ae82eaa8b4ac4329fe66099a843b48e/Xe/"
SUB = "https://huggingface.co/archimickey/SubRoformer/resolve/52aec5eb034f06b897421de603b09622d83a9548/"
FILES = {
    "leap.ckpt": (LEAP + "bs_leap_xe_voc.ckpt", "b739c1d2d87a81cd3dd3844ed9ad0bd678708c7a0a761a03a1aaff9af79a096d"),
    "leap.yaml": (LEAP + "leap_xe_config_voc.yaml", "d3cb8c84be2e9bcbc64c1086e2256dc097ab5addebc5ce507818e90ff8cbdc25"),
    "subroformer.safetensors": (
        SUB + "checkpoints/subroformer_base_4stem_1400000_ema_perceptual_finetuned_200000.safetensors",
        "7b3a681353a343dd5248bc7cc9dff4bd99b0b1cff37ff2fe534ce01c0c63c9d8"),
    "subroformer.yaml": (
        SUB + "configs/sbroformer_base_4stem_silu.yaml", "e8bb0c9b0327e3f30452bc5038b7b5392a6ff7336deb737be91092cc5463505d"),
    # A song that lost its highest sounds to compression, and a soundtrack that lost nothing.
    "song.ogg": (
        "https://librosa.org/data/audio/Karissa_Hobbs_-_Lets_Go_Fishin.hq.ogg",
        "85901bde0bc5f2cad28acb83487ccf99bd6908d7359f1a449fd799d8bebb3319"),
    "soundtrack.flac": (
        "https://media.xiph.org/sintel/sintel-master-st.flac", "49b279400b6fcad23f6a8862ae65a2a22f21f249cd7576b09991880da221412b"),
}
SOURCES = {
    "msst": ("ZFTurbo/Music-Source-Separation-Training", "ab36bf44349ef66937cab824ee4007cef8ffa782"),
    "subroformer": ("ArchiMickey/SubRoformer", "adb2424e99b00393602f365a22a3ed831fc276fe"),
}
RATE = {"leap": 44100, "subroformer": 48000}
STEMS = {"leap": ["vocals", "instrumental"], "subroformer": ["vocals", "bass", "drums", "other"]}
ROUNDS = 8


def load_down(work):
    for name, (address, want) in FILES.items():
        path = f"{work}/{name}"
        if os.path.exists(path):
            continue
        print("loading", name, flush=True)
        urllib.request.urlretrieve(address, path + ".part")
        with open(path + ".part", "rb") as f:
            assert hashlib.file_digest(f, "sha256").hexdigest() == want, name + " is another file than before"
        os.rename(path + ".part", path)
    for name, (repository, commit) in SOURCES.items():
        if not os.path.exists(f"{work}/{name}"):
            with urllib.request.urlopen(f"https://codeload.github.com/{repository}/tar.gz/{commit}") as answer:
                with tarfile.open(fileobj=answer, mode="r|gz") as t:
                    t.extractall(f"{work}/{name}.part", filter="data")
            os.rename(f"{work}/{name}.part/{repository.split('/')[1]}-{commit}", f"{work}/{name}")
            os.rmdir(f"{work}/{name}.part")


# ---- What the models hear ----


def piece(path, rate, start, n):
    x, r = soundfile.read(path, dtype="float32", always_2d=True, start=rate * start, frames=n)
    assert r == rate and x.shape == (n, 2), path
    return x.T.copy()


def lossless(work):
    """25 seconds of the soundtrack as a CD would have them: there is sound in every band."""
    import soxr
    x = soxr.resample(piece(f"{work}/soundtrack.flac", 48000, 842, 48000 * 25).T, 48000, 44100, quality="VHQ")
    return (np.round(np.clip(x[:44100 * 25], -1, 1 - 2**-15) * 32768) / 32768).T.astype(np.float32)


def sounds(work, model):
    """Longer than a block and shorter, with an end that fits nowhere, and with nothing in it."""
    if model == "leap":
        song = f"{work}/song.ogg"
        return {
            "block": lambda: piece(song, 44100, 40, 881559), "silence": lambda: np.zeros((2, 220500), np.float32),
            "short": lambda: piece(song, 44100, 60, 600011), "odd": lambda: piece(song, 44100, 50, 1000001),
            "music": lambda: piece(song, 44100, 38, 44100 * 45), "lossless": lambda: lossless(work),
        }
    song = f"{work}/soundtrack.flac"
    return {
        "block": lambda: piece(song, 48000, 840, 96000), "silence": lambda: np.zeros((2, 100000), np.float32),
        "short": lambda: piece(song, 48000, 847, 30011), "odd": lambda: piece(song, 48000, 866, 240007),
        "music": lambda: piece(song, 48000, 838, 48000 * 20),
    }


# ---- The authors' programs ----


class Leap(torch.nn.Module):
    def __init__(self, work):
        super().__init__()
        import yaml

        class Loader(yaml.SafeLoader):
            pass

        Loader.add_constructor("tag:yaml.org,2002:python/tuple", lambda loader, node: tuple(loader.construct_sequence(node)))
        sys.path.insert(0, f"{work}/msst")
        from models.bs_roformer.bs_roformer import BSRoformer
        with open(f"{work}/leap.yaml") as f:
            self.net = BSRoformer(**yaml.load(f, Loader=Loader)["model"]).eval()
        self.weights = torch.load(f"{work}/leap.ckpt", map_location="cpu", weights_only=True)
        self.net.load_state_dict(self.weights)

    def with_64_bits(self):
        window = torch.hann_window(2048, dtype=torch.float64)
        self.net.double().stft_window_fn = lambda device=None: window  # it takes one with 32 bits otherwise

    def forward(self, x):
        return self.net(x)

    def whole(self, run, mix):
        """`demix` of utils/model_utils.py as it works for this model, for one block at a time and without CUDA."""
        size, step, fade = 881559, 881559 // 2, 881559 // 10
        border, n, pad = size - step, mix.shape[1], torch.nn.functional.pad
        mix = torch.tensor(mix)
        if n > 2 * border:
            mix = pad(mix, (border, border), mode="reflect")
        total, weight = torch.zeros(mix.shape), torch.zeros(mix.shape[1])
        for start in range(0, mix.shape[1], step):
            part = mix[:, start:start + size]
            have = part.shape[1]
            part = pad(part, (0, size - have), mode="reflect" if have > size // 2 else "constant")
            window = torch.ones(size)
            if start > 0:
                window[:fade] = torch.linspace(0, 1, fade)
            if start + step < mix.shape[1]:
                window[-fade:] = torch.linspace(1, 0, fade)
            total[:, start:start + have] += (run(part).reshape(2, size) * window)[:, :have]
            weight[start:start + have] += window[:have]
        total = (total / weight).nan_to_num(nan=0.0)
        return (total[:, border:-border] if n > 2 * border else total).numpy()


class SubRoformer(torch.nn.Module):
    def __init__(self, work):
        super().__init__()
        sys.path.insert(0, f"{work}/subroformer")
        from subroformer.checkpoint_utils import extract_model_state, load_checkpoint
        from subroformer.inference.engine import load_inference_config
        from subroformer.model_utils import build_model
        self.net = build_model(load_inference_config(f"{work}/subroformer.yaml")).eval()
        self.weights = extract_model_state(load_checkpoint(f"{work}/subroformer.safetensors"))
        self.net.load_state_dict(self.weights)

    def with_64_bits(self):
        window = torch.hann_window  # it makes one with 32 bits each time, and turns the spectrum into 32 bits at the end
        torch.hann_window = lambda n, device=None, **more: window(n, dtype=torch.float64)
        self.net.double().stft_channels_to_complex = lambda x: torch.view_as_complex(
            x.reshape(x.shape[0], 2, 32, 2, *x.shape[2:]).permute(0, 1, 5, 4, 2, 3).contiguous())

    def forward(self, x):
        return self.net(x)

    def whole(self, run, mix):
        from subroformer.inference.engine import separate_overlap_add

        class One(torch.nn.Module):
            def __init__(self):
                super().__init__()
                self.none = torch.nn.Parameter(torch.zeros(1))

            def forward(self, x):
                return run(x[0])[None]

        return separate_overlap_add(One(), mix, 96000, 24000, 1)


def official(work, model, case, sound):
    """What the authors' program makes of it: {64: [stems][2][n], 32: ...}. Leap's gives the voice alone."""
    made = {}
    for bits in (64, 32):
        path = f"{work}/official/{model}-{case}-{bits}.npy"
        if not os.path.exists(path):
            begin, m = time.monotonic(), (Leap if model == "leap" else SubRoformer)(work)
            if bits == 64:
                window = torch.hann_window
                m.with_64_bits()

            def run(x):
                with torch.no_grad():
                    return m(x[None].double() if bits == 64 else x[None])[0].float()

            y = run(torch.tensor(sound)).numpy() if case == "block" else m.whole(run, sound)
            if bits == 64:
                torch.hann_window = window
            os.makedirs(os.path.dirname(path), exist_ok=True)
            np.save(path, y)
            print(f"{model} {case}: the authors' program with {bits} bits took {time.monotonic() - begin:.0f} s", flush=True)
        y = np.load(path).astype(np.float64).reshape(-1, 2, sound.shape[1])
        made[bits] = np.stack([y[0], sound - y[0]]) if model == "leap" else y
    return made


# ---- This package ----


def program(work):
    """examples/stems, with the engine's library beside it."""
    os.makedirs(f"{work}/program", exist_ok=True)
    subprocess.run(["pionc", "build", "--release", "-o", f"{work}/program/stems", f"{HERE}/../examples/stems"], check=True)
    return f"{work}/program/stems"


class Part(ctypes.Structure):
    _fields_ = [("name", ctypes.c_char_p), ("at", ctypes.c_int64), ("size", ctypes.c_int64)]


class Engine:
    """The library alone, called as native/pion_audio_stems.c does."""

    def __init__(self, library, model, weights, is_plain):
        self.lib, status = ctypes.CDLL(library), ctypes.c_int32()
        all_of_it = np.concatenate([v.numpy().ravel() for v in weights.values()])
        parts, at = (Part * len(weights))(), 0
        for i, (name, v) in enumerate(weights.items()):
            parts[i] = Part(name.encode(), at, v.numel() * 4)
            at += v.numel() * 4

        @ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_int64, ctypes.c_void_p, ctypes.c_size_t)
        def read(_, at, to, n):
            ctypes.memmove(to, all_of_it.ctypes.data + at, n)
            return 1

        self.lib.pase_model_open.restype = ctypes.c_void_p
        self.model = ctypes.c_void_p(self.lib.pase_model_open(
            1 if model == "leap" else 2, parts, len(parts), read, None, 1 if is_plain else 0, ctypes.byref(status)))
        assert self.model, f"the engine did not open it: {status.value}"
        self.shape = (self.lib.pase_model_stems(self.model), 2, self.lib.pase_model_frames(self.model))

    def run(self, sound):
        out = np.empty(self.shape, np.float32)
        assert sound.shape == self.shape[1:] and sound.dtype == np.float32 and sound.flags.c_contiguous
        go_on = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p)(lambda _: 0)
        rc = self.lib.pase_model_run(self.model, sound.ctypes.data_as(ctypes.c_void_p), out.ctypes.data_as(ctypes.c_void_p), go_on, None)
        assert rc == 0, f"the engine gave up: {rc}"
        return out


def rms(x):
    return float(np.sqrt(np.mean(np.square(x, dtype=np.float64))))


def compare(model, case, mine, want):
    """A row for each stem. True when all of them are near enough to what comes out with 64 bits."""
    good = True
    for i, stem in enumerate(STEMS[model]):
        off = {bits: rms(mine[i] - want[bits][i]) for bits in want}
        loud = rms(want[64][i])
        is_near = np.isfinite(mine[i]).all() and off[64] <= max(1e-6, 0.001 * loud)
        good = good and is_near
        percent = {bits: f"{100 * off[bits] / loud:.4f} %" if loud > 0 else f"{off[bits]:.1e}" for bits in off}
        print(f"| {model} | {case} | {stem} | {loud:.1e} | {percent[64]} | {percent[32]} | {np.abs(mine[i] - want[64][i]).max():.1e} |"
              + ("" if is_near else "  <- too far"), flush=True)
    return good


HEAD = "| Model | Sound | Stem | Loudness (RMS) | From 64 bits | From 32 bits | Largest difference |\n| --- | --- | --- | ---: | ---: | ---: | ---: |"


def block(work, model, is_plain):
    """The engine and PyTorch on the same graphics processor in turns, so that both have the same machine."""
    library = os.path.join(os.path.dirname(program(work)), "libaudio_stems_engine.dylib")
    sound = sounds(work, model)["block"]()
    want = official(work, model, "block", sound)
    theirs = (Leap if model == "leap" else SubRoformer)(work)
    engine = Engine(library, model, theirs.weights, is_plain)
    theirs, x = theirs.to("mps"), torch.tensor(sound)[None]
    ms = {"engine": [], "PyTorch": []}
    for i in range(ROUNDS + 2):
        a = time.perf_counter()
        mine = engine.run(sound)
        b = time.perf_counter()
        with torch.no_grad():
            other = theirs(x.to("mps")).cpu().numpy()[0]
        ms["engine"].append(1000 * (b - a))
        ms["PyTorch"].append(1000 * (time.perf_counter() - b))
    whole = lambda y: np.stack([y.reshape(2, -1), sound - y.reshape(2, -1)]) if model == "leap" else y
    print(HEAD)
    good = compare(model, "block, plain" if is_plain else "block", whole(mine), want)
    compare(model, "block, PyTorch", whole(other), want)
    for who, t in ms.items():
        t = sorted(t[2:])
        print(f"{model}, {who}: {statistics.median(t):.0f} ms a block ({t[0]:.0f} to {t[-1]:.0f}), load {os.getloadavg()[0]:.0f}", flush=True)
    return good


def files(work, model, cases):
    stems, good = program(work), True
    known = sounds(work, model)
    del known["block"]
    rows = []
    for case in cases or known:
        if case in known:
            sound = known[case]()
        else:
            sound, rate = soundfile.read(case, dtype="float32", always_2d=True)
            assert rate == RATE[model] and sound.shape[1] == 2, case
            sound, case = sound.T.copy(), os.path.splitext(os.path.basename(case))[0]
        want, folder = official(work, model, case, sound), f"{work}/out/{model}-{case}"
        soundfile.write(f"{work}/in.wav", sound.T, RATE[model], subtype="FLOAT")
        weights = f"{work}/leap.ckpt" if model == "leap" else f"{work}/subroformer.safetensors"
        subprocess.run([stems, f"{work}/in.wav", folder, weights], check=True)
        mine = [soundfile.read(f"{folder}/{model}-{stem}.wav", dtype="float32", always_2d=True)[0].T for stem in STEMS[model]]
        assert all(y.shape == sound.shape for y in mine), "a stem has another length than the sound"
        rows.append((case, mine, want))
    print(HEAD)
    for case, mine, want in rows:
        good = compare(model, case, mine, want) and good
    return good


def main():
    if len(sys.argv) < 3 or sys.argv[2] not in ("block", "files"):
        sys.exit(__doc__)
    work, what, rest = os.path.abspath(sys.argv[1]), sys.argv[2], sys.argv[3:]
    os.makedirs(work, exist_ok=True)
    load_down(work)
    models = [m for m in RATE if m in rest] or list(RATE)
    rest = [x for x in rest if x not in RATE]
    good = [block(work, m, "plain" in rest) if what == "block" else files(work, m, rest) for m in models]
    sys.exit(0 if all(good) else 1)


main()
