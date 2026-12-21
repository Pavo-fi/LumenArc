/**
 * @file mainwindow.h
 * @brief 主窗口：菜单/工具栏/拖放/快捷键/分析流程编排
 * @author Huang Jingyun, Liu xinghua, Huang Wenhua
 * @date 2026-05-31
 * @version 0.3
 *
 * Copyright 2026 Huang Jingyun/Liu xinghua/Huang Wenhua. All rights reserved.
 * Licensed under the Apache License, Version 2.0
 */
#pragma once

#include <QMainWindow>
#include <atomic>
#include "domain/speed_plan.h"
#include "infrastructure/segment_export_engine.h"   // 合成导出工作台信号携带 Params
#include <QPointer>
#include <QHash>
#include <QStringList>
#include "domain/analysis_snapshot.h"
#include "domain/timeline_model.h"
#include "domain/time_calibration.h"
#include "videolistpanel.h"
#include "app/project_io.h"
#include "app/video_session_manager.h"
#include "app/playback_settings.h"
#include "videostatemanager.h"
#include "ui/app_state.h"          // v2.0 前端骨架：六阶段 + 派生闸门（按值用于槽签名）

class TimeSettingsDialog;
class MultiCamPlaybackWindow;
class QSystemTrayIcon;

class VideoWidget;
class MagnifierWidget;
class FullscreenVideoWindow;
class ChartPanel;
class SnapshotOverlay;
class PinnedWidget;
class IVideoEngine;
class IAnalysisEngine;
class CalibrationService;
class KeyGuardFilter;
class CaseManager;
class CaseDock;
class CaseOpenPanel;
class RoiModel;
class GuideLineModel;
class QPushButton;
class MicroDiffDialog;
class LiveMonitorWindow;
class QLabel;
class QSplitter;
class QStackedWidget;
class QDockWidget;
class QProgressBar;
class QSlider;
class VideoListPanel;
class SpectrogramPanelEnhanced;

// v2.0 前端骨架（定义在 src/ui/ 与 mainwindow_shell.cpp）
namespace ui {
class CommandRegistry;
class WorkflowBar;
class TaskBar;
class InspectorPanel;
class ChevronButton;
} // namespace ui

/** @brief 主窗口，协调所有子组件：视频播放/图表/放大镜/截图叠加/分析引擎 */
class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow();

    /// v1.17.0 P-77（R5）：当前视频路径公开只读入口（真身在 VideoSessionManager SSOT）
    QString currentVideoPath() const
    { return m_sessionMgr ? m_sessionMgr->currentVideoPath() : QString(); }
    /// v1.17.0 D1：A/B 点只读入口（测试缝：切换/恢复链回归闸 testSwitchRestore 用）
    qint64 abPointA() const;
    qint64 abPointB() const;

    // ── v2.0 前端骨架（P0，mainwindow_shell.cpp）──────────────────────
    /// 应用状态：前端唯一真相。业务侧用 setVideoCount()/setUncalibratedCount()
    /// 等推送事实；视图只读 + 订阅 changed()（禁止各窗口自存一份）。
    ui::AppState *appState() const { return m_appState; }
    /// 命令注册表（菜单栏实时收集；命令面板/快捷键表共用）
    ui::CommandRegistry *commandRegistry() const { return m_commands; }
    /// 统一任务带（OCR/校时/转码/渲染/导出 共用一个队列）
    ui::TaskBar *taskBar() const { return m_taskBar; }

    /// v2.0 QA：前端骨架自检（返回失败项数）。
    /// 只在 `--selfcheck-shell` 启动参数下调用；正常启动不执行。
    int runShellSelfCheck();

    // v1.8.0 P1a：AnalysisPhase 硬编码两阶段枚举已删（PENDING P-32 勾销）——
    // 分析流程状态由 AnalysisTaskService 状态机持有（R7/R8），MainWindow 仅响应任务信号

