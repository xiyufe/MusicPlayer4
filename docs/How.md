# 怎么做

全项目的实现索引。每条链到具体代码位置（`文件:行`）。理由一律见 [Why.md](Why.md)。

路径相对于本文档所在的 `docs/`。

---

## 1. 构建与运行

安装步骤与构建命令在 [README.md](../README.md)。这里只记从代码里才能看出来的事。

构建产物落点由 `CMakeLists.txt:22-24` 固定为 `bin/` 与 `lib/`。可选后端从 `core/CMakeLists.txt:188` 起逐块探测，每块置一个 `MP3_HAVE_<X>` 宏，源码据此在真实实现与「未编译进来」分支之间切换。

### 1.1 环境变量

| 变量 | 作用 | 位置 |
| --- | --- | --- |
| `MP3_FONT_ENGINE=freetype\|directwrite` | 选字体引擎，优先于设置键 | `apps/windows/main.cpp:47`、`:51` |
| `QT_QPA_PLATFORM` | 已含 `fontengine=` 时不覆盖 | `apps/windows/main.cpp:71`、`:78` |
| `MP3_MEM_REPORT` | 打印 QObject 计数（3 s / 20 s 两次） | `apps/windows/main.cpp:98`、`:206` |

---

## 2. 分层与目录

| 层 | 目录 | 职责 |
| --- | --- | --- |
| Core | `core/include/mp3/`、`core/src/` | 解码、输出、播放、曲库、扫描、统计。不依赖 Qt |
| Windows | `apps/windows/` | Qt Quick 前端 + 六个 `QAbstractItemModel` 桥 |
| Android | `apps/android/` | Kotlin + Compose + JNI 薄桥 |

Windows 前端的目标框架是 Slint（见 [Architecture.md](Architecture.md) §9、[Why.md](Why.md) §5.21）；迁移开始前 `apps/windows/` 的现有实现与下文 §8 仍是 Qt 6 Quick。

Core 公开头文件 17 个：`audio_format.h`、`audio_output.h`、`core.h`、`decoder.h`、`fingerprint.h`、`gain.h`、`library.h`、`library_folders.h`、`library_scanner.h`、`metadata.h`、`play_queue.h`、`play_queue_store.h`、`play_stats.h`、`player.h`、`playlist.h`、`settings.h`、`text_normalize.h`。

