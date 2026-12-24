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
    -- 统计聚合键 = 艺术家+标题 的签名
    work_key    TEXT    NOT NULL,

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
CREATE INDEX idx_tracks_workkey ON tracks(work_key) WHERE work_key IS NOT NULL;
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

缺失标记：曲库没有文件时兜底显示的行灰显；每次打开某个播放列表时，检查是否有缺失的曲目，有就拿 ref_fingerprint 找对应的 tracks.fingerprint ,匹配上就填上 track_id。

playlist_items 重新登记的时机是「条目从对端同步进来之后、首次显示之前」：命中就写入本机 `track_id`，不命中就留 NULL。

移除曲目时 `track_id` 置 NULL（`ON DELETE SET NULL`），条目退回 `ref_*` 显示并标缺失。

最差的情况，65536 的间隔最多只能插入16次，`order_key` 可能插不进去的处理：  
每次插入后检查间隙，检测到间隙 < 2 时，重排该 playlist 的所有 order_key（65536, 131072, 196608...），更新所有行的 `updated_at`。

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
    uid       TEXT    NOT NULL UNIQUE,    -- 条目稳定身份，侧表关联用
    order_key INTEGER NOT NULL,           -- 稀疏排序键，初始间隔 65536
    track_id  INTEGER REFERENCES tracks(id) ON DELETE SET NULL,
    origin    TEXT    NOT NULL CHECK (origin IN ('user','play_next','context','shuffle')),
    added_at  INTEGER NOT NULL
);
-- 队列顺序查询主索引
CREATE INDEX idx_play_queue_order ON play_queue(order_key ASC);

origin TEXT NOT NULL CHECK (origin IN ('user','play_next','context','shuffle'))
-- 侧表按队列条目的 uid 关联，不按 play_queue.id
CREATE TABLE play_queue_sources (
    entry_uid TEXT PRIMARY KEY REFERENCES play_queue(uid) ON DELETE CASCADE,
    path      TEXT NOT NULL          -- 绝对路径，本机唯一
);

-- 队列的少量标量状态。目前只有一项：当前播放到哪一条（按条目 uid 记）
CREATE TABLE play_queue_meta (
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL,
    position_ms INTEGER NOT NULL
);
```

播放队列的重排策略和播放列表一致。

`track_id` 为 NULL 表示"曲库没有这一首"，此时条目没有标签可读，界面显示文件名。

播放队列和播放列表一样不存标签。标签一律读 `tracks`，侧表只有路径。

`origin` 是支撑「插播歌曲用颜色区分」的字段——UI 不需要猜测某条是插播的，它直接读这个值。

| 值 | 谁写进去的 | 具体场景 | 播完之后 |
| --- | --- | --- | --- |
| `user` | 用户显式操作 | 「添加到队列」、整张专辑拖进队列、拖动排序后的行 | 留着；除非用户清空 |
| `play_next` | 用户点「下一首播放」 | 正在听 A，想让 B 紧跟着播，但不打乱后面已排好的顺序 | 用完即弃 |
| `context` | 系统自动续 | 双击专辑/列表第 3 首开始播，系统按原序补齐后面 | 留着；当前播放上下文换掉时整批撤掉 |
| `shuffle` | 系统生成 | 同一上下文开了随机，顺序由洗牌算法生成 | 留着；播完一轮触发重洗 |

`play_next` 插在当前播放行紧后面，不追加到末尾；`shuffle` 记的是"这一行的顺序来自洗牌结果"，关闭随机后那些行变回 `context`（或 `user`）。洗牌顺序直接存在队列行的 `position` 里，不需要额外的表。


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

    -- 统计聚合键，写入时按当时的标签算好并冻结。NULL 则认为这个文件没有标题标签，统计时归入「Unknown」
    work_key   TEXT,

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
CREATE INDEX idx_history_work  ON play_history(work_key, played_at DESC) WHERE work_key IS NOT NULL;
CREATE INDEX idx_history_sync  ON play_history(updated_at);
```

两种统计口径都从这两列算：`播放次数 = count(*) WHERE counted = 1`，`总听歌时长 = sum(played_ms)`。

> 计入播放次数的阈值默认为曲目时长的 50% 。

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

| 用途 | Unknown 算不算 |
| --- | --- |
| 总收听时长、总听歌次数 | 算，它们是真实发生的时间 |
| 总曲数 | 算，一首没名没姓的歌也是一首 |
| 「次数排行」列表 | 不算，榜单上出现 `01`、`Track 01` 三次毫无意义 |