private slots:
    /// v2.0 前端骨架：工作流条阶段切换（先做状态+反馈，管线按阶段逐个挂接）
    void onWorkflowStage(ui::Stage s);

    /// @brief 打开视频文件主流程（P-31 起入 slots 区：QMetaObject 测试通道）
    void openVideoFile(const QString &path);
    /// @brief 打开文件对话框并加载视频
    void onOpenFile();
    /// @brief 临时打开视频（不入案，v1.3.0 M2 任务7）
    void onOpenFileTemporary();
    void onSetStartTime();
    /// @brief 播放视频
    void onPlay();
    /// @brief 暂停播放
    void onPause();
    /// @brief 停止播放
    void onStop();
    /// @brief 启动亮度分析流程（仅当前视频）
    void onAnalyze();
    /// @brief 启动音频分析流程（独立于亮度分析）
    void onAudioAnalysis();
    /// @brief 微变分析面板（2026-09-10）：非模态浮窗，可边播边调等级
    void onMicroDiff();
    /// @brief 面板参数变化 → 解析当前 ROI 并下发到 VideoWidget
    void applyMicroDiffParams();
    /// @brief 采集基准段（同步长操作，带进度与取消；R13）
    void onMicroDiffBaselineRequest(double startSec, double durationSec);
    /// @brief 计算变化率曲线（全片逐秒微变统计 + 首帧微变判定，走分析任务服务）
    void onMicroDiffCurve();
    /// P-54b：把播放降噪开关（QSettings）+ 当前降噪滑杆强度下发到
    /// 主引擎与多机窗（开着的）
    void applyPlaybackDenoiseSetting();
    /// 证据快照（2026-08-14）：视频当前帧（所见即所得含画面调节）+
    /// 曲线分析区合成 PNG，OSD 烧录标签/时间码，入案件 snapshots/。
    void onSnapshotQuick();
    /// v3.5：快照用图表区域（含徽标/读数/图例浮块），不是只渲染 QChart
    /// v3.7：顺带导出绘图区左右内缩量，供语谱图对齐（两图绘图区严格同宽）
    QImage renderSnapshotChart(const QSize &target, int *leftInset = nullptr,
                               int *rightInset = nullptr);
    void onExportSegmentClip();   // 合成导出入口（v1.16.2 起：多段+双模式；单段全保真走旧复合路径）
    void startComposeExport(SegmentExportEngine::Params params);   // 传值：放大镜所见回填后再分发（见 mainwindow_export.cpp）
    /// P-98：秒级对齐结果落库接线（无对话框时也持久化，防长任务结果丢失）
    void wireTickAlignPersistence();
    /// P-68：导出面板「开始导出」执行体（底图采集 + 引擎启动）
    /// burnRoi：烧录 ROI 区域 + 逐帧亮度（v1.19.4；单路面板恒 true，
    /// 合成工作台回落到本路径时沿用其「ROI 烧录」勾选）
    void startSegmentExport(const speedplan::SpeedPlan &plan, bool burnOsd,
                            const QString &outPath, bool burnRoi = true);
    void onClearRegions();
    void onClearData();
    void onExportCsv();
    void onSaveAnalysis();
    /// v1.19.3（用户拍板）：显式保存案件（Ctrl+S），未开案件时菜单项置灰
    void onSaveCase();
    /// v1.19.3 诊断：切换阶段前后把窗口/中央区几何写盘（用户报尺寸跳动）
    void logStageGeometry(const char *tag);
    void onLoadAnalysis();
    /// @brief 加载截图叠加参考图
    void onLoadOverlayImage();
    void onDurationChanged(qint64 durationMs);
    void onPositionChanged(qint64 timeMs);
    void onSeekFromChart(qint64 timeMs);

    // Magnifier
    void onMagnifierWheelZoom(int delta, QPoint videoPos);
    void removeMagnifier();          ///< 带动效关闭（先收右侧窗格，再拆）
    void finalizeRemoveMagnifier();  ///< 真正拆除（动效结束后调用）
    /// v2.5：切换视频后按新视频重建「校时」坞（否则坞里还是上一支视频的数据）
    void refreshCalibrationDock();

    // Analysis task service callbacks（v1.8.0 P1a：UI 中性信号，取代引擎直连）
    void onTaskStarted(const QString &taskId);
    void onTaskProgress(const QString &taskId, qreal percent, const QString &detail);
    void onTaskFinished(const QString &taskId, const AnalysisSnapshot &snapshot);
    void onTaskFailed(const QString &taskId, const QString &code, const QString &detail);
    void onTaskCancelled(const QString &taskId);

    // Multi-video
    void onVideoSelected(int index);

    // v0.5: 多边形ROI和辅助线
    void onRectMode();
    void onPolygonMode();
    void onGuideLineMode();
    void onCopyRoi();
    void onPasteRoi();
    void onPasteRoiToAll();