第三方依赖只出现在 `core/src/`（[Why.md §5.7](Why.md#57-第三方库只出现在-coresrc)）。

Core 内部的私有工具：`core/src/fs_util.h`（UTF-8 路径、`stat`、建目录）、`core/src/sqlite_util.h`（`Stmt` RAII 包装、错误映射）、`core/src/sha256.h`、`core/src/pinyin_data.h`。

---

## 3. 播放引擎

### 3.1 线程模型

三个线程 + 一个回调：

| 角色 | 入口 | 说明 |
| --- | --- | --- |
| 控制线程 | `core/src/player.cpp:410` `close()`、`:449` `play()`、`:477` `pause()`、`:490` `seek()` | 调用方线程 |
| 解码线程 | `core/src/player.cpp:712` `decode_loop()` | 环满时等待 |
| 音频回调 | `core/src/player.cpp:769` `render()` | 后端在实时线程调用 |
| 设备监听 | `core/src/backend/miniaudio/ma_output.cpp:123` `EndpointWatcher` | `IMMNotificationClient` |

状态用原子变量：`running_`、`playing_`、`seek_pending_`、`eof_`、`playhead_`。

### 3.2 环形缓冲

`FrameRing` — `core/src/player.cpp:28`：

- `write()` — `:60`，部分写语义，返回实际写入帧数
- `read()` — `:84`，CAS 推进读指针

carry 缓冲：`flush_carry()` — `:628` 保存没进环的尾巴，`read_once_into_ring()` — `:646` 每次写入前先补完。丢帧根因见 [Why.md §8.2](Why.md#82-排查先量最粗的指标)。

### 3.3 解码线程主循环

`decode_loop()` — `core/src/player.cpp:712`：

1. `seek_pending_` 置位时执行 seek（`:715`）
2. 环满时等待
3. EOF 且 carry 已清空 → 标记结束（`:745`）
4. 否则 `read_once_into_ring()`

### 3.4 音频回调

`render()` — `core/src/player.cpp:769`：

1. 静音或音量为 0 → 直接 `memset`（`:776`）
2. `ring_.read()` 取帧，不足部分补静音并记 underrun（`:788`）
3. 音量变化时 `apply_gain_ramp()`（`:801`）

实时线程内不做分配、不加锁。

### 3.5 设备变化恢复

`handle_device_change()` — `core/src/player.cpp:550` → `recover_device()` — `:579`：重建输出流并 seek 回原位置。监听源在 `core/src/backend/miniaudio/ma_output.cpp`：

- `OnDeviceRemoved` — `:269`
- `OnDefaultDeviceChanged` — `:275`
- `can_detect_device_changes()` — `:883`

### 3.6 音量

`apply_gain_ramp()` — `core/include/mp3/gain.h:41`、`apply_gain()` — `:48`，实现 `core/src/gain.cpp`。四种采样格式 × 两端饱和。U8 静音值 128，`s32` 用 double 计算，见 [Why.md §2.7](Why.md#27-音量变化要渐变)。

### 3.7 输出后端

`create_audio_output()` — `core/src/audio_output.cpp:224` 按 `OutputBackend` 分派：

- `NullOutput` — `core/src/audio_output.cpp:39`，按墙钟节奏渲染，无设备
- miniaudio — `core/src/backend/miniaudio/ma_output.cpp`，`OutputMode` 分 Shared / Exclusive / BitPerfect，分派在 `:698`、`:709`、`:719`、`:737`

### 3.8 解码后端

`create_decoder()` — `core/src/decoder.cpp:50`、`create_decoder_fd()` — `:65` → `core/src/backend/ffmpeg/ffmpeg_decoder.cpp`。fd 路径在 `:350` `open_fd()`，用 `dup()` 包自定义 `AVIOContext`（`:83`/`:94` 的 `mp3_dup_fd`、`:379` 的 `avio_alloc_context`）。

格式判定：

- `is_extension_supported()` — `core/src/decoder.cpp:87`，只比字符串
- `is_file_supported()` — `:198`，读前 16 字节（`:215`）按签名分派（`classify_head()`，`:182`），签名未知时回落到扩展名（`:228`）

---

## 4. 曲库

### 4.1 表结构

全部 DDL 在 `core/src/library_schema.h`：

| 表 | 行 |
| --- | --- |
| `artists` | `:36` |
| `albums` | `:46` |
| `tracks` | `:60` |
| `track_files` | `:93` |
| `track_artists` | `:114` |
| `tracks_search` | `:122` |
| `track_ratings` | `:134` |
| `meta` | `:146` |
| `settings` | `:158` |
| `library_folders` | `:176` |
| `play_history` | `:196` |
| `play_stats` | `:227` |
| `stats_hidden` | `:249` |
| `v_stats` | `:269` |

字段语义见 [DataModel.md](DataModel.md)。

### 4.2 注册一个文件

`LibraryStore::register_file()` — `core/src/library.cpp:559`：

1. 直接查 `track_files.file_path`（`:573`，内联 SELECT，不经 `find_track_by_path()`）→ 命中即返回，不碰磁盘
2. 未命中：`stat`（`:587`）→ 算指纹 `compute_fingerprint()`（`core/src/fingerprint.cpp:512`）→ 读标签 `read_metadata()`（`core/src/metadata.cpp:23`）→ 归一化 `normalize_name()` / `make_work_key()`（`core/src/text_normalize.cpp:139`、`:175`）
3. `BEGIN IMMEDIATE`（`:631`）后建 `artists` / `albums` / `tracks` / `track_files` 行

标签后端缺失（`ErrorCode::NotSupported`）不算失败，按无标签文件处理（`:598-607`）。

### 4.3 浏览查询

| 查询 | 位置 |
| --- | --- |
| 左侧分类列表 | `LibraryStore::load_groups()` — `core/src/library.cpp:991` |
| 文件夹子层 | `load_subfolders()` — `:1167` |
| 文件夹根 | `load_folder_roots()` — `:1210` |
| 文件夹计数 | `folder_summary()` — `:1263` |
| 分页曲目 | `query_tracks()` — `:1273` |
| 单曲 | `load_track()` — `:934` |
| 批量 | `load_tracks()` — `:952` |
| 按指纹 | `find_track_by_fingerprint()` — `:916` |
| 总数 | `track_count()` — `:977` |
| 星级 | `set_track_rating()` — `:1349` |
| 删除 | `delete_tracks()` — `:1393` |
| 清空 | `clear_library()` — `:853`（`VACUUM` 在事务外，`:895`） |

分页用 `LIMIT/OFFSET`，COUNT 与取页共用同一段 `WHERE`（`:1286-1290`），每种排序尾部追加 `t.id ASC`（`:1322`），见 [DataModel.md](DataModel.md) §6.6。

### 4.4 指纹

`compute_fingerprint()` — `core/src/fingerprint.cpp:512`：

1. `locate_audio_range()` — `:390` 跳过容器头尾标签：ID3v2（`:66`）、ID3v1 / Lyrics3v2 / APE（`strip_tail_tags()`，`:83`）
2. 按容器分派：FLAC（`:168`）、MP4（`:196`）、Ogg（`:344`）
3. 取音频段首尾各一窗口做 SHA-256（`core/src/sha256.cpp`）

### 4.5 扫描

`LibraryScanner` — `core/src/library_scanner.cpp`：

| 阶段 | 入口 | 说明 |
| --- | --- | --- |
| 1 枚举 | `enumerate()` — `:133` | `stat()` 每文件，不写库 |
| 2 对账 | `ingest()` — `:279`，第二阶段自 `:299` | 单事务：全部标 absent → 按路径恢复 → 按 (size, mtime) 认重命名（`:388` 起，实际 UPDATE 在 `:403-417`） |
| 3 注册 | 同 `ingest()`，自 `:445` | 新文件走 `register_file()`（`:455` 起） |
| 4 刷新 | 同 `ingest()`，`:483` | 一条 UPDATE 刷 `tracks.has_local_file` |

`scan()` — `:499` 依次调用枚举与对账。取消语义：枚举期取消 → 库不变（`:513`）；注册期取消 → 已写行保留。

### 4.6 文件夹三态

`LibraryFolderRules` / `LibraryFolderStore` — `core/src/library_folders.cpp`：

- `normalize_folder_path()` — `core/include/mp3/library_folders.h:55`
- `folder_path_key()` — `:64`，ASCII 小写
- `folder_is_descendant()` — `:67`
- `set_checked()` — `core/src/library_folders.cpp:222`：先收集再删除其下所有显式节点（`:243-265`），再按大小写不敏感 upsert

未编译 SQLite 时同名方法是返回 `NotSupported` 的桩（`:414`）。

### 4.7 文本归一化

`core/src/text_normalize.cpp`：

| 函数 | 行 | 用途 |
| --- | --- | --- |
| `normalize_name()` | `:139` | `name_norm` / `title_norm` |
| `make_work_key()` | `:175` | `tracks.work_key` |
| `make_pinyin_key()` | `:199` | `pinyin_key` |
| `has_han_characters()` | `:224` | 纯 ASCII 名不存拼音键 |

拼音表是生成数据：`core/src/pinyin_data.cpp`（1415 行）。分组排序键的选择在 `core/src/library.cpp:1109-1115`。

---

## 5. 播放列表与队列

### 5.1 播放列表

`PlaylistStore` — `core/src/playlist.cpp`：

| 操作 | 行 |
| --- | --- |
| `list_playlists()` | `:505` |
| `create_playlist()` | `:535` |
| `rename_playlist()` | `:560` |
| `delete_playlist()` | `:585` |
| `list_items()` | `:610` |
| `add_item()` | `:670` |
| `add_items()` | `:766`（批量判重） |
| `remove_item()` | `:903` |
| `move_item()` | `:931` |

顺序键 `order_key`，索引 `idx_items_playlist`（`:89`）。移动逻辑：中点插入（`:991-997`），相邻键差小于 2 才整表重编号（`:1000`）。

### 5.2 播放队列（内存）

`PlayQueue` — `core/include/mp3/play_queue.h:96`，实现 `core/src/play_queue.cpp`。`order_` 是 `items_` 的排列；`reshuffle()` — `:159` 只重排 `order_`，并把当前曲钉在最前（`:166-181`）；`advance_round()` — `:185` 在一轮结束后重新洗牌。

### 5.3 播放队列（持久化）

`PlayQueueStore` — `core/include/mp3/play_queue_store.h:50`，实现 `core/src/play_queue_store.cpp`。`save()` — `:397` 单事务整体重写（`BEGIN IMMEDIATE` 在 `:404`）；`load()` — `:277` 对无 `track_id` 的旧行按路径补注册（`:321`、`:368`）。

---

## 6. 统计

`PlayStatsStore` — `core/include/mp3/play_stats.h:134`，实现 `core/src/play_stats.cpp`：

| 操作 | 行 |
| --- | --- |
| `record_play()` | `:239` |
| `load_history()` | `:384` |
| `load_calendar()` | `:427` |
| `totals()` | `:453` |
| `top_played()` | `:471` |
| `hide_from_stats()` | `:503` |
| `delete_history_entry()` | `:530` |

`local_day()` 注册为 SQLite 函数（`:195`），实现 `local_day_of()`（`:121`）走真实时区转换。

---

## 7. 设置

`SettingsStore` — `core/include/mp3/settings.h:36`，实现 `core/src/settings.cpp`。值以 JSON 标量存 TEXT 列，字符串走 `decode_json_string()`（`:128`）。`meta.device_id` 由本 store 铸造（`:229-252`），接口在 `core/include/mp3/settings.h:53`。

Windows 端的偏好另有一半走 `QSettings`（窗口几何），见 §8.4。

---

## 8. Windows 前端

### 8.1 启动顺序

`apps/windows/main.cpp`：

1. `claim_single_instance()` — `:136`（实现 `apps/windows/single_instance.cpp:163`）
2. `configure_font_engine()` — `:142`，必须在 `QGuiApplication` 之前
3. `QQuickStyle::setStyle("Material")` + Dense 变体 — `:154`、`:155`
4. 注册 `CoverProvider`（`:164`、`:165`）、`PlayerController`（`:168`）、`PlaylistController`（`:176`）、`LibraryController`（`:186`）
5. 加载 `qrc:/qt/qml/MusicPlayer3/qml/Main.qml`（`:189`）

### 8.2 控制器

| 类 | 文件 | 职责 |
| --- | --- | --- |
| `PlayerController` | `apps/windows/player_controller.h:39` | 播放、队列、标签、播放记录 |
| `PlaylistController` | `apps/windows/playlist_controller.h:91` | 两个列表模型 |
| `LibraryController` | `apps/windows/library_controller.h:197` | 文件夹树、扫描、浏览、三个模型 |

`PlayerController::poll()` — `apps/windows/player_controller.cpp:894`，由 QML `Timer` 驱动。

六个模型类：`LibraryFolderTreeModel`（`library_controller.h:54`，`QAbstractItemModel`）、`LibraryGroupModel`（`:117`）、`LibraryTrackModel`（`:146`）、`PlaylistListModel`（`playlist_controller.h:36`）、`PlaylistItemModel`（`:60`）、`QueueListModel`（`queue_model.h:31`）。

### 8.3 播放会话与记录

`startPlaySession()` — `apps/windows/player_controller.cpp:453`；`finishPlaySession()` — `:471`，在曲目停止时算 `played_ms` 并交 `record_play()`。

### 8.4 持久化

| 数据 | 去处 |
| --- | --- |
| 播放列表、队列、曲库、统计、设置 | 一个 `playlists.db`，路径由 `resolve_storage_path()` 决定（`apps/windows/app_storage.cpp:33`） |
| 音量、循环档位、随机开关 | `PlayerController::saveSettings()` — `apps/windows/player_controller.cpp:1057` |
| 窗口几何 | QML `Settings { category: "window" }`，`apps/windows/qml/Main.qml:44-46` |

数据库文件名常量在三处各写一遍，值相同：`library_controller.cpp:39`、`player_controller.cpp:47`、`playlist_controller.cpp:21`。落点先试 `QStandardPaths::AppDataLocation`（`app_storage.cpp:35`），不可写才回退到可执行文件旁的 `data/`（`:47-51`）。

### 8.5 QML 页面

| 文件 | 职责 |
| --- | --- |
| `apps/windows/qml/Main.qml` | 窗口、页面切换、错误横幅、快捷键 |
| `apps/windows/qml/LibraryNav.qml` | 左栏 |
| `apps/windows/qml/TrackTable.qml` | 曲目表 |
| `apps/windows/qml/GroupTree.qml` | 分组浏览 |
| `apps/windows/qml/FolderHierarchy.qml` | 文件层次结构 |
| `apps/windows/qml/NowPlayingBar.qml` | 底栏播放控件 |
| `apps/windows/qml/SeekSlider.qml` | 进度条（拖拽中屏蔽位置回写） |
| `apps/windows/qml/PlaylistPanel.qml` | 播放列表页 |
| `apps/windows/qml/QueuePanel.qml` | 播放队列页 |
| `apps/windows/qml/RecentPlays.qml` | 播放历史页 |
| `apps/windows/qml/StatsPage.qml` | 统计页 |
| `apps/windows/qml/SettingsPage.qml` | 设置页 |
| `apps/windows/qml/SettingsRow.qml` | 设置行（标题 + 说明 + 控件） |
| `apps/windows/qml/Theme.qml` | 设计 token 唯一来源 |

布局与尺寸见 [WindowsUI.md](WindowsUI.md)。

### 8.6 封面

`CoverProvider` — `apps/windows/cover_provider.h:30`，实现 `apps/windows/cover_provider.cpp`，注册为 `image://cover/`（`main.cpp:165`）。URL 里带 `coverRevision()` 做缓存失效（`apps/windows/player_controller.cpp:241`）。

---

## 9. Android 前端

### 9.1 进程内结构

| 类 | 文件 | 职责 |
| --- | --- | --- |
| `MainActivity` | `apps/android/app/src/main/java/com/musicplayer3/MainActivity.kt` | 入口，edge-to-edge |
| `AppShell` | `.../ui/AppShell.kt` | 四个入口导航 + 迷你播放器 |
| `CorePlayer` | `.../audio/CorePlayer.kt:60` | `SimpleBasePlayer`，把 Media3 调用转给 C++ |
| `PlaybackService` | `.../audio/PlaybackService.kt:31` | `MediaSessionService` + 前台服务 |
| `PlaybackConnection` | `.../ui/PlaybackConnection.kt` | UI 与服务连接 |
| `LibraryRepository` | `.../audio/LibraryRepository.kt` | 曲库查询 |

### 9.2 JNI 桥

`apps/android/app/src/main/cpp/jni_bridge.cpp`，53 个 `Java_com_musicplayer3_audio_NativeBridge_*` 定义，分五组：

| 组 | 范围 | 个数 |
| --- | --- | --- |
| 播放器 | `:223`–`:405` | 17 |
| 曲库与扫描 | `:608`–`:1187` | 17 |
| 播放列表与队列 | `:1231`–`:1504` | 9 |
| 统计 | `:1571`–`:1826` | 9 |
| 按指纹取曲目 | `:1854` | 1 |

### 9.3 后台播放

`PlaybackService` 持前台服务类型 `mediaPlayback`（`apps/android/app/src/main/AndroidManifest.xml:82`）；`CorePlayer` 用 `PositionSupplier`（`CorePlayer.kt:615`）外推位置，由 50 ms ticker（`:624-628`，常量 `TICK_INTERVAL_MS` 在 `:736`）驱动 `nativePoll`。

### 9.4 文件访问

`Decoder::open_fd` 的基类默认实现只报不支持（`core/src/decoder.cpp:42`），真实实现在 `core/src/backend/ffmpeg/ffmpeg_decoder.cpp:350`；`Player::open_fd` 在 `core/src/player.cpp:286`。App 侧走 `ContentResolver.openFileDescriptor`，不拷文件。

---

## 10. 测试

`core/tests/`，13 个可执行文件，`ctest` 驱动（`core/tests/CMakeLists.txt`）：

| 测试 | 文件 | 覆盖 |
| --- | --- | --- |
| `core.smoke` | `smoke_test.cpp` | 接口冒烟 |
| `core.decoder` | `decoder_test.cpp` | 解码正确性、seek |
| `core.output` | `output_test.cpp` | 后端接口 |
| `core.metadata` | `metadata_test.cpp` | 标签与封面 |
| `core.gain` | `gain_test.cpp` | 四种格式增益与饱和 |
| `core.queue` | `play_queue_test.cpp` | 顺序、洗牌、循环 |
| `core.playback` | `playback_test.cpp` | 墙钟 vs 内容长度 |
| `core.playlist` | `playlist_test.cpp` | 列表 CRUD、排序 |
| `core.queue_store` | `play_queue_store_test.cpp` | 队列存取 |
| `core.text` | `text_test.cpp` | 归一化、work_key、拼音 |
| `core.library` | `library_test.cpp` | 注册、查询、评分 |
| `core.library_scanner` | `library_scanner_test.cpp` | 枚举、对账、重命名 |
| `core.play_stats` | `play_stats_test.cpp` | 记录、日历、总量 |

测试素材由 `test_wav.h`、`test_flac.h`、`test_file.h` 现场生成，不落仓库。
