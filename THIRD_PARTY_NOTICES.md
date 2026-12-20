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
