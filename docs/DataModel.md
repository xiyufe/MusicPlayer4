## 1. 歌曲的表

### 1.1 艺术家 和 流派

```sql
CREATE TABLE artists (
    id         INTEGER PRIMARY KEY,
    name       TEXT    NOT NULL,         -- 来自标签，保留原始大小写
    sort_name  TEXT    NOT NULL          -- 排序键
);

-- 排序键走覆盖索引
CREATE INDEX idx_artists_sort ON artists(sort_name);
```
`artists.sort_name` 需要与 `tracks.artist_sort` 同步更新。

```sql
CREATE TABLE genres (
    id              INTEGER PRIMARY KEY,
    name            TEXT    NOT NULL,        -- 原始名称，保留标签原始大小写
    sort_name       TEXT    NOT NULL,        -- 排序键，与 artists/albums 排序规则一致
    normalized_name TEXT    NOT NULL         -- 归一化名称：全小写+去首尾空格+统一标点，用于去重
);

-- 归一化名称唯一，避免 "Rock" / "rock" / " Rock " 生成重复条目
CREATE UNIQUE INDEX idx_genres_unique ON genres(normalized_name);
CREATE INDEX idx_genres_sort ON genres(sort_name);
```

艺术家字段的拆分规则：

| 分隔符 | 拆 | 误伤例子 | 处理 |
|---|---|---|---|
| `/` | 是 | `AC/DC` → 拆错 | 接受 |
| `、` | 是 | 极少误伤 | 安全 |
| `;` | 是 | 极少 | 安全 |
| `&` | 是 | `Simon & Garfunkel` → 拆错 | 接受 |
| `×` | 是 | 极少 | 安全 |
| ` feat. ` / ` ft. ` / ` featuring ` | 是（带前后空格） | 极少 | 安全 |

流派字段的拆分规则：

| 分隔符 | 例子 | 说明 |
|---|---|---|
| `/` | `Rock / Pop` | 最常见，手动标注和部分标签工具首选 |
| `;` | `Rock;Pop` | Picard / foobar2000 / WMP 的多值约定 |
| `,` | `Rock, Pop` | 手动标注常见；流派名本身几乎不含逗号，拆安全 |
| `、` | `摇滚、流行` | 中文顿号，和 artist 拆分同规则 |
| `\|` | `Rock \| Pop` | 少见但存在，拆无风险 |


> **Schema 版本约定（当前开发阶段）**：所有历史迁移（v2–v5）已归并为单一 `v1` 完整建库脚本（`schema_version = 1`）。`tracks.work_key` 为 `NOT NULL CHECK (length(work_key) > 0)`，`play_history.work_key` 为 `NOT NULL`（写入时按当时标签算好并冻结）。打开存在非 1 版本号或残留业务表的旧库会拒绝打开，测试时删除数据库重扫即可。

### 1.2 专辑

```sql
CREATE TABLE albums (
    id              INTEGER PRIMARY KEY,
    title           TEXT    NOT NULL,
    album_artist_id INTEGER REFERENCES artists(id) ON DELETE SET NULL,
    year            INTEGER,
    release_type    TEXT,   -- 'album' | 'single' | 'ep' | 'compilation' | 'live'
    sort_name       TEXT    NOT NULL
);

-- 同一专辑艺术家下的同名专辑视为同一张
CREATE INDEX idx_albums_sort  ON albums(sort_name);
CREATE UNIQUE INDEX idx_albums_unique
    ON albums(COALESCE(album_artist_id, -1), title);
```

`albums.sort_name` 需要与 `tracks.albums_sort` 同步更新。

兜底：专辑对应的艺术家未知时，统一归到 "未知艺术家" 。

### 1.3 曲目

```sql
CREATE TABLE tracks (
    id          INTEGER PRIMARY KEY,
    -- 曲目身份指纹 = 创建这条曲目时那个文件的指纹
    fingerprint TEXT    NOT NULL UNIQUE,
    -- 统计聚合键：已知作品 = 艺术家+\x1f+标题；缺艺术家或标题标签 = '未知'+\x1f+fingerprint
    work_key    TEXT    NOT NULL CHECK (length(work_key) > 0),

    album_id    INTEGER REFERENCES albums(id) ON DELETE SET NULL,

    -- 主艺术家：track_artists 里 role='main' 且 position 最小的那一位，冗余在此
    -- 列表页只显示主艺术家时省掉两跳 JOIN
    primary_artist_id INTEGER REFERENCES artists(id) ON DELETE SET NULL,

    title       TEXT    NOT NULL,
    track_no    INTEGER,
    disc_no     INTEGER,
    duration_ms INTEGER NOT NULL,         -- `INTEGER` 单位是毫秒
    year        INTEGER,
    genre       TEXT,

    -- 排序用
    title_sort      TEXT    NOT NULL,
    artist_sort     TEXT    NOT NULL,
    album_sort      TEXT    NOT NULL,

    --搜索用
    title_search      TEXT    NOT NULL,
    artist_search     TEXT    NOT NULL,
    album_search      TEXT    NOT NULL,

    -- 音频属性
    codec       TEXT,                     -- 'flac' | 'mp3' | 'aac' ...
    sample_rate INTEGER,
    channels    INTEGER,
    bitrate     INTEGER,                  -- 平均码率 bps

    -- 派生列：本机是否存在至少一个 present = 1 的 track_files 行。
    -- 它与文件列表是冗余的，但让"缺文件"的查询不必每次都走子查询。
    has_local_file INTEGER NOT NULL DEFAULT 0,

    added_at    INTEGER NOT NULL          -- 首次入库时间
);

CREATE INDEX idx_tracks_album   ON tracks(album_id);
CREATE INDEX idx_tracks_artist  ON tracks(primary_artist_id);
CREATE INDEX idx_tracks_added   ON tracks(added_at DESC);
CREATE INDEX idx_tracks_missing ON tracks(id) WHERE has_local_file = 0;
CREATE INDEX idx_tracks_workkey ON tracks(work_key);  -- work_key NOT NULL，全表索引即可
CREATE INDEX idx_tracks_title_sort ON tracks(title_sort);
CREATE INDEX idx_tracks_album_order ON tracks(album_id, disc_no, track_no);
```

`tracks.primary_artist_id` 需要与表 `track_artists` 同步更新。


### 1.4 文件（一首曲目可以对应多个文件）

```sql
CREATE TABLE track_files (
    id          INTEGER PRIMARY KEY,
    track_id    INTEGER NOT NULL REFERENCES tracks(id) ON DELETE CASCADE,

    file_path   TEXT    NOT NULL UNIQUE,  -- 绝对路径，本机唯一
    folder_path TEXT    NOT NULL,         -- 所在目录，供"按目录浏览"直接索引
    file_name   TEXT    NOT NULL,         -- 含扩展名，排序与显示用

    file_size   INTEGER NOT NULL,         -- 重命名检测与"内容是否变化"的判据
    file_mtime  INTEGER NOT NULL,

    present     INTEGER NOT NULL DEFAULT 1,  -- 0 = 上次扫描没见到（可能被删，也可能被移走）
    added_at    INTEGER NOT NULL,

    -- 这三列只服务于"低精度文件系统上的增量判断"，见下方小节
    fp_size         INTEGER,   -- 算 fingerprint 时的文件大小
    fp_mtime        INTEGER,   -- 算 fingerprint 时的 mtime
    fp_verified_at  INTEGER    -- 这次指纹计算结果被确认可信的时刻
);

CREATE INDEX idx_files_track  ON track_files(track_id);
CREATE INDEX idx_files_absent ON track_files(file_size, file_mtime)    WHERE present = 0;
```

同一首歌的两个拷贝如果内容不完全相同（比如一份是 320kbps、一份是 V0），指纹不同，会被当成两首曲目，这是有意的。


低精度文件系统上的增量判断：

不探测文件系统类型，一律按最坏情况（FAT32 的 2 秒粒度）处理。判据：

```text
可疑  ⇔  (已存 mtime + 2000ms > fp_verified_at)
      且  (已存 mtime <= 本次扫描时刻)

fp_verified_at = max(本次扫描开始时刻, 该文件当时的 mtime)
```

另需算指纹前后各 `stat` 一次，两次结果不一致就放弃这一轮、不写库。


登记——一个文件如何变成一条曲目：
歌曲及其标签的唯一源是扫描出来的曲库，将歌曲添加到播放列表或播放队列时，都是从曲库添加：「回曲库取到曲目 → 在目标里新建条目并登记 `track_id`」，找不到就失败。但有个例外：列表 → 列表直接用复制。从曲库往播放列表/队列加歌时，要保证曲目在 `tracks` 里有行，这个动作叫登记（`register`）。

```text
register():
按 ref_fingerprint 查 track_id
     命中 → 直接返回 track_id，不读标签、不碰文件
```

只在加入播放列表/队列时登记。


### 1.5 曲目-艺术家（多对多）和 曲目-流派（多对多）

```sql
CREATE TABLE track_artists (
    track_id  INTEGER NOT NULL REFERENCES tracks(id)  ON DELETE CASCADE,
    artist_id INTEGER NOT NULL REFERENCES artists(id) ON DELETE CASCADE,
    role      TEXT    NOT NULL DEFAULT 'main',  -- 'main'|'featured'|'remixer'|'composer'
    position  INTEGER NOT NULL DEFAULT 0,       -- 显示顺序
    PRIMARY KEY (track_id, artist_id, role)
);
CREATE INDEX idx_track_artists_artist ON track_artists(artist_id, role);
```

这张表属于 `tracks` 的一部分，随曲目整体替换。

`role` 取值与来源（`position` 在各自 `role` 组内从 0 递增）：
- `'main'`：来自 `ARTIST`/`ARTISTS` 标签中除 `feat.`/`ft.`/`featuring` 之后的名字段（`/`、`&`、`;`、`、`、`×` 拆分也归 `'main'`）。
- `'featured'`：`ARTIST`/`ARTISTS` 中由 `feat.`/`ft.`/`featuring` 拆出的客串演唱者（同一名字同时作为主唱和客串出现时以 `'main'` 为准）。`tracks.primary_artist_id` 取 `role='main'` 中 `position` 最小的一位。
- `'composer'`：来自 `COMPOSER`（ID3 `TCOM` / Vorbis `COMPOSER`）标签拆分。
- `'remixer'`：来自 `REMIXER`（ID3 `TPE4` / `TXXX:REMIXER`）标签拆分。

