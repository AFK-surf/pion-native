# Measuring `audio_stems`

`against.py` holds both models against their authors' own programs. It takes a Mac with one of Apple's processors, [uv](https://docs.astral.sh/uv/), `pionc` in the `PATH` and, for Leap, 16 GB of free memory. No CI job runs it, since none of GitHub's Macs has a graphics processor that can do this.

```sh
uv run against.py WORK block                  # one block of each model through the engine alone, and how long that takes
uv run against.py WORK block plain            # the same without the matrix units of M5 and later, as on M1 to M4
uv run against.py WORK files                  # whole files through the program examples/stems
uv run against.py WORK files leap song.wav    # a WAV file of your own, at the rate of the model
```

`WORK` is a folder for the models, the sounds and what the authors' programs made of them. These calculate on the processor, so the first time the blocks take 15 minutes and the files some hours, and later runs a few minutes. The script ends with 1 when a stem is farther from the authors' with 64 bits than 0.1 % of it.

All numbers here are of 29 December 2026.

## What it is held against

| Model | The authors' program | What the script calls |
| --- | --- | --- |
| Leap Xe Vocal | [Music-Source-Separation-Training](https://github.com/ZFTurbo/Music-Source-Separation-Training) at `ab36bf4` | Its network. `demix`, which cuts a song and joins it again, is written out in the script for one block at a time and without CUDA |
| SubRoformer Perceptual | [SubRoformer](https://github.com/ArchiMickey/SubRoformer) at `adb2424` | Its network and `separate_overlap_add` |

**What counts is the result with 64 bits.** Leap brings each of its 90 bands to the same loudness before it looks at them. A compressed song has nothing above some 16.5 kHz, so what is turned up there is the rounding of the transform before, and each program, each version of PyTorch and each processor has another one. For 20 seconds of such a song (`block`):

| Leap, one block | From the authors' program with 64 bits |
| --- | ---: |
| This package | 0.0003 % of the voice |
| The authors' program with 32 bits, on the processor | 2.13 % |
| The same, on the graphics processor | 2.94 % |

A lossless recording has sound in every band, and there all of them agree. SubRoformer has no such step.

Two things stay at 32 bits in the authors' programs even when the network has 64: the window that `torch.hann_window` makes, and in SubRoformer the spectrum behind the last layer. The script gives them 64 as well.

## Whole files

What the script prints. The percentages are of the stem itself (RMS of the difference over RMS of the stem), the largest difference is that of a single sample, where 1 is full scale. `silence` gives exact silence in all stems.

| Model | Sound | Stem | Loudness (RMS) | From 64 bits | From 32 bits | Largest difference |
| --- | --- | --- | ---: | ---: | ---: | ---: |
| leap | short | vocals | 8.8e-02 | 0.0001 % | 0.3579 % | 1.5e-06 |
| leap | short | instrumental | 1.2e-01 | 0.0001 % | 0.2645 % | 1.5e-06 |
| leap | odd | vocals | 8.6e-02 | 0.0001 % | 0.4220 % | 2.5e-06 |
| leap | odd | instrumental | 1.2e-01 | 0.0001 % | 0.3022 % | 2.5e-06 |
| leap | music | vocals | 1.0e-01 | 0.0001 % | 0.4826 % | 1.6e-06 |
| leap | music | instrumental | 1.2e-01 | 0.0001 % | 0.4151 % | 1.6e-06 |
| leap | lossless | vocals | 4.5e-02 | 0.0002 % | 0.0002 % | 9.2e-07 |
| leap | lossless | instrumental | 1.0e-01 | 0.0001 % | 0.0001 % | 9.2e-07 |
| subroformer | short | vocals | 4.1e-02 | 0.0006 % | 0.0006 % | 2.7e-06 |
| subroformer | short | bass | 2.2e-05 | 0.0064 % | 0.0086 % | 7.9e-09 |
| subroformer | short | drums | 3.1e-02 | 0.0009 % | 0.0014 % | 4.2e-06 |
| subroformer | short | other | 9.4e-02 | 0.0006 % | 0.0007 % | 6.6e-06 |
| subroformer | odd | vocals | 5.0e-02 | 0.0006 % | 0.0006 % | 3.8e-06 |
| subroformer | odd | bass | 3.3e-02 | 0.0007 % | 0.0007 % | 2.8e-06 |
| subroformer | odd | drums | 4.8e-02 | 0.0007 % | 0.0007 % | 6.9e-06 |
| subroformer | odd | other | 1.0e-01 | 0.0006 % | 0.0006 % | 8.2e-06 |
| subroformer | music | vocals | 4.5e-02 | 0.0006 % | 0.0006 % | 3.9e-06 |
| subroformer | music | bass | 7.4e-03 | 0.0016 % | 0.0016 % | 1.6e-06 |
| subroformer | music | drums | 4.4e-02 | 0.0006 % | 0.0007 % | 9.6e-06 |
| subroformer | music | other | 7.7e-02 | 0.0006 % | 0.0006 % | 8.3e-06 |

For Leap `short`, `odd` and `music` are 14, 23 and 45 seconds of a song in Ogg Vorbis, and `lossless` 25 seconds of a film's soundtrack. For SubRoformer they are 0.6, 5 and 20 seconds of that soundtrack.

## A file at another rate

Which filter brings a sound to the rate of a model is up to the program, and the authors' use another one. So here the authors' program heard what the filter of [`examples/stems`](../examples/stems/src/sound.pion) had made, and `examples/stems` the file itself:

| | M5 Pro | M5 Max | M4 |
| --- | ---: | ---: | ---: |
| Leap, 9 s at 48,000 Hz: voice, the rest | 0.0002, 0.0001 % | 0.0002, 0.0001 % | 0.0002, 0.0001 % |
| SubRoformer, 3 s at 44,100 Hz: voice (−86 dB), bass, drums, the rest | 0.0079, 0.0006, 0.0006, 0.0005 % | 0.0079, 0.0006, 0.0006, 0.0005 % | 0.0084, 0.0006, 0.0006, 0.0005 % |

The M5 Max gives the same bytes as the M5 Pro. The M4, which has no matrix units, differs from both by at most 0.0002 %, and by 0.01 % in the voice that is as good as silent: no more than each of them differs from the authors' program.

## How long it takes

One block, this package and PyTorch 2.16 on the graphics processor of the same M5 Pro (20 graphics cores) in turns, eight times each after two that do not count. The middle time, and the shortest and longest:

| | This package | PyTorch |
| --- | ---: | ---: |
| Leap, 20 s of sound of which 10 are new | 4303 ms (3957 to 4801) | 7221 ms (6997 to 7617) |
| SubRoformer, 2 s of which half a second is new | 279 ms (269 to 299) | 410 ms (404 to 413) |
| Leap, without the matrix units | 6001 ms (5775 to 6477) | 7303 ms |
| SubRoformer, without the matrix units | 309 ms (303 to 313) | 414 ms |

One minute of music at 48,000 Hz through `examples/stems`, from its start to its end, two or three times. The Macs had other work as well, which the last column tells:

| | Leap | SubRoformer | Memory | Load |
| --- | ---: | ---: | ---: | ---: |
| M5 Max, 40 graphics cores | 16.8, 16.9, 16.8 s | 16.7, 16.7, 16.8 s | 0.69, 0.91 GB | 8 to 17 |
| M5 Pro, 20 graphics cores | 37.9, 36.9 s | 41.9, 37.8 s | 0.62, 0.84 GB | 16 to 34 |
| M5 Pro, 16 graphics cores | 43.0, 42.7 s | 54.1, 49.0 s | 0.59, 0.82 GB | 17 to 65 |
| M4, 10 graphics cores | 119.3, 119.0 s | 91.8, 91.6 s | 0.58, 0.80 GB | 5 to 9 |

- With both models in one command the times add up, and the program takes 1.3 to 1.4 GB.
- The very first start on a Mac took 7 s more on an M5 Pro, 5 on the M5 Max and 2.4 on the M4. From then on the system keeps what it prepared.
- `Model::open` took 0.5 to 0.8 s on an M5 Pro, and 3.8 s for a file that was not in memory yet; 0.1 to 1.7 s on the M4.
- `Job::close` in the middle of a block came back after at most 148 ms on an M5 Pro, and 391 on the M4.

## Several at once, and what goes wrong

- Both models in one run, `--chain`, and both beside `whisper` at work in the same process: the same bytes as each by itself.
- One model opened, run and closed 9 to 21 times while the other one computed: the same bytes.
- The engine built with AddressSanitizer and UndefinedBehaviorSanitizer, and with ThreadSanitizer, runs both models, with the matrix units and without, one by one and at the same time: no report.
- The same with model files made to do harm, which have ±3.4e38, 1e-45 or 0 in every part and the filters of SubRoformer at either end of the sound: no report, and an error where what comes out are no numbers. With filters outside of the sound the engine reaches beyond its memory, so the package refuses such a file.
- After a failure of the graphics processor that was planted in the middle of a block, that block is an error, and the next ones have the same bytes as always.
- On a graphics processor that is too old, played by a build that asks for a family no processor has: `NoGpu`, and nothing more.
- Metal's own checks of the calls (`MTL_DEBUG_LAYER=1`) find nothing in both models, with the matrix units and without. **Those of the shaders (`MTL_SHADER_VALIDATION=1`) have seen only the way without**, where they find nothing either: under these checks Metal offers no matrix units.

## On which Macs

| | macOS |
| --- | --- |
| M5 Max, 18 cores, 40 graphics cores, 64 GB | 27.0.1 |
| M5 Pro, 18 cores, 20 graphics cores, 64 GB | 27.3 |
| M5 Pro, 15 cores, 16 graphics cores | 27.2.1 |
| M4, 10 cores, 10 graphics cores, 16 GB | 27.2 |

No M1, M2 or M3, and no older macOS: only that the shaders compile in the version of Metal's language that each system from macOS 11 on has.
