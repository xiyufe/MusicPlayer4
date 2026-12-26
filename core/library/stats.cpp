#include "library_store.h"
#include "sort_key.h"
#include "store_util.h"

#include <sqlite3.h>
#include <chrono>
#include <algorithm>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <random>
#include <string>

namespace core::library {

namespace {

std::string generateUuid() {
    static std::mutex m;
    static std::mt19937_64 rng{std::random_device{}()};
    std::lock_guard<std::mutex> lk(m);
    uint64_t hi = rng();
    uint64_t lo = rng();
    hi = (hi & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
    lo = (lo & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
    char buf[37];
    std::snprintf(buf, sizeof(buf),
        "%08x-%04x-%04x-%04x-%012llx",
        static_cast<unsigned>(hi >> 32),
        static_cast<unsigned>((hi >> 16) & 0xFFFF),
        static_cast<unsigned>(hi & 0xFFFF),
        static_cast<unsigned>(lo >> 48),
        static_cast<unsigned long long>(lo & 0xFFFFFFFFFFFFULL));
    return buf;
}

int64_t nowMs() {
    return static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

} // namespace

namespace {

bool localTmFromMs(int64_t ms, std::tm& outTm) {
    // 向下取整到秒（处理负毫秒）
    int64_t sec = ms / 1000;
    if (ms % 1000 != 0 && ms < 0) --sec;
    std::time_t t = static_cast<std::time_t>(sec);
#ifdef _WIN32
    if (localtime_s(&outTm, &t) != 0) return false;
#else
    if (!localtime_r(&t, &outTm)) return false;
#endif
    return true;
}

bool parseYmd(const std::string& s, int& y, int& m, int& d) {
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') return false;
    for (int i : {0, 1, 2, 3, 5, 6, 8, 9}) {
        if (s[i] < '0' || s[i] > '9') return false;
    }
    y = std::stoi(s.substr(0, 4));
    m = std::stoi(s.substr(5, 2));
    d = std::stoi(s.substr(8, 2));
    if (y < 1970 || m < 1 || m > 12 || d < 1 || d > 31) return false;
    return true;
}

} // namespace

std::string localDayOf(int64_t ms) {
    std::tm tmv{};
    if (!localTmFromMs(ms, tmv)) return "";
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
    return std::string(buf);
}

bool localDayRangeMs(const std::string& day, int64_t& from_ms, int64_t& to_ms) {
    int y = 0, m = 0, d = 0;
    if (!parseYmd(day, y, m, d)) return false;

    std::tm startTm{};
    startTm.tm_year = y - 1900;
    startTm.tm_mon = m - 1;
    startTm.tm_mday = d;
    startTm.tm_hour = 0;
    startTm.tm_min = 0;
    startTm.tm_sec = 0;
    startTm.tm_isdst = -1;
    std::time_t startSec = std::mktime(&startTm);
    if (startSec == static_cast<std::time_t>(-1)) return false;
    // mktime 会把 2月31日 归一化成 3月2日，用归一化后的日历日期校验真实存在性
    if (startTm.tm_year != y - 1900 || startTm.tm_mon != m - 1 || startTm.tm_mday != d) {
        return false;
    }

    // 次日 00:00 用日历日 +1 再 mktime，自动处理 23h/25h DST 日
    startTm.tm_mday += 1;
    std::time_t endSec = std::mktime(&startTm);
    if (endSec == static_cast<std::time_t>(-1) || endSec <= startSec) return false;

    from_ms = static_cast<int64_t>(startSec) * 1000;
    to_ms = static_cast<int64_t>(endSec) * 1000;
    return true;
}


// ============================================================
// Ratings
// ============================================================

int LibraryStore::getTrackRating(const std::string& work_key, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "getTrackRating"); return 0; }
    if (work_key.empty()) return 0;

    detail::Stmt s(db_, "SELECT rating FROM track_ratings WHERE work_key = ?;");
    if (!s.valid()) { detail::setSqliteErr(db_, err, "getTrackRating prepare", s.lastError()); return 0; }
    s.bind(1, work_key);
    int rating = 0;
    int rc = s.stepRaw();
    if (rc == SQLITE_ROW) rating = s.colInt(0);
    else if (s.hasError()) detail::setSqliteErr(db_, err, "getTrackRating step", s.lastError());
    return rating;
}

bool LibraryStore::setTrackRating(const std::string& work_key, int rating, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "setTrackRating"); return false; }
    if (work_key.empty()) { detail::setErr(err, "setTrackRating: work_key is empty"); return false; }
    if (rating < 0 || rating > 5) { detail::setErr(err, "setTrackRating: rating must be in [0,5]"); return false; }