查询口径约定（已统一为全角色）：`listArtists` 的 `track_count` 与 `listTracksByArtist(artist_id)` **都统计该艺术家以任意角色（`main` / `featured` / `composer` / `remixer`）参与的曲目**，因此卡片上的 `track_count` 与点进艺术家后的列表条数严格一致（按不同 `track_id` 去重）。

```sql
CREATE TABLE track_genres (
    track_id    INTEGER NOT NULL REFERENCES tracks(id) ON DELETE CASCADE,
    genre_id    INTEGER NOT NULL REFERENCES genres(id) ON DELETE CASCADE,
    position    INTEGER NOT NULL DEFAULT 0,  -- 标签中的原始顺序，多流派时按序显示
    PRIMARY KEY (track_id, genre_id)
);
-- 反向查询索引：支撑「按流派筛歌」「流派排行」等高频场景
CREATE INDEX idx_track_genres_genre ON track_genres(genre_id, position);
```

读取文件标签的流派字段后：

1. 按分隔符拆分为多个流派名称；
2. 逐个做归一化处理，在 `genres` 表中查找或插入；
3. 按顺序写入 `track_genres` 关联表；
4. 将第一个流派名回写 `tracks.genre` 作为冗余。


### 1.6 播放列表

```sql
CREATE TABLE playlists (
    id          INTEGER PRIMARY KEY,
    uid         TEXT    NOT NULL UNIQUE,
    name        TEXT    NOT NULL,
    description TEXT,
    kind        TEXT    NOT NULL DEFAULT 'manual',  -- 'manual' | 'smart'
    smart_query TEXT,                               -- kind='smart' 时的查询定义
    created_at  INTEGER NOT NULL,
    updated_at  INTEGER NOT NULL,
    updated_by  TEXT    NOT NULL,
    deleted_at  INTEGER
);

CREATE TABLE playlist_items (
    id          INTEGER PRIMARY KEY,

    -- 条目自身的 UUID。逐条同步的去重键，也是"这一条"的身份
    uid         TEXT    NOT NULL UNIQUE,

    playlist_id INTEGER NOT NULL REFERENCES playlists(id) ON DELETE CASCADE,

    -- 排序键：稀疏整数，间隔 65536。不用连续 position
    order_key   INTEGER NOT NULL,

    -- 登记：这一条的标签从曲库的哪一项取。本机显示一律走它
    -- 本机没有这条曲目时为 NULL，此时才退回下面的 ref_* 兜底显示。
    track_id    INTEGER REFERENCES tracks(id) ON DELETE SET NULL,

    -- 同步兜底：条目要跨设备，而对端的 track_id 与本机无关，靠这组值在对端
    ref_fingerprint TEXT,            -- 内容指纹，跨设备重新登记的依据
    ref_file_name       TEXT,            -- 表 track_files 中的 file_name ，指纹没命中时给用户的线索，显示的兜底

    added_at    INTEGER NOT NULL,

    -- 同步字段：条目现在是逐条同步的实体
    updated_at  INTEGER NOT NULL,
    updated_by  TEXT    NOT NULL,
    deleted_at  INTEGER              -- 条目的墓碑
);

CREATE INDEX idx_items_playlist ON playlist_items(playlist_id, order_key)
    WHERE deleted_at IS NULL;
CREATE INDEX idx_items_sync     ON playlist_items(updated_at);

--这首歌在哪些播放列表里
CREATE INDEX idx_items_track ON playlist_items(track_id)
    WHERE deleted_at IS NULL AND track_id IS NOT NULL;

--这首歌在一个播放列表里只能出现一次
CREATE UNIQUE INDEX idx_items_unique_track ON playlist_items(playlist_id, track_id)
    WHERE track_id IS NOT NULL AND deleted_at IS NULL;

-- playlist_items 的 partial index：快速查"缺 track_id 但 ref_fingerprint 有效"的待 resolve 条目
CREATE INDEX idx_items_pending ON playlist_items(playlist_id)
    WHERE deleted_at IS NULL AND track_id IS NULL
      AND ref_fingerprint IS NOT NULL AND ref_fingerprint != '';
```

playlist_items 重新登记的一个时机是「条目从对端同步进来之后、首次显示之前」：命中就写入本机 `track_id`，不命中就留 NULL。

移除曲目时 `track_id` 置 NULL（`ON DELETE SET NULL`），条目退回 `ref_*` 显示并标缺失。

最差的情况，65536 的间隔最多只能插入16次，`order_key` 可能插不进去的处理：  
每次插入后检查间隙，检测到间隙 < 2 时，重排该 playlist 的所有 order_key（65536, 131072, 196608...），更新所有行的 `updated_at`。

core 播放列表中间插入/移动接口（`LibraryStore`）：
- `insertTrackToPlaylist(playlist_id, track_id, index, err)`（`addTrackToPlaylist` 等价于传末尾下标调用它）：`playlist` 必须存在且未删除、`track_id` 必须在 `tracks` 中；`index` 夹取到 `[0, 有效条目数]`，写 `ref_fingerprint`/`ref_file_name`；软删除行（`deleted_at IS NOT NULL`）不参与插入位置计算也不被重排。
- `movePlaylistItem(item_id, new_index, err)`：在未删除条目中移动到新下标（夹取到 `[0, n-1]`），找不到已删除或不存在条目返回 `false` 并写 `err`。
- 两者都在同一事务中更新受影响条目的 `order_key`、`updated_at`、`updated_by='local'` 和父表 `playlists.updated_at`、`updated_by='local'`（重排时同样更新 `updated_at`，见上）。

当删除一个 playlist 时：

```sql
BEGIN IMMEDIATE;

-- 1. 标记 playlist 本身（幂等：已标记过就跳过）
UPDATE playlists
SET deleted_at = :ts, updated_at = :ts, updated_by = :device
WHERE id = :pid AND deleted_at IS NULL;

-- 2. 标记级联 items（幂等：已标记过就跳过）
UPDATE playlist_items
SET deleted_at = :ts, updated_at = :ts, updated_by = :device
WHERE playlist_id = :pid AND deleted_at IS NULL;

COMMIT;
```

### 1.7 播放队列

```sql
CREATE TABLE play_queue (
    id        INTEGER PRIMARY KEY,
    uid       TEXT    NOT NULL UNIQUE,    -- 条目稳定身份（play_queue_meta 的 current 按此关联）
    order_key INTEGER NOT NULL,           -- 稀疏排序键，初始间隔 65536
    track_id  INTEGER REFERENCES tracks(id) ON DELETE SET NULL,
    file_name TEXT,                       -- 文件名快照（入队时写入；track_id 为 NULL 时兜底显示）
    origin    TEXT    NOT NULL CHECK (origin IN ('user','play_next','context','shuffle')),
    added_at  INTEGER NOT NULL
);
-- 队列顺序查询主索引
CREATE INDEX idx_play_queue_order ON play_queue(order_key ASC);

-- 队列的少量标量状态：current_uid 记录当前播放到哪一条（值存 uid），position_ms 记其播放位置
CREATE TABLE play_queue_meta (
    key         TEXT PRIMARY KEY,
    value       TEXT NOT NULL,
    position_ms INTEGER     NOT NULL    DEFAULT 0
);
```

播放队列的重排策略和播放列表一致。

`track_id` 为 NULL 表示"曲库没有这一首"（例如曲目被从曲库删除，`ON DELETE SET NULL`），此时条目没有标签可读，界面显示 `file_name` 快照。

播放队列不存标签。标签一律读 `tracks`；`file_name` 是入队时写入的文件名快照，仅在 `track_id` 为 NULL 时兜底显示。

core 队列状态接口约定：
- `setQueueCurrent(entry_uid, position_ms, err)` 返回 `bool`（失败写 `err`）：`entry_uid` 为空等价于 `clearQueueCurrent`（内部直接走锁内辅助，不会重入死锁）；`position_ms < 0` 返回 `false` 且不改动原值。`position_ms` 写入 `play_queue_meta.position_ms`（列默认 `DEFAULT 0`），无 `current` 时 `getQueueCurrent` 返回 `uid=""` 且 `position_ms=0`。
- `addToQueue`、`removeFromQueue`、`clearQueue` 同样返回 `int64_t`/`bool` 并支持 `err`；`getQueueItems` 把 `track_id IS NULL` 映射为 `track_id = -1`，同时带出 `PlayQueueItem.file_name` 快照供缺失兜底显示。

`origin` 是支撑「插播歌曲用颜色区分」的字段——UI 不需要猜测某条是插播的，它直接读这个值。

| 值 | 谁写进去的 | 具体场景 | 播完之后 |
| --- | --- | --- | --- |
| `user` | 用户显式操作 | 「添加到队列」、整张专辑拖进队列、拖动排序后的行 | 留着；除非用户清空 |
| `play_next` | 用户点「下一首播放」 | 正在听 A，想让 B 紧跟着播，但不打乱后面已排好的顺序 | 用完即弃 |
| `context` | 系统自动续 | 双击专辑/列表第 3 首开始播，系统按原序补齐后面 | 留着；当前播放上下文换掉时整批撤掉 |
| `shuffle` | 系统生成 | 同一上下文开了随机，顺序由洗牌算法生成 | 留着；播完一轮触发重洗 |

`play_next` 插在当前播放行紧后面，不追加到末尾；`shuffle` 记的是"这一行的顺序来自洗牌结果"，关闭随机后那些行变回 `context`（或 `user`）。洗牌顺序直接存在队列行的 `order_key` 里，不需要额外的表。

core 队列中间插入/移动与 4 种 origin 接口（`LibraryStore`，均带默认参数 `std::string* err = nullptr`，失败写 `err`）：
- `insertToQueue(track_id, origin, index, err)`：在指定下标 `index`（夹取到 `[0, n]`）插入，`origin` 校验 4 枚举，`track_id` 必须在 `tracks` 中存在，写 `file_name` 快照。稀疏 `order_key` 取前后中值，间隙 < 2 时同事务整队重排为 65536 步长；队列只改 `order_key`（无 `updated_at` 列）。
- `moveQueueItem(uid, new_index, err)`：移动条目到 `new_index`（夹取到 `[0, n-1]`），只改 `order_key`；`current_uid` 按 `uid` 跟随不受影响。
- `addToQueue` 对 `origin == 'play_next'` 不按队尾追加，而是插在当前项后的连续 `play_next` 段末尾（FIFO；无有效当前项时插在队首已有 `play_next` 段末尾）；其余 origin 尾插。
- `addContextBatch(track_ids, err)`：换上下文。先校验全部 `track_id`，再在同一事务删除旧 `context`/`shuffle` 行（`user`/`play_next` 保留），将新批次以 `origin='context'` 插在当前项（及其后连续 `play_next` 段）之后；`track_ids` 为空则只清除旧批次；被删掉的 `current` 行会同步清掉 `current` 指针。`clearContextQueue` 只删除 `origin='context'` 的行。
- `shuffleContextQueue`：将队列中 `origin IN ('context','shuffle')` 的行在原有槽位内随机打乱并把 `origin` 标为 `'shuffle'`（`user`/`play_next` 位置与标记不变）；`unshuffleQueue(restore_origin)` 把 `'shuffle'` 批量改回 `'context'` 或 `'user'`。
- `advanceQueueCurrent`：前进到 `order_key` 下一项；当前项为 `play_next` 时物理删除（用完即弃），其它 origin 当前项保留在队列；有下一项则设 `current` 为该下一项 `uid` 且 `position_ms = 0`，无下一项则清除 `current`。