汇总表读取：

| 条目 | SQL |
| --- | --- |
| 总收听时长 | `SELECT SUM(total_played_ms) FROM v_stats` |
| 总曲数 | `SELECT COUNT(*) FROM v_stats` |
| 次数排行 | `SELECT stats_key, play_count AS n FROM v_stats ORDER BY n DESC LIMIT ?` |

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

搜索输入时防抖约 200 ms。

再引入 FTS5 的时机是曲库超过 10 万首、或单次查询超过 30 ms；届时用 `unicode61` + 中文二元组分词，不用 trigram。


### 1.12 排序键：`sort_name`

排序：阿拉伯数字 → 英文 → 汉字（转换成拼音；逐字比较） → 其他语种或符号。

实现方式：给排序键加首字符前缀——数字 0、英文 1、中文 2、其他语种或符号 3。

拼音方案：自带一张小型汉字 → 拼音表，扫描时算出 `pinyin_key` 列，排序走这列。

其他语种或符号一律按 Unicode 码位排。

用存储列、不注册自定义 collation。

多音字按第一读音固定。

超出字典的汉字按原字符码位兜底？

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
| OGG / Opus | Vorbis comment 在第二个 page 的 packet 里；Opus 在 `OpusTags` | 跳过头部 packet（Vorbis 3 个 / Opus 2 个）之后的音频 packet 区间 | 遍历 page 链 |
| 其余 17 种扩展名 | 不做解析 | 整文件头尾 | 零 |

头部标签的剥法：读前 10 字节，`ID3` 魔数命中则标签长度 = 10 + syncsafe 长度（syncsafe：每字节只用低 7 位），若 flags 的第 4 位（`0x10`）置位则再加 10 字节 footer。

尾部标签的剥法（循环最多 8 次，允许叠加）： `TAG` 结尾 → 减 128 字节；`APETAGEX` 结尾 → 从 footer 的 size 字段减掉；两者可交替出现。

用 SHA-256，不用 xxHash / CityHash：四条依据按重要性排：①只在第一次见到文件时算，之后靠 `(file_size, file_mtime, fp_verified_at)` ；②碰撞后果不对称，两首不同的歌被合并是数据损坏而非显示错误；③自写 SHA-256 只有约 150 行、零依赖。

局限： ①同一首歌的 FLAC 版和 MP3 版指纹不同，会被当成两首歌（跨编码识别需要声学指纹，列入将来）；②文件中间音频数据的改动检测不到；③标签长度被改动但音频相同时指纹不变——这是有意的。

解析链：对端拿着 `ref_fingerprint` 来找，命中就绑定 `track_id`；没命中退回用 `(ref_fingerprint)` 做模糊匹配（时长容差 ±2 秒）；都不中，标记为「缺失」保留条目。

### 1.14 `work_key`：统计聚合键

```text
fingerprint  一首歌 = 一个文件身份。换版本 = 换指纹 = 新曲目。
             用途：文件去重、播放列表定位、评分、播放历史回指曲目

work_key     统计聚合键 = 归一化(艺术家) + 归一化(标题)
             换版本后 work_key 不变 → 统计接上
             用途：播放次数、总收听时长
```

归一化规则：

```text
work_key = artist_name + "\x1f" + title

artist_name = tracks.primary_artist_id 指向的 artists.name（主艺术家）
title       = tracks.title
```

用 `\x1f`（单元分隔符，ASCII 不可打印）分隔，不用空格，避免两段拼接后撞在一起。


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

### 1.16 编辑曲目标签

编辑的是音乐源文件，不是表中的数据，操作顺序是**读源文件标签 → 写源文件标签 → 更新库**。

不重算指纹。

要跟着更新的有 `tracks.file_size` / `file_mtime` 与 `track_files.fp_size` / `fp_mtime` / `fp_verified_at` / `work_key`。

写失败（文件只读、被占用、磁盘满等等）必须报错并保留源文件不动——宁可不改，也不能写坏文件。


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
2. 一次性把所有 track_files.present 置 0
↓
3. 对每个枚举到的文件：
    a. 路径已在库中？ → 比对 track_files 中的 size 和 mtime，都相同则直接通过；步骤 a 没通过则进入下一步 b
    b. 按剥标签指纹查 tracks：
            匹配到 → 挂到该曲目（这是同一首歌的另一份拷贝）
            没匹配到 → 新建 tracks 行，再插入 track_files 行
    ↓
    if(track_files.present = 1) {tracks.has_local_file = 1;} elseif{tracks.has_local_file = 0}
