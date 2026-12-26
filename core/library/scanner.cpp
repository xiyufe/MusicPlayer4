#include "scanner.h"

#include "library_store.h"
#include "metadata.h"
#include "fingerprint.h"
#include "sort_key.h"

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


// 从绝对路径拆出 folder + name
void splitPath(const fs::path& p, std::string& outFolder, std::string& outName) {
    outName = toUtf8(p.filename());
    outFolder = toUtf8(p.parent_path());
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

std::vector<ScannedFile> enumerateFiles(const std::string& utf8Root,
                                        const std::vector<std::string>& excludePaths) {
    std::vector<ScannedFile> out;
    if (utf8Root.empty()) return out;

    fs::path root = fromUtf8(utf8Root);
    std::error_code ec;
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) {
        std::fprintf(stderr, "enumerateFiles: not a directory: %s\n", utf8Root.c_str());
        return out;
    }

    // 预先规范化排除路径（绝对 + lexically_normal）
    std::vector<fs::path> excluded;
    excluded.reserve(excludePaths.size());
    for (const auto& s : excludePaths) {
        excluded.push_back(fs::absolute(fromUtf8(s)).lexically_normal());
    }

    fs::recursive_directory_iterator it(
        root, fs::directory_options::skip_permission_denied, ec);
    fs::recursive_directory_iterator end;

    for (; !ec && it != end; it.increment(ec)) {
        const fs::directory_entry& entry = *it;
        std::error_code sub_ec;

        // 检查是否命中排除子树根
        if (entry.is_directory(sub_ec) && !sub_ec) {
            fs::path cur = fs::absolute(entry.path()).lexically_normal();
            for (const auto& ex : excluded) {
                if (cur == ex) {
                    it.disable_recursion_pending();
                    break;
                }
            }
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
        f.path  = toUtf8(p);
        splitPath(p, f.folder, f.name);
        f.size  = static_cast<int64_t>(sz);
        f.mtime_ms = fileTimeToUnixMs(ft);
        out.push_back(std::move(f));
    }

    return out;
}

ScanStats ingestFiles(LibraryStore& store, const std::vector<ScannedFile>& files) {
    ScanStats stats;
    stats.enumerated = static_cast<int>(files.size());

    // 步骤 2：所有 present = 0
    store.markAllFilesAbsent();

    const int64_t scanStartMs = nowUnixMs();   // 本次扫描开始时刻

    for (const ScannedFile& f : files) {
        // a. 查 track_files
        auto existing = store.findTrackFileByPath(f.path);
        if (existing && existing->file_size == f.size && existing->file_mtime == f.mtime_ms) {
            // 大小 + mtime 都没变；检查是否值得信任
            if (!isSuspicious(*existing, scanStartMs)) {
                int64_t verifiedAt = std::max(scanStartMs, f.mtime_ms);
                store.markFilePresent(existing->id, f.size, f.mtime_ms, verifiedAt);
                ++stats.skipped;
                continue;
            }
            // 可疑：落到下面算指纹确认
        }

        // b. 前置 stat：与 enumerate 时对比，确认枚举后文件没被改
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
            int64_t track_id = *track_id_opt;
            if (existing) {
                if (existing->track_id == track_id) {
                    store.markFilePresent(existing->id, f.size, f.mtime_ms, verifiedAt);
                } else {
                    // 路径不变、内容变成库里已有的另一首歌——把这条 track_files 重挂
                    store.reassignTrackFile(existing->id, track_id,
                                            f.size, f.mtime_ms, verifiedAt);
                }
                ++stats.linked;
            } else {
                store.insertTrackFile(track_id,
                                      f.path, f.folder, f.name,
                                      f.size, f.mtime_ms,
                                      f.size, f.mtime_ms, verifiedAt,
                                      scanStartMs);
                ++stats.linked;
            }
            continue;
        }

        // f. 指纹未命中 → 新 track（后续逻辑不变）
        TrackMetadata md;
        if (!readMetadata(f.path, md)) {
            ++stats.failed;
            continue;
        }

        // 主艺术家 = 拆分后的第一个
        const std::string& primary_artist = md.artists.front();
        std::string artist_sort = makeSortKey(primary_artist);
        int64_t artist_id = store.findOrCreateArtist(primary_artist, artist_sort);
        if (artist_id < 0) { ++stats.failed; continue; }

        std::string aa = md.album_artist.empty() ? primary_artist : md.album_artist;
        int64_t album_artist_id = artist_id;
        if (aa != primary_artist) {
            std::string aa_sort = makeSortKey(aa);
            album_artist_id = store.findOrCreateArtist(aa, aa_sort);
            if (album_artist_id < 0) album_artist_id = artist_id;
        }
        std::string album_sort = makeSortKey(md.album);
        int64_t album_id = store.findOrCreateAlbum(md.album, album_artist_id,
                                                   md.year, album_sort);
        if (album_id < 0) { ++stats.failed; continue; }

        // 多流派入库
        std::vector<int64_t> genre_ids;
        for (const auto& g : md.genres) {
            std::string genre_sort = makeSortKey(g);
            std::string genre_norm = normalizeName(g);
            int64_t gid = store.findOrCreateGenre(g, genre_sort, genre_norm);
            if (gid >= 0) genre_ids.push_back(gid);
        }

        // 拼接所有艺术家名用于 artist_search
        std::string artist_search_str;
        for (size_t i = 0; i < md.artists.size(); ++i) {
            if (i > 0) artist_search_str += ' ';
            artist_search_str += md.artists[i];
        }

        TrackInsertParams p;
        p.fingerprint = fp;
        p.fingerprint_version = fpResult.version;
        p.work_key = makeWorkKey(primary_artist, md.title);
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

        int64_t track_id = store.insertTrack(p);
        if (track_id < 0) { ++stats.failed; continue; }

        // 所有艺术家都进 track_artists
        for (size_t i = 0; i < md.artists.size(); ++i) {
            int64_t aid;
            if (i == 0) {
                aid = artist_id;
            } else {
                std::string sort = makeSortKey(md.artists[i]);
                aid = store.findOrCreateArtist(md.artists[i], sort);
                if (aid < 0) continue;
            }
            store.insertTrackArtist(track_id, aid, "main", static_cast<int>(i));
        }

        // 多流派关联
        for (size_t i = 0; i < genre_ids.size(); ++i) {
            store.insertTrackGenre(track_id, genre_ids[i], static_cast<int>(i));
        }

        // track_files：路径已存在（老文件内容变成了全新的歌）就 reassign，否则 insert
        if (existing) {
            store.reassignTrackFile(existing->id, track_id,
                                    f.size, f.mtime_ms, verifiedAt);
        } else {
            store.insertTrackFile(track_id,
                                  f.path, f.folder, f.name,
                                  f.size, f.mtime_ms,
                                  f.size, f.mtime_ms, verifiedAt,
                                  scanStartMs);
        }

        ++stats.inserted;
    }

    // 步骤 4：重算 has_local_file
    store.recalcAllHasLocalFile();

    return stats;
}

ScanStats scanDirectory(LibraryStore& store, const std::string& utf8Root) {
    auto files = enumerateFiles(utf8Root);
    return ingestFiles(store, files);
}

ScanStats scanLibrary(LibraryStore& store) {
    auto folders = store.listLibraryFolders();
    std::vector<std::string> roots;
    std::vector<std::string> excluded;
    for (const auto& f : folders) {
        if (f.checked) roots.push_back(f.path);
        else           excluded.push_back(f.path);
    }

    if (roots.empty()) {
        std::fprintf(stderr,
            "scanLibrary: no checked library folder — use --add-folder <path> first\n");
        return {};
    }

    // 多 root 可能重叠；用 map 按 path 去重（保留一个 ScannedFile）
    std::map<std::string, ScannedFile> merged;
    for (const auto& root : roots) {
        auto files = enumerateFiles(root, excluded);
        for (auto& f : files) {
            merged[f.path] = std::move(f);
        }
    }

    std::vector<ScannedFile> all;
    all.reserve(merged.size());
    for (auto& [k, v] : merged) all.push_back(std::move(v));

    return ingestFiles(store, all);
}



} // namespace core::library
