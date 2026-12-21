/**
 * @file ffmpeg_video_engine.h
 * @brief FFmpeg 自研播放引擎：demux/decode 线程、精确 seek、系统时钟节奏
 * @author Huang Jingyun, Liu xinghua, Huang Wenhua
 * @date 2026-07-25
 * @version 1.0
 *
 * Copyright 2026 Huang Jingyun/Liu xinghua/Huang Wenhua. All rights reserved.
 * Licensed under the Apache License, Version 2.0
 *
 * 设计要点：
 * - 单一工作线程完成 demux+decode+pace，命令（play/pause/stop/seek）经锁队列下发；
 * - position 一律为相对毫秒（PTS - start_time），UI 语义与 VLC 引擎一致；
 * - seek 后从关键帧解码并丢弃非目标帧，保证精确落点、无"弹回"；
 * - 暂停态 seek 通过 m_stepOnce 单帧显示刷新画面，无需 VLC 式 play/pause hack；
 * - 帧生产受时钟节奏自然限流，frameReady 跨线程 QueuedConnection 交付。
 */
#pragma once

#include "ivideo_engine.h"
#include "domain/audio_denoise.h"   // P-54b 播放降噪流式处理器
#include <QThread>
#include <QMutex>
#include <QWaitCondition>
#include <QElapsedTimer>
#include <QMap>
#include <QVector>
#include <QImage>
#include <QAudioFormat>
#include <atomic>
#include <memory>

class QFile;

struct AVFormatContext;
struct AVCodecContext;
struct SwsContext;
struct SwrContext;
struct AVPacket;
struct AVFrame;
struct AVBufferRef;
// 注：AVSampleFormat 是 C 枚举，**不能**在本头前向声明：
//  - `enum AVSampleFormat : int;` + FFmpeg 头的普通定义 → Clang 硬错
//    "enumeration previously declared with fixed underlying type"
//  - `enum AVSampleFormat;`（无底层类型）→ 非标准 C++，Clang/macOS 硬错
//    "ISO C++ forbids forward references to 'enum' types"（MSVC/Windows Clang 宽松放过）
// 因此本头不引 FFmpeg 头，改用 int 存枚举值（见 m_outSampleFmt），
// 仅在 .cpp（含真实 FFmpeg 头）处 static_cast 使用。
class QAudioSink;
class QIODevice;

class FfmpegVideoEngine : public IVideoEngine
{
    Q_OBJECT

public:
    explicit FfmpegVideoEngine(QObject *parent = nullptr);
    ~FfmpegVideoEngine() override;

    bool load(const QString &filePath) override;
    void play() override;
    void playAt(qint64 timeMs) override;
    void pause() override;
    void stop() override;
    void unload() override;
    void seek(qint64 timeMs) override;

    qint64 position() const override;
    qint64 duration() const override;
    PlaybackState state() const override;

    int videoWidth() const override;
    int videoHeight() const override;

    float fps() const override;
    int volume() const override;
    void setVolume(int vol) override;
    void setRate(float rate) override;
    /// P-54b 播放音频降噪（谱门控流式 DSP）：开关/强度原子写入，
    /// 工作线程在下个音频帧生效；scrub 片段音频旁路。
    void setPlaybackDenoise(bool on, double strength) override;
    float rate() const override;
    bool supportsRateAudio() const override { return true; }  // v1.1：倍速变速音频（音调随速度变化）
    /// 启用/禁用硬件解码（下次 load 生效；失败自动回退软解）
    void setHardwareDecode(bool enabled) { m_hwDecodeEnabled = enabled; }
    /// 诊断/测试用：当前是否实际处于硬解路径
    bool hardwareDecodeActive() const { return m_hwActive.load(); }

    // --- D3D11 适配器选择 ---
    struct D3D11AdapterInfo {
        int index;              // DXGI 枚举索引（传给 av_hwdevice_ctx_create）
        QString name;           // 适配器描述名
        qint64 dedicatedVramMB; // 专用显存（核显通常为 0 或很小）
    };
    /// 枚举本机可用 D3D11 适配器（跳过 WARP 软适配器）
    static QVector<D3D11AdapterInfo> availableAdapters();
    /// 选择硬解适配器：-1=自动（偏好独显），>=0=指定 DXGI 索引（下次 load 生效）
    void setHardwareAdapter(int index) { m_hwAdapterIndex = index; }
    /// 诊断/测试用：当前实际使用的适配器名（软解为空）
    QString hardwareAdapterName() const override { return m_hwAdapterName; }