### 1.8 星级评分

```sql
CREATE TABLE track_ratings (
    id          INTEGER PRIMARY KEY,
    work_key TEXT    NOT NULL UNIQUE,   -- 键就是聚合键，两端独立算得一致
    rating      INTEGER NOT NULL,          -- 0-5 星；0 = 未评分

    updated_at  INTEGER NOT NULL,
    updated_by  TEXT    NOT NULL
);
rating INTEGER NOT NULL CHECK (rating BETWEEN 0 AND 5)
CREATE INDEX idx_ratings_sync ON track_ratings(updated_at);
```

清除评分用 `rating = 0` 表达，那也是一次带时间戳的写。


### 1.9 播放历史

```sql
CREATE TABLE play_history (
    uid        TEXT    NOT NULL UNIQUE,   -- 记录自身的 UUID，同步时可去重

    -- 统计聚合键，写入时按当时的标签算好并冻结。
    work_key   TEXT   NOT NULL,

    played_at  INTEGER NOT NULL,          -- 开始播放时间，Unix ms
    played_ms  INTEGER NOT NULL,          -- 实际播放时长（不是曲目时长）


    title_snapshot  TEXT,
    artist_snapshot TEXT,

    device_id  TEXT    NOT NULL,

    counted   INTEGER     NOT NULL,   -- 0/1，算不算"听了一次"


    updated_at INTEGER NOT NULL,
    updated_by TEXT    NOT NULL

);
CREATE INDEX idx_history_time  ON play_history(played_at DESC);
CREATE INDEX idx_history_work  ON play_history(work_key, played_at DESC);
CREATE INDEX idx_history_sync  ON play_history(updated_at);
```

两种统计口径都从这两列算：`播放次数 = count(*) WHERE counted = 1`，`总听歌时长 = sum(played_ms)`。

> 计入播放次数的阈值默认为曲目时长的 50% 。
>
> core 写入接口：`bool LibraryStore::recordPlay(int64_t track_id, int64_t played_at_ms, int64_t played_ms, std::string* err = nullptr)`。
> 调用方在每次开始播放一段时记下真实起播时刻 `played_at_ms` 传入：
> `play_history.played_at` 与 `play_stats.last_played_at` 都写 `played_at_ms`（`updated_at` 写上报时刻 `nowMs()`），因此跨午夜播放按开始日期归档，与日历 `local_day(played_at)` 口径一致。
> `played_at_ms <= 0`、`played_ms <= 0` 或 `track_id` 不存在时返回 `false` 并写 `err`（不写任何表）。
> `tracks.work_key` 恒非空（未知作品已是 `"未知" + \x1f + fingerprint`）：未知作品照常写入历史与汇总（总收听时长、总次数、总曲数都算），但 `getTopPlayed` 排行按 `substr(stats_key, 1, 3) <> '未知' || char(31)` 排除它们。

播放历史的两种视图：列表 + 日历，切换按钮在页面顶部：

列表：按 `played_at` 倒序分页，每行显示歌名、艺术家、播放时长、结束方式、来源设备。直接走 `idx_history_time ON play_history(played_at DESC)`。

日历：像日历一样按月铺格子，每格一个日期，格子里显示当天的播放次数（可切换显示总时长）。点某天展开当天的记录列表。

```sql
-- 日历：按本地日期聚合。local_day() 是注册进 SQLite 的自定义函数，见下
SELECT local_day(played_at) AS d,
       COUNT(*)             AS plays,
       SUM(played_ms)       AS ms
FROM play_history
WHERE played_at >= ? AND played_at < ?      -- 先按毫秒范围裁剪，命中 idx_history_time
GROUP BY d
ORDER BY d;
```

时区分桶必须用自定义函数，不能用 `played_at + 固定偏移`。这段 SQL 依赖应用注册的 `local_day()`，直接丢进 `sqlite3` 命令行会报 `no such function`。

`LibraryStore::open` 会在连接上自动注册 `local_day(ms)`（本地时区 `localtime_s`/`localtime_r` 转换，自动处理 DST，输出 `"YYYY-MM-DD"`）。core 封装了对应查询：
- `queryPlayCalendar(from_ms, to_ms)`：即上面 SQL，`WHERE played_at >= ? AND played_at < ? GROUP BY local_day(played_at)`，返回 `{day, plays, total_played_ms}`（`plays` 为当天记录条数含未达阈值项）。
- `listPlayHistoryByDay(day, limit = -1, offset = 0)`：把 `"YYYY-MM-DD"` 用本地时区 `mktime`（日历日 +1，正确处理 23h/25h DST 日）展开成 `[当天 00:00, 次日 00:00)` 毫秒区间，按 `played_at DESC` 返回当天明细。

日历不预先分桶存表，直接查明细。时间维度依赖历史保留策略，这是有意的。碰撞不处理（`Intro`、`无题` 这类会撞，影响可接受）。

### 1.10 统计

```sql
CREATE TABLE play_stats (
    -- 一台设备一个作品只写一行。两台设备永远不会写同一行，所以同步时永远是新插入
    stats_key  TEXT    NOT NULL,      -- 已识别：work_key
    device_id  TEXT    NOT NULL,

    play_count      INTEGER NOT NULL DEFAULT 0,  -- 按 counted=1 累加的次数
    total_played_ms INTEGER NOT NULL DEFAULT 0,  -- 累计收听时长，含跳过

    last_played_at  INTEGER,          -- 最近一次收听时间
    title_snapshot  TEXT,             -- 显示用，从最近一次记录里取
    artist_snapshot TEXT,

    updated_at INTEGER NOT NULL,
    updated_by TEXT    NOT NULL,

    PRIMARY KEY (stats_key, device_id)
);
```

播放历史和统计要写在同一个事务里。汇总写入后就冻结，即使清掉播放历史，更改汇总口径，汇总也不会缩水。

| 用途 | “未知” 算不算 |
| --- | --- |
| 总收听时长、总听歌次数 | 算，它们是真实发生的时间 |
| 总曲数 | 算，一首没名没姓的歌也是一首 |
| 「次数排行」列表 | 不算，榜单上出现 `01`、`Track 01` 三次毫无意义 |

汇总表读取：

| 条目 | SQL |
| --- | --- |
| 总收听时长 | `SELECT SUM(total_played_ms) FROM v_stats` |
| 总曲数 | `SELECT COUNT(*) FROM v_stats` |
| 次数排行 | `SELECT stats_key, play_count AS n FROM v_stats WHERE substr(stats_key, 1, 3) <> '未知' || char(31) ORDER BY n DESC LIMIT ?` |

「次数排行」做成一项列表，0 次的不进列表。

```sql
CREATE VIEW v_stats AS
SELECT s.stats_key,
       SUM(s.play_count)      AS play_count,
       SUM(s.total_played_ms) AS total_played_ms
FROM play_stats s
GROUP BY s.stats_key
HAVING SUM(total_played_ms) > 0
```

### 1.11 搜索：先用 LIKE，不用 FTS5

不用 FTS5 配 `trigram` 分词器：短于 3 字符的查询匹配不到任何东西，而中文歌名两字极多。`LIKE '%…%'` 在 20000 行曲库上是毫秒级。

搜索输入时防抖约 200 ms。`searchTracks(keyword, limit, err)` 先对 `keyword` 做 ASCII 小写化，再把 `%`、`_` 和 `\` 分别转义为 `\%`、`\_`、`\\` 后包成 `'%' || keyword || '%'`，SQL 写 `LIKE ?1 ESCAPE '\'`——因此搜 `"100%"` 只匹配字面含 `"100%"` 的曲目，不会把 `"1000"` 也匹配出来。空 `keyword` 直接返回空结果；SQL 失败返回空 vector 并写 `err`。

再引入 FTS5 的时机是曲库超过 10 万首、或单次查询超过 30 ms；届时用 `unicode61` + 中文二元组分词，不用 trigram。


### 1.12 排序键：`sort_name`

排序：阿拉伯数字 → 英文 → 汉字（转换成拼音；逐字比较） → 其他语种或符号。

实现方式：给排序键加首字符前缀——数字 0、英文 1、中文 2、其他语种或符号 3。

拼音方案：自带一张小型汉字 → 拼音表，扫描时算出 `pinyin_key` 列，排序走这列。

其他语种或符号一律按 Unicode 码位排。

用存储列、不注册自定义 collation。

多音字按第一读音固定。

超出字典的汉字按原字符码位兜底

### 1.13 fingerprint 前剥标签

```text
fingerprint = SHA-256( audio_len_bytes
                     ‖ first 256 KiB of audio payload
                     ‖ last  256 KiB of audio payload )

其中 audio payload = 已定位的音频区间，标签区不算
     （ID3v2 / APEv2 / ID3v1 / Lyrics3 / FLAC metadata block / MP4 box 头 / OGG 头 packet）
```

"头尾各 256 KiB"是对音频区间取的，不是对文件取的。

各容器的音频区间定位。 只对四种主力格式做精确解析，其余按整文件头尾退化：

