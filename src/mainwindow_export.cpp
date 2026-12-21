/**
 * @file mainwindow_export.cpp
 * @brief v1.17.0 P-79：自 mainwindow.cpp 按职责域拆出（行为冻结纯移动，定义仍属 MainWindow）
 */
#include "mainwindow.h"
#include "videowidget.h"
#include "chartpanel.h"
#include "domain/roi_model.h"
#include "domain/roi_model.h"
#include "domain/guide_line_model.h"
#include "domain/timeline_model.h"
#include "infrastructure/ivideo_engine.h"
#include "infrastructure/ianalysis_engine.h"
#include "infrastructure/ffmpeg_video_engine.h"
#include "app/calibration_service.h"
#include "app/report_service.h"
#include "app/report_docx_builder.h"
#include "reportpreflightdialog.h"
#include "sitemapeditordialog.h"
#include <QProgressDialog>
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrent>
#include "app/case_manager.h"
#include "app/case_open_panel.h"
#include "app/analysis_task_service.h"
#include "app/analysis_controller.h"
#include "app/uistate.h"
#include "app/project_io.h"
#include "app/video_session_manager.h"
#include "domain/task_registry.h"
#include "casedock.h"
#include "casedialogs.h"
#include "multicamplaybackwindow.h"
#include "timesettingsdialog.h"
#include "magnifierwidget.h"
#include "fullscreenvideowindow.h"
#include "snapshotoverlay.h"
#include "playbackadjustpanel.h"
#include "displayadjust.h"
#include "pinnedwidget.h"
#include "videolistpanel.h"
#include "preprocesswindow.h"
#include "composeworkbench.h"
#include "infrastructure/segment_export_engine.h"
#include "segmentexportdialog.h"
#include <QProgressDialog>
#include "spectrogrampanel_enhanced.h"
#include "i18n.h"
#include "aboutdialog.h"
#include "accountdialog.h"
#include "feedbackdialog.h"
#include "logindialog.h"
#include "infrastructure/credential_store.h"
#include "theme.h"

#include <QListWidget>
#include <QSplitter>
#include <QMenuBar>
#include <QToolBar>
#include <QPushButton>
#include <QtConcurrent>
#include <QLabel>
#include <QProgressBar>
#include <QStatusBar>
#include <QFileDialog>
#include <QMessageBox>
#include <QApplication>
#include <QSystemTrayIcon>
#include <QStyle>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QCloseEvent>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QInputDialog>
#include <QTime>
#include <QGuiApplication>
#include <QScreen>
#include <QWindow>
#include <QFile>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QTextStream>
#include <QSettings>
#include <QCryptographicHash>
#include <QTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QProcess>
#include <QKeyEvent>
#include <QDesktopServices>
#include <QLineEdit>
#include <QTextEdit>
#include <QSlider>
#include <QTreeWidget>
#include <QDoubleSpinBox>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QPainter>
#include <QPropertyAnimation>
#include <QEasingCurve>
#include <QActionGroup>
#include <QDialog>
#include <QTableWidget>
#include <QHeaderView>
#include <QLabel>

namespace {
/// 导出结果吐司：主窗顶部居中偏右的一条浮条。
/// 为什么要有它：导出是后台任务，用户这时可能在别的页翻看证据；
/// 只在导出面板里写一行字，等于没有提示（用户实测「还是没提示」）。
}