    /// 拖拽模式：拖拽中 seek 只写原子追逐目标（worker scrub 循环连续解码追赶）；
    /// 松手走一次性精确 seek
    void setScrubMode(bool on) override {
        m_scrubMode = on;
        m_scrubTargetMs = -1;
        if (!on)
            m_scrubAudioTarget = -1;   // 退出拖拽：清除片段音频布防状态
        m_chaseDecodePosMs = -1;
        m_chaseSeekTargetMs = -1;
        m_cmdCond.wakeAll();   // 唤醒工作线程进入/退出 scrub 循环
    }
    /// 拖拽追逐目标（UI 拖拽高频调用，原子写入 + 唤醒，不经过命令队列）
    void setScrubTarget(qint64 timeMs) override {
        m_scrubTargetMs = timeMs;
        m_cmdCond.wakeAll();
    }
    /// UI 已消费一帧（有界化 frameReady 队列配额归还）
    void ackFrame() override { --m_framesInFlight; }

    /// 预览降清档（P-57 多机性能治理）：lowres 低分辨率解码，下次 load 生效；
    /// 仅软解路径应用（硬解与 lowres 互斥，硬解路本来负载就低）
    void setPreviewLowres(int level) override { m_previewLowres = qBound(0, level, 2); }
    int previewLowres() const override { return m_previewLowres; }
    /// 实测 GOP 长度（P-57 纠偏阈值联动；工作线程写/UI 线程读 → atomic）
    qint64 learnedGopMs() const override { return m_gopLearnMs.load(); }

private:
    enum class Command { None, Play, Pause, Stop, Seek };

    void workerMain();                        // 工作线程主循环
    bool openFile(const QString &filePath);   // 工作线程内调用
    void closeFile();                         // 工作线程内调用
    void handleSeek(qint64 timeMs);          // 工作线程内调用
    void scrubRedirectDemuxer(qint64 timeMs);  // Scrub 模式：主管线 demuxer 重定向
    /// 精确 seek（流时基）：ffmpeg nightly 回归——avformat_seek_file(fmt,-1,…)
    /// 用 AV_TIME_BASE 换算严重超前（实测 merged 55min seek 1500s 落 3307s）；
    /// 显式指定视频流+流时基误差 ≤1 GOP（≈2.5s），chase 追赶即可。
    static bool seekToRelMs(AVFormatContext *fmt, int vstream, qint64 startPtsMs,
                            qint64 relMs, bool indexed);
    void processVideoPacket(AVPacket *pkt);   // 送包 + 排干解码器
    void processAudioPacket(AVPacket *pkt);   // 音频解码 → 重采样 → 环形缓冲
    bool ensureAudioOutput();                 // 惰性创建 QAudioSink（工作线程内）
    void followDefaultAudioDevice();          // 系统默认输出设备变化时热切换
    bool reconfigSwrInput(const AVFrame *frame);  // 异构拼接：输入参数变化重建 swr
    void suspendAudio();
    void resumeAudio();
    bool drainDecoder();                      // 返回是否取到帧
    void displayFrame(AVFrame *frame);
    bool paceUntil(qint64 ptsRelMs);          // true=显示该帧；false=过晚丢弃（倍速追帧）
    void postCommand(Command cmd, qint64 arg = 0);
    bool hasPendingCommand();
    qint64 ptsToRelMs(int64_t pts) const;
    qint64 ptsToRelMsA(int64_t pts) const;    // 音频流时基换算

    // --- 空闲预读缓存（第二 demux 上下文，与主管线零干扰） ---
    void prefetchStart(qint64 fromRelMs);     // 工作线程内：建立预读上下文
    void prefetchStep();                      // 工作线程内：每次解少量包
    void prefetchAbort();
    bool tryDisplayFromCache(qint64 timeMs);  // seek 命中缓存立即出图
    void evictCache(qint64 centerMs);

