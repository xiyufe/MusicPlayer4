#pragma once

#include "query.h"

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct sqlite3;

namespace core::library {

enum class StoreError : int {
    Ok = 0,
    OpenFailed,
    SqlError,
    NotFound,
    Duplicate,
};

std::string toString(StoreError e);

// ---------- 行结构 ----------

struct ArtistRow {
    int64_t id = 0;
    std::string name;
    std::string sort_name;
};

struct GenreRow {
    int64_t id = 0;
    std::string name;
    std::string sort_name;
    std::string normalized_name;
};

struct AlbumRow {
    int64_t id = 0;
    std::string title;
    int64_t album_artist_id = -1;
    int year = 0;
    std::string sort_name;
};

struct TrackFileRow {
    int64_t id = 0;
    int64_t track_id = 0;
    std::string file_path;
    int64_t file_size = 0;
    int64_t file_mtime = 0;
    int present = 0;
    int64_t fp_verified_at = -1;   // -1 表示 NULL（从未验证过）
};

struct LibraryFolderRow {
    std::string path;
    int checked = 0;
    int64_t added_at = 0;
};

struct TrackInsertParams {
    std::string fingerprint;
    std::string work_key;
    int64_t album_id = -1;
    int64_t primary_artist_id = -1;
    std::string title;
    int track_no = 0;
    int disc_no = 0;
    int64_t duration_ms = 0;
    int year = 0;
    std::string genre;
    std::string title_sort;
    std::string artist_sort;
    std::string album_sort;
    std::string title_search;
    std::string artist_search;
    std::string album_search;
    std::string codec;
    int sample_rate = 0;
    int channels = 0;
    int bitrate = 0;
    int64_t added_at = 0;
};

class LibraryStore {
public:
    LibraryStore();
    ~LibraryStore();
    LibraryStore(const LibraryStore&) = delete;
    LibraryStore& operator=(const LibraryStore&) = delete;

    StoreError open(const char* utf8DbPath);
    void close();
    bool isOpen() const;
    int schemaVersion() const;
    bool hasTable(const char* name) const;

    // ---------- Artists ----------
    int64_t insertArtist(const std::string& name, const std::string& sort_name);
    std::optional<ArtistRow> findArtistByName(const std::string& name);
    int64_t findOrCreateArtist(const std::string& name, const std::string& sort_name);
    int64_t countArtists();

    // ---------- Genres ----------
    int64_t findOrCreateGenre(const std::string& name,
                              const std::string& sort_name,
                              const std::string& normalized_name);
    std::optional<GenreRow> findGenreByNormalized(const std::string& normalized_name);
    int64_t countGenres();

    // ---------- Albums ----------
    int64_t findOrCreateAlbum(const std::string& title,
                              int64_t album_artist_id,
                              int year,
                              const std::string& sort_name);

    // ---------- Tracks ----------
    int64_t insertTrack(const TrackInsertParams& p);
    std::optional<int64_t> findTrackByFingerprint(const std::string& fingerprint);

    // ---------- Track files ----------
    int64_t insertTrackFile(int64_t track_id,
                            const std::string& file_path,
                            const std::string& folder_path,
                            const std::string& file_name,
                            int64_t file_size,
                            int64_t file_mtime,
                            int64_t fp_size,
                            int64_t fp_mtime,
                            int64_t fp_verified_at,
                            int64_t added_at);
    std::optional<TrackFileRow> findTrackFileByPath(const std::string& file_path);
    // 更新 present = 1 并刷新 size/mtime/fp_verified_at
    void markFilePresent(int64_t track_file_id,
                         int64_t file_size,
                         int64_t file_mtime,
                         int64_t fp_verified_at);

    // ---------- Track 关联 ----------
    void insertTrackArtist(int64_t track_id, int64_t artist_id,
                           const std::string& role = "main", int position = 0);
    void insertTrackGenre(int64_t track_id, int64_t genre_id, int position = 0);

    // ---------- 批量更新 ----------
    void markAllFilesAbsent();
    void recalcAllHasLocalFile();

    // ---------- 曲库文件夹 ----------
    // 路径由调用方归一化（绝对路径 + lexically_normal）。
    // 已存在同 path 的行则更新 checked，不重复插入。
    void upsertLibraryFolder(const std::string& path, bool checked);
    void removeLibraryFolder(const std::string& path);
    std::vector<LibraryFolderRow> listLibraryFolders();


    // ---------- 测试用的简陋查询（保留） ----------
    struct TrackSummary {
        int64_t id = 0;
        std::string title;
        std::string artist_name;
        std::string album_title;
        int64_t duration_ms = 0;
        int has_local_file = 0;
    };
    std::vector<TrackSummary> listAllTracks();

    // ---------- 高层查询（实现放在 query.cpp） ----------
    // 专辑列表：按 sort_name 排序
    std::vector<AlbumListItem> listAlbums();

    // 艺术家列表：按 sort_name 排序
    std::vector<ArtistListItem> listArtists();

    // 某个专辑下的曲目：按 disc_no, track_no, id 排序
    std::vector<TrackRow> listTracksByAlbum(int64_t album_id);

    // 某个艺术家以任意角色参与的曲目（main / featured / remixer / composer ...）：
    // 按 title_sort 排序。同一 track 多角色时只返回一次。
    std::vector<TrackRow> listTracksByArtist(int64_t artist_id);

    // 关键词搜索：匹配 title_search / artist_search / album_search 的任意一个
    // keyword 会先做 ASCII 小写化；limit <= 0 视为无限制
    std::vector<TrackRow> searchTracks(const std::string& keyword, int limit = 100);

    // 单条曲目详情
    std::optional<TrackRow> getTrackById(int64_t track_id);

private:
    sqlite3* db_ = nullptr;
    mutable std::mutex mtx_;
};

} // namespace core::library