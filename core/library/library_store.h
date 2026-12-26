#pragma once
#include "tag_edit.h"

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

    // 失败约定（基础表 CRUD 与 query.cpp 查询）：
    //   - 新增/查找 id 类返回 int64_t，失败一律返回 -1（合法 id >= 1）；
    //     countArtists/countGenres 失败也返回 -1，成功返回 >= 0 的计数。
    //   - 写操作统一返回 bool（true 成功 / false 失败）。
    //   - 可选 err 出参：失败时写入原因（同时打印 stderr）；成功或查询正常无结果时清空 err。
    //     因此查询类传 &err 后可用 err.empty() 区分「空结果」与「SQL 报错」。

    // ---------- Artists ----------
    int64_t insertArtist(const std::string& name, const std::string& sort_name,
                         std::string* err = nullptr);
    std::optional<ArtistRow> findArtistByName(const std::string& name,
                                              std::string* err = nullptr);
    int64_t findOrCreateArtist(const std::string& name, const std::string& sort_name,
                               std::string* err = nullptr);
    int64_t countArtists(std::string* err = nullptr);

    // ---------- Genres ----------
    int64_t findOrCreateGenre(const std::string& name,
                              const std::string& sort_name,
                              const std::string& normalized_name,
                              std::string* err = nullptr);
    std::optional<GenreRow> findGenreByNormalized(const std::string& normalized_name,
                                                  std::string* err = nullptr);
    int64_t countGenres(std::string* err = nullptr);

    // ---------- Albums ----------
    int64_t findOrCreateAlbum(const std::string& title,
                              int64_t album_artist_id,
                              int year,
                              const std::string& sort_name,
                              std::string* err = nullptr);

    // ---------- Tracks ----------
    int64_t insertTrack(const TrackInsertParams& p, std::string* err = nullptr);
    std::optional<int64_t> findTrackByFingerprint(const std::string& fingerprint,
                                                  std::string* err = nullptr);

    // ---------- Track files ----------
    // 插入文件行（present=1），并在同一事务内同步该 track 的 tracks.has_local_file。
    int64_t insertTrackFile(int64_t track_id,
                            const std::string& file_path,
                            const std::string& folder_path,
                            const std::string& file_name,
                            int64_t file_size,
                            int64_t file_mtime,
                            int64_t fp_size,
                            int64_t fp_mtime,
                            int64_t fp_verified_at,
                            int64_t added_at,
                            std::string* err = nullptr);
    std::optional<TrackFileRow> findTrackFileByPath(const std::string& file_path,
                                                    std::string* err = nullptr);

    // ---------- 编辑标签（§1.16：读源文件→写源文件→更新库，不重算指纹，失败保留源文件不动） ----------
    bool editTrackTags(int64_t track_file_id, const TagEditFields& fields, std::string* err = nullptr);
    bool editTrackTagsByPath(const std::string& file_path, const TagEditFields& fields, std::string* err = nullptr);
    // 更新 present = 1 并刷新 size/mtime/fp_verified_at，同事务同步 has_local_file。
    bool markFilePresent(int64_t track_file_id,
                         int64_t file_size,
                         int64_t file_mtime,
                         int64_t fp_verified_at,
                         std::string* err = nullptr);

    // 把已有 track_files 行的 track_id 改成 new_track_id，并刷新 size/mtime/fp_verified_at。
    // 用于"同一路径的内容变了"场景：把文件挂到新指纹命中的 track（或新建 track）上。
    // 同一事务内同步旧、新两个 track_id 的 has_local_file。
    bool reassignTrackFile(int64_t track_file_id,
                           int64_t new_track_id,
                           int64_t file_size,
                           int64_t file_mtime,
                           int64_t fp_verified_at,
                           std::string* err = nullptr);

    // ---------- Track 关联 ----------
    // 幂等：同 (track_id, artist_id, role) 重复插入视为成功；外键/参数错误返回 false。
    bool insertTrackArtist(int64_t track_id, int64_t artist_id,
                           const std::string& role = "main", int position = 0,
                           std::string* err = nullptr);
    bool insertTrackGenre(int64_t track_id, int64_t genre_id, int position = 0,
                          std::string* err = nullptr);

    // ---------- 批量更新 / 扫描事务 ----------
    bool markAllFilesAbsent(std::string* err = nullptr);
    // 仅完整扫完时调用：把不在 enumerated_paths 里的 track_files 置 present=0，
    // 并在同一事务内只重算受影响 track_id 的 tracks.has_local_file（不触碰未受影响行）。
    // 仅在未取消的完整扫描结束时由调用方调用；enumerated_paths 为空表示全库当前无音频，
    // 会把原有 track_files 全部结算为 present=0。
    bool settleAbsentFiles(const std::vector<std::string>& enumerated_paths,
                           std::string* err = nullptr);

    // 多步写操作的调用方事务包裹（供扫描按单文件事务调用）。
    // 内部写方法使用 ScopedTx，检测到已有外层事务时不会重复 BEGIN 或提前 COMMIT。
    // 每个方法内部只短暂持有 mtx_，不跨多次调用持锁，因此 store 各方法仍可正常调用。
    bool beginTransaction(std::string* err = nullptr);
    bool commitTransaction(std::string* err = nullptr);
    bool rollbackTransaction(std::string* err = nullptr);
    // 启动自检/对账用全量重算；日常单条变更已由各写入口在事务内增量维护。
    bool recalcAllHasLocalFile(std::string* err = nullptr);

    // ---------- 曲库文件夹 ----------
    // 路径在库内部统一用 normalizePath 归一化（绝对 + 正斜杠 + 盘符大写），调用方无需预处理。
    // 已存在同 path 的行则更新 checked，不重复插入。
    bool upsertLibraryFolder(const std::string& path, bool checked,
                             std::string* err = nullptr);
    bool removeLibraryFolder(const std::string& path, std::string* err = nullptr);
    std::vector<LibraryFolderRow> listLibraryFolders(std::string* err = nullptr);

    // ---------- 测试用的简陋查询（保留） ----------
    struct TrackSummary {
        int64_t id = 0;
        std::string title;
        std::string artist_name;
        std::string album_title;
        int64_t duration_ms = 0;
        int has_local_file = 0;
    };
    std::vector<TrackSummary> listAllTracks(std::string* err = nullptr);

    // ---------- 高层查询（实现放在 query.cpp） ----------
    // 专辑列表：按 sort_name 排序
    std::vector<AlbumListItem> listAlbums(std::string* err = nullptr);

    // 艺术家列表：按 sort_name 排序
    std::vector<ArtistListItem> listArtists(std::string* err = nullptr);

    // 某个专辑下的曲目：按 disc_no, track_no, id 排序
    std::vector<TrackRow> listTracksByAlbum(int64_t album_id, std::string* err = nullptr);

    // 某个艺术家以任意角色参与的曲目（main / featured / remixer / composer ...）：
    // 按 title_sort 排序。同一 track 多角色时只返回一次。
    std::vector<TrackRow> listTracksByArtist(int64_t artist_id, std::string* err = nullptr);

    // 关键词搜索：匹配 title_search / artist_search / album_search 的任意一个
    // keyword 先做 ASCII 小写化，并对 LIKE 通配符 '%'、'_' 与转义符 '\' 做字面转义（ESCAPE '\'）。
    // limit <= 0 视为无限制；SQL 失败返回空并写 err。
    std::vector<TrackRow> searchTracks(const std::string& keyword, int limit = 100,
                                       std::string* err = nullptr);

    // 单条曲目详情
    std::optional<TrackRow> getTrackById(int64_t track_id, std::string* err = nullptr);

    // ---------- Playlists (schema v2) ----------
    // 创建 manual 播放列表。name 空或 SQL 失败返回 -1 并写 err。
    int64_t createPlaylist(const std::string& name,
                           const std::string& description,
                           std::string* err = nullptr);

    // 软删除：playlists 和它的 playlist_items 一起标 deleted_at（同事务）。失败返回 false 并写 err。
    bool deletePlaylist(int64_t playlist_id, std::string* err = nullptr);

    // 改名。空名视为合法 no-op 返回 true；SQL 失败返回 false 并写 err。
    bool renamePlaylist(int64_t playlist_id, const std::string& new_name, std::string* err = nullptr);

    // 列表：按 updated_at DESC。不含已删除的。SQL 失败返回空并写 err。
    std::vector<PlaylistInfo> listPlaylists(std::string* err = nullptr);

    // 某个 playlist 的条目：按 order_key, id 排序。不含已删除的条目。SQL 失败返回空并写 err。
    std::vector<PlaylistItemRow> listPlaylistItems(int64_t playlist_id, std::string* err = nullptr);

    // ---------- 智能播放列表（§1.15：kind='smart'，smart_query 存 JSON） ----------
    // 创建前先跑白名单编译器校验，非法 JSON/条件拒绝入库并写 err，成功返回 playlist_id 或 -1。
    int64_t createSmartPlaylist(const std::string& name, const std::string& smart_query_json,
                                const std::string& description = std::string(), std::string* err = nullptr);
    // 更新查询条件：编译通过才写库（将 kind 设为 'smart'、更新 smart_query 与 updated_at/updated_by），失败保留旧值。
    bool setSmartPlaylistQuery(int64_t playlist_id, const std::string& smart_query_json,
                               std::string* err = nullptr);
    // 按 JSON 直接预览查询曲目（编辑界面调试用）。limit < 0 表示不分页，limit >= 0 分页；失败返回空 vector 并写 err。
    std::vector<TrackRow> querySmartTracks(const std::string& smart_query_json,
                                          int limit = -1, int offset = 0, std::string* err = nullptr);
    // 按已存 playlist_id 查询智能播放列表曲目；非智能列表/已删除/编译失败返回空 vector 并写 err。
    std::vector<TrackRow> querySmartPlaylist(int64_t playlist_id,
                                            int limit = -1, int offset = 0, std::string* err = nullptr);

    // 往末尾追加一个 track 条目（内部调 insertTrackToPlaylist 到末尾）。返回 item id 或 -1（失败写 err）。
    // 重复 track_id（idx_items_unique_track 未删除部分唯一）/已删或不存在的 playlist/不存在的 track 均返回 -1。
    int64_t addTrackToPlaylist(int64_t playlist_id, int64_t track_id, std::string* err = nullptr);

    // 在指定位置插入 track 条目（index 夹取到 [0, 当前有效条目数]）。新条目 order_key 按稀疏间隔取中值，
    // 间隙 < 2 时同事务整表重排有效条目 order_key；插入与重排都更新受影响条目的 updated_at/updated_by 和 playlists.updated_at。
    // 成功返回新 item id，失败返回 -1 并写 err。
    int64_t insertTrackToPlaylist(int64_t playlist_id, int64_t track_id, size_t index,
                                  std::string* err = nullptr);

    // 把未删除条目移动到列表内 new_index（夹取到 [0, 条目数-1]）。更新被移动条目（及重排时其它条目）的
    // order_key/updated_at/updated_by 与父 playlists.updated_at，全部在同一事务。软删除墓碑行不动。
    // 找不到条目/失败返回 false 并写 err；移动到原位视为成功 no-op。
    bool movePlaylistItem(int64_t item_id, size_t new_index, std::string* err = nullptr);

    // 软删除一个条目（item.uid 不变，之后不出现在列表里）。失败返回 false 并写 err。
    bool removePlaylistItem(int64_t item_id, std::string* err = nullptr);

    // 把 playlist_items.track_id 填上（用于跨设备同步后靠 ref_fingerprint 解析出本机的 track）。
    // 不动 updated_at/updated_by；失败返回 false 并写 err。
    bool setPlaylistItemTrackId(int64_t item_id, int64_t track_id, std::string* err = nullptr);

    // ---------- 同步层的 resolve ----------
    // 遍历 playlist_items 里 track_id IS NULL 且 ref_fingerprint 非空的条目，
    // 用 ref_fingerprint 查 tracks.fingerprint 找到本机对应的 track，填回 track_id。
    // 没命中的条目保持 track_id = NULL（UI 显示 ref_file_name 标缺失）。
    // 不动 updated_at / updated_by —— track_id 是本机映射，对端不需要，也不触发同步。
    ReconcileStats reconcilePlaylistItems(int64_t playlist_id);
    ReconcileStats reconcileAllPlaylistItems();

    // ---------- Play queue (schema v3，含 v5 file_name) ----------
    // 入队：origin 必须是 "user"|"play_next"|"context"|"shuffle"；track_id 必须存在于 tracks；
    // 入队时写入 file_name 文件名快照。失败返回 -1 并写 err。
    // user/context/shuffle 追加到队尾；play_next 插在当前播放项之后的连续 play_next 段末尾（FIFO，无当前项时插在队首已有 play_next 段末尾）。
    int64_t addToQueue(int64_t track_id, const std::string& origin = "user",
                       std::string* err = nullptr);

    // 指定位置插入队列条目（index 夹取到 [0, 当前条目数]；此处由调用方指定确切下标，不按 play_next 特殊定位）。
    // 稀疏 order_key 取中值、间隙 < 2 整队重排 order_key。成功返回行 id，失败返回 -1 并写 err。
    int64_t insertToQueue(int64_t track_id, const std::string& origin, size_t index,
                          std::string* err = nullptr);

    // 移动队列条目到 new_index（夹取到 [0, 条目数-1]），只改 order_key，不改 origin/current（current 按 uid 跟随）。
    // 找不到 uid / SQL 失败返回 false 并写 err。
    bool moveQueueItem(const std::string& entry_uid, size_t new_index, std::string* err = nullptr);

    // 换播放上下文：同一事务内撤掉旧 context/shuffle 批次（保留 user/play_next），把 track_ids 以 origin='context'
    // 插在当前项（及其后连续 play_next 段）之后；track_ids 为空则仅清除旧批次。任何 track_id 不存在则整批回滚返回 false。
    bool addContextBatch(const std::vector<int64_t>& track_ids, std::string* err = nullptr);

    // 只删除 origin='context' 的队列条目（若删到了 current 指向的行，一并清除 current）。
    bool clearContextQueue(std::string* err = nullptr);

    // 开启/重洗随机：把当前队列中 origin IN ('context','shuffle') 的行在这些位置内随机打乱顺序，并把 origin 标为 'shuffle'；
    // user / play_next 行的位置与 origin 不变；不足 2 行时只标 origin='shuffle'。
    bool shuffleContextQueue(std::string* err = nullptr);

    // 关闭随机：把 origin='shuffle' 的行批量改回 restore_origin（仅允许 "context" 或 "user"），保留当前顺序。
    bool unshuffleQueue(const std::string& restore_origin = "context", std::string* err = nullptr);

    // 前进到下一项：当前项为 play_next 时物理删除该项（用完即弃），其余 origin 当前项保留在队列；
    // 有下一项则把 current 设为下一项 uid 且 position_ms=0，无下一项则清除 current。成功返回 true，无有效 current 或 SQL 失败返回 false。
    bool advanceQueueCurrent(std::string* err = nullptr);

    // 按 order_key 升序返回所有队列条目（track_id 为 SQL NULL 时映射为 -1）。SQL 失败返回空并写 err。
    std::vector<PlayQueueItem> getQueueItems(std::string* err = nullptr);

    // 移除一个条目（物理删除）。若它正好是 current，则同时清除 current。失败返回 false 并写 err。
    bool removeFromQueue(const std::string& entry_uid, std::string* err = nullptr);

    // 清空整个队列（物理删除）+ 清除 current。失败返回 false 并写 err。
    bool clearQueue(std::string* err = nullptr);

    // 设置当前位置（entry_uid 空字符串等价于 clearQueueCurrent，不会重入死锁）。
    // position_ms < 0 拒绝返回 false 并写 err。成功返回 true。
    bool setQueueCurrent(const std::string& entry_uid, int64_t position_ms = 0,
                         std::string* err = nullptr);

    // 清除 current（保留队列条目）。失败返回 false 并写 err。
    bool clearQueueCurrent(std::string* err = nullptr);

    // 查询当前播放位置（无 current 时 uid 为空、position_ms 为 0；SQL 失败时写 err）
    PlayQueueCurrent getQueueCurrent(std::string* err = nullptr);

    // ---------- Ratings (schema v4) ----------
    // 返回 0 表示未评分（无行 / 评分被清零）；work_key 为空返回 0；SQL 失败返回 0 并写 err。
    int  getTrackRating(const std::string& work_key, std::string* err = nullptr);
    // rating 必须在 [0, 5]、work_key 非空，否则返回 false 并写 err。0 是"清除评分"的一次带时间戳写入。
    bool setTrackRating(const std::string& work_key, int rating, std::string* err = nullptr);

    // ---------- Play history + stats (schema v4) ----------
    // 记录一次播放（同一事务里写 play_history + UPSERT play_stats）。
    // played_at_ms：本次播放的真实开始时间（Unix ms），写入 play_history.played_at 和 play_stats.last_played_at；
    //               updated_at 记上报时刻。跨午夜按开始日期归档。
    // played_ms：实际收听毫秒数（<=0 拒绝）。counted 按曲目时长 50% 阈值计算。
    // work_key 为空时兜底为 "未知\x1f"+fingerprint；未知作品照常累计统计，但不进 getTopPlayed 排行。
    // 失败返回 false 并写 err；成功返回 true 并清空 err。
    bool recordPlay(int64_t track_id, int64_t played_at_ms, int64_t played_ms,
                    std::string* err = nullptr);

    // 播放历史，按 played_at DESC 排序；limit<=0 返回空且 err 为空；SQL 失败返回空并写 err。
    std::vector<PlayHistoryRow> listPlayHistory(int limit = 100, int offset = 0,
                                               std::string* err = nullptr);

    // 日历视图：按本地日期分组汇总 [from_ms, to_ms) 内的播放记录（走 local_day(played_at) 分组，先按毫秒范围裁剪命中 idx_history_time）。
    // 失败返回空 vector 并写 err；正常无数据返回空 vector 且 err 为空。
    std::vector<PlayDayStat> queryPlayCalendar(int64_t from_ms, int64_t to_ms,
                                               std::string* err = nullptr);
    // 某一天的播放明细（本地日期 day="YYYY-MM-DD"），按 played_at DESC 排序。
    // day 格式非法或 SQL 失败返回空 vector 并写 err；limit > 0 时附加 LIMIT/OFFSET。
    std::vector<PlayHistoryRow> listPlayHistoryByDay(const std::string& day,
                                                     int limit = -1, int offset = 0,
                                                     std::string* err = nullptr);

    // 播放次数排行：排除未知作品（'未知'+\x1f 前缀）且 play_count > 0，按 play_count DESC；SQL 失败写 err。
    std::vector<PlayStatsRow> getTopPlayed(int limit = 20, std::string* err = nullptr);

    // 汇总：总次数 / 总时长 / 总曲数（都从 v_stats 取）；SQL 失败写 err。
    PlayStatsSummary getStatsSummary(std::string* err = nullptr);


private:
    // 内部辅助：调用方必须已持有 mtx_；不重复加锁，供公共接口与组合事务复用。
    int64_t findOrCreateArtistLocked(const std::string& name, const std::string& sort_name,
                                     std::string* err);
    int64_t findOrCreateGenreLocked(const std::string& name, const std::string& sort_name,
                                    const std::string& normalized_name, std::string* err);
    int64_t findOrCreateAlbumLocked(const std::string& title, int64_t album_artist_id,
                                    int year, const std::string& sort_name, std::string* err);
    int64_t insertTrackLocked(const TrackInsertParams& p, std::string* err);
    int64_t insertTrackFileLocked(int64_t track_id, const std::string& norm_file,
                                  int64_t file_size, int64_t file_mtime,
                                  int64_t fp_size, int64_t fp_mtime,
                                  int64_t fp_verified_at, int64_t added_at, std::string* err);
    bool updateHasLocalFileForTrackLocked(int64_t track_id, std::string* err);

    sqlite3* db_ = nullptr;
    mutable std::mutex mtx_;
};

} // namespace core::library