#include "schema.h"

#include <sqlite3.h>
#include <cstdio>
#include <ctime>

namespace core::library::schema {

namespace {

bool exec(sqlite3* db, const char* sql) {
    char* err = nullptr;
    int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        std::fprintf(stderr, "sqlite exec failed: %s\n", err ? err : "(null)");
        sqlite3_free(err);
        return false;
    }
    return true;
}

// ---------- v1 建表脚本 ----------
bool migrateV1(sqlite3* db) {
    const char* sql = R"SQL(
CREATE TABLE artists (
    id         INTEGER PRIMARY KEY,
    name       TEXT    NOT NULL,
    sort_name  TEXT    NOT NULL
);
CREATE INDEX idx_artists_sort ON artists(sort_name);

CREATE TABLE genres (
    id              INTEGER PRIMARY KEY,
    name            TEXT    NOT NULL,
    sort_name       TEXT    NOT NULL,
    normalized_name TEXT    NOT NULL
);
CREATE UNIQUE INDEX idx_genres_unique ON genres(normalized_name);
CREATE INDEX idx_genres_sort ON genres(sort_name);

CREATE TABLE albums (
    id              INTEGER PRIMARY KEY,
    title           TEXT    NOT NULL,
    album_artist_id INTEGER REFERENCES artists(id) ON DELETE SET NULL,
    year            INTEGER,
    release_type    TEXT,
    sort_name       TEXT    NOT NULL
);
CREATE INDEX idx_albums_sort ON albums(sort_name);
CREATE UNIQUE INDEX idx_albums_unique
    ON albums(COALESCE(album_artist_id, -1), title);

CREATE TABLE tracks (
    id                  INTEGER PRIMARY KEY,
    fingerprint         TEXT    NOT NULL UNIQUE,
    fingerprint_version INTEGER NOT NULL DEFAULT 1,
    work_key            TEXT,
    album_id            INTEGER REFERENCES albums(id) ON DELETE SET NULL,
    primary_artist_id   INTEGER REFERENCES artists(id) ON DELETE SET NULL,
    title               TEXT    NOT NULL,
    track_no            INTEGER,
    disc_no             INTEGER,
    duration_ms         INTEGER NOT NULL,
    year                INTEGER,
    genre               TEXT,
    title_sort          TEXT    NOT NULL,
    artist_sort         TEXT    NOT NULL,
    album_sort          TEXT    NOT NULL,
    title_search        TEXT    NOT NULL,
    artist_search       TEXT    NOT NULL,
    album_search        TEXT    NOT NULL,
    codec               TEXT,
    sample_rate         INTEGER,
    channels            INTEGER,
    bitrate             INTEGER,
    has_local_file      INTEGER NOT NULL DEFAULT 0,
    added_at            INTEGER NOT NULL
);
CREATE INDEX idx_tracks_album      ON tracks(album_id);
CREATE INDEX idx_tracks_artist     ON tracks(primary_artist_id);
CREATE INDEX idx_tracks_added      ON tracks(added_at DESC);
CREATE INDEX idx_tracks_missing    ON tracks(id) WHERE has_local_file = 0;
CREATE INDEX idx_tracks_workkey    ON tracks(work_key) WHERE work_key IS NOT NULL;
CREATE INDEX idx_tracks_title_sort ON tracks(title_sort);
CREATE INDEX idx_tracks_album_order ON tracks(album_id, disc_no, track_no);

CREATE TABLE track_files (
    id             INTEGER PRIMARY KEY,
    track_id       INTEGER NOT NULL REFERENCES tracks(id) ON DELETE CASCADE,
    file_path      TEXT    NOT NULL UNIQUE,
    folder_path    TEXT    NOT NULL,
    file_name      TEXT    NOT NULL,
    file_size      INTEGER NOT NULL,
    file_mtime     INTEGER NOT NULL,
    present        INTEGER NOT NULL DEFAULT 1,
    added_at       INTEGER NOT NULL,
    fp_size        INTEGER,
    fp_mtime       INTEGER,
    fp_verified_at INTEGER
);
CREATE INDEX idx_files_track  ON track_files(track_id);
CREATE INDEX idx_files_absent ON track_files(file_size, file_mtime) WHERE present = 0;

CREATE TABLE track_artists (
    track_id  INTEGER NOT NULL REFERENCES tracks(id)  ON DELETE CASCADE,
    artist_id INTEGER NOT NULL REFERENCES artists(id) ON DELETE CASCADE,
    role      TEXT    NOT NULL DEFAULT 'main',
    position  INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (track_id, artist_id, role)
);
CREATE INDEX idx_track_artists_artist ON track_artists(artist_id, role);

CREATE TABLE track_genres (
    track_id INTEGER NOT NULL REFERENCES tracks(id) ON DELETE CASCADE,
    genre_id INTEGER NOT NULL REFERENCES genres(id) ON DELETE CASCADE,
    position INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (track_id, genre_id)
);
CREATE INDEX idx_track_genres_genre ON track_genres(genre_id, position);

CREATE TABLE library_folders (
    path     TEXT PRIMARY KEY,
    checked  INTEGER NOT NULL,
    added_at INTEGER NOT NULL
);
)SQL";

    return exec(db, sql);
}

// 在当前事务里插一行 schema_version
bool recordVersion(sqlite3* db, int version) {
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(
        db,
        "INSERT INTO schema_version(version, applied_at) VALUES (?, ?);",
        -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        std::fprintf(stderr, "prepare insert schema_version: %s\n", sqlite3_errmsg(db));
        return false;
    }
    sqlite3_bind_int(stmt, 1, version);
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(std::time(nullptr)));
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        std::fprintf(stderr, "step insert schema_version: %s\n", sqlite3_errmsg(db));
        return false;
    }
    return true;
}

// 用事务包一次版本迁移；失败回滚
bool runMigration(sqlite3* db, int version, bool (*fn)(sqlite3*)) {
    if (!exec(db, "BEGIN IMMEDIATE;")) return false;
    if (!fn(db) || !recordVersion(db, version)) {
        exec(db, "ROLLBACK;");
        return false;
    }
    if (!exec(db, "COMMIT;")) {
        exec(db, "ROLLBACK;");
        return false;
    }
    return true;
}

} // namespace

bool applyMigrations(sqlite3* db) {
    if (!exec(db,
        "CREATE TABLE IF NOT EXISTS schema_version (\n"
        "    version    INTEGER PRIMARY KEY,\n"
        "    applied_at INTEGER NOT NULL\n"
        ");")) {
        return false;
    }

    int current = 0;
    {
        sqlite3_stmt* stmt = nullptr;
        int rc = sqlite3_prepare_v2(
            db, "SELECT COALESCE(MAX(version), 0) FROM schema_version;",
            -1, &stmt, nullptr);
        if (rc != SQLITE_OK) {
            std::fprintf(stderr, "query schema_version: %s\n", sqlite3_errmsg(db));
            return false;
        }
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            current = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
    }

    if (current >= kLatestVersion) return true;

    // 逐版迁移 —— 后续加 v2、v3 时在下面追加 if 分支即可
    if (current < 1) {
        if (!runMigration(db, 1, migrateV1)) return false;
        current = 1;
    }
    // if (current < 2) { ...; current = 2; }
    // if (current < 3) { ...; current = 3; }

    return current >= kLatestVersion;
}

} // namespace core::library::schema