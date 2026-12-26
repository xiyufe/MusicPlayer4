#include "library_store.h"
#include "metadata.h"
#include "path_utils.h"
#include "sort_key.h"
#include "store_util.h"
#include "tag_edit.h"
#include "fingerprint.h"

#include <fileref.h>
#include <tag.h>
#include <tpropertymap.h>
#include <tstringlist.h>

#include <sqlite3.h>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace core::library {

namespace {

namespace fs = std::filesystem;
using detail::Stmt;
using detail::ScopedTx;
using detail::setSqliteErr;
using detail::setErr;
using detail::clearErr;

int64_t nowEpochMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

int64_t fileTimeToEpochMs(fs::file_time_type t) {
    auto sys = std::chrono::time_point_cast<std::chrono::milliseconds>(
        t - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
    return sys.time_since_epoch().count();
}

std::string searchLower(const std::string& s) {
    std::string out = s;
    for (auto& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

TagLib::String toTL(const std::string& u8s) {
    return TagLib::String(u8s.c_str(), TagLib::String::UTF8);
}


std::string joinStr(const std::vector<std::string>& v, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i].empty()) continue;
        if (!out.empty()) out += sep;
        out += v[i];
    }
    return out;
}

// 在源文件标签基础上，仅把 fields 中有值的项写进 pm。
// curMd 为源文件当前 TrackMetadata（用于在只改 artists 或 featured_artists 时保留另一侧）。
TagLib::PropertyMap buildEditedPropertyMap(const TagLib::PropertyMap& origPm,
                                           const TagEditFields& fields,
                                           const TrackMetadata& curMd) {
    TagLib::PropertyMap pm = origPm;

    if (fields.title) {
        if (fields.title->empty()) pm.erase("TITLE");
        else { pm.erase("TITLE"); pm.insert("TITLE", TagLib::StringList(toTL(*fields.title))); }
    }

    if (fields.artists || fields.featured_artists) {
        std::vector<std::string> curMain, curFeat;
        if (!curMd.artist_tag_missing) {
            for (size_t i = 0; i < curMd.artists.size(); ++i) {
                bool isFeat = (i < curMd.artist_is_featured.size()) && curMd.artist_is_featured[i];
                (isFeat ? curFeat : curMain).push_back(curMd.artists[i]);
            }
        }
        const std::vector<std::string>& mains = fields.artists ? *fields.artists : curMain;
        const std::vector<std::string>& feats = fields.featured_artists ? *fields.featured_artists : curFeat;

        std::string artistTag = joinStr(mains, "; ");
        std::string featTag = joinStr(feats, "; ");
        if (!featTag.empty()) {
            if (!artistTag.empty()) artistTag += " feat. ";
            artistTag += featTag;
        }
        // 清掉 ARTISTS 防止旧的客串/多值名字在读取时又被合并回来
        pm.erase("ARTIST");
        pm.erase("ARTISTS");
        pm.erase("TXXX:ARTISTS");
        if (!artistTag.empty()) pm.insert("ARTIST", TagLib::StringList(toTL(artistTag)));
    }

    if (fields.composers) {
        pm.erase("COMPOSER");
        if (!fields.composers->empty()) {
            pm.insert("COMPOSER", TagLib::StringList(toTL(joinStr(*fields.composers, "; "))));
        }
    }
    if (fields.remixers) {
        pm.erase("REMIXER");
        pm.erase("TXXX:REMIXER");
        if (!fields.remixers->empty()) {
            pm.insert("REMIXER", TagLib::StringList(toTL(joinStr(*fields.remixers, "; "))));
        }
    }

    if (fields.album) {
        pm.erase("ALBUM");
        if (!fields.album->empty()) pm.insert("ALBUM", TagLib::StringList(toTL(*fields.album)));
    }
    if (fields.album_artist) {
        pm.erase("ALBUMARTIST");
        if (!fields.album_artist->empty()) pm.insert("ALBUMARTIST", TagLib::StringList(toTL(*fields.album_artist)));
    }
    if (fields.genres) {
        pm.erase("GENRE");
        if (!fields.genres->empty()) {
            TagLib::StringList list;
            for (const auto& g : *fields.genres) {
                if (!g.empty()) list.append(toTL(g));
            }
            if (!list.isEmpty()) pm.insert("GENRE", list);
        }
    }
    if (fields.year) {
        pm.erase("DATE");
        if (*fields.year > 0) pm.insert("DATE", TagLib::StringList(toTL(std::to_string(*fields.year))));
    }
    if (fields.track_no) {
        pm.erase("TRACKNUMBER");
        if (*fields.track_no > 0) pm.insert("TRACKNUMBER", TagLib::StringList(toTL(std::to_string(*fields.track_no))));
    }
    if (fields.disc_no) {
        pm.erase("DISCNUMBER");
        if (*fields.disc_no > 0) pm.insert("DISCNUMBER", TagLib::StringList(toTL(std::to_string(*fields.disc_no))));
    }
    return pm;
}

bool replaceFileAtomic(const fs::path& from, const fs::path& to) {
#ifdef _WIN32
    return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    std::error_code ec;
    fs::rename(from, to, ec);
    return !ec;
#endif
}

} // namespace