| 容器 | 标签位置 | 音频区间 | 定位代价 |
| --- | --- | --- | --- |
| MP3 / MP2 / AAC(ADTS) / APE / WavPack | ID3v2 在头、APEv2 与 ID3v1 在尾 | 去掉头尾标签后的整段 | 读 10 字节判魔数 |
| FLAC | `VORBIS_COMMENT` / `PICTURE` 等 metadata block 链在音频帧之前 | 最后一个 metadata block 之后到 EOF | 顺序遍历 block 链（每个 4 字节头：1 bit last + 7 bit type + 24 bit 长度） |
| MP4 / M4A | `moov.udta.meta.ilst`，`mdat` 可能在前也可能在后 | 顶层 box 里的 `mdat` 载荷（跳 8 或 16 字节 box 头） | 遍历顶层 box，`moov` 在前后都成立 |
| OGG / Opus | Vorbis comment 在第二个 page 的 packet 里；Opus 在 `OpusTags` | 跳过头部 packet（Vorbis 3 个 / Opus 2 个）之后的音频 packet 区间（流式摘要只保留首尾各 256 KiB 窗口，不整曲载入内存） | 遍历 page 链 |
| 其余 17 种扩展名 | 不做解析 | 整文件头尾 | 零 |

头部标签的剥法：读前 10 字节，`ID3` 魔数命中则标签长度 = 10 + syncsafe 长度（syncsafe：每字节只用低 7 位），若 flags 的第 4 位（`0x10`）置位则再加 10 字节 footer。

尾部标签的剥法（循环最多 8 次，允许叠加）： `TAG` 结尾 → 减 128 字节；`APETAGEX` 结尾 → 从 footer 的 size 字段减掉；两者可交替出现。

用 SHA-256，不用 xxHash / CityHash：四条依据按重要性排：①只在第一次见到文件时算，之后靠 `(file_size, file_mtime, fp_verified_at)` ；②碰撞后果不对称，两首不同的歌被合并是数据损坏而非显示错误；③自写 SHA-256 只有约 150 行、零依赖。

局限： ①同一首歌的 FLAC 版和 MP3 版指纹不同，会被当成两首歌（跨编码识别需要声学指纹，列入将来）；②文件中间音频数据的改动检测不到；③标签长度被改动但音频相同时指纹不变——这是有意的。

解析链：对端拿着 `ref_fingerprint` 来找，命中就绑定 `track_id`；没命中退回用 `(ref_fingerprint)` 做模糊匹配（时长容差 ±2 秒）；都不中，标记为「缺失」保留条目。

### 1.14 `work_key`：统计聚合键

```text
fingerprint  一首歌 = 一个文件身份。换版本 = 换指纹 = 新曲目。
             用途：文件去重、播放列表定位、播放历史回指曲目

work_key     统计聚合键 = 艺术家 + 标题
             换版本后 work_key 不变 → 统计接上
             用途：评分、播放次数、总收听时长
```

```text
work_key = artist_name + "\x1f" + title

artist_name = tracks.primary_artist_id 指向的 artists.name（主艺术家）
title       = tracks.title
```

注意区分「展示/入库用的兜底字段」和「work_key 判定用的原始标签是否缺失」：

- 界面显示和 `tracks.title` / `primary_artist_id` 仍按兜底规则：`title` 缺标签填文件名去扩展名，`artist` 缺标签归到 `未知艺术家`；
- 但只要**原始标签**里 title 或 artist 缺任意一个（代码用 `TrackMetadata.title_tag_missing` / `artist_tag_missing` 标记），就不能拿兜底值去拼 `work_key`（否则不同文件夹下同名 `01.mp3` 会撞成 `'未知艺术家\x1f01'` 同一 key）。此时统一用：

```text
work_key = "未知" + "\x1f" + tracks.fingerprint
```

用 `\x1f`（单元分隔符，ASCII 不可打印）分隔，不用空格，避免两段拼接后撞在一起。

title和artist_name缺任意一个，work_key = 未知 + "\x1f" + tracks.fingerprint

## 1.15 智能播放列表：用 JSON 语法树 + 白名单编译

`playlists.smart_query` 存一段 JSON：

```json
{
  "all": [
    { "field": "genre",       "op": "is",      "value": "Rock" },
    { "field": "duration_ms", "op": "greater", "value": 180000 },
    { "any": [
        { "field": "play_count",   "op": "less", "value": 3 },
        { "field": "last_played",  "op": "before_days", "value": 90 }
    ]}
  ]
}
```

三个逻辑节点：`{"all": [...]}`、`{"any": [...]}`、`{"not": {...}}`，可任意嵌套。一个叶子节点是 `{field, op, value}`。

安全性来自编译方式：

```text
1. field  → 查白名单表，得到固定的 SQL 列名。查不到 → 拒绝。
             （用户提供的字符串永远不会出现在 SQL 文本里）
2. op     → 查该字段类型允许的算子表，得到固定的 SQL 片段。
             （"is"/"contains"/"between"/"before_days"/"within_days" 各自映射到硬编码的片段）
3. value  → 永远作为绑定参数 ? 传入，从不拼接。
4. 嵌套深度超过 8 层 → 拒绝（防构造病态查询拖垮 UI）。
5. 叶子节点总数超过 64 → 拒绝。
```

恶意 JSON 的最坏结果是"查询条件不成立"，不可能是"执行了别的语句"。

字段白名单：

| 字段 | 类型 | 允许的算子 | 说明 |
| --- | --- | --- | --- |
| `title` | 文本 | `is` `contains` `starts` | 走归一化列 |
| `artist` | 文本 | `is` `contains` | |
| `album` | 文本 | `is` `contains` | |
| `genre` | 文本 | `is` `contains` | |
| `year` | 整数 | `is` `greater` `less` `between` | |
| `duration_ms` | 整数 | `greater` `less` `between` | UI 上用分钟输入，存储用毫秒 |
| `bitrate` | 整数 | `greater` `less` `between` | |
| `sample_rate` | 整数 | `is` `greater` `less` | |
| `codec` | 文本 | `is` | `flac`/`mp3`/… |
| `channels` | 整数 | `is` | |
| `added_at` | 时间 | `within_days` `before_days` | 距今天数（UI 上填天数，不填毫秒戳） |
| `last_played` | 时间 | `within_days` `before_days` `never` | 关联 `play_history`；`never` = 从没听过 |
| `play_count` | 整数 | `is` `greater` `less` `between` | 关联 `play_history` |
| `total_played_ms` | 整数 | `greater` `less` `between` | 总收听时长 |
| `rating` | 整数 | `is` `greater` `less` | 星级评分，0–5，0 = 未评分；见 §2.14 |
| `is_missing` | 布尔 | `is` | `true` = 库里但本机无文件 |

`last_played` / `play_count` / `total_played_ms` 是派生字段，不在 `tracks` 表里，编译时 LEFT JOIN 到 `play_history` 的聚合子查询，默认就是两端合并后的数字。

`within_days` 与 `before_days` ：

