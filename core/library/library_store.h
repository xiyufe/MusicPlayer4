#pragma once

#include "query.h"
#include "playlist.h"
#include "playqueue.h"
#include "stats.h"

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
    int fingerprint_version = 1;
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

    // 把已有 track_files 行的 track_id 改成 new_track_id，并刷新 size/mtime/fp_verified_at。
    // 用于"同一路径的内容变了"场景：把文件挂到新指纹命中的 track（或新建 track）上。
    void reassignTrackFile(int64_t track_file_id,
                           int64_t new_track_id,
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

    // ---------- Playlists (schema v2) ----------
    // 创建 manual 播放列表。name 空返回 -1。
    int64_t createPlaylist(const std::string& name,
                           const std::string& description);

    // 软删除：playlists 和它的 playlist_items 一起标 deleted_at。
    void deletePlaylist(int64_t playlist_id);

    // 改名。空名 / 已删除的 playlist 静默 no-op。
    void renamePlaylist(int64_t playlist_id, const std::string& new_name);

    // 列表：按 updated_at DESC。不含已删除的。
    std::vector<PlaylistInfo> listPlaylists();

    // 某个 playlist 的条目：按 order_key 排序。不含已删除的条目。
    std::vector<PlaylistItemRow> listPlaylistItems(int64_t playlist_id);

    // 往末尾追加一个 track 条目。返回 item id 或 -1。
    int64_t addTrackToPlaylist(int64_t playlist_id, int64_t track_id);

    // 软删除一个条目（item.uid 不变，之后不出现在列表里）
    void removePlaylistItem(int64_t item_id);

    // 把 playlist_items.track_id 填上（用于跨设备同步后靠 ref_fingerprint 解析出本机的 track）。
    // 若 playlist_items.ref_fingerprint 字段被手动保存过、这里只是回填。
    void setPlaylistItemTrackId(int64_t item_id, int64_t track_id);

    // ---------- 同步层的 resolve ----------
    // 遍历 playlist_items 里 track_id IS NULL 且 ref_fingerprint 非空的条目，
    // 用 ref_fingerprint 查 tracks.fingerprint 找到本机对应的 track，填回 track_id。
    // 没命中的条目保持 track_id = NULL（UI 显示 ref_file_name 标缺失）。
    // 不动 updated_at / updated_by —— track_id 是本机映射，对端不需要，也不触发同步。
    ReconcileStats reconcilePlaylistItems(int64_t playlist_id);
    ReconcileStats reconcileAllPlaylistItems();

    // ---------- Play queue (schema v3) ----------
    // 往队尾追加。origin 必须是 "user"|"play_next"|"context"|"shuffle"，非法返回 -1。
    // track_id 必须存在于 tracks 表，否则返回 -1。
    int64_t addToQueue(int64_t track_id, const std::string& origin = "user");

    // 按 order_key 升序返回所有队列条目
    std::vector<PlayQueueItem> getQueueItems();

    // 移除一个条目（物理删除）。若它正好是 current，则同时清除 current。
    void removeFromQueue(const std::string& entry_uid);

    // 清空整个队列（物理删除）+ 清除 current
    void clearQueue();

    // 设置当前位置。uid 空字符串等价于 clearQueueCurrent。
    void setQueueCurrent(const std::string& entry_uid, int64_t position_ms);

    // 清除 current（保留队列条目）
    void clearQueueCurrent();

    // 查询当前播放位置
    PlayQueueCurrent getQueueCurrent();

    // ---------- Ratings (schema v4) ----------
    // 返回 0 表示未评分（无行 / 评分被清零）；work_key 为空返回 0。
    int  getTrackRating(const std::string& work_key);
    // rating 必须在 [0, 5]；非法静默忽略。0 是"清除评分"的一次带时间戳写入。
    void setTrackRating(const std::string& work_key, int rating);

    // ---------- Play history + stats (schema v4) ----------
    // 记录一次播放。内部读 tracks 拿 work_key / title / duration 决定 counted；
    // 同一事务里写 play_history + UPSERT play_stats。
    // played_ms <= 0 或 track 不存在 / work_key 为空时静默跳过。
    void recordPlay(int64_t track_id, int64_t played_ms);

    // 播放历史，按 played_at DESC 排序
    std::vector<PlayHistoryRow> listPlayHistory(int limit = 100, int offset = 0);

    // 播放次数排行：identified = 1 且 play_count > 0，按 play_count DESC
    std::vector<PlayStatsRow> getTopPlayed(int limit = 20);

    // 汇总：总次数 / 总时长 / 总曲数（都从 v_stats 取）
    PlayStatsSummary getStatsSummary();


private:
    sqlite3* db_ = nullptr;
    mutable std::mutex mtx_;
};

} // namespace core::library