bool LibraryStore::editTrackTags(int64_t track_file_id, const TagEditFields& fields, std::string* err) {
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "editTrackTags"); return false; }
    if (track_file_id <= 0) { setErr(err, "editTrackTags: track_file_id must be positive"); return false; }

    // 1. 查 track_file_id 对应文件与曲目
    std::string srcPath, fingerprint, oldWorkKey;
    int64_t trackId = 0;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        Stmt q(db_, "SELECT tf.track_id, tf.file_path, t.fingerprint, t.work_key "
                    "FROM track_files tf JOIN tracks t ON t.id = tf.track_id WHERE tf.id = ?;");
        if (!q.valid()) { setSqliteErr(db_, err, "editTrackTags lookup", q.lastError()); return false; }
        q.bind(1, track_file_id);
        if (q.step()) {
            trackId = q.colInt64(0);
            srcPath = q.colText(1);
            fingerprint = q.colText(2);
            oldWorkKey = q.colText(3);
        } else {
            if (q.hasError()) setSqliteErr(db_, err, "editTrackTags lookup step", q.lastError());
            else setErr(err, "editTrackTags: track_file_id not found");
            return false;
        }
    }

    const fs::path srcFs = pathFromUtf8(srcPath);
    std::error_code ec;
    if (!fs::exists(srcFs, ec)) {
        setErr(err, "editTrackTags: source file does not exist on disk: " + srcPath);
        return false;
    }
    {
        auto perms = fs::status(srcFs, ec).permissions();
        if (ec || (perms & fs::perms::owner_write) == fs::perms::none) {
            setErr(err, "editTrackTags: source file is read-only: " + srcPath);
            return false;
        }
    }

    // 2. 读取当前标签（构建保留字段 + 校验文件可读）
    TrackMetadata curMd;
    if (!readMetadata(srcPath, curMd)) {
        setErr(err, "editTrackTags: failed to read current metadata from source file");
        return false;
    }

    TagLib::PropertyMap origPm;
    {
        TagLib::FileRef rf(srcFs.c_str(), false);
        if (rf.isNull() || !rf.file()) {
            setErr(err, "editTrackTags: TagLib cannot open source file");
            return false;
        }
        origPm = rf.file()->properties();
    }
    const TagLib::PropertyMap targetPm = buildEditedPropertyMap(origPm, fields, curMd);

    // 3. 同目录临时文件写标签并回读校验（源文件完全不动）
    const fs::path dirFs = srcFs.parent_path();
    const std::string stem = pathToUtf8(srcFs.stem());
    const std::string ext  = pathToUtf8(srcFs.extension());
    const std::string nonce = std::to_string(nowEpochMs()) + "_" + std::to_string(track_file_id);
    const fs::path tmpFs = dirFs / pathFromUtf8("." + stem + ".tagtmp-" + nonce + ext);
    const fs::path bakFs = dirFs / pathFromUtf8("." + stem + ".tagbak-" + nonce + ext);

    auto cleanupTemps = [&]() {
        std::error_code rec;
        if (fs::exists(tmpFs, rec)) {
            fs::permissions(tmpFs, fs::perms::owner_write, fs::perm_options::add, rec);
            rec.clear();
            fs::remove(tmpFs, rec);
        }
    };

    fs::copy_file(srcFs, tmpFs, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        setErr(err, "editTrackTags: failed to copy temp file: " + ec.message());
        cleanupTemps();
        return false;
    }

    bool savedOk = false;
    TagLib::PropertyMap unsupported;
    {
        TagLib::FileRef tf(tmpFs.c_str(), false);
        if (!tf.isNull() && tf.file()) {
            unsupported = tf.file()->setProperties(targetPm);
            savedOk = tf.save();
        }
    }
    if (!savedOk) {
        setErr(err, "editTrackTags: TagLib failed to save tags to temp file");
        cleanupTemps();
        return false;
    }
    // 回读验证：显式写入的非空键在保存后的临时文件中确实非空（防 TagLib 静默拒绝）
    {
        TagLib::FileRef vf(tmpFs.c_str(), false);
        if (vf.isNull() || !vf.file()) {
            setErr(err, "editTrackTags: failed to reopen temp file for verification");
            cleanupTemps();
            return false;
        }
        TagLib::PropertyMap savedProps = vf.file()->properties();
        const char* requiredKeys[] = {
            "TITLE", "ARTIST", "ALBUM", "ALBUMARTIST", "COMPOSER", "REMIXER", "GENRE"
        };
        for (const char* k : requiredKeys) {
            auto tit = targetPm.find(k);
            if (tit == targetPm.end() || tit->second.isEmpty()) continue;
            auto sit = savedProps.find(k);
            if (sit == savedProps.end() || sit->second.isEmpty()) {
                setErr(err, std::string("editTrackTags: tag key was not persisted by format writer: ") + k);
                cleanupTemps();
                return false;
            }
        }
        if (fields.year && *fields.year > 0) {
            if (savedProps.find("DATE") == savedProps.end()) {
                setErr(err, "editTrackTags: DATE tag was not persisted");
                cleanupTemps();
                return false;
            }
        }
        if (fields.track_no && *fields.track_no > 0) {
            if (savedProps.find("TRACKNUMBER") == savedProps.end()) {
                setErr(err, "editTrackTags: TRACKNUMBER tag was not persisted");
                cleanupTemps();
                return false;
            }
        }
        if (fields.disc_no && *fields.disc_no > 0) {
            if (savedProps.find("DISCNUMBER") == savedProps.end()) {
                setErr(err, "editTrackTags: DISCNUMBER tag was not persisted");
                cleanupTemps();
                return false;
            }
        }
    }

    TrackMetadata newMd;
    if (!readMetadata(pathToUtf8(tmpFs), newMd)) {
        setErr(err, "editTrackTags: written temp file failed metadata verification");
        cleanupTemps();
        return false;
    }

    // 4. 原子替换：原文件先改名到备份，临时文件改名为源文件；失败恢复备份
    if (!replaceFileAtomic(srcFs, bakFs)) {
        setErr(err, "editTrackTags: cannot rename source file to backup (file locked or read-only?)");
        cleanupTemps();
        return false;
    }
    if (!replaceFileAtomic(tmpFs, srcFs)) {
        replaceFileAtomic(bakFs, srcFs); // 恢复原文件
        setErr(err, "editTrackTags: failed to move tagged temp file into place; source restored");
        cleanupTemps();
        return false;
    }

    auto rollbackFileAndDb = [&]() {
        const fs::path discardFs = dirFs / pathFromUtf8("." + stem + ".tagdiscard-" + nonce + ext);
        replaceFileAtomic(srcFs, discardFs);
        replaceFileAtomic(bakFs, srcFs);
        std::error_code rec;
        if (fs::exists(discardFs, rec)) fs::remove(discardFs, rec);
    };

    int64_t newSize = 0, newMtime = 0;
    {
        std::error_code sec;
        newSize = static_cast<int64_t>(fs::file_size(srcFs, sec));
        if (sec) { rollbackFileAndDb(); setErr(err, "editTrackTags: stat after replace failed"); return false; }
        newMtime = fileTimeToEpochMs(fs::last_write_time(srcFs, sec));
        if (sec) { rollbackFileAndDb(); setErr(err, "editTrackTags: stat mtime after replace failed"); return false; }
    }
    const int64_t verifiedAt = std::max(nowEpochMs(), newMtime);

    // 4.5 重算真实 fingerprint：剥标签容器改标签后指纹不变；退化为整文件哈希的容器（如 WMA）
    // 写标签后字节变化会让指纹变化。若重算失败，立即从备份恢复原文件。
    const std::string newFingerprint = computeFingerprint(srcPath).hash;
    if (newFingerprint.empty()) {
        rollbackFileAndDb();
        setErr(err, "editTrackTags: recompute fingerprint after tag write failed");
        return false;
    }
    const bool fpChanged = (newFingerprint != fingerprint);
    const int64_t migratedAt = nowEpochMs();

    // 5. 单事务同步 tracks（含 fingerprint 若变化）/ track_artists / track_genres / track_files
    //    以及 work_key 变化时的 track_ratings、play_stats 迁移和 playlist_items.ref_fingerprint 同步
    {
        std::lock_guard<std::mutex> lk(mtx_);
        ScopedTx tx(db_, err);
        if (!tx.ok()) { rollbackFileAndDb(); return false; }
        auto fail = [&](const char* what, const std::string& detailMsg = std::string()) -> bool {
            if (!detailMsg.empty()) setSqliteErr(db_, err, what, detailMsg);
            else setErr(err, std::string("editTrackTags: ") + what + " failed");
            rollbackFileAndDb(); // ScopedTx 析构回滚数据库
            return false;
        };

        size_t primaryIdx = 0;
        for (size_t i = 0; i < newMd.artists.size(); ++i) {
            if (i >= newMd.artist_is_featured.size() || !newMd.artist_is_featured[i]) { primaryIdx = i; break; }
        }
        const std::string primaryArtist = newMd.artists.empty() ? std::string("未知艺术家") : newMd.artists[primaryIdx];
        const std::string artistSort = makeSortKey(primaryArtist);

        int64_t artistId = findOrCreateArtistLocked(primaryArtist, artistSort, err);
        if (artistId < 0) return fail("findOrCreateArtist", err ? *err : std::string());

        std::string aa = newMd.album_artist.empty() ? primaryArtist : newMd.album_artist;
        int64_t albumArtistId = artistId;
        if (aa != primaryArtist) {
            int64_t alt = findOrCreateArtistLocked(aa, makeSortKey(aa), err);
            if (alt >= 0) albumArtistId = alt;
            else if (err) err->clear();
        }

        int64_t albumId = -1;
        if (!newMd.album.empty()) {
            albumId = findOrCreateAlbumLocked(newMd.album, albumArtistId, newMd.year, makeSortKey(newMd.album), err);
            if (albumId < 0) return fail("findOrCreateAlbum", err ? *err : std::string());
        }

        std::vector<int64_t> genreIds;
        for (const auto& g : newMd.genres) {
            int64_t gid = findOrCreateGenreLocked(g, makeSortKey(g), normalizeName(g), err);
            if (gid < 0) return fail("findOrCreateGenre", err ? *err : std::string());
            genreIds.push_back(gid);
        }

        std::string artistSearchRaw;
        for (size_t i = 0; i < newMd.artists.size(); ++i) {
            if (i > 0) artistSearchRaw += ' ';
            artistSearchRaw += newMd.artists[i];
        }
        if (artistSearchRaw.empty()) artistSearchRaw = primaryArtist;

        const std::string workKey = makeWorkKey(newMd.artist_tag_missing ? "" : primaryArtist,
                                               newMd.title_tag_missing ? "" : newMd.title,
                                               newFingerprint);

        if (fpChanged) {
            // 指纹若被库内另一曲目占用，不能合并/抢行：报错回滚并恢复原文件，保住 track_id。
            {
                Stmt dup(db_, "SELECT id FROM tracks WHERE fingerprint = ? AND id <> ?;");
                if (!dup.valid()) return fail("check fingerprint collision prepare", dup.lastError());
                dup.bind(1, newFingerprint);
                dup.bind(2, trackId);
                if (dup.stepRaw() == SQLITE_ROW) {
                    setErr(err, "editTrackTags: 编辑后重算的 fingerprint 与库中另一曲目冲突，已回滚并恢复原文件");
                    rollbackFileAndDb();
                    return false;
                } else if (dup.hasError()) {
                    return fail("check fingerprint collision", dup.lastError());
                }
            }
            // 播放列表条目的 ref_fingerprint 同步为新指纹，但不动 updated_at / playlists.updated_at（避免无意义同步搅动）。
            // play_queue 存的是 track_id 与文件名快照，track_id 不变所以完全不用改。
            {
                Stmt rf(db_, "UPDATE playlist_items SET ref_fingerprint = ? "
                             "WHERE track_id = ? AND ref_fingerprint IS NOT NULL AND ref_fingerprint <> '';");
                if (!rf.valid()) return fail("sync playlist_items ref_fingerprint prepare", rf.lastError());
                rf.bind(1, newFingerprint);
                rf.bind(2, trackId);
                if (!rf.exec()) return fail("sync playlist_items ref_fingerprint", rf.lastError());
            }
        }

        {
            Stmt u(db_,
                "UPDATE tracks SET title = ?, album_id = ?, primary_artist_id = ?, "
                "track_no = ?, disc_no = ?, year = ?, genre = ?, "
                "title_sort = ?, artist_sort = ?, album_sort = ?, "
                "title_search = ?, artist_search = ?, album_search = ?, work_key = ?, fingerprint = ? WHERE id = ?;");
            if (!u.valid()) return fail("update tracks prepare", u.lastError());
            u.bind(1, newMd.title);
            if (albumId >= 0) u.bind(2, albumId); else u.bindNull(2);
            u.bind(3, artistId);
            u.bind(4, newMd.track_no);
            u.bind(5, newMd.disc_no);
            u.bind(6, newMd.year);
            u.bind(7, newMd.genres.empty() ? std::string{} : newMd.genres[0]);
            u.bind(8, makeSortKey(newMd.title));
            u.bind(9, artistSort);
            u.bind(10, makeSortKey(newMd.album));
            u.bind(11, searchLower(newMd.title));
            u.bind(12, searchLower(artistSearchRaw));
            u.bind(13, searchLower(newMd.album));
            u.bind(14, workKey);
            u.bind(15, newFingerprint);
            u.bind(16, trackId);
            if (!u.exec()) return fail("update tracks", u.lastError());
        }

        // work_key 变化：仅当旧 work_key 已不被其他曲目占用（曲目共享同一 work_key 时不能把别人的评分/统计搬走），
        // 在同一事务把 track_ratings 与 play_stats 迁到新 work_key；play_history 保留历史快照 key 不动。
        if (!oldWorkKey.empty() && oldWorkKey != workKey) {
            int64_t remainOld = -1;
            {
                Stmt cnt(db_, "SELECT COUNT(*) FROM tracks WHERE work_key = ?;");
                if (!cnt.valid()) return fail("count remaining work_key prepare", cnt.lastError());
                cnt.bind(1, oldWorkKey);
                if (cnt.stepRaw() != SQLITE_ROW || cnt.hasError())
                    return fail("count remaining work_key", cnt.lastError());
                remainOld = cnt.colInt64(0);
            }
            if (remainOld == 0) {
                int oldRating = -1;
                int64_t oldUpd = 0;
                {
                    Stmt r(db_, "SELECT rating, updated_at FROM track_ratings WHERE work_key = ?;");
                    if (!r.valid()) return fail("select old rating prepare", r.lastError());
                    r.bind(1, oldWorkKey);
                    int rc = r.stepRaw();
                    if (rc == SQLITE_ROW) { oldRating = r.colInt(0); oldUpd = r.colInt64(1); }
                    else if (r.hasError()) return fail("select old rating", r.lastError());
                }
                if (oldRating >= 0) {
                    int targetRating = -1;
                    int64_t targetUpd = 0;
                    {
                        Stmt tr(db_, "SELECT rating, updated_at FROM track_ratings WHERE work_key = ?;");
                        if (!tr.valid()) return fail("select target rating prepare", tr.lastError());
                        tr.bind(1, workKey);
                        int rc = tr.stepRaw();
                        if (rc == SQLITE_ROW) { targetRating = tr.colInt(0); targetUpd = tr.colInt64(1); }
                        else if (tr.hasError()) return fail("select target rating", tr.lastError());
                    }
                    if (targetRating >= 0) {
                        const int bestRating = (oldUpd >= targetUpd) ? oldRating : targetRating;
                        Stmt u(db_, "UPDATE track_ratings SET rating = ?, updated_at = ?, updated_by = 'local' WHERE work_key = ?;");
                        if (!u.valid()) return fail("merge rating update prepare", u.lastError());
                        u.bind(1, bestRating); u.bind(2, migratedAt); u.bind(3, workKey);
                        if (!u.exec()) return fail("merge rating update", u.lastError());
                        Stmt d(db_, "DELETE FROM track_ratings WHERE work_key = ?;");
                        if (!d.valid()) return fail("merge rating delete prepare", d.lastError());
                        d.bind(1, oldWorkKey);
                        if (!d.exec()) return fail("merge rating delete", d.lastError());
                    } else {
                        Stmt u(db_, "UPDATE track_ratings SET work_key = ?, updated_at = ?, updated_by = 'local' WHERE work_key = ?;");
                        if (!u.valid()) return fail("move rating prepare", u.lastError());
                        u.bind(1, workKey); u.bind(2, migratedAt); u.bind(3, oldWorkKey);
                        if (!u.exec()) return fail("move rating", u.lastError());
                    }
                }

                struct StatPart { std::string deviceId; int64_t pc = 0, ms = 0, last = 0; };
                std::vector<StatPart> parts;
                {
                    Stmt ps(db_, "SELECT device_id, play_count, total_played_ms, last_played_at FROM play_stats WHERE stats_key = ?;");
                    if (!ps.valid()) return fail("select old play_stats prepare", ps.lastError());
                    ps.bind(1, oldWorkKey);
                    while (ps.stepRaw() == SQLITE_ROW) {
                        parts.push_back({ps.colText(0), ps.colInt64(1), ps.colInt64(2), ps.colInt64(3)});
                    }
                    if (ps.hasError()) return fail("select old play_stats", ps.lastError());
                }
                if (!parts.empty()) {
                    Stmt d(db_, "DELETE FROM play_stats WHERE stats_key = ?;");
                    if (!d.valid()) return fail("delete old play_stats prepare", d.lastError());
                    d.bind(1, oldWorkKey);
                    if (!d.exec()) return fail("delete old play_stats", d.lastError());
                    for (const auto& sp : parts) {
                        Stmt u(db_,
                            "INSERT INTO play_stats(stats_key, device_id, play_count, total_played_ms, last_played_at, "
                            "title_snapshot, artist_snapshot, updated_at, updated_by) "
                            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, 'local') "
                            "ON CONFLICT(stats_key, device_id) DO UPDATE SET "
                            "  play_count = play_count + excluded.play_count, "
                            "  total_played_ms = total_played_ms + excluded.total_played_ms, "
                            "  last_played_at = NULLIF(MAX(COALESCE(last_played_at, 0), COALESCE(excluded.last_played_at, 0)), 0), "
                            "  title_snapshot = excluded.title_snapshot, "
                            "  artist_snapshot = excluded.artist_snapshot, "
                            "  updated_at = excluded.updated_at, "
                            "  updated_by = 'local';");
                        if (!u.valid()) return fail("merge play_stats prepare", u.lastError());
                        u.bind(1, workKey); u.bind(2, sp.deviceId); u.bind(3, sp.pc);
                        u.bind(4, sp.ms);
                        if (sp.last > 0) u.bind(5, sp.last); else u.bindNull(5);
                        u.bind(6, newMd.title); u.bind(7, primaryArtist); u.bind(8, migratedAt);
                        if (!u.exec()) return fail("merge play_stats", u.lastError());
                    }
                }
            }
        }

        {
            Stmt d(db_, "DELETE FROM track_artists WHERE track_id = ?;");
            if (!d.valid()) return fail("delete track_artists prepare", d.lastError());
            d.bind(1, trackId);
            if (!d.exec()) return fail("delete track_artists", d.lastError());
        }
        // 分角色逐行插入（position 在各 role 组内递增），避免未 exec 绑定
        auto writeRole = [&](const std::vector<std::string>& names, const char* role) -> bool {
            int pos = 0;
            for (const auto& nm : names) {
                if (nm.empty()) continue;
                int64_t aid = findOrCreateArtistLocked(nm, makeSortKey(nm), err);
                if (aid < 0) return false;
                Stmt ins(db_, "INSERT OR IGNORE INTO track_artists(track_id, artist_id, role, position) VALUES (?, ?, ?, ?);");
                if (!ins.valid()) return false;
                ins.bind(1, trackId);
                ins.bind(2, aid);
                ins.bind(3, role);
                ins.bind(4, pos++);
                if (!ins.exec()) return false;
            }
            return true;
        };
        std::vector<std::string> mains, feats;
        if (!newMd.artist_tag_missing) {
            for (size_t i = 0; i < newMd.artists.size(); ++i) {
                bool isFeat = (i < newMd.artist_is_featured.size()) && newMd.artist_is_featured[i];
                (isFeat ? feats : mains).push_back(newMd.artists[i]);
            }
        }
        if (!writeRole(mains, "main") || !writeRole(feats, "featured") ||
            !writeRole(newMd.composers, "composer") || !writeRole(newMd.remixers, "remixer")) {
            return fail("insert track_artists roles");
        }

        {
            Stmt d(db_, "DELETE FROM track_genres WHERE track_id = ?;");
            if (!d.valid()) return fail("delete track_genres prepare", d.lastError());
            d.bind(1, trackId);
            if (!d.exec()) return fail("delete track_genres", d.lastError());
        }
        for (size_t i = 0; i < genreIds.size(); ++i) {
            Stmt ins(db_, "INSERT OR IGNORE INTO track_genres(track_id, genre_id, position) VALUES (?, ?, ?);");
            if (!ins.valid()) return fail("insert track_genres prepare", ins.lastError());
            ins.bind(1, trackId);
            ins.bind(2, genreIds[i]);
            ins.bind(3, static_cast<int>(i));
            if (!ins.exec()) return fail("insert track_genres", ins.lastError());
        }

        {
            Stmt u(db_, "UPDATE track_files SET file_size = ?, file_mtime = ?, "
                        "fp_size = ?, fp_mtime = ?, fp_verified_at = ?, present = 1 WHERE id = ?;");
            if (!u.valid()) return fail("update track_files prepare", u.lastError());
            u.bind(1, newSize);
            u.bind(2, newMtime);
            u.bind(3, newSize);
            u.bind(4, newMtime);
            u.bind(5, verifiedAt);
            u.bind(6, track_file_id);
            if (!u.exec()) return fail("update track_files", u.lastError());
        }

        if (!tx.commit()) {
            rollbackFileAndDb();
            return false;
        }
    }

    std::error_code rec;
    fs::remove(bakFs, rec);
    return true;
}

bool LibraryStore::editTrackTagsByPath(const std::string& file_path, const TagEditFields& fields, std::string* err) {
    clearErr(err);
    if (!db_) { setSqliteErr(nullptr, err, "editTrackTagsByPath"); return false; }
    if (file_path.empty()) { setErr(err, "editTrackTagsByPath: empty file_path"); return false; }
    const std::string norm = normalizePath(file_path);
    int64_t tfId = -1;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        Stmt q(db_, "SELECT id FROM track_files WHERE file_path = ? COLLATE " CORE_LIBRARY_PATH_COLLATE " LIMIT 1;");
        if (!q.valid()) { setSqliteErr(db_, err, "editTrackTagsByPath lookup", q.lastError()); return false; }
        q.bind(1, norm);
        if (q.step()) tfId = q.colInt64(0);
        else if (q.hasError()) { setSqliteErr(db_, err, "editTrackTagsByPath step", q.lastError()); return false; }
    }
    if (tfId < 0) {
        setErr(err, "editTrackTagsByPath: file_path not found in track_files: " + file_path);
        return false;
    }
    return editTrackTags(tfId, fields, err);
}

} // namespace core::library