void MainWindow::showExportToast(bool ok, const QString &resultText)
{
    QWidget *host = centralWidget();
    if (!host)
        return;
    if (!m_exportToast) {
        m_exportToast = new QPushButton(host);
        m_exportToast->setCursor(Qt::PointingHandCursor);
        m_exportToast->setObjectName(QStringLiteral("exportToast"));
        connect(m_exportToast, &QPushButton::clicked, this, [this]() {
            const QString path = m_exportToast->property("outPath").toString();
            if (!path.isEmpty())
                QProcess::startDetached(QStringLiteral("explorer.exe"),
                                        {QStringLiteral("/select,"),
                                         QDir::toNativeSeparators(path)});
            m_exportToast->hide();
        });
        m_exportToastTimer = new QTimer(this);
        m_exportToastTimer->setSingleShot(true);
        connect(m_exportToastTimer, &QTimer::timeout, this, [this]() {
            if (m_exportToast)
                m_exportToast->hide();
        });
    }
    const QColor accent = ok ? QColor(Theme::Success) : QColor(Theme::Danger);
    m_exportToast->setStyleSheet(QStringLiteral(
        "QPushButton { background:%1; color:%2; border:1px solid %3;"
        " border-radius:8px; padding:10px 16px; font-size:13px;"
        " font-weight:bold; text-align:left; }"
        "QPushButton:hover { border-color:%2; }")
        .arg(Theme::BgCard, accent.name(), accent.name()));
    m_exportToast->setText(resultText);
    m_exportToast->setProperty("outPath", ok ? resultText.section(
        QLatin1Char('\n'), -1) : QString());
    m_exportToast->adjustSize();
    const int w = qMin(m_exportToast->width(), qMax(320, host->width() - 80));
    m_exportToast->setFixedWidth(w);
    m_exportToast->adjustSize();
    m_exportToast->move(qMax(16, (host->width() - m_exportToast->width()) / 2), 18);
    m_exportToast->show();
    m_exportToast->raise();
    m_exportToastTimer->start(ok ? 12000 : 20000);
}

/// 构建时间戳（2026-08-13）：标题栏常驻，杜绝“用户在跑旧构建”无法辨识

// ---------------------------------------------------------------------------
// P-68 导出选段视频（分段变速 + 图表/语谱同框复合导出）
// ---------------------------------------------------------------------------
void MainWindow::onExportSegmentClip()
{
    // 合成导出工作台（2026-09-03 拍板 v2：独立窗口，素材树+可播放预览+片段块时间线）
    const double fps = (m_videoEngine && m_videoEngine->fps() > 0.0f)
                           ? double(m_videoEngine->fps()) : 25.0;
    // 主窗正在播则先暂停（与多机窗同款资源互斥）
    if (m_videoEngine && m_videoEngine->state() == PlaybackState::Playing)
        m_videoEngine->pause();

    if (!m_workbench) {
        m_workbench = new ComposeWorkbenchWindow(m_caseManager, m_sessionMgr->currentVideoPath(),
                                                 fps, this);
        connect(m_workbench, &ComposeWorkbenchWindow::exportRequested, this,
                [this](const SegmentExportEngine::Params &pp) {
                    startComposeExport(pp);
                });
        connect(m_workbench, &ComposeWorkbenchWindow::cancelRequested, this, [this]() {
            if (m_segmentExporter)
                m_segmentExporter->cancel();
        });
    } else {
        m_workbench->refreshContext(m_sessionMgr->currentVideoPath(), fps);
    }
    // v2.0 方案 B：嵌入为「产出」工作区（不再弹窗）
    embedWorkspace(ui::Stage::Produce, m_workbench);
}


/// 把主窗口放大镜「当前所见」填入导出参数（所见即所得，v1.18.x）：
/// 取景区/倍率/旋转/显示链 LUT + 所属源路径（合成多源时只对该源段生效）。
/// 放大镜未开或无取景 → 不启用（导出回落满幅，与旧版逐位一致）。
/// SSOT：全部取 MagnifierWidget 当前值（含面板实际使用的 LUT，不重建不推导）。
static void fillMagnifierParams(SegmentExportEngine::Params *pp,
                                const MagnifierWidget *mag, const QString &sourcePath)
{
    if (!pp || !mag)
        return;
    const QRect src = mag->currentSourceRect();
    if (src.isEmpty())
        return;
    pp->magnifierPip = true;
    pp->magnifierSrcRect = src;
    pp->magnifierRotation = mag->displayRotation();
    pp->magnifierZoom = mag->zoomLevel();
    pp->magnifierLut = mag->displayLut();
    pp->magnifierSourcePath = sourcePath;
}

