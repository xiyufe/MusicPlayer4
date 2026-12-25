#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace core {

enum class PlayResult : int {
    Ok              = 0,   // 正常播完（回调/阻塞返回时）或启动成功（playFileAsync/playStreamAsync 同步返回值）
    InvalidArg      = 1,   // 空路径、空路径字符串或 StreamSource.read == nullptr
    DeviceInitFail  = 2,   // 音频输出设备或环形缓冲初始化失败
    DeviceStartFail = 3,   // 音频输出设备 ma_device_start 启动失败
    DecodeFail      = 4,   // 打开/解码器初始化失败、预缓冲无数据，或连续解码错误达阈值熔断（偶发坏包已跳过容错）
    AlreadyPlaying  = 5,   // 当前实例已有播放会话占用中
    Stopped         = 6,   // 被 stop() 打断（含预缓冲/暂停/尾部排空期间）
};

struct PlaybackFinishedInfo {
    PlayResult result;        // Ok / Stopped / DecodeFail / DeviceStartFail 等结束原因
    int64_t    played_ms;     // 实际累计交给声卡输出的播放时长（不因 seek 清零、pause 不涨；同步启动失败为 0）
    int64_t    duration_ms;   // 曲目总时长（ms）；容器未声明或为流估算时可能为估算值或 0
};

using PlaybackFinishedCallback = void(*)(const PlaybackFinishedInfo* info, void* userData);

// 阻塞版：启动播放并等到结束。
//   内部用会话自己的 condition_variable 等待完成（不持任何引擎锁，不轮询睡眠）。
//   启动失败 -> result = InvalidArg / AlreadyPlaying / DeviceInitFail / DeviceStartFail，played_ms = 0
//   正常播完 -> result = Ok
//   被 stop 打断（包括其他线程在 pause 状态下调用 stop） -> result = Stopped
//   解码失败 -> result = DecodeFail
PlaybackFinishedInfo playFile(const char* utf8Path);

// 异步版：在调用方线程完成音频设备与环形缓冲初始化后立即返回；
//   打开文件、约 0.2s 预缓冲（上限 3s）与解码播放全部在内部单 worker 线程执行。
//   返回值 = 同步启动结果（Ok / InvalidArg / AlreadyPlaying / DeviceInitFail）。
//   返回 Ok 时保证恰好触发一次 cb：info->result 为 Ok / Stopped / DecodeFail / DeviceStartFail；
//   返回非 Ok 时不触发 cb。
//   回调触发前槽位已释放，回调内可直接调用 playFile / playFileAsync / stop。
//   cb 可为 nullptr。
PlayResult playFileAsync(const char* utf8Path,
                         PlaybackFinishedCallback cb,
                         void* userData);

// 淡出停止（非阻塞，立即返回）：userStopped 立即生效（isPlaying 立即 false，pause/resume/seek 不再响应），
// 正在出声时按 FadeConfig 的 fadeMs/curve 平滑淡出到 0 后由音频回调置 stop，后台 worker 收尾并恰好回调一次
// result=Stopped；自然播完尾声/暂停中/预缓冲/seek 清 ring 中或 fadeMs==0 时不等静音，直接走硬停立即收尾。
// 若开启 CrossfadeConfig.enabled，则改用 crossfade.durationMs 做淡出（曲线仍取 FadeConfig.curve）。回调前槽位已释放。
void stop();

// 立即硬停（非阻塞）：不经过任何淡出淡入，直接置停止标志立即返回，由后台 worker 完成收尾并回调 Stopped。
// 适用于切歌硬切等不需要淡出余音的场景。
void stopImmediate();

// 暂停播放：isPlaying() 立即变为 false；声音按 FadeConfig（默认 200ms S 曲线）平滑淡出到 0，
// 淡出期间仍从 ring 读帧并推进 getPositionMs()/getPlayedMs()，降到精确 0 后才冻结位置与计数并输出纯静音。
// fadeMs 为 0 或预缓冲尚未完成时立即静音；淡出中途 seek 会取消剩余淡出并立即在新位置保持静音。
// 预缓冲未完成时也可调用，恢复后继续预缓冲并出声；音频设备不重启。
void pause();

