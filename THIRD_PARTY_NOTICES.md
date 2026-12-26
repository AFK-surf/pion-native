# Third-party notices

Everything in this repository is MIT-licensed (see [`LICENSE`](LICENSE)) except the files below.

## SQLite 3.55.0 amalgamation — public domain

- Files: [`packages/sqlite/native/vendor/sqlite3.c`](packages/sqlite/native/vendor/sqlite3.c),
  [`packages/sqlite/native/vendor/sqlite3.h`](packages/sqlite/native/vendor/sqlite3.h), unmodified.
- Source: <https://sqlite.org/2026/sqlite-amalgamation-3550000.zip> (SHA3-256
  `d1ae05ff834bde94ce8d795034d3727ea12fae09711b96703539ba580b824214`, as published on
  <https://sqlite.org/download.html>).
- SHA-256: `sqlite3.c` `d16663a4682aed21b2e595c68d94758b94c1efba655636093cf18f12b4c1df5a`,
  `sqlite3.h` `40f64c4288bb9ec835d5f8926bfcbb610e715af625d4041a4d82beaaa3945ed6`.
- License: SQLite is in the public domain (<https://sqlite.org/copyright.html>). The files carry
  the authors' dedication:

  > The author disclaims copyright to this source code. In place of a legal notice, here is a
  > blessing:
  >
  > May you do good and not evil.
  > May you find forgiveness for yourself and forgive others.
  > May you share freely, never taking more than you give.

- Use: compiled for Android and Windows targets (`[link.android]` and `[link.windows]` in
  [`packages/sqlite/pion.toml`](packages/sqlite/pion.toml)), or wherever a build defines
  `PION_SQLITE_BUNDLED`. Linux, macOS and iOS link the platform's system SQLite.

## libopus 1.6.1 — BSD-3-Clause

- Files: [`packages/opus/native/vendor/`](packages/opus/native/vendor), 185 files, each byte-identical to the file
  of the same path in the release. Nothing upstream is modified.
- Source: <https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz> (SHA-256
  `6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1`, as published in
  <https://downloads.xiph.org/releases/opus/SHA256SUMS.txt>).
- Taken: `COPYING`; `include/` (4 headers); `celt/` (18 sources, 25 headers); `silk/` (76 sources, 21 headers) and
  `silk/float/` (26 sources, 3 headers); `src/` (8 sources, 3 headers).
- Left out: `dnn/` (the neural networks and weights of DRED, OSCE and deep PLC), the fixed-point codec
  (`silk/fixed/`, `celt/fixed_*.h`), the SIMD and assembly files (`*/x86/`, `*/arm/`, `*/mips/`), the
  multistream and projection APIs, `silk/debug.c`, two unused SILK functions
  (`silk/float/LPC_inv_pred_gain_FLP.c`, `silk/float/regularize_correlations_FLP.c`), tests, documentation
  and build files.
- Use: compiled on every target by [`packages/opus/pion.toml`](packages/opus/pion.toml) unless the build defines
  `PION_OPUS_EXTERNAL`.
- License ([`COPYING`](packages/opus/native/vendor/COPYING)):

  > Copyright 2001-2023 Xiph.Org, Skype Limited, Octasic,
  >                     Jean-Marc Valin, Timothy B. Terriberry,
  >                     CSIRO, Gregory Maxwell, Mark Borgerding,
  >                     Erik de Castro Lopo, Mozilla, Amazon
  >
  > Redistribution and use in source and binary forms, with or without
  > modification, are permitted provided that the following conditions
  > are met:
  >
  > - Redistributions of source code must retain the above copyright
  > notice, this list of conditions and the following disclaimer.
  >
  > - Redistributions in binary form must reproduce the above copyright
  > notice, this list of conditions and the following disclaimer in the
  > documentation and/or other materials provided with the distribution.
  >
  > - Neither the name of Internet Society, IETF or IETF Trust, nor the
  > names of specific contributors, may be used to endorse or promote
  > products derived from this software without specific prior written
  > permission.
  >
  > THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
  > ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
  > LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
  > A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER
  > OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
  > EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
  > PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
  > PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
  > LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
  > NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
  > SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
  >
  > Opus is subject to the royalty-free patent licenses which are
  > specified at:
  >
  > Xiph.Org Foundation:
  > https://datatracker.ietf.org/ipr/1524/
  >
  > Microsoft Corporation:
  > https://datatracker.ietf.org/ipr/1914/
  >
  > Broadcom Corporation:
  > https://datatracker.ietf.org/ipr/1526/

## OpenCC 1.1.9 — Apache-2.0

- File: [`packages/whisper/native/pion_whisper_zh_table.h`](packages/whisper/native/pion_whisper_zh_table.h), made by
  [`zh_table.py`](packages/whisper/native/zh_table.py) beside it from the dictionaries `TSCharacters.txt` and
  `TSPhrases.txt`: only the first choice of each entry is kept, as numbers.
- Source: <https://github.com/BYVoid/OpenCC>, tag `ver.1.1.9`.
- License: [`packages/whisper/native/OpenCC-LICENSE.txt`](packages/whisper/native/OpenCC-LICENSE.txt).
- Use: compiled into every program that uses `whisper`.

`whisper` also links whisper.cpp (MIT), of which nothing is in this repository. The prebuilt libraries carry its notices in
their `licenses/`.