/// v3.3（用户拍板「单路也要有同逻辑的导出方式」）：
/// 单路复用宫格那一套——A/B 选段 + 选段内断点 + 每段倍速，导出同一条引擎链路。
/// 种子优先级：曲线图上的 A/B → 上次方案 → 整片。
void MainWindow::onExportSingleClipDialog()
{
    if (m_sessionMgr->currentVideoPath().isEmpty()) {
        showOperationStatus(lang("先打开一个视频再导出",
                                 "Open a video before exporting"));
        return;
    }
    const qint64 durMs = m_uiState ? m_uiState->effectiveDurationMs() : 0;
    speedplan::SpeedPlan plan = m_speedPlan;
    if (!plan.isValid()) {
        qint64 a = abPointA();
        qint64 b = abPointB();
        if (a < 0 && b < 0) {
            a = 0;
            b = durMs;
        } else if (a < 0) {
            a = 0;
        } else if (b < 0) {
            b = durMs;
        }
        plan.aMs = qMin(a, b);
        plan.bMs = qMax(a, b);
        plan.rates = {1.0};
        plan.normalize();
    }
    if (!plan.isValid()) {
        showOperationStatus(lang("没有可导出的区间（视频未就绪）",
                                 "Nothing to export (video not ready)"));
        return;
    }
    const QString base = QFileInfo(m_sessionMgr->currentVideoPath()).absolutePath();
    const QString suggested = QDir(base).filePath(
        QStringLiteral("LAClip_%1-%2.mp4").arg(plan.aMs).arg(plan.bMs));
    if (!m_singleExportDlg) {
        m_singleExportDlg = new SegmentExportDialog(plan, durMs ? 0 : 0, suggested,
                                                    this, /*wallEpoch=*/false);
        m_singleExportDlg->setAttribute(Qt::WA_DeleteOnClose, false);
        connect(m_singleExportDlg, &SegmentExportDialog::exportRequested, this,
                [this](const speedplan::SpeedPlan &p, bool burnOsd,
                       const QString &outPath) {
                    startSegmentExport(p, burnOsd, outPath);
                });
        connect(m_singleExportDlg, &SegmentExportDialog::cancelRequested, this,
                [this]() {
                    if (m_segmentExporter)
                        m_segmentExporter->cancel();
                });
        // 面板改选段/断点/倍率 → 曲线图上也跟着标出来（与宫格同款双向）
        connect(m_singleExportDlg, &SegmentExportDialog::planEdited, this,
                [this](const speedplan::SpeedPlan &p) {
                    if (m_chartPanel && p.isValid()) {
                        m_chartPanel->setPointA(p.aMs);
                        m_chartPanel->setPointB(p.bMs);
                    }
                });
    } else {
        m_singleExportDlg->setPlan(plan, suggested);
    }
    m_singleExportDlg->show();
    m_singleExportDlg->raise();
    m_singleExportDlg->activateWindow();
}