private:
    /// v2.0 前端骨架装配（工作流条/任务带/命令注册表）——定义于 mainwindow_shell.cpp
    void setupShell();

    // ── v2.0 方案 B：中央工作区（QStackedWidget，一个阶段一个页）──
    /// 把一个现成窗口（QDialog/QMainWindow）嵌为某阶段的工作区页
    void embedWorkspace(ui::Stage s, QWidget *w);
    /// 切到某阶段：页不存在时触发对应入口（入口内部会 embedWorkspace 回来）
    void showStage(ui::Stage s);
    /// 卡片页：标题 + 卡片（命令匹配词 + 一行提示）+ 可选最近案件
    QWidget *buildActionPage(const QString &title, const QStringList &commandTitles,
                             const QStringList &hints, bool withRecentCases,
                             QWidget *parent);
    /// 把窗口停靠到侧边（校时用：视频必须保持可见，否则无法框选时间戳）
    void dockWorkspace(ui::Stage s, QWidget *w);
    /// 阶段铬件：工具栏 / 停靠面板按阶段显隐
    void applyStageChrome(ui::Stage s);
    QList<QDockWidget *> stageDocks() const;
    /// 视图 chips（单路 / 宫格 / 全屏）
    QWidget *buildViewChips(QWidget *parent);
    void syncViewChips(int active);
    /// v3.5：⑤产出 + 单路取景时才露出「导出单路视频…」按钮（宫格取景走宫格面板）
    void updateExportSingleButton();
    /// 宫格工作区（多机窗嵌入页）成为当前页
    void showGridWorkspace();
    /// 检视器刷新（500ms 拉取当前上下文）
    void refreshInspector();
    /// 给嵌入窗口（或停靠面板）装全局快捷键守卫
    void installKeyGuardOn(QWidget *root);

    /// v2.1：案件列表展开/收起的**唯一入口**（细条按钮、占位条、放大镜恢复都走它）
    void setCaseListExpanded(bool on);

    /// v2.2：整列「左侧栏」（案件 + 检视器 + 各占位条）一键收起/展开
    void toggleLeftColumn();
    /// 分割器尺寸动画（折叠/展开轨道时平滑过渡）
    void animateSplitterSizes(const QList<int> &target);
    /// 交付页：标题 + 紧凑动作行 + 产物表（扫案件目录）
    QWidget *buildDeliverPage(QWidget *parent);
    void refreshDeliverPage();

    void createMenus();
    void createToolBar();
    void setupConnections();
    // v1.17.0 P-79：多 TU 拆分——构造体逐字抽取的分域构建方法（定义在
    // mainwindow_ui.cpp；共享样式串经参数传递；调用序与原构造一致，行为冻结）
    void buildCentralLayout(const QString &titleBarStyle,
                            const QString &collapseBtnStyle,
                            const QString &titleLabelStyle);
    void buildVideoListDock(const QString &collapseBtnStyle);
    void buildStatusBar();
    void buildServices();
    void buildCaseUi(const QString &collapseBtnStyle);
    // v1.17.0 P-79：setupConnections 按职责域拆分（定义在 mainwindow_wiring.cpp；
    // connect 集合零改动，各 (信号, 槽) 对唯一，跨域注册顺序行为中性）
    void setupTransportConnections();
    void setupAudioSpectrogramConnections();
    void setupAnalysisConnections();
    void setupMagnifierConnections();
    void setupRoiConnections();
    void setupSnapshotFusionConnections();
    void setupVideoListConnections();
    void setupCaseConnections();
    void toggleFullscreenOnScreen(QScreen *screen);   // 副屏全屏：指定屏开关
    void toggleFullscreenLastScreen();                // F11：上次选择/非主屏
    void updateTimeDisplay();
    QString formatTime(qint64 ms) const;
    /// 播放条时间文本：已校时 → 墙钟 / 总时长（悬浮提示给流内时间）；未校时 → 旧口径
    QString playbackTimeText(qint64 posMs, qint64 durMs, QString *tipOut = nullptr) const;
    /// 校时后的墙钟文本（HH:mm:ss；口径与 ChartPanel::displayMsOf 一致）
    QString wallClockText(qint64 streamMs) const;
    /// @brief 打开视频对话框公共流程（admitToCase=false 为临时打开不入案）
    void openVideosInteractive(bool admitToCase);
    /// @brief 视频入案登记（v1.3.0 M2 任务7）：重复跳过/源旁 .vla 询问导入
    ///        （默认是，复制）/同大小仅提示；无打开案件时直接返回
    void admitVideoToCase(const QString &path, bool interactive);
    /// @brief 进入案件模式（v1.3.0 M2 任务10）：CaseDock 替代视频列表、
    ///        状态栏📁、窗口标题带案件名、开案恢复现场（lastVideoId）
    void enterCaseMode();
    /// @brief 退出案件模式：恢复视频列表/状态栏/标题（不中断播放）
    void exitCaseMode();
    /// @brief 关闭案件流程（面板✕/Ctrl+W/状态栏📁 三出口共调）：
    ///        dirty → 保存/放弃/取消；取消则中止
    void closeCaseWithPrompt();
    /// @brief 窗口标题拼接案件名（案件打开时）
    QString windowTitleWithCase(const QString &base) const;
    /// @brief 新建案件（任务11）：对话框 → createCase → 自动进入案件模式
    void onNewCase();
    /// @brief 打开案件（浏览目录）
    void onOpenCase();
    void onOpenCaseBrowse();              // 面板内「浏览」→ 系统目录选择（2026-08）
    void centerCaseOpenPanel();           // 面板居中于内容区（2026-08）
    /// @brief 打开案件流程（锁冲突提示 force / 警告展示 / 错误报告）
    void openCaseFlow(const QString &dir);
    /// @brief 案件属性对话框
    void onCaseProperties();
    /// @brief 案件根目录设置（QSettings case/rootDir）
    void onCaseRootDir();
    /// @brief 起始页（启动自动显示 + 案件菜单 reopen）
    void onShowStartPage();
    /// @brief 导出结果吐司（v3.1）：不论从哪个面板导出，完成/失败都在主窗
    ///        顶部弹一条可点击的浮条（点一下打开所在文件夹），10 秒自动消失。
    void showExportToast(bool ok, const QString &resultText);
    QPushButton *m_exportToast = nullptr;
    class QTimer *m_exportToastTimer = nullptr;

    QPushButton *m_singleExportBtn = nullptr;   ///< 工具栏「选段」
    QAction *m_singleExportAction = nullptr;    ///< 产出菜单项
    /// @brief 单路「选段分段变速」导出面板（v3.3）：与宫格同一套逻辑——
    ///        时间轴打 A/B → 选段内加断点 → 每段设倍速 → 导出。
    void onExportSingleClipDialog();
    /// 单路导出面板（非模态、复用）
    class SegmentExportDialog *m_singleExportDlg = nullptr;

    /// @brief 导出移交包（v1.3.0 M3 任务12）
    void onExportCase();
    /// @brief 生成分析报告（P-28 DOCX / P-26 复活 HTML，共用采集+光栅管线）
    /// @param asHtml true=离线单文件 HTML（含时间轴章节），false=DOCX
    void onGenerateReport(bool asHtml);
    /// @brief 批量重新定位（v1.3.0 M3 任务13）
    void onBatchRelocate();
    /// @brief 多机时间线对齐只读视图（v1.3.0 M3 任务14）
    void onMultiCamView();
    void onMultiCamStandalone();   ///< 文件菜单：独立 2 路对比播放（P-57 U-1）
    /// @brief 监控直播窗口（录像机网络流接入 + 辅助线/截图叠加 + 无损录制）
    void onOpenLiveMonitor();
    /// @brief 用 Python 分析引擎的真实帧数/FPS 计算可信时长
    qint64 trustedDurationFor(const QString &path) const;
    void createMagnifier();
    bool m_magnifierClosing = false;   ///< v2.5：关闭动效进行中（防重复触发）
    void showVideoContextMenu(const QPoint &pos);
    void updatePinnedImage(const QImage &frame);
    /// @brief 按步进调整播放速度
    void adjustSpeed(float delta);
    /// @brief 循环切换播放速度
    void cycleSpeed();
    /// @brief 统一应用播放速度并更新 UI 和状态提示
    void applySpeed(float speed);
    /// @brief 根据当前播放状态刷新按钮可用性
    void updatePlaybackButtons();
    /// @brief 在状态栏左侧显示操作反馈（5秒后自动清除）
    void showOperationStatus(const QString &text);
    /// @brief 恢复分析状态（区域/校时/标签/截图融合）
    void restoreAnalysisState(const QVector<QRect> &regions,
                               const TimeCalibration &calibration,
                               const QVector<ChartLabel> &labels,
                               const QRect &pinnedRect,
                               const SnapshotFusionData &fusion,
                               const QVector<int> &regionRoiIds = {});