↓
4. 对还没算过指纹/标签的新文件，在后台逐步补齐（可随时中断）
```

步骤 1 和步骤 3 必须分开，这个分界也是 API 的分界。 步骤 1 只有 `stat`，3 秒就跑完，能给准确的"发现 N 个文件"进度；步骤 3 要读文件内容，慢得多。`LibraryScanner` 因此是三段：

| 接口 | 做的事 | 谁调 |
| --- | --- | --- |
| `scan(cancel, progress, out)` | 步骤 1–4 全跑 | Windows 与 Android 的默认路径 |
| `enumerate(cancel, progress, out_files, result)` | 只有步骤 1，`out_files` 是 `std::vector<ScannedFile>` | 想自己掌握枚举时 |
| `ingest(files, cancel, progress, out)` | 步骤 2–4，吃一份 `ScannedFile` 列表 | 枚举已在别处完成时 |

`ScannedFile` 只有五个字段：`path`、`folder`、`name`、`size`、`mtime_ms`。`scan()` 就是 `enumerate()` + `ingest()` 的串联，`core/tests/library_scanner_test.cpp` 的 `test_scan_equals_enumerate_then_ingest` 钉住两条路径结果一致且第二次 `scan()` 零变化。

步骤 3c 的指纹计算，只在"新文件"或"内容变了"时才发生。

扫描进度可中断：扫描在工作线程跑，播放不等待它；中途终止时已写入的行保留，下次从"还没算指纹的那些"继续。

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

编码按五级顺序探测：BOM → UTF-8 严格校验 → GB18030 → Shift-JIS → Latin-1 兜底。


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
| `track_ratings` | `fingerprint` |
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

星级评分存在独立的 `track_ratings` 表里（§2.14），键是 `fingerprint`。规则是**新覆盖旧**（last-write-wins），包括**清除评分**：

| 操作 | 结果 |
| --- | --- |
| PC 评 3 星（t=200） | 手机同步到 3 星 |
| 手机改 4 星（t=300） | PC 同步到 4 星 |
| PC 清除评分（t=400，写 `rating = 0`） | 手机也变成未评分 |

最后一条是关键：清除评分仍是一次**带时间戳的写**（`rating = 0`），所以它正常传播。**不要**把"值为空"实现成"不参与同步"。

**用 0 表示未评分，不用 `NULL`**，见 [Why §3.45](Why.md#345-评分用-0-而不是-null-表示未评分)：行不存在是"这台设备从没评过"，`rating = 0` 是"用户明确取消了评分"，必须传播。

**换版本会丢评分**：评分挂在 `fingerprint` 上，这是有意的设计。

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
| `track_ratings` | 星级评分 | 是 | 稳定键 `fingerprint`；曲库不同步但它必须同步 |
| `playlists` | 播放列表 | 是 | 稳定键 `uid` |
| `playlist_items` | 列表条目 | 是 | 逐条同步；`order_key` 稀疏排序；条目墓碑；只登记 `track_id` 不存标签 |
| `playlist_item_sources` | 条目的本机路径 | 否 | 设备私有侧表；不进合并、不参与墓碑 |
| `settings` | 设置 | 按 `scope` | `device` 的不走同步 |
| `play_queue` | 播放队列 | 否 | 设备本地；只登记 `track_id` 不存标签 |
| `play_queue_sources` | 队列条目的本机路径 | 否 | 设备私有侧表；按条目 `uid` 关联 |
| `play_queue_meta` | 队列的标量状态 | 否 | 目前只有 `current_uid` |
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

**`order_key` 用稀疏整数（间隔 1024）**，见 [Why §3.9](Why.md#39-稀疏-order_key)。**重排不得更新 `updated_at`。**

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

曲目与统计数据通过 `stats_key` 对齐，覆盖有 / 无 `work_key` 两种场景：

```
关联条件：v_stats.stats_key = COALESCE(tracks.work_key, tracks.fingerprint)
```

- 有 `work_key` 的曲目：按作品聚合，跨版本、跨设备统计合并；
- 无 `work_key` 的曲目：按指纹聚合，保证未识别曲目也能正确统计。

### 2.4 编译后 SQL 示例

以条件「流派是 Rock + 播放次数 < 3 + 90 天内未播放」为例：

```
SELECT t.id, t.title, t.title_sort, t.duration_ms
FROM tracks t
LEFT JOIN v_stats s 
  ON s.stats_key = COALESCE(t.work_key, t.fingerprint)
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