    // --- Scrub 追逐解码（VLC 路线：多线程软解 + 低固定开销 seek，无代理） ---
    bool scrubChaseMainFrame();               // Scrub 追逐解码：围绕原子目标连续解码追赶
    bool ensureScrubDecoder();                // 惰性创建 scrub 专用多线程软解上下文（VLC 式追赶）
    void diagScrubTick();                     // 临时诊断：scrub 显示计数 + 周期落盘
    void diagScrubFlush();                    // 临时诊断：2s 周期落盘检查

public:
    /// 诊断/测试用：本次 seek 以来写入音频缓冲的字节数
    qint64 audioBytesWritten() const { return m_audioBytesWritten.load(); }
    // 是否成功建立了可用的音频输出 sink（本机有无音频输出设备 / 设备是否接受）。
    // v1.18.0：无头环境（CI runner / 无声卡服务器）下 ensureAudioOutput() 不建 sink，
    // 此时 audioBytesWritten 恒为 0，不应用来断言音频链路健康。
    bool audioSinkOk() const { return m_audioSinkOk.load(); }
    /// 诊断/测试用：音频主时钟（相对毫秒）
    qint64 audioClockMs() const;
    /// 诊断/测试用：是否存在可用音轨
    bool hasAudio() const { return m_astream >= 0; }

private:

    // --- 控制面（UI 线程读写，经锁/原子保护） ---
    mutable QMutex m_cmdMutex;
    QWaitCondition m_cmdCond;
    Command m_pendingCmd = Command::None;
    qint64 m_cmdArg = 0;
    std::atomic<bool> m_quit{false};
    std::atomic<int> m_state{static_cast<int>(PlaybackState::Idle)};
    std::atomic<qint64> m_positionMs{0};
    std::atomic<qint64> m_durationMs{0};
    std::atomic<int> m_width{0};
    std::atomic<int> m_height{0};
    std::atomic<float> m_fps{0.0f};
    std::atomic<float> m_rate{1.0f};
    std::atomic<int> m_volume{100};
    // P-54b 播放降噪：开关/强度原子（UI 线程写），处理器对象归工作线程
    std::atomic<bool> m_pbDenoiseOn{false};
    std::atomic<double> m_pbDenoiseStrength{0.0};
    std::unique_ptr<SpectralGateStream> m_pbDenoise;   // 仅工作线程访问

    // --- 播放面（仅工作线程访问） ---
    QThread *m_thread = nullptr;
    QString m_pendingPath;          // load() 传入，openFile 在工作线程使用
    AVFormatContext *m_fmt = nullptr;
    AVCodecContext *m_vdec = nullptr;
    AVCodecContext *m_scDec = nullptr;  // scrub 长追赶专用软解上下文（多线程吞吐优先）
    SwsContext *m_sws = nullptr;
    int m_swsW = 0, m_swsH = 0, m_swsFmt = -1;
    int m_swsOutW = 0, m_swsOutH = 0;   // sws 输出尺寸（scrub 降采样预览）
    qint64 m_lastReseekWallMs = 0;      // 诊断：本轮 reseek 起点
    int m_vstream = -1;
    qint64 m_startPtsMs = 0;        // 流起始 PTS（绝对），用于相对时间换算
    bool m_indexed = true;          // 容器是否有 seek 索引（PS/TS 无索引）
    AVBufferRef *m_hwDeviceCtx = nullptr;   // D3D11VA 设备上下文（软解为 nullptr）
    std::atomic<bool> m_hwDecodeEnabled{true};
    std::atomic<bool> m_hwActive{false};    // 已确认收到硬解帧
    std::atomic<int> m_hwAdapterIndex{-1};  // -1=自动（偏好独显）
    QString m_hwAdapterName;                // 当前实际使用的适配器名
    int m_previewLowres = 0;                // 预览降清档（0=全分辨率，load 时应用）
    qint64 m_discardBeforeRelMs = -1; // seek 后丢弃早于该相对 PTS 的帧
    qint64 m_demuxTargetRelMs = -1;   // 本次 seek 的 demux 目标（用于 margin 自适应）
    qint64 m_seekMarginMs = 2500;     // 无索引容器 seek 前移量（按实测误差自适应）
    bool m_needMarginMeasure = false; // 本次 seek 后尚未测量落点误差
    bool m_stepOnce = false;        // 暂停态 seek 后显示一帧
    bool m_clockValid = false;
    qint64 m_clockBasePtsMs = 0;    // 时钟基准（相对毫秒）
    qint64 m_clockBaseElapsed = 0;  // 时钟基准对应的单调时钟
    QElapsedTimer m_monotonic;      // 工作线程持久单调时钟
    bool m_eof = false;
    bool m_drainedAtEof = false;    // EOF 时解码器是否已冲空（frame threading 滞留帧）