    const int64_t now = nowMs();
    detail::Stmt s(db_,
        "INSERT INTO track_ratings(work_key, rating, updated_at, updated_by) "
        "VALUES (?, ?, ?, 'local') "
        "ON CONFLICT(work_key) DO UPDATE SET "
        "  rating = excluded.rating, "
        "  updated_at = excluded.updated_at, "
        "  updated_by = excluded.updated_by;");
    if (!s.valid()) { detail::setSqliteErr(db_, err, "setTrackRating prepare", s.lastError()); return false; }
    s.bind(1, work_key); s.bind(2, rating); s.bind(3, now);
    if (!s.exec()) { detail::setSqliteErr(db_, err, "setTrackRating step", s.lastError()); return false; }
    return true;
}

// ============================================================
// Play history + stats
// ============================================================

bool LibraryStore::recordPlay(int64_t track_id, int64_t played_at_ms, int64_t played_ms,
                              std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    if (!db_) { detail::setSqliteErr(nullptr, err, "recordPlay"); return false; }
    if (played_at_ms <= 0) {
        detail::setErr(err, "recordPlay: played_at_ms must be > 0");
        return false;
    }
    if (played_ms <= 0) {
        detail::setErr(err, "recordPlay: played_ms must be > 0");
        return false;
    }

    std::string work_key, fingerprint, title, artist;
    int64_t duration_ms = 0;
    {
        detail::Stmt s(db_,
            "SELECT COALESCE(t.work_key, ''), COALESCE(t.fingerprint, ''), t.title, "
            "       COALESCE(t.duration_ms, 0), COALESCE(ar.name, '') "
            "FROM tracks t "
            "LEFT JOIN artists ar ON ar.id = t.primary_artist_id "
            "WHERE t.id = ?;");
        if (!s.valid()) {
            detail::setSqliteErr(db_, err, "recordPlay(tracks)", s.lastError());
            return false;
        }
        s.bind(1, track_id);
        if (s.stepRaw() != SQLITE_ROW) {
            if (s.hasError()) detail::setSqliteErr(db_, err, "recordPlay(tracks)", s.lastError());
            else detail::setErr(err, "recordPlay: track " + std::to_string(track_id) + " not found");
            return false;
        }
        work_key    = s.colText(0);
        fingerprint = s.colText(1);
        title       = s.colText(2);
        duration_ms = s.colInt64(3);
        artist      = s.colText(4);
    }
    if (work_key.empty()) {
        work_key = makeUnknownWorkKey(fingerprint);
    }

    const int counted = (duration_ms > 0 && played_ms * 2 >= duration_ms) ? 1 : 0;
    const int64_t now = nowMs();
    const std::string uid = generateUuid();

    detail::ScopedTx tx(db_, err);
    if (!tx.ok()) return false;

    {
        detail::Stmt ins(db_,
            "INSERT INTO play_history(uid, work_key, played_at, played_ms, "
            "  title_snapshot, artist_snapshot, device_id, counted, "
            "  updated_at, updated_by) "
            "VALUES (?, ?, ?, ?, ?, ?, 'local', ?, ?, 'local');");
        if (!ins.valid()) {
            detail::setSqliteErr(db_, err, "recordPlay(history)", ins.lastError());
            return false;
        }
        ins.bind(1, uid);
        ins.bind(2, work_key);
        ins.bind(3, played_at_ms);
        ins.bind(4, played_ms);
        ins.bind(5, title);
        ins.bind(6, artist);
        ins.bind(7, counted);
        ins.bind(8, now);
        if (!ins.exec()) {
            detail::setSqliteErr(db_, err, "recordPlay(history)", ins.lastError());
            return false;
        }
    }

    {
        detail::Stmt ups(db_,
            "INSERT INTO play_stats(stats_key, device_id, "
            "  play_count, total_played_ms, last_played_at, "
            "  title_snapshot, artist_snapshot, updated_at, updated_by) "
            "VALUES (?, 'local', ?, ?, ?, ?, ?, ?, 'local') "
            "ON CONFLICT(stats_key, device_id) DO UPDATE SET "
            "  play_count = play_count + excluded.play_count, "
            "  total_played_ms = total_played_ms + excluded.total_played_ms, "
            "  last_played_at = excluded.last_played_at, "
            "  title_snapshot = excluded.title_snapshot, "
            "  artist_snapshot = excluded.artist_snapshot, "
            "  updated_at = excluded.updated_at, "
            "  updated_by = excluded.updated_by;");
        if (!ups.valid()) {
            detail::setSqliteErr(db_, err, "recordPlay(stats)", ups.lastError());
            return false;
        }
        ups.bind(1, work_key);
        ups.bind(2, counted);
        ups.bind(3, played_ms);
        ups.bind(4, played_at_ms);
        ups.bind(5, title);
        ups.bind(6, artist);
        ups.bind(7, now);
        if (!ups.exec()) {
            detail::setSqliteErr(db_, err, "recordPlay(stats)", ups.lastError());
            return false;
        }
    }

    return tx.commit();
}

