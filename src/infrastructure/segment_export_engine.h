#ifndef SEGMENT_EXPORT_ENGINE_H
#define SEGMENT_EXPORT_ENGINE_H

/// @file segment_export_engine.h
/// @brief 选段分段变速复合导出引擎（P-68，docs/SEGMENT_EXPORT_TECH_DESIGN_CN.md
///        拍板定稿）：源文件只读 → 进程内逐帧解码（分段变速映射）→ QImage 画布
///        合成（上视频 + 下亮度曲线/语谱[无数据自动隐藏] + 可选 OSD 角标）
///        → rawvideo 管道喂 ffmpeg 子进程（libx264 CRF18 + 音频分段
///        atrim/atempo/concat）→ 单个 MP4。
///
/// 取证红线：源文件永不写；离线确定性合成（每帧时间戳由 speedplan 纯函数决定，
/// 非实时机录屏）；产物角标可明示「倍速 · 区间墙钟 · 案件号」（v1.15.3：
/// 去掉「演示副本」前缀——取证导出物不标演示字样）。

#include <QObject>
#include <QImage>
#include <QSize>
#include <QString>
#include <QHash>
#include <QRect>
#include <QRectF>
#include <QPolygon>
#include <QColor>
#include <QPair>
#include <QJsonObject>
#include "domain/speed_plan.h"
#include "domain/analysis_snapshot.h"   // ChartLabel（导出标签竖标+OSD 5s 烧录）
#include "domain/time_calibration.h"
#include "domain/sync_model.h"

class QThread;

class SegmentExportEngine : public QObject
{
    Q_OBJECT

public:
    /// 单路烧录的分析成果快照（v1.19.4 用户）：ROI 区域 + **逐帧** ROI 亮度量化。
    /// 数据来源两路：
    ///  · 主窗单路导出 → 启动时从 RoiModel / TimelineModel 内存快照（不等 .vla
    ///    异步落盘，避免刚分析完就导出时烧不出来）；
    ///  · 合成导出（runCompose 单视频段）→ 自 .vla 载入（loadComposeOverlay 填同一结构）。
    /// 行序 = AnalysisSnapshot::lumEntries 序（矩形在前、多边形在后，与 CSV/曲线一致）；
    /// 亮度值单位与「亮度分析」同口径（GRAY8 均值，0~255）。
    struct RoiBurnData {
        QVector<QRect> rects;             ///< 矩形 ROI（源视频像素坐标）
        QVector<QPolygon> polygons;       ///< 多边形 ROI（源视频像素坐标）
        QVector<int> rectIds;             ///< 与 rects 对齐的 roiId（空/0=未知）
        QVector<int> polyIds;             ///< 与 polygons 对齐的 roiId
        QVector<qint64> lumTs;            ///< 亮度共享时间轴（流内 ms）
        QVector<QVector<qreal>> lumRows;  ///< 逐 ROI 亮度行（与 lumEntries 同序）
        QVector<DataEntry> lumEntries;    ///< 行 → ROI 类型/ID

        bool hasRoi() const { return !rects.isEmpty() || !polygons.isEmpty(); }
        bool hasLum() const { return !lumTs.isEmpty() && !lumRows.isEmpty(); }
        /// 矩形 / 多边形下标 → 亮度行下标（无对应行返回 -1：ROI 后加或数据过期）
        int rowOfRect(int rectIndex) const;
        int rowOfPolygon(int polyIndex) const;
        /// 第 row 行在 srcMs 处的亮度值（最近邻采样）；无数据返回 NaN
        qreal valueAt(int row, qint64 srcMs) const;
    };

    struct Params {
        QString sourcePath;            ///< 源视频（只读）
        QString outputPath;            ///< 产物 MP4 路径
        speedplan::SpeedPlan plan;     ///< 分段变速方案（已 normalize）
        double outFps = 25.0;          ///< 输出帧率 = 源帧率
        QSize canvas {1920, 1080};     ///< 固定 1080p（拍板 Q6）
        QImage chartBase;              ///< 亮度曲线底图（[A,B] 区间光栅化；空=隐藏面板）
        QImage specBase;               ///< 语谱底图（同上）
        bool burnOsd = true;           ///< 烧录信息角标（拍板 Q2：可选）
        QString caseLabel;             ///< 案件号（OSD 末段；空=不显示）
        TimeCalibration calibration;   ///< 有效则 OSD 显示区间墙钟（北京时间口径，
                                       ///< 文案带「北京时间」前缀，见 osdTimeLabel）
        /// 单路（run 路径）烧录：ROI 区域 + 逐帧 ROI 亮度量化。
        /// 空 = 不烧（无 ROI 或未分析；与旧版逐位一致）。
        RoiBurnData roi;
        /// roi 非空时是否真的烧（v1.19.4：单路导出默认开；合成工作台回落到
        /// 本路径时沿用其「ROI 烧录」勾选）
        bool burnRoi = true;