    // --- 预读缓存（仅工作线程访问） ---
    AVFormatContext *m_pfFmt = nullptr;
    AVCodecContext *m_pfDec = nullptr;
    SwsContext *m_swsPf = nullptr;
    int m_pfVstream = -1;
    qint64 m_pfPendingFromMs = -1;  // 待启动的预读起点（-1=无）
    qint64 m_pfEndMs = -1;          // 预读覆盖终点
    QMap<qint64, QImage> m_frameCache;  // relMs -> 1080p 缓存帧
    static constexpr qint64 CACHE_SPAN_MS = 2000;   // 预读覆盖 seek 点后 2s
    static constexpr int CACHE_MAX_FRAMES = 60;     // 内存上限（1080p≈6MB/帧）

    // --- Scrub 追逐状态（仅工作线程访问，目标为原子供 UI 高频写入） ---
    std::atomic<bool> m_scrubMode{false}; // 拖拽模式：seek 只写追逐目标
    std::atomic<qint64> m_scrubTargetMs{-1}; // 拖拽追逐目标（-1=无目标，UI 高频写入）
    std::atomic<int> m_framesInFlight{0};   // 已 emit 未被 UI 消费的帧数（有界化丢帧）
    qint64 m_chaseDecodePosMs = -1;         // 追逐解码位置（含未显示帧，-1=未知）
    qint64 m_chaseSeekTargetMs = -1;        // 本次追逐 seek 的目标（decodePos 未知时的追逐基准）
    AVCodecContext *m_chaseDec = nullptr;   // 本次追逐当前解码器（seek 时选，decode-through 沿用）
    qint64 m_lastCatchupMs = 0;             // 上次实测 seek 追赶长度（学习 GOP，长则直接软解）

    // --- Scrub 显示节拍闸（第二层：输出侧匀速化） ---
    // 拖拽显示由“解码事件驱动”改为“~30Hz 墙钟节拍驱动”：闸未开时软解帧
    // 静默入滚动缓存（超前量有界），硬解帧持帧等到下一拍；消除解码吞吐
    // 波动/GOP 切换导致的显示位置-时刻双重不均匀。
    qint64 m_lastScrubDisplayElapsed = 0;   // 上次 scrub 显示的单调时钟
    static constexpr qint64 SCRUB_DISPLAY_INTERVAL_MS = 25;  // 显示节拍（40Hz，对 60Hz UI 留有余量）
    static constexpr qint64 SCRUB_LOOKAHEAD_MS = 800;        // 软解超前解码上限（40Hz 节拍下 30× 快拖不饿解码）
    int m_scrubGateExtraMs = 0;             // 节拍自适应增量：UI 背压丢帧时 +5ms（上限 +20），
                                            // 成功显示逐帧衰减——生产速率自动降到 UI 可持续水平，
                                            // 防“光标在动画面冻结”的观感
    qint64 scrubGateIntervalMs() const { return SCRUB_DISPLAY_INTERVAL_MS + m_scrubGateExtraMs; }
    bool m_hopFirstFrame = false;           // 超长 GOP：本次 seek 首帧布防关键帧跳显
    qint64 m_hopTargetMs = -1;              // 上一跳显的目标（抑制锚点，-1=无）
    qint64 m_hopGapMs = 0;                  // 上一跳显时目标-关键帧间距（≈GOP 长）
    qint64 m_lastChaseWallMs = 0;           // 上次实测追赶墙钟耗时（跳显自适应依据）
    qint64 m_chaseStartElapsed = -1;        // 本次追赶墙钟计时起点（-1=无）
    std::atomic<qint64> m_gopLearnMs{0};      // 实测 GOP 长度（reseek 落点间距，跳显判定 + P-57 纠偏阈值用）

