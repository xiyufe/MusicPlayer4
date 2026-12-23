# SQLite (amalgamation)

Version 3.54.1 (`sqlite-amalgamation-3540100`), downloaded from
<https://sqlite.org/download.html> on 2026-12-04.

Only `sqlite3.c` and `sqlite3.h` are vendored: the shell (`shell.c`) and the
extension header (`sqlite3ext.h`) are not used by this project.

## Why vendored rather than linked

Windows builds take SQLite from pkg-config, so nothing changes there. Android
has no SQLite in the NDK: there is a `/system/lib64/libsqlite.so` on the device,
but it is a private platform library and not part of the NDK stable ABI, so
linking against it is unsupported and would break on any OS update that changed
its layout. Vendoring the amalgamation is the supported way to get SQLite into
an app.

Compiled with the trim flags in `core/CMakeLists.txt` (no FTS, no JSON, no
RTREE, no virtual tables) it adds about 0.75 MB to `libmp3jni.so` on arm64 --
3.75% of the 20 MB release budget (docs/Dependencise.md section 3). The full
feature set would be 1.07 MB; the trim list is exactly what this project does
not use, and `tracks_search` is a plain table rather than an FTS5 index
(docs/Architecture.md section 8).

## Licence

SQLite is in the public domain. The author disclaims copyright and asks only
that the blessing at the top of `sqlite3.c` be kept, which it is.