```text
before_days  → col IS NOT NULL AND col <  ?
within_days  → col IS NOT NULL AND col >= ?
```
core 编译器接口（`core/library/smart_playlist.h`）：
- `bool compileSmartQuery(smartQueryJson, out, err)`：自带严格 JSON 解析器（拒绝重复键、孤立代理项、未转义控制符、前导零、尾随垃圾；纯 JSON 嵌套上限 64 层），产出 `CompiledSmartQuery{whereSql, params, needsStatsJoin, needsRatingJoin}`。
- 根节点与逻辑节点允许额外携带 `"version": 1`（缺省视为 1；非整数 1 拒绝）；**任何节点出现不认识的键一律整体拒绝**（不静默忽略）。根必须是 `all`/`any`/`not` 之一；`all`/`any` 数组非空；叶子必须且只能有 `{field, op, value}` 三键。条件嵌套深度从根逻辑节点算第 1 层，超过 8 层拒绝；叶子总数超过 64 个拒绝。
- 字段映射：`title`/`artist`/`album` 分别走 `t.title_search`/`t.artist_search`/`t.album_search`（比较值也做 ASCII 小写，`contains`/`starts` 对 `%`/`_`/`\` 转义后 `LIKE ? ESCAPE ''`）；`genre` 用 `EXISTS(track_genres JOIN genres)` 半连接按 `g.normalized_name` 匹配（多流派不产生重复曲目行）；`codec` 按小写比较 `t.codec`；`is_missing` 用 `t.has_local_file = ?`（`value=true` 绑定 0，即库里但本机无文件）。
- 时间字段 `within_days`/`before_days` 的 `value` 是**距今天数（非负整数）**，编译时换算成毫秒时间戳参数（`now - days*86400000`），SQL 严格按上文 `IS NOT NULL AND col >= ?` / `col < ?`；`last_played` 的 `never` 编译为 `s.last_played_at IS NULL`（`value` 不绑定参数）。
- 派生统计字段 `play_count`/`total_played_ms`/`last_played` 置 `needsStatsJoin=true`（执行器加 `LEFT JOIN v_stats s ON s.stats_key = t.work_key`，前两者表达式用 `COALESCE(s.play_count, 0)` / `COALESCE(s.total_played_ms, 0)`，从未播放按 0 匹配）；`rating` 置 `needsRatingJoin=true`（`LEFT JOIN track_ratings tr ON tr.work_key = t.work_key`，用 `COALESCE(tr.rating, 0)` 对应 0=未评分）。

core 集成接口与 `v_stats`（`LibraryStore`）：
- `createSmartPlaylist(name, smart_query_json, description = "", err)`：先编译校验再入库（`kind='smart'`），非法条件返回 -1 且不产生列表行。
- `setSmartPlaylistQuery(playlist_id, smart_query_json, err)`：编译通过才更新 `smart_query` 并置 `kind='smart'`、刷新 `updated_at` 与 `updated_by='local'`；编译失败或列表不存在/已删除保留原值并写 `err`。
- `querySmartTracks(smart_query_json, limit = -1, offset = 0, err)`（直接按 JSON 预览）与 `querySmartPlaylist(playlist_id, limit = -1, offset = 0, err)`（读已存列表；非 `kind='smart'` 或已软删报错）：按需 `LEFT JOIN v_stats s ON s.stats_key = t.work_key` / `LEFT JOIN track_ratings tr ON tr.work_key = t.work_key`，所有参数用 prepared statement 绑定，结果按 `t.title_sort, t.id` 排序；`limit < 0` 不分页，`limit >= 0` 用 `LIMIT ? OFFSET ?` 分页。查询结果不做强制 `has_local_file = 1` 过滤（交给 `is_missing` 条件控制）。
- `v_stats` 视图第 4 列 `MAX(s.last_played_at) AS last_played_at`（前三列 `stats_key`/`play_count`/`total_played_ms` 顺序不变，排行榜和汇总不受影响）已直接并入唯一建库脚本。**注**：草案 §2.2 的 `stats_hidden` 过滤暂未加入（`stats_hidden` 目前只在同步草案里被引用，文档尚无它的正式建表 DDL，待表结构定稿后再补 `LEFT JOIN stats_hidden` 过滤）。


### 1.16 编辑曲目标签

编辑的是音乐源文件，不是表中的数据，操作顺序是**读源文件标签 → 写源文件标签 → 更新库**。

写入后重算一次真实 `fingerprint`（`computeFingerprint`）：剥标签容器（MP3/FLAC/MP4/M4A/OGG/Opus/WAV/AIFF 等）改标签不动音频载荷，指纹不变；未剥标签退化整文件哈希的容器（如 WMA/ASF）改标签后字节变化会导致指纹变化。若重算指纹与库内另一曲目冲突，整事务回滚并从备份恢复原文件。

要跟着更新的有 `track_files.file_size` / `track_files.file_mtime` 与 `track_files.fp_size` / `track_files.fp_mtime` / `track_files.fp_verified_at` / `tracks.work_key`（以及指纹变化时的 `tracks.fingerprint`）。播放队列只存 `track_id` 与文件名快照，`track_id` 不变故无需更新；播放列表条目的显示字段来自 `JOIN tracks` 实时读取，也不刷 `playlist_items.updated_at`。

写失败（文件只读、被占用、磁盘满等等）必须报错并保留源文件不动——宁可不改，也不能写坏文件。

core 接口（`LibraryStore`）：
- `editTrackTags(track_file_id, fields, err)` 与 `editTrackTagsByPath(file_path, fields, err)`：参数 `fields` 为 `TagEditFields`（`std::optional` 字段，未填的不动；空串/空 vector/`<=0` 表示清除对应标签；只改 `artists` 或 `featured_artists` 一侧时另一侧保留原标签）。
- 实现在同目录临时副本上用 TagLib 写标签并回读校验，成功后备份原文件并原子替换源文件；随后在单个事务里完成以下同步（数据库同步任何一步失败都回滚事务并从备份恢复原文件）：
  1. `tracks`（`title`/`album_id`/`primary_artist_id`/`track_no`/`disc_no`/`year`/`genre`、排序与搜索键、`work_key`），若重算指纹变化则原地更新 `tracks.fingerprint`（`track_id` 不变；若该新指纹已被另一 `track_id` 占用则报错回滚并恢复原文件）。
  2. `track_artists` 四种 role（`main`/`featured`/`composer`/`remixer`）与 `track_genres`。
  3. `track_files` 的 `file_size`/`file_mtime`/`fp_size`/`fp_mtime`/`fp_verified_at`（`present` 置 1）。
  4. 若 `tracks.fingerprint` 变化：同事务把 `playlist_items.ref_fingerprint` 更新为新指纹，但**不修改** `playlist_items.updated_at` 与 `playlists.updated_at`（跨设备列表条目顺序/同步时间戳不被一次本地标签修正搅动）。播放列表和播放队列条目本身均无需插入、删除或改 `track_id`。
  5. 若 `tracks.work_key` 变化，且旧 `work_key` 已不被库内其他曲目占用：同事务把 `track_ratings` 与 `play_stats` 从旧 `work_key` 迁移到新 `work_key`（`track_ratings` 目标 key 已有评分时保留 `updated_at` 较新者；`play_stats` 按 `(stats_key, device_id)` 合并 `play_count`/`total_played_ms` 相加、`last_played_at` 取大者；迁移行 `updated_at` 刷为当前时间以便同步）。`play_history` 作为已发生的历史快照保留原 `work_key` 不动。


### 1.17 曲库扫描

音乐文件夹：一张表 + 树上的勾选：

```sql
CREATE TABLE IF NOT EXISTS library_folders (
    path     TEXT PRIMARY KEY,           -- 归一化后的绝对路径
    checked  INTEGER NOT NULL,           -- 1 = 显式勾选，0 = 显式取消
    added_at INTEGER NOT NULL
);
```

曲库扫描的流程：

```text
手动触发（或 library.scan_on_start 打开时在启动后延迟触发）
↓
1. 从 library_folders 里取出所有 checked = 1 的行作为根，
   对每个根递归枚举，遇到 checked = 0 的显式取消节点就跳过整棵子树
   —— 只读元数据，不打开文件内容
↓
2. 【不再】在扫描开头把 track_files.present 置 0（避免中断时把未扫到的旧文件误标为缺失）
↓
3. 对每个枚举到的文件（每文件入库前才轮询 cancel）：
    a. 路径已在库中？ → 比对 track_files 中的 size 和 mtime，都相同且指纹验证时间可信则 markFilePresent 直接通过
    b. 前置 stat → 算指纹 → 后置 stat 确认枚举后文件未被修改
    c. 按剥标签指纹查 tracks：
            匹配到 → 挂到该曲目（markFilePresent / reassignTrackFile / insertTrackFile）
            没匹配到 → 新建 tracks + track_artists + track_genres + track_files
    ↓
    【单文件事务】：每个文件的多表写入包裹在一个事务（beginTransaction / commitTransaction / 失败 rollbackTransaction）
                  中执行，任何一步 SQL 失败整文件回滚、stats.failed++（并保留首个 DB 错误到 err），不留下孤儿 tracks。
                  已提交的文件立即生效，取消/崩溃不丢已完成进度（也不保存断点）。
    ↓
    tracks.has_local_file 与 track_files.present 在同一事务内增量同步（只更新受影响的 track_id，不全表重算）。
↓
4. 仅当扫描【完整且未取消】结束时调用 settleAbsentFiles(enumeratedPaths)，
   把不在本次枚举清单里的旧 track_files.present 置 0，并同步重算这些受影响 track_id 的 has_local_file；
   若扫描中途取消（stats.cancelled=true），跳过本步，未扫到的旧行保持原 present 不变。
```

步骤 1 和步骤 3 必须分开（步骤 1 只有 `stat`，步骤 3 读文件内容慢得多），但**对外只暴露 `LibraryScanner::scanLibrary` 一个完整扫描入口**；`enumerate` / `ingest` 只在 `scanner.cpp` 内部使用（匿名命名空间），旧的 `scanDirectory` 与自由函数 `scanLibrary`/`enumerateFiles`/`ingestFiles` 均已删除——单独扫一个目录再重置全库 `present` 会把其它目录误标缺席。

| 接口 | 签名与行为 | 可见性 |
| --- | --- | --- |
| `scanLibrary` | `static ScanStats scanLibrary(LibraryStore& store, const ScanCancelCallback& cancel = {}, const ScanProgressCallback& progress = {}, std::string* err = nullptr)` | **对外公开，唯一入口** |
| `enumerateFiles` / `ingestFiles` | 内部枚举（`stat`）与入库函数 | 仅 `scanner.cpp` 内部 |

- `ScanCancelCallback` 为 `std::function<bool()>`，返回 `true` 请求取消：枚举阶段在每个目录项前检查、入库阶段在每个文件前检查；所有回调都不持有 `LibraryStore` 锁。
- `ScanProgressCallback` 为 `std::function<void(const ScanProgress&)>`；`ScanProgress { int stage; int processed; int total; std::string current_path; }`，`stage=1` 枚举（`processed`/`total` 为当前已发现数）、`stage=2` 入库（`total` 为待入库文件总数）；阶段开始/结束必发，中间约每 200ms 节流一次。
- `ScanStats` 增加 `bool cancelled`。取消后已入库的文件保留（单文件事务已提交），不保存断点进度；**只有完整未取消跑完才结算缺席**（调用 `settleAbsentFiles` 把不在本次枚举清单内的 `track_files` 置 `present=0` 并同步受影响 `tracks.has_local_file`），中断绝不把没扫到的旧文件误标为缺失。`has_local_file` 是 `track_files.present` 的派生冗余：所有 `track_files` 写入口（`insertTrackFile`/`markFilePresent`/`reassignTrackFile`/`markAllFilesAbsent`/`settleAbsentFiles`）都在各自同一事务内只更新受影响 `track_id` 的 `has_local_file`（`markFilePresent`/`reassignTrackFile` 的 track_id 读取也在该事务内完成）；`recalcAllHasLocalFile` 仅保留作全量对账自检。
- `ScannedFile` 只有五个字段：`path`、`folder`、`name`、`size`、`mtime_ms`。

扫描进度可中断：扫描在工作线程跑，播放不等待它。

### 1.18 需要双向同步的冗余字段的汇总：
- `artists.sort_name` ↔ `tracks.artist_sort`
- `albums.sort_name` ↔ `tracks.album_sort`
- `track_artists` 主艺术家 ↔ `tracks.primary_artist_id`
- `track_files.file_path` ↔ `folder_path` / `file_name`

建议：应用层封装统一的更新接口，所有修改必须通过同一入口，禁止直连表更新。


## 2 设置

### 2.1 歌词

不建表。歌词从源文件读，读完即用，不进数据库。

解析顺序：

```text
1. 内嵌歌词         优先
        ↓ 没有
2. 同目录同名 .lrc  仅当设置开关打开
        ↓ 没有
3. 显示"暂无歌词"
```

设置项：

| 键 | 类型 | 默认 | 作用域 | 文案 |
| --- | --- | --- | --- | --- |
| `lyrics.external_lrc` | bool | `false` | `shared` | 标题「从 .lrc 中获取歌词」，副标题「总是优先获取内嵌歌词」 |

编码识别只作用于**外部 `.lrc` 文件的字节流**；内嵌歌词（ID3v2 `USLT`/`SYLT`、FLAC `LYRICS`/`UNSYNCEDLYRICS`、MP4 `©lyr` 等）由 TagLib 按容器声明直接解码成 Unicode 字符串，不再做字节编码探测。

外部 `.lrc` 编码识别分两阶段（不用固定先后顺序盲试 GB18030/Shift-JIS，避免日文或西文被 GB18030 静默误吃）：

```text
阶段一：确定解码（命中即停）
1. 显式 BOM      UTF-8 BOM（EF BB BF）/ UTF-16 LE BOM（FF FE）/ UTF-16 BE BOM（FE FF），按对应编码解码
2. UTF-8 严格    utf8proc_map(..., UTF8PROC_STRICT) 校验通过即按 UTF-8（纯 ASCII 天然在此通过）

阶段二：无 BOM 且非合法 UTF-8 时，候选解码 + 打分
同时用严格模式试解 GB18030、Shift-JIS（CP932）、CP1252、Latin-1（解码报错或产生 U+FFFD 的候选直接淘汰），
对解码成功的候选文本打分：
- LRC 结构分（权重最高）：行首 `[mm:ss.xx]` / `[ti:]` / `[ar:]` 等标签完整匹配比例
  （GBK/SJIS 尾字节含 0x5B '['，错误编码会吞掉下一行时间戳的 '[' 导致标签残缺）