// 从暂停恢复播放，并立即唤醒因 ring 满而阻塞的解码线程。
// 若配置了 fadeMs > 0，从当前包络增益平滑淡入回满音量（中途打断淡出时按剩余增益距离比例折算时长）。
void resume();

// 异步帧级精确定位：调用立即返回，由内部 worker 线程完成 seek 与重新预缓冲。
//   - 连续快速调用时最后一次生效；定位瞬间到重新预填完成前短暂输出静音，音频设备不重启
//     （不调用 ma_device_stop/start，因此不影响系统默认设备的热插拔自动续播）。
//   - 精度：向后找 <= positionMs 的关键帧解码，丢弃早于目标点的帧并对跨界帧做样本裁剪，
//     随后 getPositionMs() 以首个输出的精确帧时间戳为基准随实际消费推进。
//   - 失败不自杀：流不支持 seek 或 av_seek_frame 失败时，旧位置 ring 音频无缝续播，
//     会话不中断、不报 DecodeFail。
//   - positionMs 超过曲目时长时钳到末尾（自然播完回调 Ok）。
//   - 调用后 getPositionMs() 在定位生效前（通常几十毫秒）仍返回旧位置，生效后自动切换。
void seek(uint64_t positionMs);
// 当前播放位置（ms）：内容位置基准 + 基准后实际被声卡消费的帧数。
// 随 seek 重置为新目标基准，在 pause 期间保持不变；总时长已知时上限钳到 durationMs。
uint64_t getPositionMs();
uint64_t getDurationMs();

// isPlaying() 定义：「正在出声播放」= 会话存在、预缓冲已完成、未暂停、未收到 stop、
// 未发生解码错误且未播到尾部排空。
// 注意：预缓冲（starting）阶段和 pause 期间均返回 false。
bool isPlaying();

// 累积播放时长（ms）：实际交给声卡输出的 PCM 帧数换算值，不随 seek 清零，pause 期间不增长。
// 播放中返回实时值；播放结束后 session 释放，getPlayedMs() 返回 0（结束时的总值见回调 info->played_ms）。
int64_t getPlayedMs();

// ---------- 流式输入（为自定义来源 / 未来 Android SAF 预留） ----------
//
// 纯 C 回调流描述。不包含任何平台类型（不依赖 HANDLE / fd / JNI），
// 各平台壳层可用自己的文件句柄、内存缓冲或 SAF fd 实现这四个函数。
struct StreamSource {
    void* opaque;  // 调用方上下文指针，core 原样透传给下面四个回调

    // 读最多 size 字节到 buf：返回实际读取字节数（>0 且 <= size）；
    // 返回 0 表示到达 EOF；返回负数表示读取错误。
    // 应尽快返回，内部不要做无限重试，以便 stop() 及时打断。
    // 必填（为空时播放接口判 InvalidArg）。
    int64_t (*read)(void* opaque, uint8_t* buf, int64_t size);

    // 移动读位置：offset + whence，whence 取 <cstdio> 的 SEEK_SET / SEEK_CUR / SEEK_END。
    // 成功返回新的绝对字节偏移，失败/不支持返回负数。
    // 可为 nullptr：表示流不可 seek（如管道），此时也不应支持 seek() 定位。
    int64_t (*seek)(void* opaque, int64_t offset, int whence);

    // 返回流总字节数；不可知返回负数。可为 nullptr（等同于返回 -1）。
    int64_t (*size)(void* opaque);

    // 释放 opaque 资源。可为 nullptr（表示无需释放）。
    // 所有权契约（重要）：一旦把 StreamSource 传给 playStream / playStreamAsync，
    // 该资源所有权立即转移给 core——不论接口返回 Ok 还是非 Ok（含 InvalidArg、
    // AlreadyPlaying），core 都保证在关闭该流时把 close(opaque) 调用恰好一次
    // （close 为 nullptr 则不调用），随后不再触碰 opaque。调用方请勿再自行 close。
    void (*close)(void* opaque);
};