        // ---- 多机模式（P-68 第 10 条：多机同步播放同款选段导出）----
        // lanes 非空 → 多机模式：plan 的 aMs/bMs/splits 全部墙钟域；
        // 每路按 syncStreamOf 换算取帧，缺席时刻画「无画面」占位。
        QVector<SyncLaneData> lanes;
        int audioLane = -1;            ///< 音轨来源路（-1 = 无音轨）
        /// 多机宫格窗位映射：laneCell[i] = 第 i 路落在哪个格子（行优先 0 基）。
        /// 必须与播放窗格的顺序完全一致，否则导出顺序与屏幕不同（所见非所得）。
        /// 空/越界 → 按原顺序（向后兼容）。
        QVector<int> laneCell;

        // ---- 放大镜 PIP（真机反馈：导出画面应包含放大镜画面）----
        /// 多机逐路放大（与 lanes 对齐；zoom>1 生效，center 归一化源坐标）
        struct LaneZoomSpec {
            qreal zoom = 1.0;
            QPointF center {0.5, 0.5};
        };
        QVector<LaneZoomSpec> laneZooms;
        // ---- 放大镜同框（v1.18.x 所见即所得）----
        // magnifierPip 且 srcRect 非空 → 导出画面左侧=源画面（带取景括号）+ 右侧=放大视图；
        // 单路（run）与合成单视频段（runCompose）同款版式（drawMagnifierSplit 共用）。
        bool magnifierPip = false;
        QRect magnifierSrcRect;
        int magnifierRotation = 0;
        qreal magnifierZoom = 1.0;
        /// 放大视图显示链 LUT（256 字节，空=恒等）——与放大镜面板同一张表，
        /// 保证产物右半与屏幕放大视图逐位一致（仅缩放比例不同）。
        QByteArray magnifierLut;
        /// 放大镜所属源路径（合成多源时仅对该源的单视频段生效；空=不校验，单源旧口径）
        QString magnifierSourcePath;

        /// 图表标签（单路模式）：曲线条打竖标 + 播到标签时刻 OSD 烧录
        /// 内容显示 5 秒隐去（真机反馈拍板）
        QVector<ChartLabel> labels;

        /// P2.7 标注（演示片烧录）：聚光灯/箭头/字幕；时间=源域流内 ms（与段 in/out 同轴），
        /// 坐标=归一化内容坐标 0..1（spotlight=聚焦框；arrow=起点→终点；caption 忽略坐标）
        struct ComposeAnno {
            enum Type { Spotlight, Arrow, Caption };
            Type type = Spotlight;
            qint64 inMs = 0, outMs = 0;
            QRectF rect = QRectF(0.0, 0.0, 1.0, 1.0);
            QString text;                 ///< caption 文本
            quint32 colorRgb = 0xffe14d;  ///< 标注色（默认黄）
        };

        // ---- 合成导出 P1（2026-09-03 拍板：多段序列模式，取代分段导出入口）----
        struct ComposeSeg {
            QString sourcePath;          ///< 单视频段源文件（多段可多源；lanes 非空时忽略）
            qint64 inMs = 0, outMs = 0;  ///< 单视频段=流内毫秒 [in,out)；多通道段=墙钟毫秒
            double rate = 1.0;           ///< 段速率（0.25~64；v1.19.4 起含 16/32/64）
            /// P1.5（2026-09-03 拍板）：多通道宫格段——非空即多机位同屏段
            /// （SyncLaneData 快照，与多机播放窗同口径；暂不支持合并轨 lane）
            QVector<SyncLaneData> lanes;
            int audioLane = -1;          ///< 宫格段主听路（越界/未全程覆盖 → 该段静音）
            /// P2.13（2026-09-28 用户拍板「每个视频自由选窗位」）：`laneCell[i]` =
            /// 第 i 路占用哪个格子（行优先 0 基）。空/越界 → 按原顺序（向后兼容）。
            /// 预览（工作台宫格）与导出、覆盖条/OSD 名共用同一份映射（避免所见非所得）。
            QVector<int> laneCell;
            QString displayName;         ///< 显示名（时间线块/清单），空=自动
            /// P2：宫格布局 0=均分宫格（默认） 1=主听路大窗（左 2/3）+其余右侧纵列
            int gridLayout = 0;
            /// P2：单视频段烧录开关（演示模式；数据自 Params::vlaPathByPath 载入，
            /// 无数据自动缺席回落满幅）
            bool burnRoi = false;        ///< ROI 叠加（矩形+多边形，源像素坐标映射）
            bool burnChart = false;      ///< 底部曲线滚动条（亮度+音量+标签+跟随游标）
            QVector<ComposeAnno> annos;  ///< P2.7：标注轨（单视频段；聚光灯/箭头/字幕）
            bool isLanes() const { return !lanes.isEmpty(); }
        };
        /// 非空 = 多段序列模式（plan/chartBase/specBase/labels/放大镜 PIP 全部忽略）
        QVector<ComposeSeg> segments;
        /// 按源路径取校正时间（无校正或缺失 → 角标回落流内时间）
        QHash<QString, TimeCalibration> calibrationByPath;
        /// P2：按源路径取 .vla 路径（burnRoi/burnChart 段的数据源；缺省=源旁 .vla）
        QHash<QString, QString> vlaPathByPath;
        /// 证据模式：无损直拷 + 侧车清单 JSON（不经过合成管线，像素零改动）
        bool evidenceCopy = false;
        /// 证据清单签署人（账号档案姓名/单位；调用方从 CredentialStore 填）
        QString operatorName;
        QString operatorOrg;
    };