- 假名奖励：平假名（U+3040–U+309F）/ 片假名（U+30A0–U+30FF）占比高 → 加分给 Shift-JIS
- 乱码/控制符惩罚：C1 控制字符（U+0080–U+009F，Latin-1 会把 CP1252 的弯引号/省略号解成控制符）、
  连续生僻汉字或西文单词被双字节吞字（如 CP1252 的 `élan` 被 GBK 解成单个汉字+`an`）→ 扣分
- 平分兜底顺序：GB18030 → Shift-JIS → CP1252 → Latin-1
```

底层字符集转换用系统接口封装 `decodeBytes(bytes, charset)`（Windows `MultiByteToWideChar`：代码页 54936 / 932 / 1252；Android NDK 内置 `iconv`），上层打分逻辑纯 Unicode 两端共用。解码完成后统一把 `\r\n` / `\r` 换成 `\n`。

core 接口（`core/library/lyrics.h`，不建表、不入库）：
- `decodeLrcBytes(bytes, outUtf8, detectedCharset)`：实现上述两阶段识别（注：内置 utf8proc 2.12 已移除 `UTF8PROC_STRICT` 宏，2.x 默认严格拒绝非法 UTF-8，调用 `utf8proc_map(..., 0)` 校验）。Latin-1 逐字节直映射避免 Windows 代码页标志差异；CP932 用 `MB_ERR_INVALID_CHARS` 严格解码。
- `parseLrcCues(utf8Lrc)`：解析 `[mm:ss]` / `[mm:ss.xx]` / `[mm:ss.xxx]` 时间标签，应用 `[offset:ms]` 并按 `time_ms` 稳定升序返回 `std::vector<LrcCue>`。
- `readLyrics(audioFilePathUtf8, externalLrcEnabled, out, err)`：`lyrics.external_lrc` 开关以参数 `externalLrcEnabled`（默认 `false`）传入（`settings` 表尚在草案区，未建表）。`out.source` 为 `None`/`Embedded`/`ExternalLrc`，`source == None` 时 `text` 为空串，界面显示 `kNoLyricsPlaceholder`（`"暂无歌词"`）。


---
**从此处往下皆为草案，不具有指导性**
---


### 2.2 设置的同步范围（草案）

```sql
CREATE TABLE settings (
    key        TEXT PRIMARY KEY,
    value      TEXT NOT NULL,            -- JSON 编码的值
    scope      TEXT NOT NULL DEFAULT 'shared',  -- 'shared' | 'device'

    updated_at INTEGER NOT NULL,
    updated_by TEXT    NOT NULL,
    deleted_at INTEGER
);
```

`scope` 是必要的：有些设置天生不该同步。

- `shared`：主题、语言、EQ 曲线、音量、播放模式、交叉淡化时长。
- `device`：输出设备名、缓冲帧数、输出模式三档（`audio.output_mode`）、动态取色开关（`ui.dynamic_color`）、窗口位置尺寸、音乐库目录的勾选状态。Android 上「扫描方式」（`library.scan_method`，取值 `direct` / `saf`）作为设置项预留但暂无第二个实现——目录遍历是唯一实现，两种方式现在都会在枚举阶段落到同一份 `LibraryScanner::ingest()`，差别只在"谁去调 `stat()`"。

`audio.output_mode` 取值 `Shared` / `Exclusive` / `BitPerfect`，默认 `Shared`。三档的语义与契约（尤其 `BitPerfect` 协商失败必须报错、不许静默降级）。

| 键 | 类型 | 默认 | 作用域 | 文案 |
| --- | --- | --- | --- | --- |
| `library.scan_on_start` | bool | `false` | `device` | 标题「启动时扫描变更」，副标题「在后台检查音乐库有没有新增或移动的文件」 |
| `library.scan_delay_seconds` | 整数 | `30` | `device` | 启动后延迟多久开始扫描。不暴露在 UI 上，留给调试 |



只存显式设置过的节点。用户添加 `D:/Music`（默认勾选）后只在表里留一行；把 `D:/Music/Rock` 取消勾选后再加一行。中间层不存，生效状态按最长前缀匹配算出来。

**生效状态的解析：最长前缀匹配。

```text
对目录 D，从 D 开始向上找，取第一个在 library_folders 里有行的祖先（含 D 自己）：
  找到且 checked = 1  → D 生效，扫描
  找到且 checked = 0  → D 不生效，跳过
  一直找到根都没有    → D 不生效（没有任何祖先被勾选）
```

勾选/取消一个节点时清空它子树内的显式设置：勾选 `D:/Music` 时删掉表里所有以 `D:/Music/` 开头的行，再写入 `D:/Music` 一行 `checked = 1`。

路径归一化（两端同一套规则）。 `normalize_folder_path()` 保留原始大小写，只统一分隔符（`\` → `/`）、折叠重复分隔符、去掉尾部分隔符（根 `/` 与 `D:` 除外）；比较一律走 `folder_path_key()` = 前者 + 全部 ASCII 字母转小写。两份实现都没有平台条件编译。

不一致的后果是"两个键并成一个键"，不是"一个键裂成两个"。 NTFS / FUSE emulated / exFAT / FAT32 都折叠大小写，与 `folder_path_key()` 一致；ext4 默认与 F2FS 默认不折叠，于是 `Drums` 与 `drums` 两个真目录共用一个键 → 主键冲突 → 勾选 `Drums` 会覆盖勾选 `drums`。mtime 粒度是另一件事，不受文件系统类型影响。

Android 侧记录的路径必须是 `/storage/emulated/0/...` 形式。

SAF 仍用于"用户临时挑一个文件播放"，那条路径是 `content://` URI（进 `library_folders` 的只有真实绝对路径）。


### 2.3 同步状态与同步日志

```sql
CREATE TABLE sync_state (
    remote       TEXT PRIMARY KEY,   -- WebDAV 路径或对端 device_id
    last_cursor  INTEGER NOT NULL DEFAULT 0,  -- 上次同步到的 updated_at 水位
    last_sync_at INTEGER,            -- 上次成功同步的时间
    last_error   TEXT
);
```

设置页要展示的是一份上一次同步的分项报告（哪几类成功、哪几类失败、失败项），而单个 `last_error` 字段只能记住最后一条，且会被下一次成功覆盖。故另存两份：

```sql
CREATE TABLE sync_runs (
    id          INTEGER PRIMARY KEY,
    started_at  INTEGER NOT NULL,
    finished_at INTEGER,
    trigger     TEXT    NOT NULL,
    result      TEXT    NOT NULL,

    CONSTRAINT ck_runs_trigger CHECK (trigger IN ('manual', 'auto')),
    CONSTRAINT ck_runs_result  CHECK (result  IN ('ok', 'no_change', 'partial', 'failed'))
);

CREATE INDEX idx_sync_runs_started ON sync_runs(started_at);

CREATE TABLE sync_run_items (
    run_id    INTEGER NOT NULL REFERENCES sync_runs(id) ON DELETE CASCADE,
    category  TEXT NOT NULL,
    result    TEXT NOT NULL,
    -- 对端推给本机的条数 / 本机推给对端的条数，用于"同步了几项"的展示
    count_in  INTEGER NOT NULL DEFAULT 0,
    count_out INTEGER NOT NULL DEFAULT 0,
    detail    TEXT,

    PRIMARY KEY (run_id, category),
    CONSTRAINT ck_items_result CHECK (result IN ('ok', 'no_change', 'failed', 'skipped'))
);
```

`category` 是同步的分类，不是表名，给用户看的是可读名字：`settings` / `playlists` / `ratings` / `history` / `devices`。

`sync_runs` 与 `sync_run_items` 都不参与同步，是纯本机日志。

### 2.4 存储与同步

`smart_query` 是一个 `TEXT` 列，里面是 JSON 文本。它属于 `playlists` 实体，随播放列表一起同步。

同步的是查询定义，不是查询结果：两端曲库不同，同步结果集毫无意义。

版本兼容：JSON 里带 `"version": 1`，旧客户端遇到不认识的字段就把整个智能播放列表标记为不可用，不静默忽略那一条条件——那会让列表内容和名字不符。

### 6.6 结果不设上限：全部显示，靠分页控制开销

**查询不加 `LIMIT`。** 真正要控制的不是结果条数，而是**一次读进内存的字段数**。虚拟化视图（Qt 的 `ListView` / `TableView`；迁移后的 Slint `ListView`）只渲染可见区域但需要按索引取行，所以做法是**游标分页**：

```text
SELECT t.id, t.title, a.name, t.duration_ms, t.album_id
FROM ... WHERE <编译出的条件>
ORDER BY <排序键>, t.id ASC
LIMIT 100 OFFSET ?
```

列表只需要 id / 标题 / 艺术家 / 时长四五个字段；`year`、`bitrate`、`codec`、封面路径等按 id 单独查。这样即便 20 万首全命中，常驻内存也只有一个窗口的量。

**排序键必须有确定性兜底**：排序通常"按添加时间""按标题"，两者都可能重复，顺序不稳定会让同一首歌在两页里都出现或都没有，所以任何排序后都追加 `, t.id ASC`。

---

## 7. 同步协议草案

分两阶段，先做简单的。

### 阶段一：快照备份（v0.3）

用户点「导出」，得到一个文件（SQLite 数据库或 JSON），包含所有 `shared` 范围的表，含墓碑。用户点「导入」，按照规则同步。

这个阶段**不需要 `updated_at`**，纯快照，但表结构已经用对了，阶段二不用改表。

**导出内容就是 §0.1 右边那一列**，曲库不在里面，所以备份文件只有几百 KB。恢复到空白曲库上时，播放列表条目会全部变成「缺失」灰条保留，等文件拷过去扫描一次，凭 `ref_fingerprint` 自动复活。

### 阶段二：WebDAV 双向合并（v0.6）

```text
musicplayer3/
├── snapshots/
│   ├── {device_id}-{timestamp}.db     ← 每台设备上传自己的
│   └── ...
└── manifest.json                       ← 各设备最后同步时间
```

合并算法，对每一行：

```text
对 (表, 稳定键) 这个键：
   本地没有、远端有        → 插入远端行
   远端没有、本地有        → 保留（可能是对方还没同步过）
   两边都有：
      按 (updated_at, updated_by) 取大的，整行替换
      deleted_at 只是这一行里的一个普通列，不参与特殊判断
```