    // --- 拖拽滚动帧缓存：追赶解码的副产品帧（软解路径）保留在环形缓存，
    //     目标落在缓存内直接显示（后退微调/抖动 0ms，免 seek 免重解码）。
    //     仅存软解帧（refcount clone 零拷贝）；硬解帧持 GPU 表面会耗尽解码池，不存。
    struct ChaseCacheEntry { qint64 relMs; AVFrame *frame; };
    QVector<ChaseCacheEntry> m_chaseCache;  // 追加序≈PTS 序（解码器按显示序输出）
    void chaseCachePush(qint64 relMs, AVFrame *frame);   // 超内存预算逐出最旧
    AVFrame *chaseCacheFind(qint64 targetMs, qint64 halfFrameMs); // 取 ≥target-半帧 的最小 relMs
    void chaseCacheClear();
    /// v1.7.1：音量 >100% 的 PCM 增益（按 sink 样本格式分支，削波保护）
    void applyVolumeGain(char *data, qint64 bytes, double gain);

    // --- 音频面（仅工作线程访问，计数器为原子供诊断读取） ---
    AVCodecContext *m_adec = nullptr;
    SwrContext *m_swr = nullptr;
    QAudioSink *m_sink = nullptr;
    QIODevice *m_sinkIo = nullptr;  // 推模式输出设备
    int m_astream = -1;
    int m_outSampleRate = 0;
    int m_outChannels = 0;
    int m_outBytesPerSample = 2;    // sink 实际样本字节（Int16=2，Int64=8…）
    // S16 = 1（FFmpeg AVSampleFormat 枚举值）。不能用该枚举类型：C 枚举无法在本头
    // 前向声明（见上方注释），所以用 int 存，.cpp 处 static_cast 还原
    int m_outSampleFmt = 1;
    QAudioFormat m_sinkFmt;       // sink 实际格式（设备热切换重建用）
    QByteArray m_sinkDeviceId;    // sink 当前输出设备 id
    int m_devCheckCounter = 0;    // 周期性检查系统默认输出设备变化
    // swr 输入侧参数快照（异构拼接直拷：采样率/声道/格式中途变化时重建）
    int m_swrInRate = 0;
    int m_swrInFmt = -1;
    uint64_t m_swrInMask = 0;
    bool m_audioMaster = false;     // 有可用音轨且 rate==1.0 时音频为主时钟
    std::atomic<qint64> m_audioBytesWritten{0};
    qint64 m_audioBaseRelMs = -1;   // 首个写入样本的 PTS（相对毫秒），-1=未锚定
    bool m_audioFastMuted = false;  // v1.19.4：≥16x 整包跳过音频中（回 1x 需重锚）
    qint64 m_audioDiscardBeforeRelMs = -1; // seek 后丢弃早于该相对 PTS 的音频
    std::atomic<bool> m_audioSinkOk{false};
    qint64 m_lastAudioProgressElapsed = 0;// 音频时钟上次前进对应的单调时钟
    qint64 m_audioFrameMs = 64;           // 音频帧时长估算（AAC 1024样本）
    // --- 音频时钟平滑（低通滤波，消除低采样率阶梯卡顿） ---
    qint64 m_smoothAudioClock = -1;       // 平滑时钟基准（-1=未锚定）
    qint64 m_smoothClockElapsed = 0;      // 平滑基准对应的单调时钟
    qint64 m_lastRawAudioClock = -1;      // 上次原始时钟观测值