    explicit SegmentExportEngine(QObject *parent = nullptr);
    ~SegmentExportEngine() override;

    /// 启动导出（异步：内部工作线程解码合成 + ffmpeg 子进程编码）。
    /// 参数非法（plan 无效/路径空/画布空）立即 finished(false, ...)。
    void start(const Params &p);
    /// 取消：杀子进程、清理半成品文件（幂等，线程安全）
    void cancel();
    bool isRunning() const;

    /// 纯函数：分段音频 filter_complex 链（atrim+atempo 级联[0.5,2] + concat），
    /// 供单测直验。inputLabel 形如 "1:a"。无音频/单段 1x 仍返回合法链。
    static QString buildAudioFilterChain(const speedplan::SpeedPlan &plan,
                                         const QString &inputLabel);
    /// 映射版：逐段显式给源流内区间（多机墙钟→该路流内换算后调用）
    static QString buildAudioFilterChainRanges(const QVector<double> &rates,
                                               const QVector<QPair<qint64, qint64>> &streamRanges,
                                               const QString &inputLabel);
    /// atempo 级联分解：rate 拆成 ∈[0.5,2.0] 的因子串（0.25→"0.5,0.5"；8→"2,2,2"）
    static QStringList atempoChain(double rate);

    /// 多段模式音频链：逐段独立输入标签（inputLabels[i] 形如 "2:a"；空串 =
    /// 该段无音轨 → anullsrc 补等长静音）。全分支统一 aresample 到 48k 立体声
    /// （异构源直拷 concat 要求参数一致；8k 单声道 DVR 与 48k 立体声混拼防御）
    static QString buildAudioFilterChainMulti(const QVector<double> &rates,
                                              const QVector<QPair<qint64, qint64>> &streamRanges,
                                              const QStringList &inputLabels);

    /// P2.6 部分覆盖细分：一段 = 若干「有源/静音」子片顺序拼接
    /// （宫格段主听路只盖住选段一部分时：覆盖区映射真音轨、盲区补等长静音）
    struct AudioSegPart {
        QString inputLabel;   ///< 空 = 静音片（anullsrc 补等长）
        qint64 inMs = 0;      ///< 有源片：源流内区间
        qint64 outMs = 0;
        double rate = 1.0;    ///< 输出变速（静音片长度 = 区间长 / rate）
    };
    static QString buildAudioFilterChainV2(const QVector<QVector<AudioSegPart>> &segs);
    /// 多段模式单段输出帧数（纯函数，进度总量用）
    static qint64 composeSegOutFrames(const Params::ComposeSeg &seg, double outFps);
    /// 证据模式清单 JSON（纯函数，单测直验）：侧车内容与产物/源哈希
    static QJsonObject buildEvidenceManifest(const QString &appVersion,
                                             const QString &caseNo,
                                             const QString &opName, const QString &opOrg,
                                             const QVector<Params::ComposeSeg> &segs,
                                             const QStringList &sourceSha256,
                                             const QString &outFileName,
                                             const QString &outSha256, qint64 outBytes);

    /// 多机宫格：第 lane 路实际落在哪个格子（纯函数，播放/导出同源）。
    /// laneCell 空、越界或重复占用时回落到原顺序，保证任何输入都能生成排列。
    static int gridCellIndex(int lane, const QVector<int> &laneCell, int laneCount);

