// The vendored public-domain SQLite amalgamation (`vendor/sqlite3.c`) as one translation unit of
// the package, compiled where `[link.android]`, `[link.windows]` (or a host build) lists this file.
//
// Link modes (v0.4.0; Windows bundled since v0.5.1):
// - embedded (default on Android and Windows): the amalgamation is compiled here and provides
//   every `sqlite3_*` symbol.
// - external (`-DPION_SQLITE_EXTERNAL`): this unit is empty, so it defines no symbol at all; the
//   process (a host binary that already links its own SQLite, e.g. a bundled copy of another
//   runtime) provides `sqlite3_*`. `pion_sqlite.c` still compiles against `vendor/sqlite3.h`
//   (`PION_SQLITE_BUNDLED`) and refuses to open a connection when the provided library is older
//   than 3.37.0 or built without mutexes (`SQLITE_THREADSAFE=0`).
// Exactly one copy of SQLite ends up in the process either way: two copies would both define
// `sqlite3_*` (a duplicate-symbol link error) and keep separate POSIX lock tables for one file.

#if !defined(PION_SQLITE_EXTERNAL)
#include "vendor/sqlite3.c"
#else
// ISO C requires at least one declaration in a translation unit.
typedef int pion_sqlite_amalgamation_external_t;
#endif