// 阻塞版流播放：从 StreamSource 自定义 AVIO 解码并播放直到结束（或外部 stop/pause/seek）。
// 返回规则与 playFile 完全一致；返回前本流已完成关闭（close(opaque) 恰好调用一次）。
// 若 source.seek == nullptr（不可 seek 管道流），播放期间调用 seek() 会被忽略且不中断当前播放。
PlaybackFinishedInfo playStream(StreamSource source);

// 异步版流播放：在调用方线程初始化音频设备后立即返回，打开流/探测格式/预缓冲/解码都在 worker 线程做。
//   - 同步返回 Ok：保证恰好回调一次 cb（info->result 为 Ok / Stopped / DecodeFail / DeviceStartFail；
//     例如流为空或格式无法识别时返回 Ok，后台打开失败回调 DecodeFail）。
//   - 同步返回非 Ok（source.read == nullptr 时为 InvalidArg；正在播放其他内容时为 AlreadyPlaying；
//     音频设备初始化失败时为 DeviceInitFail）：不触发 cb。
//   - 无论同步返回 Ok 还是非 Ok，core 都保证把 source.close(source.opaque) 调用恰好一次
//     （同步非 Ok 时在返回前调用；Ok 时在播放结束并断开流之后、触发 cb 之前调用）。调用方切勿自行 close。
//   - 回调触发前槽位已释放，回调内可直接调用 playFile / playStream / playStreamAsync 续播下一首。
PlayResult playStreamAsync(StreamSource source,
                           PlaybackFinishedCallback cb,
                           void* userData);

// ---------- 软件音量 ----------
// 单位：分贝（dB），范围 [-60.0f, 0.0f]。0 dB 为原始音量不衰减（默认值，线性增益精确为 1.0f），-60 dB 为静音（线性增益精确为 0.0f）。
// 越界截断：NaN、-inf 及低于下限的值归为 -60.0f，+inf 及高于上限的值归为 0.0f；getVolume 返回截断后的有限 dB 值。
// 内部将 dB 转为线性增益（10^(dB/20)），当前正在播放的曲目在音频回调块内做线性增益斜坡（防爆音）平滑生效，后续新曲目沿用该音量。
// 静音 -60.0f 仅将输出增益降为 0，播放进度、seek、自然播完回调照常推进。
// 线程安全，可在任意线程调用。
void setVolume(float volumeDb);
float getVolume();

// ---------- 均衡器（自写 RBJ biquad 多段 EQ，运行在音频回调内、软件音量斜坡之前） ----------

enum class EqBandType : int {
    Peaking   = 0,   // 峰值（bell）：在 freqHz 附近按 gainDb 提升/衰减
    LowShelf  = 1,   // 低架：低于 freqHz 的低频整体按 gainDb 调整
    HighShelf = 2,   // 高架：高于 freqHz 的高频整体按 gainDb 调整
    LowPass   = 3,   // 低通：滤除高于 freqHz 的成分（忽略 gainDb）
    HighPass  = 4,   // 高通：滤除低于 freqHz 的成分（忽略 gainDb）
};

struct EqBand {
    EqBandType type   = EqBandType::Peaking;
    double     freqHz = 1000.0;  // 频率，范围 [20, 20000] Hz；越界截断，NaN/inf 归默认 1000 Hz（计算系数时另做 Nyquist 保护）
    float      gainDb = 0.0f;    // 增益，范围 [-12, +12] dB；越界截断，NaN/inf 归 0 dB（LowPass/HighPass 忽略此字段）
    double     q      = 1.0;     // 品质因数 Q，范围 [0.3, 10.0]；越界截断，NaN/inf 归默认 1.0
};