    /// 从宫格参数派生「只导某一路」的单视频段参数（纯函数：无 UI、无 IO、不调 ffmpeg）。
    /// 产物：`segments` 只留 1 个 ComposeSeg（sourcePath=lanePath、lanes/laneCell/annos
    /// 清空、burnRoi=true（ROI 区域 + 逐帧亮度，数据按该路 .vla 自动缺席）、
    /// burnChart=false、gridLayout=0、audioLane=-1），走 runCompose
    /// 的单视频段分支；顶层按路下标对齐的 lanes/laneCell/laneZooms/audioLane 一并清空
    /// （避免残留悬空下标），sourcePath 同步置为 lanePath。
    /// 沿用：outputPath / outFps / canvas / burnOsd / caseLabel / calibration /
    /// plan / chartBase / specBase / labels / calibrationByPath / vlaPathByPath /
    /// 放大镜 PIP 各字段 / evidenceCopy 与签署人。
    ///  · 音轨：单视频段取该路源文件自带音轨（无音轨自动静音）——与宫格「主听路」无关。
    ///  · 区间：段内 inMs/outMs 必须是**该路流内毫秒**。宫格 plan / 宫格段 inMs-outMs
    ///    是墙钟域，故按该机位 SyncLaneData（syncStreamOf + 覆盖区间求交）换算，
    ///    并按该路 durationMs 收边；找不到该机位数据时按「调用方给的已是流内域」直接用。
    ///  · 速率：ComposeSeg 只能带一个速率 → 取 plan 首段速率（非法/空 → 1.0）。
    ///    **分段变速不随单路段生效**（compose 模式引擎忽略 plan）：需要逐段倍速时，
    ///    调用方按保留下来的 out.plan 自行拆成多个 ComposeSeg（本函数刻意只做一段）。
    ///  · lanePath 为空 → **原样返回 gridParams**（不造 sourcePath 为空的非法段；
    ///    调用方可据此判「没选到路」并回落宫格导出）。
    static Params makeSingleLaneParams(const Params &gridParams,
                                       const QString &lanePath,
                                       int laneIndex);

    /// 布局计算（纯函数）：给定画布与可用面板数（0~2），返回
    /// {视频区, 曲线区, 语谱区}（不可用面板区为空矩形）。上下布局（拍板 Q1 改判）。
    static void layoutRects(const QSize &canvas, bool hasChart, bool hasSpec,
                            QRect *videoRect, QRect *chartRect, QRect *specRect);

    /// OSD 时刻文案（纯函数，v1.19.4 用户「显示的时间要标明是北京时间」）：
    ///  · 已校时且有日期 →「北京时间 yyyy-MM-dd HH:mm:ss」；
    ///  · 只对过钟点（日期未知）→「监控时间 h:mm:ss」（钟点串，不硬贴日期）；
    ///  · 未校时 →「流内时间 h:mm:ss」（文件内位置，不冒充北京时）。
    static QString osdTimeLabel(const TimeCalibration &cal, qint64 streamMs);

    /// ROI 逐帧亮度读数（纯函数，与主画面游标读数同款）：
    /// 「R1:143.08  R2:122.24  P1:98.70」——两位小数、条目序编号、空格分隔。
    /// 无亮度数据或该时刻无值（分析未覆盖）返回空串。
    static QString roiReadoutText(const RoiBurnData &roi, qint64 srcMs);

    /// ROI 读数分段（文本 + 颜色）：导出 OSD 按段着色，每段与 ROI 框同色
    /// （矩形 R 用 RoiModel::regionColor，多边形 P 用 polygonColor）。
    static QVector<QPair<QString, QColor>> roiReadoutRuns(const RoiBurnData &roi,
                                                          qint64 srcMs);

signals:
    void progress(int doneFrames, int totalFrames);
    /// ok=false 时 message 为类型化错误（[SEGMENT_EXPORT] 前缀）；取消时为「已取消」
    void finished(bool ok, const QString &message);

private:
    void run();   // 工作线程体
    void runMultiCam();   // 多机模式（lanes 非空；墙钟域 plan）
    void runCompose();        // 合成导出 P1：多段序列（segments 非空）
    void runEvidenceCopy();   // 证据模式：无损直拷 + 侧车清单
    Params m_params;
    QThread *m_thread = nullptr;
    volatile bool m_cancelled = false;
    bool m_running = false;
};

#endif // SEGMENT_EXPORT_ENGINE_H