不同表的稳定键不同：

| 表 | 稳定键 |
| --- | --- |
| `playlists` | `uid` |
| `playlist_items` | `uid` |
| `settings` | `key` |
| `play_history` | `uid` |
| `track_ratings` | `work_key` |
| `play_stats` | `(stats_key, device_id)` |
| `stats_hidden` | `stats_key` |

**`play_stats` 是唯一不需要合并规则的表**：两台设备永远不会写同一行（主键里有 `device_id`），同步就是"把对端的行搬过来"。

**`stats_hidden` 要先于 `play_stats` 合并**（§2.15），否则统计页会先闪出旧的次数再归零。合并顺序写进协议。

**不要把 `deleted_at` 写成单独的判断分支**：任何"某列非空就永远保留"的规则都是单向棘轮，用户在对端重新加回的歌本机再也收不到。见 [Why §3.14](Why.md#314-墓碑必须是普通列)。

`updated_by` 参与比较：两台设备时钟可能差几秒，同一毫秒修改时用设备 ID 做确定性裁决，避免"每次同步结果都不一样"。

**已知局限：** last-write-wins 靠系统时钟，手机时钟被调快 5 分钟就在冲突里永远赢。见 [Why §3.61](Why.md#361-last-write-wins-的已知局限)。

### 增量水位的定义

`sync_state.last_cursor` **必须定义为「从对端见过的最大的 `updated_at`」，不是「本机上次同步的时钟时刻」**。慢钟设备（手机慢 1 天）离线写 3 条再与 PC 同步：按前者拉到 3 / 3，按后者拉到 0 / 3——水位来自对端写过的值，慢钟设备写入的下一行总比它自己的上一行大。这不需要额外状态，也不需要时钟同步。

**唯一的漏洞**是同一台设备的时钟往回跳，此后新写的行全部低于水位 → 漏行。补救不需要代码：设置页的「强制全量同步」把 `last_cursor` 置 0 重拉一遍，数据幂等。

### 增量传输：按 `updated_at` 水位

每次同步只传 `updated_at > 上次水位` 的行。曲库不同步之后，数据量比原先估算的小得多：

| 场景 | 大小 |
| --- | --- |
| 播放列表 + 设置（几百条），gzip | 几十 KiB |
| 每天新增播放历史（45 条） | 7.0 KiB 原始 / 约 1.8 KiB 压缩后 |
| 播放历史 1 年（16000 条），gzip | **1.12 MiB** |
| 播放历史 10 年 | 十 MB 量级 |

**播放历史是唯一会长大的那一项**，稳态每年约 1 MiB（gzip 后），日常增量不到 2 KiB，所以不需要归档策略。

⚠️ **增量拉取看不到删除**：被删掉的行不会再被推送。需要传播删除的表必须让删除表现为一次带时间戳的写入。这是墓碑不可省的核心依据（[Why §3.60](Why.md#360-增量拉取看不到删除)）。

**需要传播删除的只有 `playlists` / `playlist_items` / `settings` 三张表**。播放历史与星级评分不做跨设备删除（§2.10、§2.14），它们的删除是本机物理删除，对端不受影响。

### 播放列表合并：不需要「覆盖 / 不覆盖 / 融合」三选一

**加了条目墓碑之后，合并变成了确定性的自动操作**，三选一退化成粗糙的替代品——用户真正想要的是"这几首我不要"，不是"整个列表我要哪一份"。

**合并规则（对所有 `playlist_items` 按 `uid` 做）：**

```text
对端有、本机没有      → 插入
两边都有              → 按 (updated_at, updated_by) 取大的，整行替换
```

就这两条。**`deleted_at` 不是需要单独判断的东西**，它随整行一起被 last-write-wins。

**顺序无关是取消三选一的前提**：PC `[A,B,C]` 与手机 `[A,C,D]`（手机有 `B` 的墓碑）无论谁先拉，结果完全一致。见 [Why §3.56](Why.md#356-不需要三选一)。

### 同步结果的三种提示：Toast / 浮窗 / 持久横幅

**没变化时也得让用户知道同步确实跑过了**，但不同结果该用不同强度的提示。

| 结果 | 提示形式 | 消失方式 | 依据 |
| --- | --- | --- | --- |
| 成功，**有变化** | 浮窗（条目列表 + 勾选框） | 用户手动关 | 需要用户决策 |
| 成功，**无变化** | Toast「同步完成，无变化」 | 3 秒自动 | 无需决策，只是确认收到了指令 |
| **失败** | 顶部持久横幅 + 「重试」按钮 | 重试成功或用户手动关 | 见下 |

**失败绝不能用 Toast**：Toast 三秒后消失，用户回来看到界面一切正常，会以为数据同步了。

**Toast 只给"手动同步"用**，自动同步在无变化时静默，只更新 `sync_state.last_sync_at`；一天几十条「同步成功」会让用户学会无视所有提示。

**文案用「同步完成，无变化」**：同步的不止播放列表；"无变化"三个字直接回答"到底更新了什么"。

展开见 [Why §3.57](Why.md#357-失败绝不能用-toast)。

### 设置页：上一次同步的分项报告

Toast 和浮窗都会消失，但用户需要一个随时能查的地方——**设置里的同步页面，不是常驻主页的横幅**。页面顶部一行摘要，下面可展开分项明细：

```text
上次同步：<时刻>（手动）· 成功

设置        ✅ 成功     接收 3 项，发送 1 项
播放列表    ✅ 成功     接收 2 项，发送 4 项
评分        ✅ 无变化
播放历史    ✅ 成功     接收 40 项，发送 12 项
汇总        ✅ 成功     接收 66 项，发送 15 项
```

失败时对应那行变成「❌ 失败 · HTTP 507 Insufficient Storage」，并保留「重试」按钮。数据来自 `sync_runs` / `sync_run_items` 两张表（§2.12），不参与同步、只存最近 20 次。

**失败要精确到分类**："同步失败"没法排查，分类后用户至少知道该改哪件事。

### 同步结果浮窗：勾选框就是墓碑的写入口

浮窗**只在确实有变化时**出现，**只列新增的曲目和被移除的曲目**（不列整个列表——300 首全列出来等于没列表）。

浮窗里每一项带勾选框，默认勾选状态是：

| 类别 | 默认 | 取消勾选的含义 |
| --- | --- | --- |
| 新增曲目（对端有、本机没有） | ✅ 勾选（加入） | 本机不要这首 → **写墓碑** |
| 被移除曲目（对端删除） | ✅ 勾选（移除） | 本机保留这首 → **清墓碑** |

**这两个勾选框必须落成带时间戳的写，不能只"这次跳过"**：不插入的话，对端那条 `D` 还是"活着"的，下次同步又出现、每次都问一遍。反向也成立：重新勾选一条有墓碑的歌必须清掉墓碑，清墓碑本身也是带时间戳的写。这跟评分清除是同一条规则——**"没有"也必须是一次显式的、带时间戳的写**（[Why §3.58](Why.md#358-勾选框必须落成带时间戳的写)）。

### 「清除所有播放列表的墓碑」：保留，但必须二次确认

这个设置项保留，给用户"抛弃前嫌、重头再来"的权利。**但它有真实的破坏性**：PC 删了 B → 本机有 B 的墓碑 → PC 点了"清除墓碑" → 墓碑行被物理删除 → 之后与手机同步，手机说"我有 B"，B 回来了。

**所以必须有二次确认窗口**，并且说明后果是"这些被删掉的歌可能在下次同步时回来"。

**安全水位：加，但单设备时不设限。** 判定规则：

```text
有对端设备（devices 表里除本机外还有记录）：
    只清 deleted_at < min(所有设备的 last_sync_at) 的墓碑
没有对端设备：
    直接全清
```

**`devices.last_sync_at` 是"本机观测到的、该设备上次同步成功的时间"，不是那台设备自己写下的值**。这张表不同步（§8），每台机器各记各的。

单设备用户不存在"对端有 B"，全清是安全的。

此外还有一条**自动**的墓碑回收规则：`deleted_at` 早于 90 天、且所有已知设备都已同步过该时间点的墓碑物理删除，与手动按钮是两回事，这里应该添加设置项，用户可手动选择开启或关闭这条规则（默认开启）。

展开见 [Why §3.59](Why.md#359-清墓碑必须二次确认)。

### 设置的冲突：仍然只给"覆盖 / 不覆盖"

设置的标识就是 `key`，不存在"两个同名设置"，所以合并没有意义，只在真冲突时问用户。**判据和播放列表一样**：

```text
真冲突  ⇔  本地.updated_at > 对端.last_sync_at
       且 远端.updated_at > 本地.last_sync_at
```

只有一边改过就静默取那一边，不问。

**同名但 uid 不同的播放列表不构成冲突**：按 uid 合并的结果就是两个同名列表并存，用户去改个名就行，不需要"重名检测"。

### 字段级同步语义：`rating`

星级评分存在独立的 `track_ratings` 表里（§2.14），键是 `work_key`。规则是**新覆盖旧**（last-write-wins），包括**清除评分**：

| 操作 | 结果 |
| --- | --- |
| PC 评 3 星（t=200） | 手机同步到 3 星 |
| 手机改 4 星（t=300） | PC 同步到 4 星 |
| PC 清除评分（t=400，写 `rating = 0`） | 手机也变成未评分 |

最后一条是关键：清除评分仍是一次**带时间戳的写**（`rating = 0`），所以它正常传播。**不要**把"值为空"实现成"不参与同步"。

**用 0 表示未评分，不用 `NULL`**，见 [Why §3.45](Why.md#345-评分用-0-而不是-null-表示未评分)：行不存在是"这台设备从没评过"，`rating = 0` 是"用户明确取消了评分"，必须传播。

**换版本不丢评分**：评分挂在 `work_key`（艺术家+标题）上，同一作品换文件/换码率编码评分仍在；改标题或主艺术家导致 `work_key` 变化时由 `editTrackTags` 同事务迁移评分（见 §1.16）。

### 墓碑回收

**对 `playlists` / `playlist_items` / `settings` 三张表都适用**（曲库不同步，`tracks` 上没有 `deleted_at`，删歌就是 `DELETE` 行）。判据同上，需要读 `devices.last_sync_at`。

---

## 8. 表清单

| 表 | 用途 | 同步 | 说明 |
| --- | --- | --- | --- |
| `meta` | 键值元信息 | 部分 | `device_id` 不同步 |
| `devices` | 对端设备 | 否 | 本机视角的观测值；同步会互相覆盖 `last_sync_at` |
| `artists` | 艺术家 | **否** | 本机扫描缓存，不是同步实体 |
| `albums` | 专辑 | **否** | 本机扫描缓存 |
| `tracks` | 曲目 | **否** | 本机扫描缓存；`fingerprint`/`work_key` 两端各算各的也能一致 |
| `track_files` | 曲目的本地文件 | 否 | 设备本地；一首曲目可对应多个文件 |
| `library_folders` | 音乐文件夹的勾选状态 | 否 | 设备本地；只存显式设置过的节点，生效状态按最长前缀匹配算（§2.8.1.1） |
| `track_artists` | 曲目-艺术家关系 | 否 | 随曲目，本机派生 |
| `track_ratings` | 星级评分 | 是 | 稳定键 `work_key`；曲库不同步但它必须同步 |
| `playlists` | 播放列表 | 是 | 稳定键 `uid` |
| `playlist_items` | 列表条目 | 是 | 逐条同步；`order_key` 稀疏排序；条目墓碑；只登记 `track_id` 不存标签 |
| `playlist_item_sources` | 条目的本机路径 | 否 | 设备私有侧表；不进合并、不参与墓碑 |
| `settings` | 设置 | 按 `scope` | `device` 的不走同步 |
| `play_queue` | 播放队列 | 否 | 设备本地；只登记 `track_id` 不存标签 |
| `play_queue_meta` | 队列的标量状态 | 否 | `key/value`（目前只有 `key='current'`）及 `position_ms` |
| `play_history` | 播放历史 | 是 | 按 `uid` 去重；统计用快照兜底 |
| `play_stats` | 统计 | 是 | 主键 `(stats_key, device_id)`，两端永不撞行 |
| `stats_hidden` | 手动删除的汇总条目 | 是 | 键 `stats_key`；先于 `play_stats` 合并 |
| `v_stats` | 汇总视图（隐藏判定） | 否 | 派生视图，读 `play_stats` + `stats_hidden` |
| `tracks_search` | 搜索用归一化列 | 否 | 派生，可重建 |
| `sync_state` | 同步水位 | 否 | 设备本地 |
| `sync_runs` | 同步日志（每次一行） | 否 | 只留最近 20 次 |
| `sync_run_items` | 同步日志分项 | 否 | 随 `sync_runs` 级联删除 |

**注意「同步」那一栏打「是」的只有 7 张**：`track_ratings`、`playlists`、`playlist_items`、`settings`（仅 `shared` 部分）、`play_history`、`play_stats`、`stats_hidden`。其余全部是本机私有的缓存或状态，怎么删怎么重建都不影响对端。

---


## 0. 同步用的字段

| 字段 | 作用 |
| --- | --- |
| `revision` | 每一次备份都会将本机shujuku +1 ，若恢复时发现 |
| `updated_at` | 判断"谁更新"，合并时的新旧依据 |
| `updated_by` | 设备 ID，时间戳打平时的裁决者 |
| `deleted_at` | **墓碑**：记录"某条被删了"。缺它则删除无法传播，同步会把删掉的东西复活 |


没有 ，合并只用 `(updated_at, updated_by)`；墓碑在 90 天后物理删除（§7）。见 [Why §3.21](Why.md#321-软删除)、[Why §3.22](Why.md#322-没有-revision-列)。

导出导入备份不用上面任何字段，整份快照直接覆盖。这些字段全部为 WebDAV 双向合并服务。

两个额外字段：

| 字段 | 作用 |
| --- | --- |
| `fingerprint` | 曲目的**跨设备稳定标识**，见 §4 |
| `work_key` | 统计聚合键，见 §4.6 |

### 0.1 同步的范围：曲库不同步

| 同步 | 不同步 |
| --- | --- |
| 播放列表、列表条目 | 艺术家、专辑、曲目、文件 |
| 设置（`shared` 作用域） | 设置（`device` 作用域）、播放队列 |
| 播放历史 | 搜索用的归一化列 |
| 星级评分 | 同步水位与同步日志 |
| 统计 | |

两端仍能对齐，靠的是两个**纯算法算出来的值**，不是存下来的数据：

| 值 | 怎么来 | 用途 |
| --- | --- | --- |
| `fingerprint` | 两端对同一段音频算出同一个值 | 文件身份：播放列表定位、评分对上号、播放历史回指曲目 |
| `work_key` | 两端对同一组标签算出同一个值 | 统计聚合：播放次数、总时长 |

曲库表因此没有 `updated_at` / `updated_by` / `deleted_at`，用户删歌就是物理 `DELETE`。见 [Why §3.1](Why.md#31-曲库不同步)、[Why §3.3](Why.md#33-没有墓碑)。

---

## 1. 三条通用规则

**规则一：同步的单位是「实体」，不是「行」。**
`playlists`、`playlist_items`、`settings`、`play_history`、`track_ratings`、`play_stats` 是实体，各有自己的 `uid` 或稳定键和同步字段，**逐条合并**。其中 `playlists` / `playlist_items` / `settings` 带 `deleted_at`，其余不带。

**曲库表（`artists` / `albums` / `tracks` / `track_files` / `track_artists` / `tracks_search`）不参与同步**（§0.1），既没有 `uid` 也没有同步字段，互相之间是普通外键关系。

**`playlist_items` 是逐条同步的实体**，不是"关系表，随列表整体替换"——整体替换做不了按条目删除的传播，也无法只拒绝同步进来的某一首歌。

**`order_key` 用稀疏整数（初始间隔 65536，插入取前后中值，间隙 < 2 时整表重排为 65536, 131072…，与 §1.5/§1.7 一致）。**播放列表插入/移动/重排在同一事务里同步更新受影响条目的 `updated_at` 和 `updated_by = 'local'` 及父 `playlists.updated_at`（队列 `play_queue` 无 `updated_at` 列，只改 `order_key`）。

**规则二：所有时间戳都是 Unix 毫秒（`INTEGER`）。**
不用 SQLite 的 `DATETIME` 文本，不用 ISO 8601 字符串。

**规则三：曲库表用自增 `INTEGER PRIMARY KEY` 作主键；同步实体额外有一个跨设备的稳定标识。**
同步实体带 `uid TEXT UNIQUE`（UUID），播放历史用 `uid`、评分用 `fingerprint`、统计用 `(stats_key, device_id)`、播放列表条目用 `uid` 并按 `ref_fingerprint` 去重。同步只认这些键。

---


设置项：

| 键 | 类型 | 默认 | 作用域 | 文案 |
| --- | --- | --- | --- | --- |
| `library.play_count_threshold` | 整数（百分比） | `50` | `shared` | 标题「听够多少算一次播放」，副标题「更改阈值不会改变以前的计数」 |


### 1.1 元信息与设备

```sql
CREATE TABLE devices (
    device_id    TEXT PRIMARY KEY,   -- UUID
    name         TEXT NOT NULL,      -- "xiyufe 的 PC"
    platform     TEXT NOT NULL,      -- 'windows' | 'android'
    last_sync_at INTEGER,            -- Unix ms，设备同步成功时，写当前时间到此处，并清空 last_error
    last_error   TEXT                -- 设备同步失败时，写失败的错误信息
);
```



## 二、智能播放列表：基于 `play_stats` 的聚合优化

放弃实时 JOIN 播放历史明细做聚合，改为复用已有的 `play_stats` 预聚合表 + `v_stats` 视图，性能提升显著且统计口径全局统一。

### 2.1 核心收益

- **量级差提速**：`play_history` 是明细（可到几十万行），`v_stats` 是作品级聚合（和曲目数同量级），查询速度提升一个数量级。
- **口径完全统一**：和全局统计、排行榜的计算规则一致，避免两处结果不一致。
- **天然跨设备**：`v_stats` 已合并多设备数据，和多端同步设计无缝对齐。

### 2.2 先更新 `v_stats` 视图

补充最近播放时间聚合，支撑 `last_played` 条件：

```
CREATE VIEW v_stats AS
SELECT 
    s.stats_key,
    SUM(s.play_count)          AS play_count,
    SUM(s.total_played_ms)     AS total_played_ms,
    MAX(s.last_played_at)      AS last_played_at
FROM play_stats s
LEFT JOIN stats_hidden h ON h.stats_key = s.stats_key
WHERE h.stats_key IS NULL  -- 排除已隐藏的条目
GROUP BY s.stats_key
HAVING SUM(total_played_ms) > 0
```

### 2.3 关联逻辑

曲目与统计数据通过 `stats_key` 对齐（`tracks.work_key` 恒非空，未知作品编码为 `未知\x1f`+指纹）：

```
关联条件：v_stats.stats_key = tracks.work_key
```

- 正常标签曲目：`work_key` 为 `artist`+`\x1f`+`title`，按作品聚合，跨版本、跨设备统计合并；
- 缺标签曲目：`work_key` 为 `未知`+`\x1f`+`fingerprint`，按文件指纹聚合，不同未知文件不会合并。

### 2.4 编译后 SQL 示例

以条件「流派是 Rock + 播放次数 < 3 + 90 天内未播放」为例：

```
SELECT t.id, t.title, t.title_sort, t.duration_ms
FROM tracks t
LEFT JOIN v_stats s 
  ON s.stats_key = t.work_key
WHERE 1=1
  -- 流派条件：用 EXISTS 半连接，避免多流派导致重复行
  AND EXISTS (
      SELECT 1 
      FROM track_genres tg
      JOIN genres g ON g.id = tg.genre_id
      WHERE tg.track_id = t.id
        AND g.normalized_name = :rock_normalized
  )
  -- 播放次数 < 3（含从未播放）
  AND COALESCE(s.play_count, 0) < 3
  -- 90天内未播放（从未播放也满足）
  AND (s.last_played_at IS NULL OR s.last_played_at < :ninety_days_ago_ts)
  AND t.has_local_file = 1
ORDER BY t.title_sort
LIMIT :limit OFFSET :offset;
```

### 2.5 边界处理

- **从未播放的曲目**：`LEFT JOIN` 无匹配，`COALESCE` 后 `play_count=0`、`last_played_at=NULL`，正确匹配 `play_count = 0`、`last_played = never` 等条件。
- **隐藏条目**：`v_stats` 已排除 `stats_hidden`，智能列表天然不包含隐藏作品，口径全局一致。
- **安全性不变**：所有字段、算子仍走白名单编译，值全部参数绑定，无 SQL 注入风险。