/// 合成导出入口（v1.16.2）：双模式分发——证据直拷 / 多段合成走新管线；
/// 单段+当前视频+原速+图表面板勾选 → 旧复合导出路径（曲线/语谱/放大镜全保真）
void MainWindow::startComposeExport(SegmentExportEngine::Params pp)
{
    if (!m_workbench)
        return;
    if (m_segmentExporter && m_segmentExporter->isRunning()) {
        m_workbench->setResult(false, lang("已有导出进行中", "Export already running"));
        return;
    }
    // 放大镜当前所见入导出（两条管线共用）：旧路径此前自己填一份（同值），
    // 新管线（多段/宫格/标注）此前完全没带放大镜——此处补齐。
    // 证据模式（无损直拷）不重编码 → 放大镜无意义，不填。
    if (!pp.evidenceCopy) {
        fillMagnifierParams(&pp, m_magnifier, m_sessionMgr->currentVideoPath());
        // 仅在清单里确有「放大镜所属源」的单视频段时才提示（多源合成易错配预期）
        bool magUsed = false;
        for (const auto &s : pp.segments)
            if (!s.isLanes() && s.sourcePath == pp.magnifierSourcePath) {
                magUsed = true;
                break;
            }
        if (magUsed)
            showOperationStatus(lang("导出含放大镜同框：左原图 + 右放大视图",
                                     "Export includes magnifier split view"));
    }
    if (pp.segments.size() == 1 && !pp.evidenceCopy
        && pp.segments.first().sourcePath == m_sessionMgr->currentVideoPath()
        && qAbs(pp.segments.first().rate - 1.0) < 0.01
        && pp.segments.first().annos.isEmpty()   // 有标注 → 新管线烧录
        && m_workbench->wantPanels()) {
        // 旧复合路径（图表/语谱/放大镜/标签 OSD 全套，v1.15.3 行为冻结）
        QVector<qint64> labelTimes;
        for (const ChartLabel &lb : m_chartPanel->labels())
            labelTimes.append(lb.timeMs);
        const speedplan::SpeedPlan plan = speedplan::planFromLabels(
            pp.segments.first().inMs, pp.segments.first().outMs, labelTimes);
        // 工作台的「ROI 烧录」勾选要跟着落到旧复合路径（v1.19.4）
        startSegmentExport(plan, pp.burnOsd, pp.outputPath,
                           pp.segments.first().burnRoi);
        return;
    }
    if (!m_segmentExporter) {
        m_segmentExporter = new SegmentExportEngine(this);
        // 连接只在创建时建一次（v1.15.3 卡死修同款教训）
        if (m_workbench)
            connect(m_segmentExporter, &SegmentExportEngine::progress, m_workbench,
                    &ComposeWorkbenchWindow::setProgress);
        connect(m_segmentExporter, &SegmentExportEngine::finished, this,
                [this](bool ok, const QString &msg) {
                    if (m_workbench)
                        m_workbench->setResult(ok, msg);
                    // v3.1：主窗顶部浮条——导出是后台任务，光在面板里写一行
                    // 等于没有提示（用户实测「还是没提示」）
                    showExportToast(ok, ok
                        ? lang("✅ 导出完成\n%1",
                               "✅ Export finished\n%1").arg(msg)
                        : lang("❌ 导出失败：%1", "Export failed: %1").arg(msg));
                    if (ok)
                        showOperationStatus(lang("合成导出完成", "Compose export done"));
                });
    }
    const bool evidence = pp.evidenceCopy;
    qint64 total = 0;
    if (!evidence)
        for (const auto &s : pp.segments)
            total += SegmentExportEngine::composeSegOutFrames(s, pp.outFps);
    m_workbench->setExportRunning(true, evidence ? 100 : int(qMax<qint64>(1, total)));
    m_segmentExporter->start(pp);
}


