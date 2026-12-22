# 依赖清单

这份文档只回答「用了什么、怎么装进来、多大、什么许可」。**选型依据一律见 [Why.md §5](Why.md#5-依赖)。**

新增依赖的流程见 §5。**没写进 §1 表的依赖，不算被批准。**

## 1. 清单

### 1.1 Core 层

| 依赖 | 版本 | 许可证 | 用途 | 引入方式 |
| --- | --- | --- | --- | --- |
| **FFmpeg**（avformat/avcodec/avutil/swresample） | 9.x | LGPL-2.1+（`--disable-gpl`） | 解码全部格式 | vendored 音频专用构建，见 §2.1 |
| **miniaudio** | — | PD / MIT-0（二选一） | 音频设备封装 | vendor 单头文件 `third_party/miniaudio/` |
| **TagLib** | 2.3.2 | LGPL-2.1（双许可，取 LGPL 分支） | 读写元数据与封面 | Windows：pkg-config；Android：源码 vendor，见 §2.2 |
| **SQLite** | 3.54.1 | PD | 曲库 | Windows：pkg-config；Android：源码 vendor，见 §2.3 |
| **utf8proc** | 2.12.0 | MIT | NFC/NFKC 归一化、大小写折叠 | 源码 vendor `third_party/utf8proc/`，静态编进 core |
| **uchardet** | — | LGPL-2.1+（**不取 MPL-1.1**） | `.lrc` 编码探测 | 源码 vendor，未引入 |
| **nlohmann/json** | — | MIT | `smart_query`、设置、同步载荷 | 头部单文件，未引入 |
| **SHA-256** | — | PD | 曲目指纹 | 自写 `core/src/sha256.cpp`（FIPS 180-4） |

选择依据：[§5.9 解码](Why.md#59-解码用-ffmpeg不用封装)、[§5.10 设备](Why.md#510-音频设备用-miniaudio)、[§5.11 标签](Why.md#511-标签用-taglib)、[§5.12 SQLite](Why.md#512-曲库用-sqlite)、[§5.13 归一化/编码/JSON](Why.md#513-归一化编码探测json-各用一个小组件)、[§5.14 指纹](Why.md#514-指纹用-sha-256-而不是-xxhash--cityhash)。

**依赖只出现在 `core/src/`**，`core/include/mp3/` 下一行第三方 `#include` 都不许有（[Why §5.7](Why.md#57-第三方库只出现在-coresrc)）。

### 1.2 平台层

| 依赖 | 版本 | 许可证 | 用途 |
| --- | --- | --- | --- |
| **WASAPI** | 系统 API | — | Windows 音频输出。`OutputMode` 三档全靠它实现 |
| **AAudio** | 系统 API | — | Android 音频输出（8.0+）。OpenSL ES 作为兜底 |
| **Slint**（slint-cpp，C++ API） | 1.19.1 | GPL-3.0-only（三选一，项目取 GPL 路径） | Windows 端 UI。winit 后端 + software 渲染器，源码 vendor，见 §2.5 |
| **Corrosion** | 0.6.1 | MIT | 构建期工具：CMake 调 Cargo 构建 slint-cpp。仅构建期，不进发布产物 |
| **Media3**（只取 `media3-session`） | 1.11.1 | Apache-2.0 | Android 媒体会话。连带 `media3-common`/`media3-datasource`/`media3-database` |
| **Compose** + **Material 3** | — | Apache-2.0 | Android 端 UI |

### 1.3 明确不用

| 不用 | 选型依据 |
| --- | --- |
| Qt Multimedia | 见 [Why §5.17](Why.md#517-明确不用的几类) |
| libmpv / mpv 库 | 同上 |
| ICU | 同上 |
| Qt for Android | 同上 |
| Electron / Flutter / .NET MAUI | 同上 |
| Boost | 同上 |
| HuskarUI | 见 [Why §1.7](Why.md#17-不引入第三方-qml-组件库) |
| 图标库 | 见 [Why §5.3](Why.md#53-不引入图标库) |
| Qt 6 Quick（Windows 端 UI） | 已被 Slint 取代，见 [Why §5.21](Why.md#521-windows-界面用-slint-而不是-qt-quick) |

**图标一律从 Material Symbols 取，用哪个 vendor 哪个。** 路径本身就是 Material Icons 的官方路径，不是自己画的。落点：`apps/android/app/src/main/java/com/musicplayer3/ui/Glyphs.kt`（`ImageVector` 手写）、`apps/windows/qml/`（Qt 的 `Image`/`IconImage`）。

### 1.4 评估过但未引入

**HuskarUI**（0.7.0.1，MIT，单人维护）。否决依据见 [Why §1.7](Why.md#17-不引入第三方-qml-组件库)。三条实现层面的限制记在这里，供以后判断同类库时参考：

- `HusTreeView.checkedKeys` 把"显式勾选"与"半选"混进同一个集合，拿不到"用户显式勾了哪些节点"。Windows 设置页的树形控件需要的正是这个。
- `HusTableView` 的 `columnWidthProvider` 直接返回 `columns[i].width`，没有"填满剩余宽度"的策略。
- `HusProgress.percent` 是 0–100（不是 0–1）；环形直径由 `implicitHeight` 决定，显式 `width/height` 不生效。

**结论：借鉴其 token 结构，不引入代码。** 落点为 `apps/windows/qml/Theme.qml`。

## 2. 引入方式

### 2.1 FFmpeg：两份自编译构建

| 平台 | 前缀 | 产物 |
| --- | --- | --- |
| Windows | `third_party/ffmpeg-audio/win64/` | 4 个 DLL + import lib + 公开头文件 |
| Android arm64 | `third_party/ffmpeg-audio/android-arm64/` | 4 个 `.so` 在 `lib/arm64-v8a/` + 公开头文件 |

配置列表（两端同一份 `--enable-*`，见 [Why §5.15](Why.md#515-ffmpeg-必须自编译成音频专用版)）：

```text
--disable-everything --disable-autodetect --disable-programs --disable-doc
--disable-network --disable-avdevice --disable-avfilter --disable-swscale
--disable-debug --disable-x86asm --enable-small --enable-swresample
--enable-protocol=file
--enable-demuxer=mp3,flac,ogg,mov,aac,wav,aiff,ape,wv,asf,dsf,matroska,caf,w64,tta
--enable-decoder=mp3float,flac,vorbis,opus,aac,alac,ape,wavpack,wmav1,wmav2,wmapro,wmalossless,tta,dsd_lsbf,dsd_lsbf_planar,dsd_msbf,dsd_msbf_planar,pcm_*
--enable-parser=mpegaudio,flac,aac,vorbis,opus
```

Windows 额外：`--target-os=mingw32 --arch=x86_64 --enable-shared --disable-static`。
Android 额外：

```text
--target-os=android --arch=aarch64 --cpu=armv8-a --enable-cross-compile
--sysroot=$NDK/toolchains/llvm/prebuilt/windows-x86_64/sysroot
--cross-prefix=.../llvm-  --cc=.../aarch64-linux-android26-clang
--ar=llvm-ar --ranlib=llvm-ranlib --strip=llvm-strip --nm=llvm-nm
--extra-cflags="-fPIC -O3"  --extra-ldflags="-Wl,-z,max-page-size=16384"
```

**Android 头文件只装公开的那一套**（不是把源码树的 `.h` 全拷，那会带进 746 个内部头、11 MB）：只拷 Windows 版公开头文件集里的同名文件——`libavcodec` 25 个、`libavformat` 4 个、`libavutil` 103 个、`libswresample` 3 个，共 1.5 MB。

**Windows 两条查找路径，构建时二选一，不能同进程混用**（符号冲突、全局状态冲突）：

- 默认 `-DMP3_FFMPEG_ROOT=<prefix>`。根 `CMakeLists.txt` 在 `third_party/ffmpeg-audio/win64/lib` 存在时自动填它，所以默认配置就用自编译版，不用传参数。配置输出里有 `FFmpeg backend from MP3_FFMPEG_ROOT=...` 一行可核对。
- 备选 `-DMP3_USE_SYSTEM_FFMPEG=ON`，走 pkg-config。只在自编译版出问题时用。pkg-config 路的两个缺口与选择依据见 [Why §5.16](Why.md#516-windows-默认走-mp3_ffmpeg_rootpkg-config-只当备选)。

自带 `.pc` 也能用：`third_party/ffmpeg-audio/win64/lib/pkgconfig/*.pc` 里的 `prefix` 写死为编译时的安装前缀，而 Windows 版 pkg-config **默认开启 `--define-prefix`**，会按 `.pc` 文件自身位置反推 `prefix`，于是路径正确。显式传 `--dont-define-prefix` 才会拿到失效路径。

**CMake 侧的 Android 分支不能走 `find_library`**（见 [Why §5.15](Why.md#515-ffmpeg-必须自编译成音频专用版)）：直接 `set(MP3_AVFORMAT_LIB "${MP3_FFMPEG_LIB_DIR}/${ANDROID_ABI}/libavformat.so")` 并逐个 `EXISTS` 检查。

**Gradle 侧**（`apps/android/app/build.gradle.kts`）：

```kotlin
ndk { abiFilters += listOf("arm64-v8a") }
sourceSets["main"].jniLibs.srcDir(
    rootProject.file("../../third_party/ffmpeg-audio/android-arm64/lib"),
)
// arguments 里加
"-DMP3_FFMPEG_ROOT=${rootProject.projectDir}/../../third_party/ffmpeg-audio/android-arm64",
```

`abiFilters` 只剩 arm64：vendored FFmpeg 是 arm64 交叉构建，x86_64 切片链不上它，要加就得再编一份给模拟器用，而这个项目不用模拟器做测试。

`.gitignore` 里原有的 `*.so` 规则会吃掉这四个文件，所以照 Windows 的 `.dll` 写法补了 `!third_party/ffmpeg-audio/android-arm64/lib/*/*.so`。

**pkg-config 在 Android 上被显式关掉**：`core/CMakeLists.txt` 在 `if(ANDROID)` 分支里 `set(PkgConfig_FOUND FALSE)`。

### 2.2 TagLib

Windows 用 MSYS2 的 2.3.2，`pkg-config` 能找到。Android 不能：NDK 没有 pkg-config，仓库里也没有 TagLib，所以源码 vendor 进 `third_party/taglib/`（3.4 MB，含硬依赖 `3rdparty/utfcpp/`），在 `core/CMakeLists.txt` 里用 `add_subdirectory` 编成静态库 `libtag.a`，接进 `libmp3jni.so`。

### 2.3 SQLite

Windows 走 pkg-config（`core/CMakeLists.txt:342`、`:356`）。Android vendor 官方 amalgamation 进 `third_party/sqlite/`（`sqlite3.c` + `sqlite3.h`，版本 3.54.1，取自 `sqlite.org/download.html`）。

`core/CMakeLists.txt` 里它编成一个**独立的静态库 target** `mp3_sqlite`，不是直接塞进 `mp3_core`（它是 C，而 `mp3_core` 带 `-Wold-style-cast` 等 C++ 专用警告）：

```cmake
if(ANDROID AND EXISTS ${MP3_SQLITE_DIR}/sqlite3.c)
    add_library(mp3_sqlite STATIC ${MP3_SQLITE_DIR}/sqlite3.c)
    target_include_directories(mp3_sqlite PUBLIC ${MP3_SQLITE_DIR})
    target_compile_definitions(mp3_sqlite PRIVATE
        SQLITE_OMIT_LOAD_EXTENSION=1
        SQLITE_THREADSAFE=1
        SQLITE_DEFAULT_FOREIGN_KEYS=1
        SQLITE_OMIT_EXPLAIN=1
        SQLITE_OMIT_DESERIALIZE=1
        SQLITE_OMIT_GET_TABLE=1)
    target_compile_options(mp3_sqlite PRIVATE -w)
    set(MP3_HAVE_VENDORED_SQLITE ON)
endif()
```

`-w` 用于压掉 `sqlite3.c` 在自己的编译开关下的 16 条未使用变量类警告。哪些 omit 开关不能用，见 [Why §5.12](Why.md#512-曲库用-sqlite)。

### 2.4 utf8proc

源码 vendor `third_party/utf8proc/`，与 `mp3_sqlite` 同一处理：C 源码不与 C++ 专用警告混编。静态编进 core。

### 2.5 Slint

**状态：依赖准入已通过；Windows 前端迁移尚未开始，主工程当前仍链接 Qt 6 Quick。**

选型依据见 [Why §5.21](Why.md#521-windows-界面用-slint-而不是-qt-quick)。

**引入形态**（见 `TEST/slint-cpp-probe/` 探针工程）：

- 源码 vendor 到 `third_party/slint/`（slint 1.19.1）与 `third_party/corrosion/`（0.6.1，仅构建期）；Corrosion 先 `cmake --install` 到本地前缀，主工程 `CMAKE_PREFIX_PATH` 指向它，不走联网 `FetchContent`。
- Windows 工具链仍是 MSYS2 UCRT64 的 g++，构建增加 Rust（`x86_64-pc-windows-gnu` 目标，slint 1.19.1 要求 Rust ≥ 1.95）。CMake 生成器用 `MinGW Makefiles`；C++ 标准 C++20（slint 生成的 `private/slint_enums.h` 用 `std::u8string_view`）。
- 特性开关：`SLINT_FEATURE_BACKEND_WINIT=ON`、`SLINT_FEATURE_RENDERER_SOFTWARE=ON`，关闭 femtovg / skia / interpreter；`BUILD_SHARED_LIBS=ON`。**不启用 GPU 渲染器**。
- 界面用 `slint_target_sources(<target> <ui.slint>)` 生成 C++ 头（探针生成 127 KB）；控件模型用 `slint::VectorModel<T>`，由控制器直接填充。
- 发布产物需要 `slint_cpp.dll` 与 MinGW 运行库 `libgcc_s_seh-1.dll`、`libstdc++-6.dll`、`libwinpthread-1.dll`（后者与 FFmpeg 共用同一份）；全部放在 exe 旁即可启动。

**探针产物体积**（Release、strip，`TEST/slint-cpp-probe/build/`）：

| 产物 | 字节 |
| --- | --- |
| `slint_cpp.dll` | 29,599,270 B（28.2 MiB） |
| `slint_cpp_probe.exe` | 1,197,518 B（1.14 MiB） |
| `libstdc++-6.dll` | 2,659,194 B |
| `libgcc_s_seh-1.dll` | 150,025 B |
| `libwinpthread-1.dll` | 73,308 B |
| `slint-compiler.exe`（仅构建期） | 约 12.6 MB |

`slint_cpp.dll` 是发布体积的最大单项。首次构建约 9 分钟（Cargo 编译依赖 + slint-compiler），增量构建为秒级；构建期 crate 缓存约 1.69 GB，可清理。

**迁移期间的边界**：主工程只链接一套 UI 框架，不同时在同一个进程里加载 Qt Quick 与 Slint 两套事件循环；Qt 的 `qtbase`/`qtdeclarative`/`qt6-shadertools` 在迁移完成后从构建与 README 移除。

## 3. 体积预算

"短小精悍"是明确要求，下面是由此推出来的**硬约束**（[Why §5.20](Why.md#520-体积预算是硬约束)）：

| 目标 | 预算 | 现状 |
| --- | --- | --- |
| Android APK（发布签名） | ≤ 20 MB | **18,114,773 B（17.3 MiB）**，arm64 单 ABI |
| Android 装完占用 | ≤ 40 MB | — |
| Windows 安装包 | ≤ 40 MB | 约 30 MB（当前实现：Qt 动态链接 + 精简 FFmpeg） |
| Windows 装完占用 | ≤ 90 MB | — |

**迁移到 Slint 后的 Windows 体积（探针推算，非成品安装包）**：`slint_cpp.dll` 29,599,270 B + MinGW 运行库 2,882,527 B + 探针 exe 1,197,518 B + FFmpeg 四库 2,067,548 B = **35,746,863 B（约 34.1 MiB）未压缩**。不含真实应用代码与安装器开销；安装包 ≤ 40 MB 的预算维持，发布前按最终产物复测。若复测超限，优先评估 `slint_cpp.dll` 的构建裁剪项（未用特性、LTO）。

APK 的 17.3 MiB 构成：Compose dex 10.4 MB、`libmp3jni.so` 4.8 MB（Core、TagLib、SQLite、JNI 都在里面）、FFmpeg 四库 2.0 MB（§3.2）、资源与清单 0.75 MB。

**符号必须走 AGP 的 `ndk { debugSymbolLevel = "FULL" }`，单独产出 `native-debug-symbols.zip`。** `packaging.jniLibs.keepDebugSymbols` 是全局 packaging 选项，写在 `debug {}` 块里也会作用于 release；打开后未 strip 的 `libmp3jni.so` 是 38.3 MB，而进包的那一份只有 4.8 MB，差额全是 `.debug_*` 段。

### 3.1 Windows 端 FFmpeg 体积

四个 DLL（`third_party/ffmpeg-audio/win64/bin/`）：

| 文件 | 音频专用版 | MSYS2 完整版 |
| --- | --- | --- |
| `avcodec-63.dll` | 827,392 B | 21,433,835 B |
| `avformat-63.dll` | 551,936 B | 3,098,076 B |
| `avutil-61.dll` | 539,648 B | 1,305,845 B |
| `swresample-7.dll` | 75,264 B | 189,010 B |
| 合计 | **2,067,548 B** | 26,026,766 B |

运行期额外只依赖 `libwinpthread-1.dll`（73,308 B，随包携带）；`KERNEL32`、`bcrypt`、UCRT 的 `api-ms-win-crt-*` 是 Windows 10+ 自带。

### 3.2 Android 端 FFmpeg 体积

`third_party/ffmpeg-audio/android-arm64/lib/arm64-v8a/`：

| 文件 | 大小 |
| --- | --- |
| `libavcodec.so` | 822,872 B |
| `libavformat.so` | 539,184 B |
| `libavutil.so` | 573,728 B |
| `libswresample.so` | 77,200 B |
| 合计 | **2,012,984 B** |

`lib/<abi>/` 这一层不能省：AGP 的 `mergeDebugNativeLibs` 按 `jniLibs/<abi>/*.so` 认 ABI，平铺一层会报 `out extracted from path ...\libavcodec.so is not an ABI`。既然打包要这个形状，链接也直接用它，不另外维护副本。

## 4. 许可证

应用是 **GPL-3.0**（见仓库根 `LICENSE`）。

| 依赖许可证 | 与 GPL-3.0 组合 | 备注 |
| --- | --- | --- |
| 公有领域（SQLite、miniaudio 可选项、SHA-256 实现） | ✅ 无任何义务 | 最省心 |
| MIT / MIT-0 / BSD / zlib（utf8proc、nlohmann、miniaudio） | ✅ | 保留版权声明即可 |
| Apache-2.0（Media3、Compose、AndroidX） | ✅ | **与 GPLv2 不相容**，不能把项目的 GPL 版本降回 v2 |
| LGPL-2.1+（FFmpeg、TagLib） | ✅ | 静态链接时用"提供完整源码"满足重链接义务；动态链接更简单 |
| GPL-3.0-only（Slint 1.19.1） | ✅ | Slint 是 `GPL-3.0-only` OR `LicenseRef-Slint-Royalty-free-2.0` OR `LicenseRef-Slint-Software-3.0` 三选一；应用为 GPL-3.0-or-later，取 GPL-3.0-only 分支即可，随应用源码分发（[Why §5.19](Why.md#519-许可证与-gpl-30-的相容性)） |
| MIT（Corrosion 0.6.1） | ✅ | 构建期工具，不进发布产物 |
| MPL-2.0（TagLib 可选） | ✅ 有二级许可条款 | 取 LGPL 分支更省事 |
| **MPL-1.1**（uchardet 的可选项之一） | ❌ | uchardet 是三许可，**必须显式取 LGPL-2.1+ 分支** |
| GPL-2.0-only | ❌ | 直接排除 |

引入前先确认 `LICENSE` 文件里写的具体版本，不看 README 的徽章（[Why §5.19](Why.md#519-许可证与-gpl-30-的相容性)）。

## 5. 引入新依赖的流程

按这个顺序走，缺一步就别加：

1. **说清它解决什么问题**，以及不解决会怎样。
2. **填一张表**：许可证、最后提交时间、同类场景的使用者、退出成本。
3. **看它会不会出现在 `core/include/mp3/` 里**。会 → 设计一个自己的抽象接口，把库关在 `.cpp` 里。
4. **算体积**，对 §3 的预算做加减。
5. **在本文档 §1 加一行**，写明选型依据。**没写进这张表的依赖，不算被批准。**

## 6. 已知风险

| 风险 | 影响 | 应对 |
| --- | --- | --- |
| FFmpeg API 在 major 版本间变动 | 升级会编译失败，甚至行为变化 | 锁定 major 版本；升级前跑解码回归测试（各格式样本各一份） |
| uchardet 准确率有限（短文本尤其） | 极少数 `.lrc` 猜错编码、显示乱码 | 探测结果作为默认值，设置里允许用户手动指定编码覆盖 |
| Compose 与 AndroidX 版本强耦合 | Gradle 依赖对齐出问题 | 用 Gradle version catalog 集中管理，不散落各模块 |
| Slint 小版本间的 `.slint` 行为与生成代码差异 | Windows UI 升级后样式漂移或编译失败 | 锁定 1.19.1；升级前先跑构建与探针界面核对 |
| MinGW 从源码构建 slint-cpp 依赖 Rust | 缺 Rust / GNU 目标时构建失败；Ninja 在本机挂起 | 构建说明写死工具链与 `MinGW Makefiles`；CI/新机器按 §2.5 准备 |
| `slint_cpp.dll` 29.6 MB 占 Windows 发布体积大头 | 安装包 ≤ 40 MB 预算吃紧 | 发布前按 §3 复测；逐项评估构建裁剪与压缩 |
| Slint `std-widgets` 默认风格与 Material 3 不一致 | Windows 与 Android 视觉规格漂移 | 按 [Architecture.md](Architecture.md) §9 的集中规格自绘/主题化控件；不直接套默认外观 |
| Slint 生态在 Windows/Android 上较新，无障碍与原生对话框需自行补齐 | 屏幕阅读器、文件对话框等功能缺口 | 迁移阶段逐项检查；缺口在 [Todolist.md](Todolist.md) 登记 |
| 第三方库成为供应链风险（投毒、撤包） | 构建突然不可复现 | 关键依赖锁到 commit/tag，vendor 进 `third_party/` 的保留源码 |
| Android 上 `read_metadata()` 失败被当成致命错误 | 扫描「成功」但一首都没进库 | `LibraryStore::register_file()` 只把 `NotSupported` 降级为空元数据，其余错误照旧返回；扫描摘要里 `failed_files` 单独计数 |

## 7. 一张总表

| 名称 | 层 | 许可证 | 引入方式 | 是否已在仓库 |
| --- | --- | --- | --- | --- |
| FFmpeg | Core | LGPL-2.1+ | vendored 音频专用构建（win64 / arm64-v8a）；pkg-config 为备选 | **已引入** |
| miniaudio | Core | PD / MIT-0 | vendor 单头文件 | **已引入** |
| TagLib | Core | LGPL-2.1 | Windows：pkg-config；Android：源码 vendor | **已引入** |
| SQLite | Core | PD | Windows：pkg-config；Android：源码 vendor | **已引入** |
| utf8proc | Core | MIT | vendor 源码 | **已引入** |
| uchardet | Core | LGPL-2.1+ | vendor 源码 | 未引入 |
| nlohmann/json | Core | MIT | vendor 单头文件 | 未引入 |
| SHA-256 | Core | PD | 自己写 | **已实现** |
| Slint（slint-cpp） | App/UI（Windows） | GPL-3.0-only（三选一，取 GPL 路径） | 源码 vendor + Corrosion 从源码构建，动态链接 `slint_cpp.dll` | 探针已引入，主工程待迁 |
| Corrosion | 构建期 | MIT | CMake 模块本地安装 | 探针已引入，主工程待迁 |
| Media3 | App（Android） | Apache-2.0 | Gradle | **已引入** |
| Compose + Material3 | UI（Android） | Apache-2.0 | Gradle | **已引入** |