struct EqConfig {
    bool     enabled     = false;  // 总开关；false 时完全旁路（含 preampDb），输出与不开启 EQ 逐位一致
    float    preampDb    = 0.0f;   // 前置增益，范围 [-24, 0] dB；越界截断，NaN/inf 归 0 dB（仅 enabled==true 且 bands 非空时生效）
    uint32_t crossfadeMs = 15;     // 新旧滤波器组交叉淡化时长，范围 [0, 500] ms；0 = 直接切换不做交叉淡化，越界截断；用本次 setEq 的值
    // 频段列表，默认 10 个 ISO 倍频程常用频点（Peaking, 0 dB, Q=1.0）；最多 64 段（超出截断），传空 vector 等价于旁路。
    // 段与段之间按数组顺序串联（cascade），不做并联；所有频段共用同一个 type/freqHz/gainDb/q 各自独立。
    std::vector<EqBand> bands = {
        {EqBandType::Peaking, 31.5,    0.0f, 1.0},
        {EqBandType::Peaking, 63.0,    0.0f, 1.0},
        {EqBandType::Peaking, 125.0,   0.0f, 1.0},
        {EqBandType::Peaking, 250.0,   0.0f, 1.0},
        {EqBandType::Peaking, 500.0,   0.0f, 1.0},
        {EqBandType::Peaking, 1000.0,  0.0f, 1.0},
        {EqBandType::Peaking, 2000.0,  0.0f, 1.0},
        {EqBandType::Peaking, 4000.0,  0.0f, 1.0},
        {EqBandType::Peaking, 8000.0,  0.0f, 1.0},
        {EqBandType::Peaking, 16000.0, 0.0f, 1.0},
    };
};

// 实时设置均衡器参数（对默认实例生效；空闲时设置保存为后续新播放会话的初始配置，后续每次新播放都沿用最近一次配置）。
// 播放中调用会在音频回调内按新配置的 crossfadeMs 把旧滤波器组输出平滑交叉淡化到新滤波器组输出，避免滤波器系数突变爆音；
// 段数可任意增删（包括 0 段或切到 enabled=false 旁路，均同样参与交叉淡化后无缝落到直通）。
// 不在回调线程做系数计算和内存分配：所有截断、biquad 系数预算与新状态分配都在调用 setEq 的本线程完成。
// 线程安全，可在任意线程调用；seek 清空 ring 重新预填时同步重置滤波器延迟状态 z1/z2（不会把淡出侧旧状态混回）。
void setEq(const EqConfig& cfg);

// 返回当前生效配置的快照（经范围截断后的值，与实际送入处理器的参数一致；getEq() 不受播放状态影响）。
EqConfig getEq();

// ---------- 播放淡入淡出与顺序式切歌交叉淡变 ----------

enum class FadeCurve : int {
    Smooth = 0,  // smoothstep S 曲线（t*t*(3-2t)），起点与终点斜率为 0，听感柔和
    Linear = 1,  // 纯线性增益斜坡
};

// A（pause/resume）+ B（stop 淡出）淡入淡出配置：控制线程只写原子请求，包络在音频回调单线程推进。
struct FadeConfig {
    uint32_t  fadeMs = 200;             // 统一淡出/淡入时长，范围 [0, 5000] ms；0 = 关闭淡出淡入（完全回退旧版硬切）
    FadeCurve curve  = FadeCurve::Smooth; // 包络曲线；非法枚举值截断为 Smooth
};

// 顺序式切歌交叉淡变（不重叠：旧歌淡出结束触发旧歌自己的 Stopped 回调后，由调用方在回调里调 playFileAsync 接下一首，
// core 回调前已释放槽位，回调内可直接调 playFileAsync）。
struct CrossfadeConfig {
    bool     enabled    = false;   // 是否开启切歌交叉淡变；false 时 stop()/开播完全沿用 FadeConfig 规则、无自动开播淡入
    uint32_t durationMs = 1500;    // 交叉时长（同时用于开启时的 stop() 淡出与新会话开播淡入），范围 [100, 10000] ms
};

// 线程安全；越界值自动截断（不报错）；播放中修改对下一次过渡生效（已在途的过渡保持其启动时参数，不被半途改时长打断）。
void setFadeConfig(const FadeConfig& cfg);
FadeConfig getFadeConfig();
void setCrossfadeConfig(const CrossfadeConfig& cfg);
CrossfadeConfig getCrossfadeConfig();