/// P-68：面板「开始导出」→ 采集底图 + 引擎启动（进度回报回面板）
void MainWindow::startSegmentExport(const speedplan::SpeedPlan &planIn,
                                    bool burnOsd, const QString &outPath,
                                    bool burnRoi)
{
    if (m_segmentExporter && m_segmentExporter->isRunning()) {
        if (m_workbench)
            m_workbench->setResult(false,
                                   lang("已有导出进行中", "Export already running"));
        if (m_singleExportDlg)
            m_singleExportDlg->setResult(false,
                                         lang("已有导出进行中", "Export already running"));
        showExportToast(false, lang("❌ 已有导出进行中", "Export already running"));
        return;
    }
    speedplan::SpeedPlan plan = planIn;
    plan.normalize();
    m_speedPlan = plan;          // 拍板 Q5：方案随 .vla 持久化
    saveCurrentVlaAsync();

    // 底图光栅化：X 轴定区间 [A,B]（语谱经 xAxisRangeChanged 联动跟随），
    // 2x 超采样保清晰度；渲染后恢复视口。无数据面板 = 空图（拍板 Q3 隐藏）。
    QImage chartBase, specBase;
    const AnalysisSnapshot snap = m_timelineModel->snapshot();
    // v1.17.0 P-76（R3 收口）：轴范围改走公开只读接口（替代 axisX() 穿透）
    const QPair<qreal, qreal> oldRange = m_chartPanel->xAxisRange();
    m_chartPanel->setXAxisRange(plan.aMs, plan.bMs);
    if (!snap.timestamps.isEmpty())
        chartBase = m_chartPanel->renderToImage(QSize(3840, 420));
    if (snap.audioData().hasSpectrogram())
        specBase = m_spectrogramEnhanced->renderHeatmapImage(QSize(3840, 400));
    m_chartPanel->setXAxisRange(oldRange.first, oldRange.second);

    SegmentExportEngine::Params pp;
    pp.sourcePath = m_sessionMgr->currentVideoPath();
    pp.outputPath = outPath;
    pp.plan = plan;
    pp.outFps = (m_videoEngine && m_videoEngine->fps() > 0.0f)
                    ? double(m_videoEngine->fps()) : 25.0;
    pp.chartBase = chartBase;
    pp.specBase = specBase;
    pp.burnOsd = burnOsd;
    pp.caseLabel = (m_caseManager && m_caseManager->isOpen())
                       ? m_caseManager->meta().caseNo : QString();
    pp.calibration = m_calibration;
    pp.burnRoi = burnRoi;
    // v1.19.4（用户）：单路导出画面烧录 ROI 区域 + 逐帧 ROI 亮度量化。
    // 直接从内存模型快照，不读 .vla——刚分析完就点导出时 .vla 的异步落盘
    // 可能还没完成；空数据 = 不烧（与旧版逐位一致）。
    if (m_roiModel) {
        pp.roi.rects = m_roiModel->regions();
        pp.roi.polygons = m_roiModel->polygons();
        pp.roi.rectIds = m_roiModel->roiIds();
        pp.roi.polyIds = m_roiModel->polygonRoiIds();
    }
    if (m_timelineModel && snap.hasLuminance()) {
        pp.roi.lumTs = snap.timestamps;
        pp.roi.lumRows = snap.lumRows();
        pp.roi.lumEntries = snap.lumEntries();
    }
    // 图表标签入导出（曲线条竖标 + OSD 5 秒烧录，真机反馈拍板）
    if (m_chartPanel)
        pp.labels = m_chartPanel->labels();
    // 放大镜开着且有取景 → 导出画面左右同框：左原图（取景括号）+ 右放大视图
    // （右侧走放大镜显示链：旋转 + 画面调节 LUT，与屏幕逐位一致）
    fillMagnifierParams(&pp, m_magnifier, m_sessionMgr->currentVideoPath());
    // v1.19.5：把「这一枪有没有带放大镜」明确说出来——面板没开时产物只有整屏，
    // 别再让用户导出后才发现少了一半（用户真实反馈的困惑点）
    if (pp.magnifierPip)
        showOperationStatus(lang("导出含放大镜同框：左原图 + 右放大视图",
                                 "Export includes magnifier split view"));
    else
        showOperationStatus(lang("导出不含放大镜（放大镜面板未打开）",
                                 "Export without magnifier (panel closed)"));

    if (!m_segmentExporter) {
        m_segmentExporter = new SegmentExportEngine(this);
        // v1.15.3 卡死修：连接只在创建时建一次——旧代码每次导出都 connect，
        // Qt::UniqueConnection 对 lambda 无效（每次新地址），finished 槽逐次
        // 堆叠：第一次完成弹 1 窗、第二次 2 窗……模态窗堵死界面=“不能再导出”。
        connect(m_segmentExporter, &SegmentExportEngine::progress, m_workbench,
                &ComposeWorkbenchWindow::setProgress);
        connect(m_segmentExporter, &SegmentExportEngine::finished, this,
                [this](bool ok, const QString &msg) {
                    if (m_workbench)
                        m_workbench->setResult(ok, msg);
                    if (m_singleExportDlg)
                        m_singleExportDlg->setResult(ok, msg);
                    showExportToast(ok, ok
                        ? lang("✅ 导出完成\n%1", "✅ Export finished\n%1").arg(msg)
                        : lang("❌ 导出失败：%1", "Export failed: %1").arg(msg));
                    if (ok)
                        showOperationStatus(lang("选段视频导出完成", "Clip exported"));
                    // v1.15.3 用户拍板：不要完成弹窗（QMessageBox 在该机器上
                    // 无法关闭、拦截全应用输入，见档案 docs/INVESTIGATION_EXPORT_
                    // FROZEN_20260825.md）——完成提示走面板结果条 + 📂 打开所在
                    // 文件夹按钮 + 状态栏提示，已足够。
                });
    }
    SegmentExportEngine *eng = m_segmentExporter;
    const int totalFrames = int(plan.outputFrameCount(pp.outFps));
    if (m_workbench)
        m_workbench->setExportRunning(true, totalFrames);
    if (m_singleExportDlg)
        m_singleExportDlg->setExportRunning(true, totalFrames);
    eng->start(pp);
}


