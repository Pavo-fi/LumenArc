/**
 * @file mainwindow_magnifier.cpp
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
#include <QCoreApplication>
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

/// 构建时间戳（2026-08-13）：标题栏常驻，杜绝“用户在跑旧构建”无法辨识

namespace {
/// v1.19.5：自检（--selfcheck-shell）会反复开关放大镜，不能把用户的
/// 「放大镜是否开着」偏好写坏——自检态一律不落 QSettings。
bool magnifierPrefPersistable()
{
    return !QCoreApplication::arguments().contains(
        QStringLiteral("--selfcheck-shell"));
}
} // namespace

/// @brief 创建放大镜：设置视频尺寸/区域模型/同步截图叠加
void MainWindow::createMagnifier()
{
    if (m_magnifier || m_magnifierClosing)
        return;

    m_magnifier = new MagnifierWidget(this);
    // v1.19.5：记住「放大镜开着」——换视频/重启后自动恢复，导出不再莫名少了放大镜
    if (magnifierPrefPersistable())
        QSettings().setValue(QStringLiteral("ui/magnifierOpen"), true);

    int vw = m_videoEngine ? m_videoEngine->videoWidth() : 1920;
    int vh = m_videoEngine ? m_videoEngine->videoHeight() : 1080;
    m_magnifier->setVideoSize(vw, vh);
    m_magnifier->setRegionModel(m_roiModel);
    m_magnifier->setPolygonModel(m_roiModel);
    m_magnifier->setGuideLineModel(m_guideLineModel);

    // 旋转档位 + 画面调节同步（Q1 方案 A：放大视图随主画面一起转/调）
    m_magnifier->setDisplayRotation(m_videoWidget->displayRotation());
    if (m_adjustPanel)
        m_magnifier->setDisplayAdjust(m_adjustPanel->adjust());

    // v1.17.x：逐视频恢复放大镜源区域——magnifierRect 自 v1.0 起逐视频写入
    // .vla，但读路径从未接线（restoreFromRect 为既有孤儿 API）。切回本视频
    // 重开放大镜时指回上次位置/倍率；未存过则保持 setVideoSize 默认（中心 2x）。
    QRect savedMagRect;
    if (m_sessionMgr && m_sessionMgr->stateManager()->magnifierRectOf(
            m_sessionMgr->currentVideoPath(), savedMagRect))
        m_magnifier->restoreFromRect(savedMagRect, vw, vh);

    // 放大镜来源标识框（§14 Q1）：源区域变化实时同步到主画面 overlay；
    // 初始值立即下发（setVideoSize 的信号早于 connect）
    connect(m_magnifier, &MagnifierWidget::sourceRectChanged,
            this, [this](const QRect &storedRect, qreal zoom) {
                m_videoWidget->overlay()->setMagnifierRect(storedRect, zoom);
            });
    m_videoWidget->overlay()->setMagnifierRect(m_magnifier->currentSourceRect(),
                                               m_magnifier->zoomLevel());

    // Sync current ROI mode to magnifier overlay
    if (m_magnifier->overlay()) {
        m_magnifier->overlay()->setPolygonMode(m_videoWidget->overlay()->isPolygonMode());
        m_magnifier->overlay()->setGuideLineMode(m_videoWidget->overlay()->isGuideLineMode());
    }

    m_topRow->addWidget(m_magnifier);   // 内嵌顶行右半（v1.13.1）
    m_topRow->setStretchFactor(1, 1);
    m_magnifier->show();
    // v2.3：左右比例改成「布局落定后再分 + 动画到位」。
    // 原来 addWidget 之后立刻 setSizes，此时 splitter 宽度还是旧值，
    // 用户看到的就是「缩放不正确 / 一开就先跳一下」。
    m_topRow->setStretchFactor(0, 1);
    m_topRow->setStretchFactor(1, 1);
    QTimer::singleShot(0, this, [this]() {
        if (!m_magnifier || !m_topRow)
            return;
        const int w = m_topRow->width();
        if (w <= 0)
            return;
        QList<int> target;
        if (m_topRowSavedSizes.size() == 2 && m_topRowSavedSizes[0] > 0
            && m_topRowSavedSizes[1] > 0)
            target = m_topRowSavedSizes;
        else
            target = {w / 2, w - w / 2};

        const QList<int> from = m_topRow->sizes();
        if (from.size() != 2 || from == target) {
            m_topRow->setSizes(target);
            return;
        }
        auto *anim = new QVariantAnimation(this);
        anim->setDuration(180);
        anim->setEasingCurve(QEasingCurve::OutCubic);
        anim->setStartValue(0.0);
        anim->setEndValue(1.0);
        connect(anim, &QVariantAnimation::valueChanged, this,
                [this, from, target](const QVariant &v) {
                    const double t = v.toDouble();
                    QList<int> cur;
                    for (int i = 0; i < target.size(); ++i)
                        cur << int(from[i] + (target[i] - from[i]) * t);
                    m_topRow->setSizes(cur);
                });
        anim->start(QAbstractAnimation::DeleteWhenStopped);
    });

    // v2.4：放大镜**不再动左侧栏**（用户要求：开启放大镜后左侧栏保持原样）。
    // 只是把视频区分成左右两半，左原始 + 右放大。

    // Sync snapshot overlay if currently active
    if (m_snapshotOverlay && m_snapshotOverlay->hasSnapshot() && m_snapshotOverlay->isOverlayActive()) {
        m_magnifier->setSnapshotOverlay(m_snapshotOverlay->snapshotImage(),
                                         m_snapshotOverlay->brightness(),
                                         m_snapshotOverlay->contrastValue(),
                                         m_snapshotOverlay->opacityValue());
    }

    // Connect magnifier overlay's regionAdjustmentFinished for data invalidation warning
    connect(m_magnifier->overlay(), &OverlayWidget::regionAdjustmentFinished,
            this, [this](int regionIndex, const QRect &originalRect, const QRect &newRect) {
                Q_UNUSED(newRect);
                AnalysisSnapshot snapshot = m_timelineModel->snapshot();
                if (!snapshot.isEmpty()) {
                    int roiId = m_roiModel->roiIdAt(regionIndex);
                    if (roiId > 0 && snapshot.dataIndexOfRoiId(roiId, DataEntry::Rect) >= 0) {
                        auto reply = QMessageBox::question(this,
                            lang("数据失效警告", "Data Invalidation Warning"),
                            lang("调整该区域将导致亮度量化数据失效。\n确定要继续吗？",
                                 "Adjusting this region will invalidate the luminance analysis data.\nContinue?"),
                            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
                        if (reply == QMessageBox::Yes) {
                            m_timelineModel->removeRegionDataByRoiId(roiId, DataEntry::Rect);
                        } else {
                            m_roiModel->updateRegion(regionIndex, originalRect);
                        }
                    }
                }
            });

    // Connect magnifier overlay's polygonAdjustmentFinished
    connect(m_magnifier->overlay(), &OverlayWidget::polygonAdjustmentFinished,
            this, [this](int polygonIndex, const QPolygon &originalPolygon, const QPolygon &newPolygon) {
                Q_UNUSED(newPolygon);
                AnalysisSnapshot snapshot = m_timelineModel->snapshot();
                if (!snapshot.isEmpty()) {
                    int roiId = m_roiModel->polygonRoiIdAt(polygonIndex);
                    int dataIdx = snapshot.dataIndexOfRoiId(roiId, DataEntry::Polygon);
                    if (dataIdx >= 0) {
                        auto reply = QMessageBox::question(this,
                            lang("数据失效警告", "Data Invalidation Warning"),
                            lang("调整该多边形将导致亮度量化数据失效。\n确定要继续吗？",
                                 "Adjusting this polygon will invalidate the luminance analysis data.\nContinue?"),
                            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
                        if (reply == QMessageBox::Yes) {
                            m_timelineModel->removeRegionDataByRoiId(roiId, DataEntry::Polygon);
                        } else {
                            m_roiModel->updatePolygon(polygonIndex, originalPolygon);
                        }
                    }
                }
            });

    // Forward the current frame so the magnifier shows content immediately
    // even if the video is paused or has ended.
    // 注意必须给【原始帧】：放大镜内部按原视频系坐标裁剪（旋转由 ContentWidget
    // 在显示前应用）；currentFrame() 是已旋转+LUT 的显示帧，裁剪几何会错。
    if (!m_videoWidget->rawFrame().isNull()) {
        m_magnifier->onFrameReady(m_videoWidget->applyMicroDiffTo(m_videoWidget->rawFrame()));
    }
}

void MainWindow::removeMagnifier()
{
    if (!m_magnifier || m_magnifierClosing)
        return;

    // v2.5：开有动效，关也要有 —— ESC / 关闭按钮 / 右键菜单都走这里。
    // 先把右侧窗格宽度收回到 0（160ms InCubic），动画结束再真正拆控件；
    // 否则一按 ESC 画面就「啪」地跳回满幅，和开启时的顺滑对不上。
    const int w = m_topRow ? m_topRow->width() : 0;
    const QList<int> from = m_topRow ? m_topRow->sizes() : QList<int>();
    if (w <= 0 || from.size() != 2 || from[1] <= 0 || from[0] >= w - 1) {
        finalizeRemoveMagnifier();
        return;
    }

    m_magnifierClosing = true;
    m_topRowSavedSizes = from;      // 记住用户调过的左右比例，下次打开沿用

    auto *anim = new QVariantAnimation(this);
    anim->setDuration(160);
    anim->setEasingCurve(QEasingCurve::InCubic);   // 越收越快，收尾利落
    anim->setStartValue(0.0);
    anim->setEndValue(1.0);
    connect(anim, &QVariantAnimation::valueChanged, this,
            [this, from, w](const QVariant &v) {
                if (!m_topRow || m_topRow->count() != 2)
                    return;
                const double t = v.toDouble();
                const int left = int(from[0] + (w - from[0]) * t);
                m_topRow->setSizes({left, w - left});
            });
    connect(anim, &QVariantAnimation::finished, this, [this]() {
        m_magnifierClosing = false;
        finalizeRemoveMagnifier();
    });
    anim->start(QAbstractAnimation::DeleteWhenStopped);
}

void MainWindow::finalizeRemoveMagnifier()
{
    if (!m_magnifier)
        return;

    m_videoWidget->overlay()->setMagnifierRect(QRect(), 0.0);   // 标识框随放大镜关闭消失
    m_magnifier->clearSnapshotOverlay();
    // v1.19.5：用户主动关掉 → 记住关闭，换视频/重启不再自动弹开
    if (magnifierPrefPersistable())
        QSettings().setValue(QStringLiteral("ui/magnifierOpen"), false);
    // 立即摘出分割条（deleteLater 要等事件循环才重排，右侧会留半行空白）
    m_magnifier->setParent(nullptr);
    m_magnifier->close();
    m_magnifier->deleteLater();
    m_magnifier = nullptr;
    // 单孩 QSplitter 不自动拉伸剩余子项（offscreen 实测），显式吃满整行
    if (m_topRow)
        m_topRow->setSizes({m_topRow->width()});
}

void MainWindow::onMagnifierWheelZoom(int delta, QPoint videoPos)
{
    if (!m_magnifier)
        createMagnifier();

    if (m_magnifier) {
        m_magnifier->zoomAtPoint(delta, videoPos);
    }
}

void MainWindow::showVideoContextMenu(const QPoint &pos)
{
    QMenu menu;

    if (m_chartPanel->isABRegionSet()) {
        QAction *loopAction = menu.addAction(m_chartPanel->isABLoop()
            ? lang("关闭循环", "Disable Loop")
            : lang("开启循环", "Enable Loop"));
        QAction *clearABAction = menu.addAction(lang("清除 A/B 区域", "Clear A/B Region"));
        QAction *chosen = menu.exec(m_videoWidget->overlay()->mapToGlobal(pos));
        if (chosen == loopAction) {
            m_chartPanel->setABLoop(!m_chartPanel->isABLoop());
        } else if (chosen == clearABAction) {
            m_chartPanel->clearAB();
        }
    } else {
        if (m_magnifier) {
            menu.addAction(lang("关闭放大镜", "Close Magnifier"));
            QAction *invertAction = menu.addAction(lang("反向平移", "Invert Pan"));
            invertAction->setCheckable(true);
            invertAction->setChecked(m_magnifier->isinvertPan());
            QAction *chosen = menu.exec(m_videoWidget->overlay()->mapToGlobal(pos));
            if (m_magnifier && chosen && chosen->text() == lang("关闭放大镜", "Close Magnifier")) {
                removeMagnifier();
            } else if (chosen == invertAction) {
                m_magnifier->setInvertPan(invertAction->isChecked());
            }
        } else {
            menu.exec(m_videoWidget->overlay()->mapToGlobal(pos));
        }
    }
}

void MainWindow::updatePinnedImage(const QImage &frame)
{
    if (!m_pinned || m_pinnedRect.isEmpty() || frame.isNull())
        return;
    // 同步源视频原生分辨率（帧坐标换算基准；videoSizeChanged 仅在 load 时发出一次，
    // 而 PinnedWidget 跨视频存活，故每帧同步，赋值零开销）
    if (m_videoEngine)
        m_pinned->setVideoSize(m_videoEngine->videoWidth(), m_videoEngine->videoHeight());
    m_pinned->setPinnedImage(frame, m_pinnedRect);
}