std::vector<PlayHistoryRow> LibraryStore::listPlayHistory(int limit, int offset, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    std::vector<PlayHistoryRow> out;
    if (!db_) { detail::setSqliteErr(nullptr, err, "listPlayHistory"); return out; }
    if (limit <= 0) return out;

    detail::Stmt s(db_,
        "SELECT uid, COALESCE(work_key, ''), played_at, played_ms, "
        "       COALESCE(title_snapshot, ''), COALESCE(artist_snapshot, ''), "
        "       device_id, counted "
        "FROM play_history "
        "ORDER BY played_at DESC, uid DESC "
        "LIMIT ? OFFSET ?;");
    if (!s.valid()) { detail::setSqliteErr(db_, err, "listPlayHistory prepare", s.lastError()); return out; }
    s.bind(1, limit);
    s.bind(2, offset);

    while (s.step()) {
        PlayHistoryRow r;
        r.uid = s.colText(0);
        r.work_key = s.colText(1);
        r.played_at = s.colInt64(2);
        r.played_ms = s.colInt64(3);
        r.title_snapshot = s.colText(4);
        r.artist_snapshot = s.colText(5);
        r.device_id = s.colText(6);
        r.counted = s.colInt(7);
        out.push_back(std::move(r));
    }
    if (s.hasError()) {
        out.clear();
        detail::setSqliteErr(db_, err, "listPlayHistory step", s.lastError());
    }
    return out;
}

// ============================================================
// Stats queries
// ============================================================

std::vector<PlayStatsRow> LibraryStore::getTopPlayed(int limit, std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    std::vector<PlayStatsRow> out;
    if (!db_) { detail::setSqliteErr(nullptr, err, "getTopPlayed"); return out; }
    if (limit <= 0) return out;

    detail::Stmt s(db_,
        "SELECT stats_key, play_count, total_played_ms "
        "FROM v_stats "
        "WHERE play_count > 0 "
        "  AND substr(stats_key, 1, 3) <> '未知' || char(31) "
        "ORDER BY play_count DESC, stats_key "
        "LIMIT ?;");
    if (!s.valid()) { detail::setSqliteErr(db_, err, "getTopPlayed prepare", s.lastError()); return out; }
    s.bind(1, limit);

    while (s.step()) {
        PlayStatsRow r;
        r.stats_key = s.colText(0);
        r.play_count = s.colInt64(1);
        r.total_played_ms = s.colInt64(2);
        out.push_back(std::move(r));
    }
    if (s.hasError()) {
        out.clear();
        detail::setSqliteErr(db_, err, "getTopPlayed step", s.lastError());
    }
    return out;
}