// ---------- 外部调参配置（默认实例参数封装） ----------
//
// 设计约定：
//   - 默认值与内核内置调参完全一致；全部字段带默认初始值，后续在末尾追加新字段不破坏已有调用方源码兼容。
//   - 以后新增「输出设备切换、淡出淡入、无间隙播放、播放增益、单声道、均衡器、混响」等特性组时，
//     同样建议按各自独立 struct + get/set 的方式扩展（参考本 TuningConfig 或独立 AudioEffectsConfig 等）。
//   - setTuning 对越界值按下方标注范围自动截断（与 setVolume 风格一致，不报错、不部分拒绝）。
//   - setTuning 线程安全，可在任意线程甚至播放回调内调用；绝不调用设备启停等重操作，音频回调不读取本配置。
struct TuningConfig {
    // 以下两项「下一首播放」才生效（ring 在开播同步阶段一次性分配，不支持播放中途热改容量）：
    int      ringBufferSeconds    = 2;     // ring 容量秒数，范围 [1, 30]
    uint32_t prebufferMs          = 200;   // 开播初始预缓冲毫秒数，范围 [20, 10000]，实际帧数另受 ring 容量 80% 上限保护

    // 以下各项在当前播放会话内即可生效（seekPrebufferMs 在下一次 seek() 时生效）：
    uint32_t seekPrebufferMs      = 200;   // seek 后重新预填毫秒数，范围 [20, 10000]，实际帧数不超过当前 ring 容量 80%
    uint32_t prebufferMaxWaitMs   = 3000;  // 预缓冲最长等待毫秒数，范围 [50, 60000]
    uint32_t cvTimeoutMs          = 50;    // 条件变量兜底超时毫秒数，范围 [10, 2000]（最小 10ms 防误设 0 导致忙等）
    int      maxConsecutiveErrors = 32;    // 连续解码错误熔断阈值，范围 [1, 100000]（1 表示一错即熔断）
    int      maxEagainRetries     = 16;    // 单包 EAGAIN 最大重试次数，范围 [1, 1000]
    uint32_t streamEagainWaitMs   = 5;     // 非阻塞流 EAGAIN 退避毫秒数，范围 [1, 500]
};

TuningConfig getTuning();
void setTuning(const TuningConfig& cfg);

// ---------- 当前输出与音源信息查询（只读快照） ----------

enum class SampleFormat : int {
    Unknown = 0,
    U8      = 1,
    S16     = 2,
    S24     = 3,
    S32     = 4,
    F32     = 5,
};

struct OutputInfo {
    bool         active           = false;  // 是否有活跃播放会话（含预缓冲/播放/暂停）；false 时其余数值字段为 0、字符串为空
    // 输出到声卡的实际 PCM 参数（会话同步初始化完成后即有效）：
    int          sampleRate       = 0;      // 输出采样率（Hz），当前通常为 48000
    int          channels         = 0;      // 输出声道数，当前通常为 2
    SampleFormat sampleFormat     = SampleFormat::Unknown;  // 输出样本格式（当前固定 F32）
    int64_t      outputBitrateBps = 0;      // 输出未压缩 PCM 码率（bps）= sampleRate × channels × 位深（F32 48k 立体声为 3072000）

    // 音源文件/流的编码信息（worker 完成 openDecoder 后一次性填充，此前为 0 / 空串）：
    int64_t      sourceBitrateBps = 0;      // 音源编码码率（bps，如 128 kbps 为 128000；未知为 0；WAV 为原始 PCM 码率）
    int          sourceSampleRate = 0;      // 音源原始采样率（Hz，重采样前）
    int          sourceChannels   = 0;      // 音源原始声道数（重采样前）
    std::string  sourceCodecName;           // 解码器名称（如 "mp3float"、"pcm_s16le"）
};

// 线程安全快照：返回当前默认实例的输出与音源信息；空闲（无会话）时 active=false 且数值清零。
OutputInfo getOutputInfo();

} // namespace core
