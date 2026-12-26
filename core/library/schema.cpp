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

// 单一合并 v1 建库脚本：包含原 v2–v5 的全部最终列、约束与索引，不再逐版迁移。
const char* kV1SchemaSql = R"SQL(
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
    work_key            TEXT    NOT NULL CHECK (length(work_key) > 0),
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
CREATE INDEX idx_tracks_album       ON tracks(album_id);
CREATE INDEX idx_tracks_artist      ON tracks(primary_artist_id);
CREATE INDEX idx_tracks_added       ON tracks(added_at DESC);
CREATE INDEX idx_tracks_missing     ON tracks(id) WHERE has_local_file = 0;
CREATE INDEX idx_tracks_workkey     ON tracks(work_key);
CREATE INDEX idx_tracks_title_sort  ON tracks(title_sort);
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
CREATE TABLE playlists (
    id          INTEGER PRIMARY KEY,
    uid         TEXT    NOT NULL UNIQUE,
    name        TEXT    NOT NULL,
    description TEXT,
    kind        TEXT    NOT NULL DEFAULT 'manual',
    smart_query TEXT,
    created_at  INTEGER NOT NULL,
    updated_at  INTEGER NOT NULL,
    updated_by  TEXT    NOT NULL,
    deleted_at  INTEGER
);

CREATE TABLE playlist_items (
    id              INTEGER PRIMARY KEY,
    uid             TEXT    NOT NULL UNIQUE,
    playlist_id     INTEGER NOT NULL REFERENCES playlists(id) ON DELETE CASCADE,
    order_key       INTEGER NOT NULL,
    track_id        INTEGER REFERENCES tracks(id) ON DELETE SET NULL,
    ref_fingerprint TEXT,
    ref_file_name   TEXT,
    added_at        INTEGER NOT NULL,
    updated_at      INTEGER NOT NULL,
    updated_by      TEXT    NOT NULL,
    deleted_at      INTEGER
);

CREATE INDEX idx_items_playlist ON playlist_items(playlist_id, order_key)
    WHERE deleted_at IS NULL;
CREATE INDEX idx_items_sync     ON playlist_items(updated_at);
CREATE INDEX idx_items_track    ON playlist_items(track_id)
    WHERE deleted_at IS NULL AND track_id IS NOT NULL;
CREATE UNIQUE INDEX idx_items_unique_track ON playlist_items(playlist_id, track_id)
    WHERE track_id IS NOT NULL AND deleted_at IS NULL;

CREATE INDEX idx_items_pending  ON playlist_items(playlist_id)
    WHERE deleted_at IS NULL AND track_id IS NULL
      AND ref_fingerprint IS NOT NULL AND ref_fingerprint != '';
CREATE TABLE play_queue (
    id        INTEGER PRIMARY KEY,
    uid       TEXT    NOT NULL UNIQUE,
    order_key INTEGER NOT NULL,
    track_id  INTEGER REFERENCES tracks(id) ON DELETE SET NULL,
    file_name TEXT,                       -- 文件名快照（入队时写入；track_id 为 NULL 时兜底显示）
    origin    TEXT    NOT NULL CHECK (origin IN ('user','play_next','context','shuffle')),
    added_at  INTEGER NOT NULL
);
CREATE INDEX idx_play_queue_order ON play_queue(order_key ASC);

CREATE TABLE play_queue_meta (
    key         TEXT PRIMARY KEY,
    value       TEXT    NOT NULL,
    position_ms INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE track_ratings (
    id         INTEGER PRIMARY KEY,
    work_key   TEXT    NOT NULL UNIQUE,
    rating     INTEGER NOT NULL CHECK (rating BETWEEN 0 AND 5),
    updated_at INTEGER NOT NULL,
    updated_by TEXT    NOT NULL
);
CREATE INDEX idx_ratings_sync ON track_ratings(updated_at);

CREATE TABLE play_history (
    uid             TEXT    NOT NULL UNIQUE,
    work_key        TEXT    NOT NULL,          -- 写入时算好冻结；与 tracks.work_key 无强制外键（跨设备独立）
    played_at       INTEGER NOT NULL,
    played_ms       INTEGER NOT NULL,
    title_snapshot  TEXT,
    artist_snapshot TEXT,
    device_id       TEXT    NOT NULL,
    counted         INTEGER NOT NULL,
    updated_at      INTEGER NOT NULL,
    updated_by      TEXT    NOT NULL
);
CREATE INDEX idx_history_time ON play_history(played_at DESC);
CREATE INDEX idx_history_work ON play_history(work_key, played_at DESC);
CREATE INDEX idx_history_sync ON play_history(updated_at);

CREATE TABLE play_stats (
    stats_key       TEXT    NOT NULL,
    device_id       TEXT    NOT NULL,
    play_count      INTEGER NOT NULL DEFAULT 0,
    total_played_ms INTEGER NOT NULL DEFAULT 0,
    last_played_at  INTEGER,
    title_snapshot  TEXT,
    artist_snapshot TEXT,
    updated_at      INTEGER NOT NULL,
    updated_by      TEXT    NOT NULL,
    PRIMARY KEY (stats_key, device_id)
);

CREATE VIEW v_stats AS
SELECT s.stats_key,
       SUM(s.play_count)      AS play_count,
       SUM(s.total_played_ms) AS total_played_ms,
       MAX(s.last_played_at)  AS last_played_at
FROM play_stats s
GROUP BY s.stats_key
HAVING SUM(s.total_played_ms) > 0;
)SQL";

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

} // namespace

bool applyMigrations(sqlite3* db) {
    if (!db) return false;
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
        if (sqlite3_prepare_v2(
                db, "SELECT COALESCE(MAX(version), 0) FROM schema_version;",
                -1, &stmt, nullptr) != SQLITE_OK) {
            std::fprintf(stderr, "query schema_version: %s\n", sqlite3_errmsg(db));
            sqlite3_finalize(stmt);
            return false;
        }
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            current = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
    }

    int bizObjects = 0;
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "SELECT COUNT(*) FROM sqlite_master "
                "WHERE type IN ('table', 'view') AND name <> 'schema_version';",
                -1, &stmt, nullptr) != SQLITE_OK) {
            std::fprintf(stderr, "query sqlite_master: %s\n", sqlite3_errmsg(db));
            sqlite3_finalize(stmt);
            return false;
        }
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            bizObjects = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
    }

    if (current == kLatestVersion) {
        if (bizObjects == 0) {
            std::fprintf(stderr, "schema_version is %d but database has no tables\n", current);
            return false;
        }
        return true;
    }

    if (current != 0 || bizObjects != 0) {
        std::fprintf(stderr,
                     "Unsupported schema_version %d (expected 0 or %d). "
                     "Migrations are merged into a single v1; delete the old database and rescan.\n",
                     current, kLatestVersion);
        return false;
    }

    if (!exec(db, "BEGIN IMMEDIATE;")) return false;
    if (!exec(db, kV1SchemaSql) || !recordVersion(db, kLatestVersion)) {
        exec(db, "ROLLBACK;");
        return false;
    }
    if (!exec(db, "COMMIT;")) {
        exec(db, "ROLLBACK;");
        return false;
    }
    return true;
}

} // namespace core::library::schema
