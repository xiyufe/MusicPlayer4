#include "scanner.h"

#include "library_store.h"
#include "metadata.h"
#include "fingerprint.h"
#include "sort_key.h"
#include "path_utils.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

namespace core::library {

namespace {

namespace fs = std::filesystem;

// 支持的音频格式扩展名（小写，不带点）。
// 原则：FFmpeg 已编译对应 demuxer/decoder（能播放）+ TagLib 能读元数据（readMetadata 不会失败）。
// 注意：不含 mpc（FFmpeg 未编译 MPC）、spx（FFmpeg 未编译 Speex 解码器）；
//       不含 w64/caf（FFmpeg 能播，但 TagLib 无后端，readMetadata 会失败）。
const char* const kSupportedExts[] = {
    "mp3", "mp2",
    "flac",
    "m4a", "mp4", "aac",
    "ogg", "oga", "opus",
    "wav",
    "aiff", "aif",
    "wma", "asf",
    "ape", "wv",
    "tta", "dsf",
    "mka", "mkv", "webm"
};

bool isSupportedExt(const std::string& ext_lower) {
    for (const char* e : kSupportedExts) {
        if (ext_lower == e) return true;
    }
    return false;
}

std::string toLowerAscii(const std::string& s) {
    std::string out = s;
    for (auto& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// UTF-8 std::string → std::filesystem::path（Windows 下需要显式走 u8string）
fs::path fromUtf8(const std::string& s) {
    return fs::path(std::u8string(
        reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

// std::filesystem::path → UTF-8 std::string
std::string toUtf8(const fs::path& p) {
    auto u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
}

// 把 file_time_type 转成 Unix 毫秒。
// C++20 的 clock_cast 在 GCC 16 里可能还没完全落地，手动算更稳。
int64_t fileTimeToUnixMs(fs::file_time_type t) {
    auto now_file = fs::file_time_type::clock::now();
    auto now_sys  = std::chrono::system_clock::now();
    auto diff     = t - now_file;   // 可能负（文件早于 now）或正
    auto sys_tp   = now_sys + std::chrono::duration_cast<std::chrono::system_clock::duration>(diff);
    auto ms       = std::chrono::duration_cast<std::chrono::milliseconds>(sys_tp.time_since_epoch()).count();
    return static_cast<int64_t>(ms);
}

int64_t nowUnixMs() {
    return static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

// 判断已存的 mtime 是否"可疑"（可能被 FAT32 的 2 秒粒度掩盖了修改）。
//   可疑 ⇔ (mtime + 2000 > fp_verified_at) 且 (mtime <= scanStartMs)
// 若 fp_verified_at < 0（从未验证过）→ 一定可疑。
bool isSuspicious(const TrackFileRow& existing, int64_t scanStartMs) {
    if (existing.fp_verified_at < 0) return true;
    bool mtimePlus2sAfterVerified =
        existing.file_mtime + 2000 > existing.fp_verified_at;
    bool mtimeNotInFuture = existing.file_mtime <= scanStartMs;
    return mtimePlus2sAfterVerified && mtimeNotInFuture;
}


// 搜索用文本：小写 + 原样（后续可以加更多归一化）
std::string makeSearchKey(const std::string& s) {
    std::string out = s;
    for (auto& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

} // namespace

namespace {

bool cancelledBy(const ScanCancelCallback& cancel) {
    return cancel && cancel();
}

// 匿名命名空间内部实现：不对外暴露
struct ScanCallbacks {
    const ScanCancelCallback* cancel;
    const ScanProgressCallback* progress;
    std::chrono::steady_clock::time_point last_progress{};
    int last_stage = 0;

    void emit(int stage, int processed, int total, const std::string& path, bool force) {
        if (!progress || !*progress) return;
        const auto now = std::chrono::steady_clock::now();
        if (force || stage != last_stage ||
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_progress).count() >= 200) {
            ScanProgress sp;
            sp.stage = stage;
            sp.processed = processed;
            sp.total = total;
            sp.current_path = path;
            (*progress)(sp);
            last_progress = now;
            last_stage = stage;
        }
    }
};

std::vector<ScannedFile> enumerateFiles(const std::string& utf8Root,
                                        const std::vector<std::string>& excludePaths,
                                        const ScanCancelCallback& cancel,
                                        bool& cancelled) {
    std::vector<ScannedFile> out;
    if (utf8Root.empty()) return out;

    const std::string normRoot = normalizePath(utf8Root);
    if (normRoot.empty()) return out;

    // 排除路径统一走同一套归一化（'/' 分隔、盘符大写）
    std::vector<std::string> excluded;
    excluded.reserve(excludePaths.size());
    for (const auto& s : excludePaths) {
        std::string ex = normalizePath(s);
        if (!ex.empty()) excluded.push_back(std::move(ex));
    }
    for (const auto& ex : excluded) {
        if (isPathInside(normRoot, ex)) return out;   // 根本身在被排除的子树内
    }

    fs::path root = fromUtf8(normRoot);
    std::error_code ec;
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) {
        std::fprintf(stderr, "enumerateFiles: not a directory: %s\n", utf8Root.c_str());
        return out;
    }

    fs::recursive_directory_iterator it(
        root, fs::directory_options::skip_permission_denied, ec);
    fs::recursive_directory_iterator end;

    for (; !ec && it != end; it.increment(ec)) {
        if (cancelledBy(cancel)) { cancelled = true; break; }
        const fs::directory_entry& entry = *it;
        std::error_code sub_ec;

        // 检查是否命中排除子树根（已规范化字符串比较，分隔符/盘符一致）
        if (entry.is_directory(sub_ec) && !sub_ec) {
            const std::string cur = normalizePathLexical(toUtf8(entry.path()));
            bool skip = false;
            for (const auto& ex : excluded) {
                if (isPathInside(cur, ex)) { skip = true; break; }
            }
            if (skip) it.disable_recursion_pending();
            continue;
        }

        if (!entry.is_regular_file(sub_ec) || sub_ec) continue;

        const fs::path& p = entry.path();
        std::string ext = toLowerAscii(toUtf8(p.extension()));
        if (!ext.empty() && ext[0] == '.') ext = ext.substr(1);
        if (!isSupportedExt(ext)) continue;

        auto sz = entry.file_size(sub_ec);
        if (sub_ec) continue;
        auto ft = entry.last_write_time(sub_ec);
        if (sub_ec) continue;

        ScannedFile f;
        // root 已是 normalizePath 结果，子项只做词法归一化，避免每文件一次 weakly_canonical
        f.path  = normalizePathLexical(toUtf8(p));
        splitNormalizedPath(f.path, f.folder, f.name);
        f.size  = static_cast<int64_t>(sz);
        f.mtime_ms = fileTimeToUnixMs(ft);
        out.push_back(std::move(f));
    }

    return out;
}

// 每个文件的入库写库包在一个单文件事务里：任何一步 SQL 失败都回滚整文件，不残留半条 track。
// 普通文件读取失败只计 stats.failed 不写 scanErr；SQL/事务错误累计进 scanErr 便于上层告警。
ScanStats ingestFiles(LibraryStore& store, const std::vector<ScannedFile>& files,
                      ScanCallbacks& cb, std::string* scanErr) {
    ScanStats stats;
    stats.enumerated = static_cast<int>(files.size());

    const int64_t scanStartMs = nowUnixMs();   // 本次扫描开始时刻
    const int total = static_cast<int>(files.size());
    cb.emit(2, 0, total, "", true);

    std::string firstDbErr;
    auto noteDbErr = [&](const std::string& path, const std::string& e) {
        if (!e.empty() && firstDbErr.empty()) firstDbErr = path + ": " + e;
    };

    for (size_t fi = 0; fi < files.size(); ++fi) {
        if (cancelledBy(cb.cancel ? *cb.cancel : ScanCancelCallback{})) {
            stats.cancelled = true;
            break;
        }
        const ScannedFile& f = files[fi];
        cb.emit(2, static_cast<int>(fi), total, f.path, false);

        // a. 查 track_files
        auto existing = store.findTrackFileByPath(f.path);
        if (existing && existing->file_size == f.size && existing->file_mtime == f.mtime_ms) {
            if (!isSuspicious(*existing, scanStartMs)) {
                int64_t verifiedAt = std::max(scanStartMs, f.mtime_ms);
                std::string e;
                if (store.markFilePresent(existing->id, f.size, f.mtime_ms, verifiedAt, &e)) {
                    ++stats.skipped;
                } else {
                    noteDbErr(f.path, e);
                    ++stats.failed;
                }
                continue;
            }
            // 可疑：落到下面算指纹确认
        }

        // b. 前置 stat：与 enumerate 时对比，确认枚举后文件没被改（尚未开事务，不产生 DB 写入）
        {
            std::error_code ec;
            auto p = fromUtf8(f.path);
            auto sz = fs::file_size(p, ec);
            if (ec) { ++stats.failed; continue; }
            auto ft = fs::last_write_time(p, ec);
            if (ec) { ++stats.failed; continue; }
            auto mtime = fileTimeToUnixMs(ft);
            if (static_cast<int64_t>(sz) != f.size || mtime != f.mtime_ms) {
                ++stats.failed;
                continue;
            }
        }

        // c. 算指纹
        auto fpResult = computeFingerprint(f.path);
        if (fpResult.hash.empty()) {
            ++stats.failed;
            continue;
        }
        const std::string& fp = fpResult.hash;

        // d. 后置 stat：确认算指纹期间没被改
        {
            std::error_code ec;
            auto p = fromUtf8(f.path);
            auto sz = fs::file_size(p, ec);
            if (ec) { ++stats.failed; continue; }
            auto ft = fs::last_write_time(p, ec);
            if (ec) { ++stats.failed; continue; }
            auto mtime = fileTimeToUnixMs(ft);
            if (static_cast<int64_t>(sz) != f.size || mtime != f.mtime_ms) {
                ++stats.failed;
                continue;
            }
        }
        const int64_t verifiedAt = std::max(scanStartMs, f.mtime_ms);

        // e. 查 tracks.fingerprint
        std::optional<int64_t> track_id_opt = store.findTrackByFingerprint(fp);
        if (track_id_opt.has_value()) {
            // 指纹命中已有曲目：只动 track_files（markFilePresent / reassign / insert 各自已是单事务）
            const int64_t track_id = *track_id_opt;
            std::string e;
            bool ok = false;
            if (existing) {
                if (existing->track_id == track_id) {
                    ok = store.markFilePresent(existing->id, f.size, f.mtime_ms, verifiedAt, &e);
                } else {
                    // 路径不变、内容变成库里已有的另一首歌——把这条 track_files 重挂
                    ok = store.reassignTrackFile(existing->id, track_id,
                                                 f.size, f.mtime_ms, verifiedAt, &e);
                }
            } else {
                ok = store.insertTrackFile(track_id,
                                           f.path, f.folder, f.name,
                                           f.size, f.mtime_ms,
                                           f.size, f.mtime_ms, verifiedAt,
                                           scanStartMs, &e) > 0;
            }
            if (ok) ++stats.linked;
            else {
                noteDbErr(f.path, e);
                ++stats.failed;
            }
            continue;
        }

        // f. 指纹未命中 → 新 track：整段多表写入包在单文件事务里
        TrackMetadata md;
        if (!readMetadata(f.path, md)) {
            ++stats.failed;
            continue;
        }

        std::string fileErr;
        if (!store.beginTransaction(&fileErr)) {
            noteDbErr(f.path, fileErr);
            ++stats.failed;
            continue;
        }

        auto buildNewTrackTx = [&]() -> bool {
            size_t primary_idx = 0;
            for (size_t i = 0; i < md.artists.size(); ++i) {
                if (i >= md.artist_is_featured.size() || !md.artist_is_featured[i]) {
                    primary_idx = i;
                    break;
                }
            }
            const std::string primary_artist = md.artists.empty() ? std::string("未知艺术家") : md.artists[primary_idx];
            std::string artist_sort = makeSortKey(primary_artist);
            int64_t artist_id = store.findOrCreateArtist(primary_artist, artist_sort, &fileErr);
            if (artist_id < 0) return false;

            std::string aa = md.album_artist.empty() ? primary_artist : md.album_artist;
            int64_t album_artist_id = artist_id;
            if (aa != primary_artist) {
                std::string aa_sort = makeSortKey(aa);
                // album_artist 解析失败允许退回主艺术家（原语义保留，不污染 fileErr）
                int64_t alt_id = store.findOrCreateArtist(aa, aa_sort, nullptr);
                if (alt_id >= 0) album_artist_id = alt_id;
            }
            std::string album_sort = makeSortKey(md.album);
            int64_t album_id = store.findOrCreateAlbum(md.album, album_artist_id,
                                                       md.year, album_sort, &fileErr);
            if (album_id < 0) return false;

            std::vector<int64_t> genre_ids;
            for (const auto& g : md.genres) {
                std::string genre_sort = makeSortKey(g);
                std::string genre_norm = normalizeName(g);
                int64_t gid = store.findOrCreateGenre(g, genre_sort, genre_norm, nullptr);
                if (gid >= 0) genre_ids.push_back(gid);
            }

            std::string artist_search_str;
            for (size_t i = 0; i < md.artists.size(); ++i) {
                if (i > 0) artist_search_str += ' ';
                artist_search_str += md.artists[i];
            }
            if (artist_search_str.empty()) artist_search_str = makeSearchKey(primary_artist);

            TrackInsertParams p;
            p.fingerprint = fp;
            p.work_key = makeWorkKey(md.artist_tag_missing ? "" : primary_artist,
                                     md.title_tag_missing ? "" : md.title,
                                     fp);
            p.album_id = album_id;
            p.primary_artist_id = artist_id;
            p.title = md.title;
            p.track_no = md.track_no;
            p.disc_no = md.disc_no;
            p.duration_ms = md.duration_ms;
            p.year = md.year;
            p.genre = md.genres.empty() ? std::string{} : md.genres[0];
            p.title_sort = makeSortKey(md.title);
            p.artist_sort = artist_sort;
            p.album_sort = album_sort;
            p.title_search = makeSearchKey(md.title);
            p.artist_search = makeSearchKey(artist_search_str);
            p.album_search = makeSearchKey(md.album);
            p.codec = md.codec;
            p.sample_rate = md.sample_rate;
            p.channels = md.channels;
            p.bitrate = md.bitrate;
            p.added_at = scanStartMs;

            int64_t track_id = store.insertTrack(p, &fileErr);
            if (track_id < 0) return false;

            // 演唱艺术家按 main / featured 写入 track_artists，position 在各自 role 组内递增
            int pos_main = 0, pos_feat = 0;
            for (size_t i = 0; i < md.artists.size(); ++i) {
                const bool isFeat = (i < md.artist_is_featured.size()) && md.artist_is_featured[i];
                int64_t aid = artist_id;
                if (md.artists[i] != primary_artist) {
                    std::string sort = makeSortKey(md.artists[i]);
                    aid = store.findOrCreateArtist(md.artists[i], sort, &fileErr);
                    if (aid < 0) return false;
                }
                const char* role = isFeat ? "featured" : "main";
                int pos = isFeat ? pos_feat++ : pos_main++;
                if (!store.insertTrackArtist(track_id, aid, role, pos, &fileErr)) {
                    return false;
                }
            }

            // 作曲 / 混音 remixer 单独角色入库
            auto insertCreditRoles = [&](const std::vector<std::string>& names, const char* role) -> bool {
                for (size_t i = 0; i < names.size(); ++i) {
                    std::string sort = makeSortKey(names[i]);
                    int64_t aid = store.findOrCreateArtist(names[i], sort, &fileErr);
                    if (aid < 0) return false;
                    if (!store.insertTrackArtist(track_id, aid, role, static_cast<int>(i), &fileErr)) {
                        return false;
                    }
                }
                return true;
            };
            if (!insertCreditRoles(md.composers, "composer")) return false;
            if (!insertCreditRoles(md.remixers, "remixer")) return false;

            for (size_t i = 0; i < genre_ids.size(); ++i) {
                if (!store.insertTrackGenre(track_id, genre_ids[i], static_cast<int>(i), &fileErr)) {
                    return false;
                }
            }

            // track_files：路径已存在（老文件内容变成了库里全新的指纹）时，
            // 通过 reassignTrackFile UPDATE 已有 track_files 行的 track_id（同事务生效），
            // 绝不能 insert 同一条 file_path 撞 UNIQUE 约束导致每次扫描都失败。
            bool tfOk = false;
            if (existing) {
                tfOk = store.reassignTrackFile(existing->id, track_id,
                                               f.size, f.mtime_ms, verifiedAt, &fileErr);
            } else {
                tfOk = store.insertTrackFile(track_id,
                                             f.path, f.folder, f.name,
                                             f.size, f.mtime_ms,
                                             f.size, f.mtime_ms, verifiedAt,
                                             scanStartMs, &fileErr) > 0;
            }
            return tfOk;
        };

        bool ok = buildNewTrackTx();
        if (ok) ok = store.commitTransaction(&fileErr);
        if (!ok) {
            std::string rbErr;
            store.rollbackTransaction(&rbErr);
            noteDbErr(f.path, fileErr.empty() ? rbErr : fileErr);
            ++stats.failed;
            continue;
        }
        ++stats.inserted;
    }

    if (scanErr && !firstDbErr.empty()) *scanErr = firstDbErr;
    cb.emit(2, stats.cancelled ? (stats.inserted + stats.linked + stats.skipped + stats.failed)
                               : total,
            total, "", true);
    return stats;
}

} // namespace (内部枚举/入库工具)

ScanStats LibraryScanner::scanLibrary(LibraryStore& store,
                                      const ScanCancelCallback& cancel,
                                      const ScanProgressCallback& progress,
                                      std::string* err) {
    ScanStats total_stats;
    if (err) err->clear();

    ScanCallbacks cb{&cancel, &progress, std::chrono::steady_clock::now(), 0};

    auto folders = store.listLibraryFolders(err);
    if (err && !err->empty()) {
        return total_stats;  // 读取 library_folders 失败
    }
    std::vector<std::string> roots;
    std::vector<std::string> excluded;
    for (const auto& f : folders) {
        if (f.checked) roots.push_back(f.path);
        else           excluded.push_back(f.path);
    }

    if (roots.empty()) {
        std::fprintf(stderr,
            "scanLibrary: no checked library folder — use --add-folder <path> first\n");
        return total_stats;
    }

    // 步骤 1：枚举所有勾选根（多 root 重叠按 path 去重）
    std::map<std::string, ScannedFile> merged;
    cb.emit(1, 0, 0, roots.front(), true);
    for (const auto& root : roots) {
        if (cancelledBy(cancel)) {
            total_stats.cancelled = true;
            break;
        }
        bool root_cancelled = false;
        auto files = enumerateFiles(root, excluded, cancel, root_cancelled);
        for (auto& f : files) {
            merged[f.path] = std::move(f);
        }
        cb.emit(1, static_cast<int>(merged.size()), static_cast<int>(merged.size()),
                root, true);
        if (root_cancelled || cancelledBy(cancel)) {
            total_stats.cancelled = true;
            break;
        }
    }

    std::vector<ScannedFile> all;
    std::vector<std::string> enumerated_paths;
    all.reserve(merged.size());
    enumerated_paths.reserve(merged.size());
    for (auto& [k, v] : merged) {
        enumerated_paths.push_back(k);
        all.push_back(std::move(v));
    }
    total_stats.enumerated = static_cast<int>(all.size());

    if (total_stats.cancelled) {
        // 枚举阶段即被取消：直接返回，不动 present
        return total_stats;
    }

    // 步骤 2-3：逐个入库（每个文件一个事务）
    std::string ingestDbErr;
    ScanStats ingest_stats = ingestFiles(store, all, cb, &ingestDbErr);
    ingest_stats.enumerated = total_stats.enumerated;
    if (ingest_stats.cancelled) {
        ingest_stats.cancelled = true;
        if (err && !ingestDbErr.empty()) *err = ingestDbErr;
        return ingest_stats;  // 中断不结算缺席
    }

    // 步骤 4：仅完整未取消扫完才结算缺席（增量同步受影响 track 的 has_local_file）
    std::string settleErr;
    bool settled = store.settleAbsentFiles(enumerated_paths, &settleErr);
    if (err) {
        if (!settleErr.empty()) *err = settleErr;
        else *err = ingestDbErr;
    }
    (void)settled;
    return ingest_stats;
}

} // namespace core::library