    // --- 临时诊断：音频健康日志（定位后移除） ---
    qint64 m_diagDecodedMs = 0;           // 本日志周期内已解码音频时长
    int m_diagPeak = 0;                   // 本日志周期内 s16 输出峰值
    // AV 追踪探针（LUMENARC_AUDIO_TAP=目录 时启用；光标-曲线偏移根因调查）：
    // PCM 写入流落盘 + 写/显示事件墙钟 CSV，供离线对齐分析
    QFile *m_tapPcm = nullptr;
    QFile *m_tapLog = nullptr;
    void tapEnsure();                     // 懒开（env 未设则恒 null）
    void tapClose();                      // 析构/unload 冲刷关闭（stdio 缓冲）
    void tapAudioWrite(qint64 payload, qint64 bytesFreeAfter);
    void tapVideoDisplay(qint64 relMs);
    bool m_tapMetaWritten = false;        // meta 行（真实输出格式）首写时落盘
    int m_tapLines = 0;                   // 周期冲刷计数
    // 音频 PTS 空档补偿（对齐分析侧 P-59）：DVR 写盘卡顿产生的空档若不补，
    // 空档后内容被压塌提前——声响比曲线/语谱早出现（用户实测 ~2s、时有时无）。
    // 播放侧向写入流补等长静音，保持「字节位置↔内容时间」映射守恒。
    qint64 m_audioNextPtsRelMs = -1;      // 下一音频帧期望起点（-1=未锚定/seek 后）
    qint64 m_audioPendingPadMs = 0;       // 待补写的空档静音（DSP 缓冲期帧也会累计）
    void padAudioSilence(qint64 gapMs);   // 分块背压写静音；被命令打断即弃
    bool m_diagOutFailLogged = false;     // ensureAudioOutput 失败只记一次

    // --- 临时诊断：scrub 卡顿归因计数（定位后移除） ---
    int m_diagScrubDisplays = 0;          // 周期内 scrub 显示帧数
    int m_diagScrubCacheHits = 0;         // 周期内缓存命中显示数
    int m_diagScrubReseeks = 0;           // 周期内 reseek 次数
    int m_diagScrubDrops = 0;             // 周期内因 UI 背压（inFlight≥2）丢弃的图像帧数
    int m_diagScrubMaxGapMs = 0;          // 周期内相邻显示最大墙钟间隔（卡顿体感）
    qint64 m_diagScrubLastDispElapsed = -1; // 上次 scrub 显示的单调时钟
    qint64 m_diagScrubLastLogElapsed = 0; // 上次 scrub 统计落盘的单调时钟
    void diagScrubDisplay(const char *site, qint64 relMs, qint64 target); // 临时：显示点追踪

    /// @brief 变速音频重采样：线性插值 s16 交错 PCM
    /// rate>1 抽稀加速（音调升高），rate<1 插值减速（音调降低）
    QByteArray resampleAudioForRate(const char *pcm, qint64 bytes, float rate) const;

    // --- Scrub 片段音频（拖拽有声：目标变更时重置 sink 并播放 ~100ms 片段） ---
    qint64 m_scrubAudioTarget = -1;         // 当前片段对应的目标（-1=未布防）
    qint64 m_lastScrubAudioEmitElapsed = 0; // 上次片段发出的单调时钟（节流）
    static constexpr qint64 SCRUB_AUDIO_WINDOW_MS = 100;   // 片段时长
    static constexpr qint64 SCRUB_AUDIO_EMIT_GAP_MS = 120; // 片段节流间隔

    // --- Scrub 目标速度估计（片段音频随速度闸控） ---
    // 快拖（>4×）时片段音频及其收割会阻塞追逐循环：每次显示后收割 100ms 音频
    // 窗口要读 ~80 包（≈100ms 墙钟），加上 sink reset/start 每 120ms 一次——
    // 显示节拍被切成一段一段，是拖拽“时好时坏”的元凶。快拖时片段本身
    // 也只是无意义啾声，直接关闭；慢拖保留（拖拽听觉反馈）
    double m_scrubVel = 0.0;                // 目标速度 EMA（时间轴 ms / 墙钟 ms）
    qint64 m_velLastTargetMs = -1;          // 上次目标采样
    qint64 m_velLastElapsed = 0;            // 上次采样单调时钟
    bool m_scrubSnippetAudio = true;        // 片段音频闸（<4× 开）
};