PlayStatsSummary LibraryStore::getStatsSummary(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    PlayStatsSummary out;
    if (!db_) { detail::setSqliteErr(nullptr, err, "getStatsSummary"); return out; }

    detail::Stmt s(db_,
        "SELECT COALESCE(SUM(play_count), 0), "
        "       COALESCE(SUM(total_played_ms), 0), "
        "       COUNT(*) "
        "FROM v_stats;");
    if (!s.valid()) { detail::setSqliteErr(db_, err, "getStatsSummary prepare", s.lastError()); return out; }
    int rc = s.stepRaw();
    if (rc == SQLITE_ROW) {
        out.total_plays = s.colInt64(0);
        out.total_played_ms = s.colInt64(1);
        out.total_tracks = s.colInt64(2);
    } else if (s.hasError()) {
        detail::setSqliteErr(db_, err, "getStatsSummary step", s.lastError());
    }
    return out;
}


std::vector<PlayDayStat> LibraryStore::queryPlayCalendar(int64_t from_ms, int64_t to_ms,
                                                         std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    std::vector<PlayDayStat> out;
    if (!db_) { detail::setSqliteErr(nullptr, err, "queryPlayCalendar"); return out; }
    if (from_ms >= to_ms) return out;

    detail::Stmt s(db_,
        "SELECT local_day(played_at) AS d, COUNT(*) AS plays, COALESCE(SUM(played_ms), 0) AS ms "
        "FROM play_history "
        "WHERE played_at >= ? AND played_at < ? "
        "GROUP BY d "
        "ORDER BY d;");
    if (!s.valid()) {
        detail::setSqliteErr(db_, err, "queryPlayCalendar", s.lastError());
        return out;
    }
    s.bind(1, from_ms);
    s.bind(2, to_ms);
    while (s.step()) {
        PlayDayStat r;
        r.day = s.colText(0);
        r.plays = s.colInt64(1);
        r.total_played_ms = s.colInt64(2);
        out.push_back(std::move(r));
    }
    if (s.hasError()) {
        out.clear();
        detail::setSqliteErr(db_, err, "queryPlayCalendar", s.lastError());
    }
    return out;
}

std::vector<PlayHistoryRow> LibraryStore::listPlayHistoryByDay(const std::string& day,
                                                               int limit, int offset,
                                                               std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    detail::clearErr(err);
    std::vector<PlayHistoryRow> out;
    if (!db_) { detail::setSqliteErr(nullptr, err, "listPlayHistoryByDay"); return out; }

    int64_t fromMs = 0, toMs = 0;
    if (!localDayRangeMs(day, fromMs, toMs)) {
        detail::setErr(err, "listPlayHistoryByDay: invalid local date '" + day + "'");
        return out;
    }

    std::string sql =
        "SELECT uid, work_key, played_at, played_ms, title_snapshot, artist_snapshot, device_id, counted "
        "FROM play_history WHERE played_at >= ? AND played_at < ? ORDER BY played_at DESC, uid";
    if (limit > 0) sql += " LIMIT ? OFFSET ?";
    sql += ";";

    detail::Stmt s(db_, sql.c_str());
    if (!s.valid()) {
        detail::setSqliteErr(db_, err, "listPlayHistoryByDay", s.lastError());
        return out;
    }
    s.bind(1, fromMs);
    s.bind(2, toMs);
    if (limit > 0) { s.bind(3, limit); s.bind(4, std::max(offset, 0)); }

    while (s.step()) {
        PlayHistoryRow r;
        r.uid = s.colText(0);
        r.work_key = s.colText(1);
        r.played_at = s.colInt64(2);
        r.played_ms = s.colInt64(3);
        r.title_snapshot = s.colText(4);
        r.artist_snapshot = s.colText(5);
        r.device_id = s.colText(6);
        r.counted = s.colInt(7);
        out.push_back(std::move(r));
    }
    if (s.hasError()) {
        out.clear();
        detail::setSqliteErr(db_, err, "listPlayHistoryByDay", s.lastError());
    }
    return out;
}

} // namespace core::library