protected:
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;
    void closeEvent(QCloseEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;   // 打开面板居中（2026-08）
    /// v1.17.0 P-78（Q5）：18 键快捷键路由（共享处理函数；
    /// 由 KeyGuardFilter::eventFilter 转发调用，不写大 switch）
    bool handleGlobalShortcut(QKeyEvent *e);
    /// v1.17.0 D2：openVideoFile 恢复扇出（hasMemoryState 分支逐字抽取）
    void applyRestoredState(const VideoState &st);
    /// v1.17.0 D2：openVideoFile 无状态清空扇出（逐字抽取）
    void resetForNewVideo();
    /// v1.17.0 D2：两分支共用的播放/分析按钮启用块（消除重复）
    void enableVideoActions();

    VideoWidget *m_videoWidget = nullptr;
    MagnifierWidget *m_magnifier = nullptr;
    FullscreenVideoWindow *m_fsWindow = nullptr;   // 副屏全屏展示窗（多屏主机）
    bool m_videoListWasExpanded = true;  // 保存呼出放大镜前视频列表状态
    PinnedWidget *m_pinned = nullptr;
    ChartPanel *m_chartPanel = nullptr;
    SnapshotOverlay *m_snapshotOverlay = nullptr;
    IVideoEngine *m_videoEngine = nullptr;
    /// v1.9.0 P-31 T3：引擎/任务服务生命周期归 AnalysisController；
    /// 以下两指针为非持有别名（接线面最小化，调用点零改动）
    class AnalysisController *m_analysisController = nullptr;
    IAnalysisEngine *m_analysisEngine = nullptr;
    class AnalysisTaskService *m_taskService = nullptr;
    /// v1.9.0 P-31 T4：视频时长 SSOT（消 m_trusted/m_current 两副本，P-37）
    class UiState *m_uiState = nullptr;
    /// v1.17.0 P-77：播放倍速 + 降噪强度 SSOT（消 m_currentSpeed/m_noiseReductionStrength）
    PlaybackSettings *m_playbackSettings = nullptr;
    /// v1.17.0 P-78（Q5）：快捷键守卫（18 键 switch 经 handleGlobalShortcut 转发）
    KeyGuardFilter *m_keyGuard = nullptr;
    /// v1.9.0 P-31 T2-A：视频会话（VideoStateManager 归属 + 打开决策数据面）
    class VideoSessionManager *m_sessionMgr = nullptr;
    /// v1.9.0 P-31 T1：工程读写（vla/CSV/时间戳ROI记忆/徽标文案）
    ProjectIO *m_projectIo = nullptr;
    CalibrationService *m_calibrationService = nullptr;
    /// 案件管理器（v1.3.0 M2）：.vla 路径分流/框选记忆随案 SSOT；
    /// 无打开案件或未入案视频时全部回落独立模式老路径（v1.2.2 逐点一致）
    CaseManager *m_caseManager = nullptr;
    CaseDock *m_caseDock = nullptr;          ///< 案件面板（任务10，仅案件模式可见）
    CaseOpenPanel *m_caseOpenPanel = nullptr; ///< 打开案件面板（2026-08，页面内居中）
    QPushButton *m_caseStatusBtn = nullptr;  ///< 状态栏📁标识（点击=退出案件模式）
    QAction *m_closeCaseAction = nullptr;    ///< 菜单「关闭案件」(Ctrl+W)
    QAction *m_casePropsAction = nullptr;    ///< 菜单「案件属性」
    QAction *m_saveCaseAction = nullptr;     ///< 菜单「保存案件」(Ctrl+S)
    QAction *m_genReportAction = nullptr;    ///< P-28 菜单「生成分析报告」
    QAction *m_genHtmlReportAction = nullptr; ///< P-26 复活 菜单「导出HTML报告（含时间轴）」
    QAction *m_sitemapAction = nullptr;      ///< P-74 菜单「编辑监控点位图」
    QAction *m_exportCaseAction = nullptr;   ///< 菜单「导出移交包」(M3)
    QAction *m_batchRelocateAction = nullptr; ///< 菜单「批量重新定位」(M3)
    QAction *m_multiCamAction = nullptr;      ///< 菜单「多机同步播放」(M3/P-57)
    QToolButton         *m_leftToggleBtn = nullptr;   ///< 顶栏「左侧栏」开关
    bool                 m_leftColumnHidden = false;
    QHash<QDockWidget *, bool> m_leftDockStash;       ///< 收起前各左侧坞的可见性
    QPointer<MultiCamPlaybackWindow> m_multiCamWin;  ///< 非模态多机播放窗口（P-57）
    QPointer<LiveMonitorWindow> m_liveMonitorWin;    ///< 非模态监控直播窗口（RTSP 接入）
    TimeCalibration m_calibration;   // 当前视频校时 SSOT（.vla v8 持久化）
    QPointer<TimeSettingsDialog> m_calibrationDialog;  // 非模态校时窗口（v1.2.1）
    QPointer<TimeSettingsDialog> m_roiDialog;          // 框选中的校时窗口
    /// 校时长任务完成的 Windows toast 通知（v1.2.2，用户最小化等待场景）
    void showTrayNotification(const QString &title, const QString &message);
    QSystemTrayIcon *m_trayIcon = nullptr;
    /// v1.7.1：后台保存当前视频 .vla + 同步案件校时徽标（分析完成/校时采用共用）
    void saveCurrentVlaAsync();
    /// UI 侧收集 .vla 保存参数（P-31 T1：ProjectIO 请求装配）
    ProjectIO::VlaSaveRequest collectVlaSaveRequest();
    /// .vla 装载结果统一应用（R9 去重：直载/缓存两路共用）
    void applyAnalysisArtifacts(const ProjectIO::LoadedVla &lv);
    bool m_volumeWarnShown = false;   // v1.7.1：音量破 200% 提示（每会话一次）
    RoiModel *m_roiModel = nullptr;
    GuideLineModel *m_guideLineModel = nullptr;
    TimelineModel *m_timelineModel = nullptr;

    QSplitter *m_splitter = nullptr;
    QSplitter *m_topRow = nullptr;      ///< v1.13.1 顶行 [视频|放大镜] 水平分割
    QList<int> m_topRowSavedSizes;      ///< 用户拖过的左右比例（关放大镜时保存）

    // ── v2.0 前端骨架（mainwindow_shell.cpp）──
    ui::AppState        *m_appState = nullptr;     ///< 前端唯一真相
    ui::CommandRegistry *m_commands = nullptr;     ///< 命令注册表
    ui::WorkflowBar     *m_workflowBar = nullptr;  ///< 六阶段工作流条
    ui::TaskBar         *m_taskBar = nullptr;      ///< 统一任务带

    // ── v2.0 方案 B：中央工作区 ──
    QStackedWidget      *m_workspaceStack = nullptr;  ///< 阶段页容器
    QHash<int, QWidget *> m_stagePages;              ///< Stage -> 页面
    QWidget             *m_analyzePage = nullptr;    ///< 分析页 = 原中央部件
    QList<QPushButton *>  m_viewChips;               ///< 视图 chips（单路/宫格/全屏）
    QWidget             *m_viewChipsBar = nullptr;   ///< chips 的横条（v3.4：提到阶段容器顶部，各阶段共用）
    int                  m_viewMode = 0;             ///< 取景方式 0=单路 1=宫格（⑤产出据此决定落哪）
    QPushButton         *m_exportSingleBtn = nullptr; ///< v3.5：chips 行右端的「导出单路视频…」
    ui::InspectorPanel   *m_inspector = nullptr;     ///< 检视器（当前上下文）
    QDockWidget          *m_inspectorDock = nullptr; ///< 检视器停靠窗
    QWidget              *m_noiseBar = nullptr;      ///< 底部左侧降噪控件容器（有音频才显）
    class QTableWidget   *m_deliverTable = nullptr;  ///< 交付页产物表
    class QLabel         *m_deliverSummary = nullptr;///< 交付页汇总行
    bool                   m_docksStashed = false;   ///< 停靠面板是否已被暂存隐藏
    QHash<QDockWidget *, bool> m_dockStash;          ///< 暂存的可见性
    QLabel *m_timeLabel = nullptr;

    QPushButton *m_playBtn = nullptr;
    QPushButton *m_pauseBtn = nullptr;
    QPushButton *m_stopBtn = nullptr;
    QPushButton *m_analyzeBtn = nullptr;
    // 微变分析（2026-09-10）
    QPushButton *m_microDiffBtn = nullptr;
    MicroDiffDialog *m_microDiffDialog = nullptr;
    std::atomic<bool> m_microDiffCancel{false};
    /// 曲线触发用：基准段已采集成功 + 其流内时间（秒）
    bool m_microDiffBaselineReady = false;
    double m_microDiffBaseStartSec = 0.0;
    double m_microDiffBaseDurSec = 0.0;

    /// @brief 由 RoiModel 解析微变处理区（矩形 ROI 的并集外框；无则回退全画面）
    QRect resolveMicroDiffRoi(bool *hasRoi) const;
    /// @brief 把参数（含 ROI）下发 VideoWidget，并刷新面板的区域摘要
    void pushMicroDiffToWidget();
    QPushButton *m_audioAnalysisBtn = nullptr;  // v0.3: 音频分析按钮
    QPushButton *m_setTimeBtn = nullptr;
    QPushButton *m_captureBtn = nullptr;
    QPushButton *m_editBtn = nullptr;
    QPushButton *m_placeBtn = nullptr;
    QPushButton *m_snapshotBtn = nullptr;    ///< 证据快照（视频+曲线合成 PNG）
    QPushButton *m_adjustBtn = nullptr;      ///< 画面调节面板开关
    QLabel *m_modeLabel = nullptr;           ///< v1.18：当前区域模式指示（矩形/多边形/辅助线）
    class PlaybackAdjustPanel *m_adjustPanel = nullptr;
    QPushButton *m_speedBtn = nullptr;

    QTimer *m_seekThrottleTimer = nullptr;  // 拖拽 seek 节流（50ms leading+trailing）
    qint64 m_pendingSeekMs = -1;
    qint64 m_lastIssuedSeekMs = -1;
    QLabel *m_operationLabel = nullptr;   // 操作反馈标签（状态栏左侧）
    QLabel *m_chartReadoutLabel = nullptr;   ///< v2.5n 轨道标题行的游标读数
    QLabel *m_statusLabel = nullptr;
    QLabel *m_hwAdapterLabel = nullptr;   // 硬解适配器名称（状态栏右侧）
    QProgressBar *m_progressBar = nullptr;
    QPushButton *m_cancelBtn = nullptr;

    // Noise floor slider for spectrogram
    QSlider *m_noiseFloorSlider = nullptr;
    QLabel *m_noiseFloorLabel = nullptr;
    QLabel *m_noiseFloorValueLabel = nullptr;

    // Noise reduction slider for audio analysis
    QSlider *m_noiseReductionSlider = nullptr;
    QLabel *m_noiseReductionLabel = nullptr;
    QLabel *m_noiseReductionValueLabel = nullptr;
    QPushButton *m_nrApplyBtn = nullptr;
    QPushButton *m_toggleVideoListBtn = nullptr;
    ui::ChevronButton *m_chartCollapseBtn = nullptr;
    ui::ChevronButton *m_spectrogramCollapseBtn = nullptr;
    QPushButton *m_videoListCollapseBtn = nullptr;

    // v0.5: 多边形ROI和辅助线
    QPushButton *m_rectModeBtn = nullptr;
    QPushButton *m_polygonModeBtn = nullptr;
    QPushButton *m_guideLineBtn = nullptr;
    QPushButton *m_copyRoiBtn = nullptr;
    QPushButton *m_pasteRoiBtn = nullptr;
    QVector<QPolygon> m_polygonClipboard;
    QVector<QRect> m_roiClipboard;
    QVector<GuideLine> m_guideLineClipboard;
    QWidget *m_videoListSidebar = nullptr;
    QWidget *m_videoListContent = nullptr;
    QDockWidget *m_videoListPlaceholder = nullptr;
    QDockWidget *m_casePlaceholder = nullptr;   ///< 案件列表折叠占位条（v1.12.9）
    QPushButton *m_caseCollapseBtn = nullptr;   ///< 案件列表常驻手动折叠钮（v1.13.1）
    QWidget *m_caseListContent = nullptr;       ///< 案件列表内容（折叠时隐藏）
    bool m_caseDockWasExpanded = false;
    /// 打开素材转码拼接窗口（v1.2 独立任务窗口）
    void openPreprocessWindow();
    /// v1.18 UI 重组：Ctrl+K 命令面板（从菜单栏实时收集命令，可搜索直达）
    void showCommandPalette();
    QWidget *m_chartContainer = nullptr;
    QWidget *m_chartContent = nullptr;
    QWidget *m_spectrogramContainer = nullptr;
    QWidget *m_spectrogramContent = nullptr;
    QList<int> m_splitterSizes;
    bool m_initialSplitApplied = false;  ///< v1.13.1 首次 resizeEvent 落地纵向比例
    /// v2.4：左侧栏 案件 : 检视器 = 4 : 6（用户指定比例）
    /// force=true 强制按比例摆；false 时若用户手动拖过分隔条则不抢
    void applyLeftColumnRatio(bool force = false);
    /// v2.5c：校时在任务带（右下角）显示「正在进行 + 进度」，别再一直显示「空闲」
    void onCalibrationProgress(const QString &stage);
    void finishCalibrationTask(bool ok, const QString &note = QString());
    /// v2.5c：切回某支视频时，把它在后台跑完的校时结果取来应用
    void applyPendingCalibration();
    int  m_calibTaskId = -1;      ///< 任务带里的校时任务 id（-1=无）
    int  m_calibTaskPct = 0;
    /// v2.5e：分析类任务（亮度/音频/微变/ROI 量化）在任务带里的 id 映射
    QHash<QString, int> m_anaTaskIds;
    QString m_anaProgressTask;    ///< 节流：上次更新进度的是哪个任务
    int     m_anaProgressPct = -1;
    qint64  m_anaProgressAt = 0;
    bool m_leftRatioApplied = false;     ///< 是否已成功落地过一次
    int  m_leftRatioCaseH = 0;           ///< 上次由代码设定的案件坞高度
    int  m_leftRatioTotal = 0;           ///< 上次设定时的两坞总高
    QList<int> m_chartSavedSizes;
    // v2.3：轨道收起用**显式状态位**（原来靠 minimumHeight()==24 猜，
    // 而收起时设的是 28 → 条件永不成立 → 展开一条会连带把另一条拉出来且内容空白）
    bool m_chartCollapsed = false;
    bool m_specCollapsed  = false;
    int  m_chartPrefH = 230;   ///< 亮度/音量 展开时偏好的高度
    int  m_specPrefH  = 230;   ///< 语谱 展开时偏好的高度
    QList<int> m_spectrogramSavedSizes;
    QRect m_pinnedRect;
    SnapshotFusionData m_snapshotFusion;

    // v0.3: Multi-video and audio visualization
    VideoListPanel *m_videoListPanel = nullptr;
    // P-68 选段导出（分段变速方案随 .vla 持久化，拍板 Q5）
    speedplan::SpeedPlan m_speedPlan;
    class SegmentExportEngine *m_segmentExporter = nullptr;
    QPushButton *m_exportClipBtn = nullptr;
    QAction *m_composeExportAction = nullptr;  ///< v1.18：合成导出（菜单+工作台溢出共用）
    class ComposeWorkbenchWindow *m_workbench = nullptr;   // 合成导出工作台（v1.16.2 P1.5）
    SpectrogramPanelEnhanced *m_spectrogramEnhanced = nullptr;

};
