#include "segment_export_engine.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <algorithm>
}

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QFontMetrics>
#include <QPainter>
#include <QProcess>
#include <QThread>
#include <QJsonArray>
#include <QJsonDocument>
#include <QCryptographicHash>
#include <QDir>
#include <cmath>







#include "infrastructure/tool_paths.h"
#include "compose_render.h"
#include "theme.h"
#include "domain/roi_model.h"   // ROI 调色板（读数分段与框同色）
#include "displayadjust.h"   // applyDisplayLut：放大镜显示链 LUT（纯数据+QImage，无 Widgets）

namespace {
constexpr const char *kErrPrefix = "[SEGMENT_EXPORT] ";

/// ffmpeg stderr 旁车日志路径（<产物>.ffmpeg.log）
static QString ffmpegLogPath(const QString &outputPath)
{
    return outputPath + QStringLiteral(".ffmpeg.log");
}

/// 启动 ffmpeg 前统一接线：stderr 落文件。
/// 缘由（2026-09-24 真机 4 路宫格实测）：QProcess 的 stderr 管道在工作线程里
/// 无人读（本线程不跑事件循环），为 4096 字节；源越多开场信息（banner+逐路
/// Input 块）越大，写满后 ffmpeg 永久阻塞在 stderr 写、**再不读 stdin**
/// （实测 ReadTransferCount=0 / WriteTransferCount=2366 / 进度恒 0%）。
/// 落文件后即使错误刷屏也不会阻塞，且失败可留证（成功由调用方删除）。
static void attachFfmpegStderrLog(QProcess *proc, QStringList *args, const QString &outputPath)
{
    if (args && !args->contains(QStringLiteral("-nostats")))
        args->insert(1, QStringLiteral("-nostats"));   // 紧跟 -y：全局选项，先于 -i
    const QString log = ffmpegLogPath(outputPath);
    QFile::remove(log);
    proc->setStandardErrorFile(log, QIODevice::WriteOnly | QIODevice::Truncate);
}

/// 失败时的 stderr 尾部（stderr 已落文件，不再走管道）
static QString ffmpegStderrTail(const QString &outputPath, int maxBytes)
{
    QFile f(ffmpegLogPath(outputPath));
    if (!f.open(QIODevice::ReadOnly))
        return QString();
    return QString::fromLocal8Bit(f.readAll().right(maxBytes)).trimmed();
}

/// 成功后清理旁车日志（失败保留：用户可看、可入报告）
static void removeFfmpegStderrLog(const QString &outputPath)
{
    QFile::remove(ffmpegLogPath(outputPath));
}

/// 收尾等待（有界）：C4 对外部进程的同步等待必须有超时——背压保证收尾待消化
/// ≤256MB（数秒级），180s 不到即视为异常，杀进程并把日志尾部带回给用户。
static bool waitFfmpegFinishBounded(QProcess *proc, int timeoutMs = 180000)
{
    if (proc->waitForFinished(timeoutMs))
        return true;
    proc->kill();
    proc->waitForFinished(5000);
    return false;
}

/// 源文件存在性预检（多机/合成）：缺失即类型化报错。
/// 不做预检的后果：ffmpeg 拿到不存在的 -i 只能报错，而此前该错误被
/// “stderr 管道无人读” 吞成永久卡死——用户看到的是进度 0% 假死，
/// 而不是“文件已移动”。labels 与 paths 同序（可空）：报错逐条给「机位/来源：路径」。
static bool checkSourcesExist(const QStringList &paths, QString *err,
                              const QStringList &labels = QStringList())
{
    QStringList missing;
    for (int i = 0; i < paths.size(); ++i) {
        const QString &f = paths.at(i);
        if (QFileInfo::exists(f))
            continue;
        const QString label = (i < labels.size() && !labels.at(i).isEmpty())
            ? labels.at(i) + QStringLiteral("：") : QString();
        const QString item = label + f;
        if (!missing.contains(item))
            missing << item;
    }
    if (missing.isEmpty())
        return true;
    if (err)
        *err = QStringLiteral("源文件不存在（可能已移动/改名，请用案件「批量重新定位」重新指向后重试）：")
               + missing.join(QStringLiteral("；"));
    return false;
}

/// 编码器探测（P-68④ 实锤：LGPL 版 ffmpeg 无 libx264；按 ffmpeg 二进制路径缓存）
/// 优先 libx264（画质/体积最优）→ libopenh264（LGPG 版自带）→ h264_mf（Windows 保底）
QString pickH264Encoder(const QString &ffmpegPath)
{
    static QHash<QString, QString> cache;
    const auto it = cache.constFind(ffmpegPath);
    if (it != cache.constEnd())
        return it.value();
    QString enc = QStringLiteral("h264_mf");
    QProcess probe;
    probe.start(ffmpegPath, {QStringLiteral("-hide_banner"),
                             QStringLiteral("-encoders")});
    if (probe.waitForFinished(8000)) {
        const QString out = QString::fromLocal8Bit(probe.readAllStandardOutput());
        if (out.contains(QStringLiteral("libx264")))
            enc = QStringLiteral("libx264");
        else if (out.contains(QStringLiteral("libopenh264")))
            enc = QStringLiteral("libopenh264");
    }
    cache.insert(ffmpegPath, enc);
    return enc;
}

/// P2.7 提速：编码器实跑冒烟（1s testsrc2 → null）。nvenc 在名单≠能用（无 GPU/驱动崩
/// 会在运行期才炸），故逐候选实编码验证；结果按 ffmpeg 路径缓存。
bool encoderWorks(const QString &ffmpegPath, const QString &enc)
{
    QProcess p;
    p.start(ffmpegPath, {QStringLiteral("-v"), QStringLiteral("error"),
                         QStringLiteral("-f"), QStringLiteral("lavfi"),
                         QStringLiteral("-i"),
                         QStringLiteral("testsrc2=size=320x240:rate=5:duration=1"),
                         QStringLiteral("-c:v"), enc,
                         QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"),
                         QStringLiteral("-f"), QStringLiteral("null"),
                         QStringLiteral("-")});
    if (!p.waitForFinished(15000)) {
        p.kill();
        p.waitForFinished(2000);
        return false;
    }
    return p.exitCode() == 0;
}

/// 速度优先选型（合成/复合导出用；runMultiCam 冻结路径仍用 pickH264Encoder）：
/// h264_nvenc（硬编，RTX 系数倍速）→ libx264 veryfast → openh264 → h264_mf
QString pickH264EncoderFast(const QString &ffmpegPath)
{
    static QHash<QString, QString> cache;
    const auto it = cache.constFind(ffmpegPath);
    if (it != cache.constEnd())
        return it.value();
    QString enc = QStringLiteral("h264_mf");
    QProcess probe;
    probe.start(ffmpegPath, {QStringLiteral("-hide_banner"),
                             QStringLiteral("-encoders")});
    QString listed;
    if (probe.waitForFinished(8000))
        listed = QString::fromLocal8Bit(probe.readAllStandardOutput());
    for (const QString &cand : {QStringLiteral("h264_nvenc"), QStringLiteral("libx264"),
                                QStringLiteral("libopenh264"), QStringLiteral("h264_mf")}) {
        if (listed.contains(cand) && encoderWorks(ffmpegPath, cand)) {
            enc = cand;
            break;
        }
    }
    cache.insert(ffmpegPath, enc);
    return enc;
}

/// 各编码器画质/速度参数（演示片口径：视觉无损优先，体积其次）
QStringList h264QualityArgsFast(const QString &enc)
{
    if (enc == QStringLiteral("h264_nvenc"))
        return {QStringLiteral("-preset"), QStringLiteral("p4"),
                QStringLiteral("-cq"), QStringLiteral("21")};
    if (enc == QStringLiteral("libx264"))
        return {QStringLiteral("-preset"), QStringLiteral("veryfast"),
                QStringLiteral("-crf"), QStringLiteral("18")};
    return {QStringLiteral("-b:v"), QStringLiteral("8M")};
}
}

/// OSD 时刻文案（v1.19.4 用户「显示的时间要标明是北京时间」）：见头文件说明。
QString SegmentExportEngine::osdTimeLabel(const TimeCalibration &cal, qint64 streamMs)
{
    auto hhmmss = [](qint64 ms) {
        ms = qMax<qint64>(0, ms);
        return QStringLiteral("%1:%2:%3")
            .arg(ms / 3600000, 2, 10, QLatin1Char('0'))
            .arg(ms / 60000 % 60, 2, 10, QLatin1Char('0'))
            .arg(ms / 1000 % 60, 2, 10, QLatin1Char('0'));
    };
    if (cal.isValid()) {
        if (cal.dateKnown)
            return QStringLiteral("北京时间 ")
                + QDateTime::fromMSecsSinceEpoch(cal.beijingMsOf(streamMs))
                      .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
        return QStringLiteral("监控时间 ") + hhmmss(cal.wallMsOf(streamMs));
    }
    return QStringLiteral("流内时间 ") + hhmmss(streamMs);
}

/// OSD 行自适应字号（v1.19.4：读数追加多个 ROI 后行会变长，22px 放不下就往
/// 下缩到 16px，保证不被裁字；单路与合成单路共用）
static QFont fitOsdFont(const QFont &base, const QString &text, int maxW)
{
    QFont f = base;
    f.setBold(true);
    int px = 22;
    f.setPixelSize(px);
    while (px > 16 && QFontMetrics(f).horizontalAdvance(text) > maxW)
        f.setPixelSize(--px);
    return f;
}

/// OSD 整行分段着色（v1.19.5 用户：ROI 读数每段要跟画面上的 ROI 框同色）。
/// runs 里已含分隔符与案件号段；底板/自适应字号沿用旧版式（整行宽度不变）。
static void drawOsdRuns(QPainter &painter, const QRect &osdRect,
                        const QVector<QPair<QString, QColor>> &runs)
{
    if (runs.isEmpty())
        return;
    QString joined;
    for (const auto &r : runs)
        joined += r.first;
    painter.setFont(fitOsdFont(painter.font(), joined, osdRect.width() - 12));
    const QFontMetrics fm(painter.font());
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(0, 0, 0, 140));
    painter.drawRoundedRect(osdRect.adjusted(-6, -2, 6, 2), 6, 6);
    int x = osdRect.left();
    for (const auto &r : runs) {
        const int w = fm.horizontalAdvance(r.first);
        painter.setPen(r.second);
        painter.drawText(QRect(x, osdRect.top(), w + 2, osdRect.height()),
                         Qt::AlignVCenter | Qt::AlignLeft, r.first);
        x += w;
    }
}

QString SegmentExportEngine::roiReadoutText(const RoiBurnData &roi, qint64 srcMs)
{
    QStringList parts;
    for (const auto &run : roiReadoutRuns(roi, srcMs))
        parts << run.first;
    return parts.join(QStringLiteral("  "));
}

QVector<QPair<QString, QColor>> SegmentExportEngine::roiReadoutRuns(
    const RoiBurnData &roi, qint64 srcMs)
{
    QVector<QPair<QString, QColor>> runs;
    if (!roi.hasLum())
        return runs;
    // 与主画面游标读数（ChartPanel::updateCursorPosition 的 R1:xx.xx）同款：
    // 两位小数、按亮度条目序编号、空格分隔；该时刻无值（分析未覆盖）的行跳过，
    // 但编号仍按行序推进，避免后面的 ROI 串号。
    // 颜色：与 ROI 框同一张调色板（矩形 regionColor / 多边形 polygonColor），
    // 用户一眼能把读数和画面上的框对上（v1.19.5 用户要求）。
    int rectLabel = 0, polyLabel = 0;
    for (int r = 0; r < roi.lumRows.size(); ++r) {
        const bool isPoly = r < roi.lumEntries.size()
                            && roi.lumEntries[r].type == DataEntry::Polygon;
        const QString tag = isPoly ? QStringLiteral("P%1").arg(++polyLabel)
                                   : QStringLiteral("R%1").arg(++rectLabel);
        const qreal v = roi.valueAt(r, srcMs);
        if (std::isnan(double(v)))
            continue;
        // 颜色索引按 roiId 对回几何列表（画面框的顺序），条目序与几何序不一致
        // 时也不会串色；没有 id 时退回编号序
        const int entryId = (r < roi.lumEntries.size()) ? roi.lumEntries[r].roiId : -1;
        int colorIndex = isPoly ? polyLabel - 1 : rectLabel - 1;
        if (entryId > 0) {
            const int idx = isPoly ? roi.polyIds.indexOf(entryId)
                                   : roi.rectIds.indexOf(entryId);
            if (idx >= 0)
                colorIndex = idx;
        }
        const QColor color = isPoly ? RoiModel::polygonColor(colorIndex)
                                    : RoiModel::regionColor(colorIndex);
        runs.append(qMakePair(QStringLiteral("%1:%2").arg(tag).arg(double(v), 0, 'f', 2),
                              color));
    }
    return runs;
}

SegmentExportEngine::SegmentExportEngine(QObject *parent)
    : QObject(parent)
{
}

SegmentExportEngine::~SegmentExportEngine()
{
    cancel();
    if (m_thread) {
        m_thread->wait(5000);
        delete m_thread;
        m_thread = nullptr;
    }
}

bool SegmentExportEngine::isRunning() const { return m_running; }

void SegmentExportEngine::cancel()
{
    m_cancelled = true;
}

// ---------------------------------------------------------------------------
// 纯函数：音频滤镜链与布局
// ---------------------------------------------------------------------------

QStringList SegmentExportEngine::atempoChain(double rate)
{
    // atempo 单级合法域 [0.5, 2.0]；超出则级联分解
    QStringList chain;
    double r = rate;
    while (r > 2.0 + 1e-9) { chain << QStringLiteral("atempo=2.0"); r /= 2.0; }
    while (r < 0.5 - 1e-9) { chain << QStringLiteral("atempo=0.5"); r *= 2.0; }
    if (qAbs(r - 1.0) > 1e-9)
        chain << QStringLiteral("atempo=%1").arg(r, 0, 'f', 4);
    if (chain.isEmpty())
        chain << QStringLiteral("atempo=1.0");   // 保底合法（concat 一致性）
    return chain;
}

QString SegmentExportEngine::buildAudioFilterChain(const speedplan::SpeedPlan &plan,
                                                   const QString &inputLabel)
{
    QVector<QPair<qint64, qint64>> ranges;
    QVector<double> rates;
    for (int i = 0; i < plan.segmentCount(); ++i) {
        qint64 s, e;
        plan.segmentBounds(i, &s, &e);
        ranges.append({s, e});
        rates.append(plan.segmentRate(i));
    }
    return buildAudioFilterChainRanges(rates, ranges, inputLabel);
}

QString SegmentExportEngine::buildAudioFilterChainRanges(
    const QVector<double> &rates,
    const QVector<QPair<qint64, qint64>> &streamRanges,
    const QString &inputLabel)
{
    const int n = streamRanges.size();
    QStringList parts;
    for (int i = 0; i < n; ++i) {
        const double r = (i < rates.size()) ? rates.at(i) : 1.0;
        QString chain = QStringLiteral("[%1]atrim=start=%2:end=%3,asetpts=PTS-STARTPTS")
                            .arg(inputLabel)
                            .arg(streamRanges[i].first / 1000.0, 0, 'f', 3)
                            .arg(streamRanges[i].second / 1000.0, 0, 'f', 3);
        for (const QString &at : atempoChain(r))
            chain += QLatin1Char(',') + at;
        chain += QStringLiteral("[a%1]").arg(i);
        parts << chain;
    }
    QStringList inputs;
    for (int i = 0; i < n; ++i)
        inputs << QStringLiteral("[a%1]").arg(i);
    parts << QStringLiteral("%1concat=n=%2:v=0:a=1[aout]").arg(inputs.join(QString()), QString::number(n));
    return parts.join(QStringLiteral(";"));
}

/// 放大镜 PIP 绘制（单路/多机共用）：cell 右下角嵌入放大内容（38% 宽，
/// 上限 45% 高），Accent 描边 + 「放大镜 ×N」角标（真机反馈：导出画面
/// 应包含放大镜画面）
/// v1.15.3 主界面同款放大镜源区域标记：金色四角括号（衬影+主体）+ 倍率徽章。
/// 样式复制自 FrameAnnotation::drawMagnifierIndicator（v1.17.0 C0 前为 OverlayWidget 静态；引擎层不依赖 widget）。
static void drawMagnifierBrackets(QPainter &painter, const QRect &rect,
                                  qreal zoom, int penWidth, int fontPx)
{
    if (!rect.isValid() || rect.isEmpty())
        return;
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, false);
    const QColor accent(Theme::Accent);
    const int arm = qBound(8, qMin(rect.width(), rect.height()) / 4, 40);
    const int w = qMax(1, penWidth);
    auto brackets = [&](const QPoint &off, const QColor &color, int width) {
        painter.setPen(QPen(color, width, Qt::SolidLine, Qt::SquareCap));
        const int l = rect.left() + off.x(), t = rect.top() + off.y();
        const int r = rect.right() + off.x(), b = rect.bottom() + off.y();
        painter.drawLine(l, t, l + arm, t);
        painter.drawLine(l, t, l, t + arm);
        painter.drawLine(r, t, r - arm, t);
        painter.drawLine(r, t, r, t + arm);
        painter.drawLine(l, b, l + arm, b);
        painter.drawLine(l, b, l, b - arm);
        painter.drawLine(r, b, r - arm, b);
        painter.drawLine(r, b, r, b - arm);
    };
    brackets(QPoint(w, w), QColor(0, 0, 0, 160), w);
    brackets(QPoint(0, 0), accent, w);
    if (zoom > 0.0) {
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(0, 0, 0, 160));
        painter.drawRect(QRect(rect.left(), rect.top(), 64, 18));
        painter.setPen(accent);
        QFont f = painter.font();
        f.setPixelSize(qMax(10, fontPx));
        f.setBold(true);
        painter.setFont(f);
        painter.drawText(QRect(rect.left() + 2, rect.top(), 60, 18),
                         Qt::AlignVCenter | Qt::AlignLeft,
                         QStringLiteral("×%1").arg(zoom, 0, 'f', 1));
    }
    painter.restore();
}

static void drawPipImage(QPainter &painter, const QRect &cell,
                         const QImage &content, qreal zoomForBadge)
{
    if (content.isNull() || cell.width() < 120)
        return;
    int w = int(cell.width() * 0.38);
    int h = int(qreal(w) * content.height() / qMax(1, content.width()));
    const int maxH = int(cell.height() * 0.45);
    if (h > maxH) {
        h = maxH;
        w = int(qreal(h) * content.width() / qMax(1, content.height()));
    }
    const QRect dst(cell.right() - w - 8, cell.bottom() - h - 8, w, h);
    painter.drawImage(dst, content);
    painter.setPen(QPen(QColor(Theme::Accent), 2));
    painter.setBrush(Qt::NoBrush);
    painter.drawRect(dst);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(0, 0, 0, 160));
    painter.drawRect(QRect(dst.left(), dst.top(), 76, 18));
    painter.setPen(QColor(Theme::Accent));
    QFont f = painter.font();
    f.setPixelSize(12);
    painter.setFont(f);
    painter.drawText(QRect(dst.left() + 4, dst.top(), 72, 18),
                     Qt::AlignVCenter | Qt::AlignLeft,
                     QStringLiteral("放大镜 ×%1").arg(zoomForBadge, 0, 'f', 1));
}

/// 放大镜「左右同框」绘制（单路复合导出 run 与合成单视频段 runCompose 共用，
/// 避免两处版式漂移）：左 = 源画面（原始像素，取景区金色四角括号 + ×N 徽章，
/// 与主界面视频面板同款）+ 右 = 放大视图。
/// 所见即所得：右半走放大镜显示链（裁剪 → 旋转 → 画面调节 LUT，与放大镜面板
/// 逐位一致，仅缩放比例不同）；恒等（旋转 0 + 空表）时与旧版产物逐位相同。
/// @param lut 放大镜显示链 LUT（256 字节；空/长度不符 = 恒等）
/// @param leftRect 出参：左半实际显示矩形（ROI/标注按它映射；可空）
/// @param roi 非空 → 右半放大视图也画 ROI（v1.19.4 用户：放大镜里没有 ROI）
/// @return false = 无有效取景或画面区过窄 → 调用方回落满幅居中
static bool drawMagnifierSplit(QPainter &painter, const QRect &videoRect,
                               const QImage &frame, const QRect &srcRectIn,
                               int rotation, qreal zoom, const QByteArray &lut,
                               QRect *leftRect = nullptr,
                               const SegmentExportEngine::RoiBurnData *roi = nullptr)
{
    if (frame.isNull() || videoRect.width() < 240 || videoRect.height() <= 0)
        return false;
    const QRect src = srcRectIn.intersected(QRect(0, 0, frame.width(), frame.height()));
    if (src.isEmpty())
        return false;

    const int halfW = videoRect.width() / 2 - 3;
    const QRect leftHalf(videoRect.x(), videoRect.y(), halfW, videoRect.height());
    const QRect rightHalf(videoRect.x() + halfW + 6, videoRect.y(),
                          videoRect.width() - halfW - 6, videoRect.height());

    // ---- 左：源画面（等比居中）+ 取景括号（主界面同款：衬影+主体+倍率徽章）----
    const QImage scaledL = frame.scaled(leftHalf.size(), Qt::KeepAspectRatio,
                                        Qt::SmoothTransformation);
    const QRect dispL(leftHalf.x() + (leftHalf.width() - scaledL.width()) / 2,
                      leftHalf.y() + (leftHalf.height() - scaledL.height()) / 2,
                      scaledL.width(), scaledL.height());
    painter.drawImage(dispL, scaledL);
    if (leftRect)
        *leftRect = dispL;
    {
        const double sx = double(dispL.width()) / frame.width();
        const double sy = double(dispL.height()) / frame.height();
        const QRect mk(dispL.x() + int(src.x() * sx), dispL.y() + int(src.y() * sy),
                       qMax(1, int(src.width() * sx)), qMax(1, int(src.height() * sy)));
        drawMagnifierBrackets(painter, mk, zoom, qMax(1, dispL.height() / 540),
                              qMax(10, dispL.height() / 36));
    }

    // ---- 右：放大视图（与放大镜面板同一显示链）----
    QImage crop = frame.copy(src);
    if (rotation % 360 != 0)
        crop = crop.transformed(QTransform().rotate(rotation));
    crop = applyDisplayLut(crop, lut.size() == 256 ? lut : QByteArray());
    const QImage scaledR = crop.scaled(rightHalf.size(), Qt::KeepAspectRatio,
                                      Qt::SmoothTransformation);
    const int rx = rightHalf.x() + (rightHalf.width() - scaledR.width()) / 2;
    const int ry = rightHalf.y() + (rightHalf.height() - scaledR.height()) / 2;
    painter.drawImage(rx, ry, scaledR);
    // v1.19.4（用户）：放大视图里也要有 ROI（按取景框 + 显示旋转映射，裁到视图内）
    if (roi && roi->hasRoi())
        drawRoiOverlayInView(painter, QRect(rx, ry, scaledR.width(), scaledR.height()),
                             src, rotation, *roi);
    return true;
}

void SegmentExportEngine::layoutRects(const QSize &canvas, bool hasChart, bool hasSpec,
                                      QRect *videoRect, QRect *chartRect, QRect *specRect)
{
    const int W = canvas.width(), H = canvas.height();
    const int pad = 8;
    const int panels = (hasChart ? 1 : 0) + (hasSpec ? 1 : 0);
    int panelH = 0;
    if (panels == 2)
        panelH = 400;             // 曲线 200 + 语谱 192 + 间隔
    else if (panels == 1)
        panelH = 240;
    const QRect video(pad, pad, W - 2 * pad, H - panelH - 2 * pad - (panels ? pad : 0));
    if (videoRect) *videoRect = video;
    int y = video.bottom() + 1 + (panels ? pad : 0);
    if (chartRect) {
        *chartRect = hasChart
            ? QRect(pad, y, W - 2 * pad, panels == 2 ? 200 : 240) : QRect();
        if (hasChart)
            y += chartRect->height() + pad;
    }
    if (specRect) {
        *specRect = hasSpec
            ? QRect(pad, y, W - 2 * pad, panels == 2 ? 192 : 240) : QRect();
    }
}

// ---------------------------------------------------------------------------
// 启动 / 工作线程
// ---------------------------------------------------------------------------

void SegmentExportEngine::start(const Params &p)
{
    if (m_running) {
        emit finished(false, QLatin1String(kErrPrefix) + QStringLiteral("引擎忙"));
        return;
    }
    // 合成导出 P1 双模式参数校验：segments 非空时 plan/sourcePath 豁免
    if (p.evidenceCopy) {
        if (p.segments.isEmpty() || p.outputPath.isEmpty()) {
            emit finished(false, QLatin1String(kErrPrefix)
                             + QStringLiteral("参数非法（证据模式需片段序列与输出路径）"));
            return;
        }
        for (const auto &s : p.segments)
            if (s.isLanes()) {
                emit finished(false, QLatin1String(kErrPrefix)
                                 + QStringLiteral("证据模式仅支持单视频片段（宫格需重编码，请用演示模式）"));
                return;
            }
    } else if (!p.segments.isEmpty()) {
        if (p.outputPath.isEmpty() || p.canvas.isEmpty() || p.outFps <= 0.0) {
            emit finished(false, QLatin1String(kErrPrefix)
                             + QStringLiteral("参数非法（路径/画布/帧率）"));
            return;
        }
        for (const auto &s : p.segments) {
            if (s.inMs < 0 || s.outMs <= s.inMs || s.rate < 0.24 || s.rate > 64.01) {
                emit finished(false, QLatin1String(kErrPrefix)
                                 + QStringLiteral("片段参数非法（区间/速率）"));
                return;
            }
            if (s.isLanes()) {
                // 多通道段校验：2~4 路；合并轨暂不支持（同多机选段导出口径）；
                // 每路须已校时或临时路（有 tempOffset 映射），否则墙钟无义
                if (s.lanes.size() < 2 || s.lanes.size() > 4) {
                    emit finished(false, QLatin1String(kErrPrefix)
                                     + QStringLiteral("多通道段须 2~4 路机位"));
                    return;
                }
                for (const auto &l : s.lanes) {
                    if (l.isMerged()) {
                        emit finished(false, QLatin1String(kErrPrefix)
                                         + QStringLiteral("合并轨暂不支持合成导出（同多机播放窗口径）"));
                        return;
                    }
                    if (!l.calibrated && !l.temporary) {
                        emit finished(false, QLatin1String(kErrPrefix)
                                         + QStringLiteral("机位「%1」未校时，无法对齐同屏").arg(l.displayName));
                        return;
                    }
                }
            } else if (s.sourcePath.isEmpty()) {
                emit finished(false, QLatin1String(kErrPrefix)
                                 + QStringLiteral("片段参数非法（源路径为空）"));
                return;
            }
        }
    } else if (!p.plan.isValid() || p.outputPath.isEmpty()
        || (p.lanes.isEmpty() && p.sourcePath.isEmpty())
        || p.canvas.isEmpty() || p.outFps <= 0.0) {
        emit finished(false, QLatin1String(kErrPrefix)
                         + QStringLiteral("参数非法（选段/路径/画布/帧率）"));
        return;
    }
    m_params = p;
    m_cancelled = false;
    m_running = true;
    m_thread = QThread::create([this]() { run(); });
    connect(m_thread, &QThread::finished, this, [this]() {
        m_running = false;
        m_thread->deleteLater();
        m_thread = nullptr;
    });
    m_thread->start();
}

namespace {

/// 水平重映射：把 [A,B] 线性底图按分段变速映射 warp 成输出时间轴宽度
/// （输出列 x ↔ outMs ↔ srcMs ↔ 底图列）。每导出一次一图，亚秒级。
QImage warpStripByPlan(const QImage &base, const speedplan::SpeedPlan &plan,
                       int outW, int outH)
{
    if (base.isNull() || outW <= 0 || outH <= 0)
        return QImage();
    QImage src = base.convertToFormat(QImage::Format_ARGB32);
    QImage dst(outW, outH, QImage::Format_ARGB32);
    dst.fill(QColor(Theme::BgPanel));
    const double outDur = plan.outputDurationMs();
    const double span = double(plan.bMs - plan.aMs);
    if (outDur <= 0.0 || span <= 0.0)
        return dst;
    const int bw = src.width();
    for (int x = 0; x < outW; ++x) {
        const double outMs = (double(x) + 0.5) / outW * outDur;
        const double srcMs = plan.sourceMsAtOutputMs(outMs);
        const int bx = qBound(0, int((srcMs - plan.aMs) / span * bw), bw - 1);
        for (int y = 0; y < outH; ++y) {
            const int sy = qMin(src.height() - 1, int(double(y) / outH * src.height()));
            dst.setPixel(x, y, src.pixel(bx, sy));
        }
    }
    return dst;
}

} // namespace

void SegmentExportEngine::run()
{
    const Params &p = m_params;
    if (p.evidenceCopy) {       // 合成导出 P1：证据模式（无损直拷）
        runEvidenceCopy();
        return;
    }
    if (!p.segments.isEmpty()) {   // 合成导出 P1：多段序列模式
        runCompose();
        return;
    }
    if (!p.lanes.isEmpty()) {   // P-68 第 10 条：多机模式（墙钟域 plan）
        runMultiCam();
        return;
    }
    auto fail = [this](const QString &msg) {
        emit finished(false, QLatin1String(kErrPrefix) + msg);
    };

    // ---- 打开源（libav，只读）----

    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, p.sourcePath.toUtf8().constData(), nullptr, nullptr) < 0) {
        fail(QStringLiteral("无法打开源文件"));
        return;
    }
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        fail(QStringLiteral("流信息读取失败"));
        return;
    }
    int vstream = -1;
    for (unsigned i = 0; i < fmt->nb_streams; ++i)
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { vstream = int(i); break; }
    if (vstream < 0) {
        avformat_close_input(&fmt);
        fail(QStringLiteral("无视频流"));
        return;
    }
    bool hasAudio = false;
    for (unsigned i = 0; i < fmt->nb_streams; ++i)
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) { hasAudio = true; break; }

    const AVCodec *codec = avcodec_find_decoder(fmt->streams[vstream]->codecpar->codec_id);
    AVCodecContext *dec = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (!dec || avcodec_parameters_to_context(dec, fmt->streams[vstream]->codecpar) < 0
        || avcodec_open2(dec, codec, nullptr) < 0) {
        if (dec) avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        fail(QStringLiteral("解码器打开失败"));
        return;
    }
    const AVRational tb = fmt->streams[vstream]->time_base;
    dec->pkt_timebase = tb;   // 帧时间戳与 tb 同基（引擎测试对照验证）

    // v1.15.3 冻结根因（湛江遂溪 D15 实测）：部分 DVR 流的包时间戳从
    // start_time 起算（D15=62585s，非 0），而 aMs/bMs 是流内毫秒（从 0 起）——
    // 直接比较恒错，curPtsMs 恒压过 target，主循环永不拉新帧 → 全产物首帧。
    // 解法：seek 与帧位置都按 start_time 归一到流内毫秒（对齐
    // engine_test catchup-bench 的 startPtsUs+startMs 模型）。
    const qint64 startMs = (fmt->start_time != AV_NOPTS_VALUE)
        ? fmt->start_time / 1000 : 0;   // µs → ms；D15 = 62585001
    const qint64 seekUs = startMs * 1000LL + p.plan.aMs * 1000LL;   // 绝对µs
    if (avformat_seek_file(fmt, -1, INT64_MIN, seekUs, seekUs,
                           AVSEEK_FLAG_BACKWARD) < 0)
        av_seek_frame(fmt, vstream,
                      av_rescale_q(startMs + p.plan.aMs, AVRational{1, 1000}, tb),
                      AVSEEK_FLAG_BACKWARD);
    avcodec_flush_buffers(dec);

    SwsContext *sws = nullptr;
    auto frameToImage = [&](AVFrame *fr, QImage *out) -> bool {
        sws = sws_getCachedContext(sws, fr->width, fr->height, AVPixelFormat(fr->format),
                                   fr->width, fr->height, AV_PIX_FMT_RGBA,
                                   SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!sws)
            return false;
        QImage img(fr->width, fr->height, QImage::Format_RGBA8888);
        uint8_t *dst[4] = {img.bits(), nullptr, nullptr, nullptr};
        int dstStride[4] = {int(img.bytesPerLine()), 0, 0, 0};
        sws_scale(sws, fr->data, fr->linesize, 0, fr->height, dst, dstStride);
        *out = img;
        return true;
    };

    // ---- 启动 ffmpeg 编码子进程（rawvideo stdin 管道）----

    const QString ffmpeg = ToolPaths::findFfmpegPath();
    QStringList args;
    args << QStringLiteral("-y")
         << QStringLiteral("-f") << QStringLiteral("rawvideo")
         << QStringLiteral("-pix_fmt") << QStringLiteral("rgba")
         << QStringLiteral("-s") << QStringLiteral("%1x%2").arg(p.canvas.width()).arg(p.canvas.height())
         << QStringLiteral("-r") << QString::number(p.outFps, 'f', 3)
         << QStringLiteral("-i") << QStringLiteral("pipe:0");
    if (hasAudio)
        args << QStringLiteral("-i") << p.sourcePath;
    QString filter;
    if (hasAudio) {
        filter = buildAudioFilterChain(p.plan, QStringLiteral("1:a"));
        args << QStringLiteral("-filter_complex") << filter
             << QStringLiteral("-map") << QStringLiteral("0:v")
             << QStringLiteral("-map") << QStringLiteral("[aout]");
    } else {
        args << QStringLiteral("-map") << QStringLiteral("0:v");
    }
    const QString encoder = pickH264EncoderFast(ffmpeg);
    args << QStringLiteral("-c:v") << encoder
         << QStringLiteral("-pix_fmt") << QStringLiteral("yuv420p");
    args << h264QualityArgsFast(encoder);
    if (hasAudio)
        args << QStringLiteral("-c:a") << QStringLiteral("aac")
             << QStringLiteral("-b:a") << QStringLiteral("128k")
             << QStringLiteral("-shortest");
    args << p.outputPath;

    QProcess proc;
    proc.setProgram(ffmpeg);
    attachFfmpegStderrLog(&proc, &args, p.outputPath);   // 可能补 -nostats → 先于 setArguments
    proc.setArguments(args);
    proc.start();
    if (!proc.waitForStarted(10000)) {
        sws_freeContext(sws);
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        fail(QStringLiteral("ffmpeg 启动失败：") + proc.errorString());
        return;
    }

    // ---- 画布布局 + 底图 warp（一次）----

    QRect videoRect, chartRect, specRect;
    const bool hasChart = !p.chartBase.isNull();
    const bool hasSpec = !p.specBase.isNull();
    layoutRects(p.canvas, hasChart, hasSpec, &videoRect, &chartRect, &specRect);
    QImage chartStrip = hasChart ? warpStripByPlan(p.chartBase, p.plan,
                                                   chartRect.width(), chartRect.height()) : QImage();
    QImage specStrip = hasSpec ? warpStripByPlan(p.specBase, p.plan,
                                                 specRect.width(), specRect.height()) : QImage();

    const qint64 totalFrames = p.plan.outputFrameCount(p.outFps);
    const double outDur = p.plan.outputDurationMs();
    const QString srcBase = QFileInfo(p.sourcePath).completeBaseName();

    // ---- 解码-合成-写管道主循环 ----

    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    QImage curFrame;            // 当前源帧（RGBA）
    double curPtsMs = -1.0;
    bool eof = false;
    qint64 k = 0;
    QString errMsg;
    bool cancelled = false;

    auto pullNext = [&]() -> bool {   // 推进到下一解码帧（填 curFrame/curPtsMs）
        while (!eof) {
            if (m_cancelled) return false;
            int rr = av_read_frame(fmt, pkt);
            if (rr < 0) {   // EOF：flush
                av_packet_unref(pkt);
                avcodec_send_packet(dec, nullptr);
                eof = true;
                continue;
            }
            if (pkt->stream_index != vstream) { av_packet_unref(pkt); continue; }
            // v1.15.3 冻结修：流内位置以 packet 时间戳为准（stream time_base），
            // 不用 fr->best_effort_timestamp——部分 DVR HEVC 流的帧时间戳不随
            // 帧推进（湛江遂溪 D15 实测），用 fr 时间会致 curPtsMs 恒压过
            // target → 全产物复用首帧。与 engine_test catchup-bench 同源。
            const int64_t pktMs = (pkt->dts != AV_NOPTS_VALUE)
                ? av_rescale_q(pkt->dts, tb, AVRational{1, 1000}) - startMs
                : (pkt->pts != AV_NOPTS_VALUE
                       ? av_rescale_q(pkt->pts, tb, AVRational{1, 1000}) - startMs
                       : AV_NOPTS_VALUE);
            if (avcodec_send_packet(dec, pkt) < 0) { av_packet_unref(pkt); continue; }
            av_packet_unref(pkt);
            while (avcodec_receive_frame(dec, fr) == 0) {
                const double ms = (pktMs != AV_NOPTS_VALUE)
                    ? double(pktMs) : -1.0;
                if (ms < p.plan.aMs - 1.0) { av_frame_unref(fr); continue; }  // 关键帧前导丢弃
                if (!frameToImage(fr, &curFrame)) { av_frame_unref(fr); continue; }
                curPtsMs = ms;
                av_frame_unref(fr);
                return true;
            }
        }
        return false;
    };

    while (k < totalFrames) {
        if (m_cancelled) { cancelled = true; break; }
        const double target = p.plan.sourceMsAtOutputFrame(k, p.outFps);
        // 推进解码到覆盖 target（快放跳帧；慢放 target 前进慢则复用当前帧）
        while ((curPtsMs < 0.0 || curPtsMs < target - 0.5) && !eof) {
            if (!pullNext())
                break;
        }
        if (curFrame.isNull()) {
            if (!pullNext() || curFrame.isNull()) {
                errMsg = QStringLiteral("源解码失败（选段起点之后无可用帧）");
                break;
            }
        }

        // ---- 合成 ----
        QImage canvas(p.canvas, QImage::Format_RGBA8888);
        canvas.fill(Qt::black);
        {
            QPainter painter(&canvas);
            painter.setRenderHint(QPainter::SmoothPixmapTransform);
            QImage scaled = curFrame.scaled(videoRect.size(), Qt::KeepAspectRatio,
                                            Qt::SmoothTransformation);
            const int vx = videoRect.x() + (videoRect.width() - scaled.width()) / 2;
            const int vy = videoRect.y() + (videoRect.height() - scaled.height()) / 2;
            // v1.15.3 拍板：放大镜导出 = 主界面同款左右 50% 并列——
            // 左半边原图（源区域金色四角括号标记），右半边放大视图
            // （v1.18.x：右半走放大镜显示链——旋转+画面调节 LUT，与屏幕逐位一致）。
            QRect videoDisp(vx, vy, scaled.width(), scaled.height());
            bool magDrawn = false;
            if (p.magnifierPip) {
                QRect leftRect;
                magDrawn = drawMagnifierSplit(painter, videoRect, curFrame,
                                              p.magnifierSrcRect, p.magnifierRotation,
                                              p.magnifierZoom, p.magnifierLut, &leftRect,
                                              (p.burnRoi && p.roi.hasRoi())
                                                  ? &p.roi : nullptr);
                if (magDrawn)
                    videoDisp = leftRect;   // ROI/标注按左半实际显示区映射
            }
            if (!magDrawn)
                painter.drawImage(vx, vy, scaled);

            // v1.19.4（用户）：单路导出画面带 ROI 区域；亮度数值走底部读数行
            // （与主画面游标读数同款，见 osd 拼接处）。放大镜右半已由
            // drawMagnifierSplit 一并绘制。
            if (p.burnRoi && p.roi.hasRoi())
                drawRoiOverlay(painter, videoDisp, curFrame.size(), p.roi);

            const double outMs = double(k) * 1000.0 / p.outFps;
            // 光标对齐图表区坐标（原误按画布全宽算，右端溢出 pad 错位；
            // 顶部加三角柄读作「光标」——真机反馈误认为静态时间轴）
            auto drawCursor = [&](const QRect &rc) {
                const int cx = outDur > 0.0
                    ? rc.x() + int(outMs / outDur * rc.width()) : rc.x();
                painter.setPen(QPen(QColor(Theme::Accent), 2));
                painter.drawLine(cx, rc.top(), cx, rc.bottom());
                painter.setPen(Qt::NoPen);
                painter.setBrush(QColor(Theme::Accent));
                const QPoint tri[3] = { {cx - 6, rc.top()},
                                        {cx + 6, rc.top()},
                                        {cx, rc.top() + 8} };
                painter.drawPolygon(tri, 3);
            };
            if (!chartStrip.isNull()) {
                painter.drawImage(chartRect, chartStrip);
                // 标签竖标（选段内；输出域位置随变速 warp）
                for (const auto &lb : p.labels) {
                    if (lb.timeMs < p.plan.aMs || lb.timeMs > p.plan.bMs)
                        continue;
                    const double lo = p.plan.outputMsAtSourceMs(lb.timeMs);
                    const int lx = chartRect.x()
                        + int(lo / outDur * chartRect.width());
                    painter.setPen(QPen(lb.color, 2));
                    painter.drawLine(lx, chartRect.top(), lx, chartRect.bottom());
                    painter.setPen(lb.color);
                    QFont f = painter.font();
                    f.setPixelSize(11);
                    painter.setFont(f);
                    painter.drawText(QRect(lx + 3, chartRect.top() + 2, 200, 14),
                                     Qt::AlignLeft | Qt::AlignTop, lb.text);
                }
                drawCursor(chartRect);
            }
            if (!specStrip.isNull()) {
                painter.drawImage(specRect, specStrip);
                drawCursor(specRect);
            }
            if (p.burnOsd) {
                const double rate = p.plan.rateAtOutputMs(outMs);
                // v1.19.4（用户）：时刻文案必须标明口径（北京时间/监控时间/流内时间）
                const QString timeStr = osdTimeLabel(p.calibration, qint64(target));
                // v1.19.5（用户）：ROI 读数分段着色——每段与画面上的 ROI 框同色
                QVector<QPair<QString, QColor>> osdRuns;
                osdRuns.append(qMakePair(QStringLiteral("%1x · %2")
                                             .arg(rate, 0, 'g', 3).arg(timeStr),
                                         QColor(Theme::Accent)));
                if (p.burnRoi && p.roi.hasLum()) {
                    const auto roiRuns = roiReadoutRuns(p.roi, qint64(target));
                    if (!roiRuns.isEmpty()) {
                        osdRuns.append(qMakePair(QStringLiteral(" · "),
                                                 QColor(Theme::Accent)));
                        for (int i = 0; i < roiRuns.size(); ++i) {
                            if (i > 0)
                                osdRuns.append(qMakePair(QStringLiteral("  "),
                                                         QColor(Theme::Accent)));
                            osdRuns.append(roiRuns[i]);
                        }
                    }
                }
                if (!p.caseLabel.isEmpty())
                    osdRuns.append(qMakePair(QStringLiteral(" · 案件 %1")
                                                 .arg(p.caseLabel),
                                             QColor(Theme::Accent)));
                // 标签 OSD：播到标签时刻起烧录其内容，显示 5 秒后隐去
                // （多标签重叠取最新一个）
                const ChartLabel *activeLb = nullptr;
                for (const auto &lb : p.labels) {
                    if (lb.timeMs < p.plan.aMs || lb.timeMs > p.plan.bMs)
                        continue;
                    const double lo = p.plan.outputMsAtSourceMs(lb.timeMs);
                    if (outMs >= lo && outMs < lo + 5000.0)
                        activeLb = &lb;
                }
                const QRect osdRect(videoRect.left() + 12, videoRect.bottom() - 40,
                                    videoRect.width() - 24, 32);
                drawOsdRuns(painter, osdRect, osdRuns);
                // 标签 OSD 行（主行上方，标签色；显示 5 秒隐去）
                if (activeLb) {
                    const QRect lbRect(videoRect.left() + 12,
                                       osdRect.top() - 38,
                                       videoRect.width() - 24, 30);
                    painter.setPen(Qt::NoPen);
                    painter.setBrush(QColor(0, 0, 0, 160));
                    painter.drawRoundedRect(lbRect.adjusted(-6, -2, 6, 2), 6, 6);
                    painter.setPen(activeLb->color);
                    painter.drawText(lbRect, Qt::AlignVCenter | Qt::AlignLeft,
                                     QStringLiteral("🏷 %1").arg(activeLb->text));
                    painter.setPen(QColor(Theme::Accent));
                }
            }
        }
        const QByteArray bytes(reinterpret_cast<const char *>(canvas.constBits()),
                               canvas.sizeInBytes());
        qint64 written = 0;
        while (written < bytes.size()) {
            const qint64 w = proc.write(bytes.constData() + written,
                                        bytes.size() - written);
            if (w < 0) { errMsg = QStringLiteral("ffmpeg 管道写入失败"); break; }
            written += w;
            if (m_cancelled) break;
        }
        // 背压（P-68④ 实测隐患）：QProcess 写缓冲由管道写入线程异步排空，
        // 生产者（解码+合成）快于消费者（x264 编码）时缓冲无限膨胀——
        // 1080p 一帧 8.3MB，长选段可吃光内存。超阈值即等排空。
        while (proc.bytesToWrite() > 256ll * 1024 * 1024 && !m_cancelled) {
            if (!proc.waitForBytesWritten(5000))
                break;
        }
        if (!errMsg.isEmpty() || m_cancelled)
            break;
        ++k;
        if (k % 5 == 0 || k == totalFrames)
            emit progress(int(k), int(totalFrames));
    }

    // ---- 收尾 ----

    proc.closeWriteChannel();
    if (cancelled || m_cancelled) {
        proc.kill();
        proc.waitForFinished(3000);
        QFile::remove(p.outputPath);   // 半成品清理（P4 惯例）
        av_packet_free(&pkt);
        av_frame_free(&fr);
        sws_freeContext(sws);
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        emit finished(false, QStringLiteral("已取消"));
        return;
    }
    // 收尾等待有界：stderr 已落文件（无无人读管道→无死锁），180s 内必须退出
    const bool finishOk = waitFfmpegFinishBounded(&proc);
    const bool ok = !errMsg.isEmpty() ? false
                    : (finishOk && proc.exitStatus() == QProcess::NormalExit
                       && proc.exitCode() == 0);
    if (!finishOk && errMsg.isEmpty())
        errMsg = QStringLiteral("ffmpeg 收尾超时（180s 未退出）");
    if (!ok && errMsg.isEmpty())
        errMsg = QStringLiteral("ffmpeg 编码失败：") + ffmpegStderrTail(p.outputPath, 500);
    av_packet_free(&pkt);
    av_frame_free(&fr);
    sws_freeContext(sws);
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    if (!ok) {
        QFile::remove(p.outputPath);
        fail(errMsg);
        return;
    }
    removeFfmpegStderrLog(p.outputPath);   // 成功不留旁车
    emit progress(int(totalFrames), int(totalFrames));
    emit finished(true, p.outputPath);
}

// =============================================================================
// 多机模式（P-68 第 10 条）：墙钟域分段变速 + 瓦片宫格 + 覆盖条
// =============================================================================
namespace {

/// 单路顺序解码器（多机导出每路一个；只前进不后退——导出映射单调递增）
struct SeqDecoder {
    AVFormatContext *fmt = nullptr;
    AVCodecContext *dec = nullptr;
    SwsContext *sws = nullptr;
    AVPacket *pkt = nullptr;
    AVFrame *fr = nullptr;
    int vstream = -1;
    AVRational tb {0, 1};
    QImage cur;
    double curPtsMs = -1.0;
    bool eof = false;
    /// 容器起点（ms）：DVR/NVR 流的包 PTS 从 start_time 起算（如 33583s），
    /// 而调用方传的是流内 0 基毫秒——不归一会导致首帧 PTS 远大于 target，
    /// pullTo 永远“已覆盖” → 整路只解 1 帧（画面定格）。
    /// 修法与 run()/runCompose 单源段同款（v1.15.3 湛江遂溪冻结根因）。
    qint64 startTimeMs = 0;

    bool open(const QString &path, qint64 startMs, QString *err)
    {
        if (avformat_open_input(&fmt, path.toUtf8().constData(), nullptr, nullptr) < 0) {
            *err = QStringLiteral("无法打开");
            return false;
        }
        if (avformat_find_stream_info(fmt, nullptr) < 0) {
            *err = QStringLiteral("流信息失败");
            return false;
        }
        for (unsigned i = 0; i < fmt->nb_streams; ++i)
            if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                vstream = int(i);
                break;
            }
        if (vstream < 0) { *err = QStringLiteral("无视频流"); return false; }
        const AVCodec *codec = avcodec_find_decoder(fmt->streams[vstream]->codecpar->codec_id);
        dec = codec ? avcodec_alloc_context3(codec) : nullptr;
        if (!dec || avcodec_parameters_to_context(dec, fmt->streams[vstream]->codecpar) < 0
            || avcodec_open2(dec, codec, nullptr) < 0) {
            *err = QStringLiteral("解码器失败");
            return false;
        }
        tb = fmt->streams[vstream]->time_base;
        startTimeMs = (fmt->start_time != AV_NOPTS_VALUE) ? fmt->start_time / 1000 : 0;
        pkt = av_packet_alloc();
        fr = av_frame_alloc();
        if (startMs > 0 || startTimeMs > 0) {
            // seek 目标 = 容器起点 + 流内起点（绝对时间戳域）
            av_seek_frame(fmt, vstream,
                          av_rescale_q(startTimeMs + startMs, AVRational{1, 1000}, tb),
                          AVSEEK_FLAG_BACKWARD);
            avcodec_flush_buffers(dec);
        }
        return true;
    }

    /// 推进解码至覆盖 targetMs（返回 false = 取消）
    bool pullTo(double targetMs, qint64 discardBeforeMs, volatile bool *cancelled)
    {
        while ((curPtsMs < 0.0 || curPtsMs < targetMs - 0.5) && !eof) {
            if (*cancelled)
                return false;
            const int rr = av_read_frame(fmt, pkt);
            if (rr < 0) {
                av_packet_unref(pkt);
                avcodec_send_packet(dec, nullptr);
                eof = true;
                break;
            }
            if (pkt->stream_index != vstream) { av_packet_unref(pkt); continue; }
            if (avcodec_send_packet(dec, pkt) < 0) { av_packet_unref(pkt); continue; }
            av_packet_unref(pkt);
            while (avcodec_receive_frame(dec, fr) == 0) {
                const int64_t pts = (fr->best_effort_timestamp != AV_NOPTS_VALUE)
                                        ? fr->best_effort_timestamp : fr->pts;
                if (pts == AV_NOPTS_VALUE) { av_frame_unref(fr); continue; }
                const double ms = double(pts) * tb.num * 1000.0 / tb.den - startTimeMs;
                if (ms < discardBeforeMs - 1.0) { av_frame_unref(fr); continue; }
                sws = sws_getCachedContext(sws, fr->width, fr->height,
                                           AVPixelFormat(fr->format),
                                           fr->width, fr->height, AV_PIX_FMT_RGBA,
                                           SWS_BILINEAR, nullptr, nullptr, nullptr);
                if (sws) {
                    QImage img(fr->width, fr->height, QImage::Format_RGBA8888);
                    uint8_t *dst[4] = {img.bits(), nullptr, nullptr, nullptr};
                    int stride[4] = {int(img.bytesPerLine()), 0, 0, 0};
                    sws_scale(sws, fr->data, fr->linesize, 0, fr->height, dst, stride);
                    cur = img;
                    curPtsMs = ms;
                }
                av_frame_unref(fr);
                if (curPtsMs >= targetMs - 0.5)
                    return true;
            }
        }
        return true;
    }

    void close()
    {
        if (pkt) av_packet_free(&pkt);
        if (fr) av_frame_free(&fr);
        if (sws) sws_freeContext(sws);
        if (dec) avcodec_free_context(&dec);
        if (fmt) avformat_close_input(&fmt);
        fmt = nullptr; dec = nullptr; sws = nullptr; pkt = nullptr; fr = nullptr;
    }
};

} // namespace

int SegmentExportEngine::gridCellIndex(int lane, const QVector<int> &laneCell,
                                      int laneCount)
{
    if (lane < 0 || laneCount <= 0)
        return 0;
    if (lane >= laneCell.size())
        return qBound(0, lane, laneCount - 1);
    const int want = laneCell.at(lane);
    if (want < 0 || want >= laneCount)
        return qBound(0, lane, laneCount - 1);
    // 重复占用（脏数据）时仍按原顺序，避免两路重叠画在同一格
    for (int i = 0; i < laneCell.size() && i < laneCount; ++i) {
        if (i != lane && laneCell.at(i) == want)
            return qBound(0, lane, laneCount - 1);
    }
    return want;
}

// ---------------------------------------------------------------------------
// 单路烧录数据：ROI → 亮度行映射（v1.19.4 用户：逐帧 ROI 亮度量化）
// ---------------------------------------------------------------------------

int SegmentExportEngine::RoiBurnData::rowOfRect(int rectIndex) const
{
    if (rectIndex < 0 || rectIndex >= rects.size())
        return -1;
    if (!lumEntries.isEmpty()) {
        // 新格式（条目带 roiId）行序不再等于 ROI 序：分析后删过 ROI 时若按序
        // 回退，会把别的框的亮度贴到这个框上（图表此时是「无数据」）——只认 id，
        // 匹配不上就是这一路没数据。
        int maxId = 0;
        for (const DataEntry &e : lumEntries)
            maxId = qMax(maxId, e.roiId);
        if (maxId > 0) {
            const int id = rectIds.value(rectIndex, -1);
            if (id > 0)
                for (int r = 0; r < lumEntries.size(); ++r)
                    if (lumEntries[r].type == DataEntry::Rect
                        && lumEntries[r].roiId == id)
                        return r;
            return -1;
        }
        // 旧 .vla 条目无 roiId：矩形在前、多边形在后，按序取第 N 条矩形
        int seen = 0;
        for (int r = 0; r < lumEntries.size(); ++r)
            if (lumEntries[r].type == DataEntry::Rect && seen++ == rectIndex)
                return r;
        return -1;
    }
    return rectIndex < lumRows.size() ? rectIndex : -1;
}

int SegmentExportEngine::RoiBurnData::rowOfPolygon(int polyIndex) const
{
    if (polyIndex < 0 || polyIndex >= polygons.size())
        return -1;
    if (!lumEntries.isEmpty()) {
        int maxId = 0;
        for (const DataEntry &e : lumEntries)
            maxId = qMax(maxId, e.roiId);
        if (maxId > 0) {
            const int id = polyIds.value(polyIndex, -1);
            if (id > 0)
                for (int r = 0; r < lumEntries.size(); ++r)
                    if (lumEntries[r].type == DataEntry::Polygon
                        && lumEntries[r].roiId == id)
                        return r;
            return -1;
        }
        int seen = 0;
        for (int r = 0; r < lumEntries.size(); ++r)
            if (lumEntries[r].type == DataEntry::Polygon && seen++ == polyIndex)
                return r;
        return -1;
    }
    // 无条目信息：亮度行按「矩形段 + 多边形段」铺开
    const int row = rects.size() + polyIndex;
    return row < lumRows.size() ? row : -1;
}

qreal SegmentExportEngine::RoiBurnData::valueAt(int row, qint64 srcMs) const
{
    if (row < 0 || row >= lumRows.size() || lumTs.isEmpty())
        return qQNaN();
    const auto &values = lumRows[row];
    if (values.isEmpty())
        return qQNaN();
    // 分析没覆盖到该时刻（局部重分析/数据短于导出区间）→ 返回 NaN，
    // 不拿首/末帧的值冒充「逐帧亮度」
    const qint64 step = (lumTs.size() >= 2)
        ? qMax<qint64>(qint64(1),
                       (lumTs.last() - lumTs.first()) / (lumTs.size() - 1))
        : qint64(1000);
    if (srcMs < lumTs.first() - step / 2 || srcMs > lumTs.last() + step / 2)
        return qQNaN();
    // 最近邻：亮度逐帧（间隔=源帧时距），导出目标落在两帧之间时取更近的一帧
    auto it = std::lower_bound(lumTs.begin(), lumTs.end(), srcMs);
    int idx = int(it - lumTs.begin());
    if (idx >= lumTs.size()) {
        idx = lumTs.size() - 1;
    } else if (idx > 0) {
        const qint64 dPrev = srcMs - lumTs[idx - 1];
        const qint64 dNext = lumTs[idx] - srcMs;
        if (dPrev <= dNext)
            --idx;
    }
    if (idx >= values.size())
        return qQNaN();
    return values[idx];
}

// ---------------------------------------------------------------------------
// 单路派生（v1.18.x，用户拍板「导出里要能只导某一路视频」）
// 纯函数：只做参数换算，不解码、不探文件、不起 ffmpeg。
// ---------------------------------------------------------------------------

SegmentExportEngine::Params SegmentExportEngine::makeSingleLaneParams(
    const Params &gridParams, const QString &lanePath, int laneIndex)
{
    // 没选到路 → 原样返回宫格参数：绝不造 sourcePath 为空的段
    // （那种段会被 start() 判「片段参数非法」，这里宁可不改）
    if (lanePath.isEmpty())
        return gridParams;

    Params out = gridParams;    // 其余字段先整体沿用（输出/画布/帧率/plan/OSD/案件号/
                                // 校时表/.vla 表/放大镜/证据模式与签署人）

    // 派不出单路参数时的统一出口：清空一切「要导什么」的字段，让调用方据
    // segments.isEmpty() 明确提示，而不是静默改导整屏宫格或整支录像。
    auto noContent = [&gridParams, &lanePath]() {
        Params none = gridParams;
        none.sourcePath = lanePath;
        none.segments.clear();
        none.lanes.clear();
        none.laneCell.clear();
        none.laneZooms.clear();
        none.audioLane = -1;
        return none;
    };

    // ---- ① 找该机位数据：**只认路径**（换算必须与要导的源文件同源；按下标兜底
    //      会拿别路的墙钟基线去换算，导出内容就会串到另一路）----
    const SyncLaneData *lane = nullptr;
    const Params::ComposeSeg *tplSeg = nullptr;   // 区间口径模板段
    for (const auto &l : gridParams.lanes) {      // 顶层 lanes＝多机播放窗（plan 为墙钟域）
        if (l.path == lanePath) {
            lane = &l;
            break;
        }
    }
    for (const auto &s : gridParams.segments) {   // 合成模式：宫格段内各机位
        if (!s.isLanes())
            continue;
        if (!tplSeg)
            tplSeg = &s;
        if (lane)
            continue;
        for (const auto &l : s.lanes) {
            if (l.path == lanePath) {
                lane = &l;
                tplSeg = &s;
                break;
            }
        }
    }
    if (!lane) {
        // 该机位本来就是单视频段（工作台逐段模式）→ 它的区间已是流内域
        for (const auto &s : gridParams.segments) {
            if (!s.isLanes() && s.sourcePath == lanePath) {
                tplSeg = &s;
                break;
            }
        }
    }
    Q_UNUSED(laneIndex);   // 只用于面板里的选择，不进换算（见上：按路径认源）

    // ---- ② 区间：宫格域（墙钟）→ 该路流内 ----
    qint64 inMs = 0, outMs = 0;
    if (tplSeg && !tplSeg->isLanes()) {
        inMs = tplSeg->inMs;              // 已是流内域
        outMs = tplSeg->outMs;
    } else {
        if (!lane || lane->durationMs <= 0) {
            // 没有该路的墙钟数据 / 时长未回报 → 没法换算。绝不把墙钟毫秒当流内
            // 毫秒塞进去（那会让 seek 越过文件尾，最后报「段起点后无可用帧」）。
            return noContent();
        }
        qint64 a = gridParams.plan.aMs;   // 无模板段＝多机选段导出：plan 为墙钟域
        qint64 b = gridParams.plan.bMs;
        if (tplSeg) {                     // 宫格段的 inMs/outMs 同为墙钟域
            a = tplSeg->inMs;
            b = tplSeg->outMs;
        }
        // 与该路「有画面」的墙钟区间求交后再换算：缺画面的部分不进单路产物
        const qint64 wa = qMax(a, syncLaneWallStart(*lane));
        const qint64 wb = qMin(b, syncLaneWallEnd(*lane));
        if (wb <= wa) {
            // 各机位开机时间不同，「选段恰好没覆盖这一路」很常见 —— 明确交给
            // 调用方提示「该机位在这段里没有画面」，不回落成整路导出
            return noContent();
        }
        inMs = syncStreamOf(*lane, wa);
        outMs = syncStreamOf(*lane, wb);
    }
    if (lane && lane->durationMs > 0) {
        inMs = qBound<qint64>(0, inMs, lane->durationMs);
        outMs = qBound<qint64>(0, outMs, lane->durationMs);
    }
    if (outMs <= inMs)
        return noContent();

    // ---- ③ 速率：单段只能一个倍速 → 取 plan 首段速率（NaN/越界回落 1.0）----
    double rate = gridParams.plan.rates.isEmpty() ? 1.0 : gridParams.plan.rates.first();
    if (!(rate >= 0.25 && rate <= 64.0))
        rate = 1.0;

    // ---- ④ 组段：单视频段（lanes 空＝引擎的单路分支）----
    Params::ComposeSeg seg;
    seg.sourcePath = lanePath;
    seg.inMs = inMs;
    seg.outMs = outMs;
    seg.rate = rate;
    seg.lanes.clear();        // 空 lanes = 单视频段
    seg.laneCell.clear();     // 窗位映射只对宫格段有意义
    seg.annos.clear();        // 宫格标注轨不沿用（时刻/坐标是按合成画面配的）
    // v1.19.4（用户）：单路产物必须带 ROI 区域 + 逐帧 ROI 亮度——数据按该路
    // 自己的 .vla 载入（无 ROI/无亮度自动缺席，只导原画面）
    seg.burnRoi = true;
    seg.burnChart = false;    // 曲线条按宫格合成配的，单路不烧（亮度已逐帧标注）
    seg.audioLane = -1;       // 主听路只对宫格段有意义；单视频段音频取自身源
    seg.gridLayout = 0;
    seg.displayName.clear();  // 空＝自动（单视频段 OSD 不用它）

    out.sourcePath = lanePath;
    // P1（审查）：单路 OSD 的时间口径必须补上——宫格段是靠 lanes 里的 cal 得到
    // 北京时间，而单视频段走的是 calibrationByPath；不补的话同一选段会出现
    // 「宫格导出带日期、单路导出退化成流内 H:MM:SS」，取证交付物口径静默降级。
    if (lane && lane->calibrated && lane->cal.isValid())
        out.calibrationByPath.insert(lanePath, lane->cal);
    out.segments.clear();
    out.segments.append(seg);
    out.lanes.clear();        // 以下均为「按路下标对齐」字段：lanes 已空，留着就是
    out.laneCell.clear();     // 悬空下标（compose 分支本就不读它们，清干净防误用）
    out.laneZooms.clear();
    out.audioLane = -1;       // 同上；实际取音行为不变（见 ②/④ 注释）
    return out;
}

void SegmentExportEngine::runMultiCam()
{
    const Params &p = m_params;
    auto fail = [this](const QString &msg) {
        emit finished(false, QLatin1String(kErrPrefix) + msg);
    };
    const int n = p.lanes.size();
    // 源存在性预检：缺文件立即报错（带机位名；不拿不存在的 -i 去起 ffmpeg）
    {
        QStringList lanePaths, laneNames;
        for (const auto &l : p.lanes) {
            lanePaths << l.path;
            laneNames << l.displayName;
        }
        QString missingErr;
        if (!checkSourcesExist(lanePaths, &missingErr, laneNames)) {
            fail(missingErr);
            return;
        }
    }
    // ---- 每路解码器（打不开的路标记但继续——其他路照常，格内画错误占位）----
    QVector<SeqDecoder *> decs(n, nullptr);
    QVector<QString> laneErr(n);
    for (int i = 0; i < n; ++i) {
        const SyncLaneData &l = p.lanes[i];
        if (!l.calibrated && !l.temporary) {
            laneErr[i] = QStringLiteral("未校时");
            continue;
        }
        // 该路选段内首个有画面时刻对应的流内起点
        const qint64 ws = qMax(syncLaneWallStart(l), p.plan.aMs);
        const qint64 streamStart = qMax<qint64>(0, syncStreamOf(l, ws));
        auto *d = new SeqDecoder;
        QString err;
        if (!d->open(l.path, streamStart, &err)) {
            laneErr[i] = err;
            d->close();
            delete d;
            continue;
        }
        decs[i] = d;
    }
    bool anyOk = false;
    for (auto *d : decs)
        if (d) anyOk = true;
    if (!anyOk) {
        fail(QStringLiteral("多机：所有机位均无法解码"));
        return;
    }
    // ---- 音轨判定：audioLane 全程覆盖选段才带音 ----
    bool withAudio = false;
    QString audioNote;
    QVector<QPair<qint64, qint64>> audioRanges;
    QVector<double> audioRates;
    if (p.audioLane >= 0 && p.audioLane < n && decs[p.audioLane]) {
        const SyncLaneData &al = p.lanes[p.audioLane];
        bool covered = true;
        for (int i = 0; i < p.plan.segmentCount(); ++i) {
            qint64 ws, we;
            p.plan.segmentBounds(i, &ws, &we);
            const qint64 ss = syncStreamOf(al, ws);
            const qint64 se = syncStreamOf(al, we);
            if (ss < 0 || se > al.durationMs + 500 || se <= ss) {
                covered = false;
                break;
            }
            audioRanges.append({ss, se});
            audioRates.append(p.plan.segmentRate(i));
        }
        if (covered)
            withAudio = true;
        else
            audioNote = QStringLiteral("（音轨机位未全程覆盖选段，产物无音轨）");
    }
    // ---- ffmpeg 子进程 ----
    const QString ffmpeg = ToolPaths::findFfmpegPath();
    QStringList args;
    args << QStringLiteral("-y")
         << QStringLiteral("-f") << QStringLiteral("rawvideo")
         << QStringLiteral("-pix_fmt") << QStringLiteral("rgba")
         << QStringLiteral("-s") << QStringLiteral("%1x%2").arg(p.canvas.width()).arg(p.canvas.height())
         << QStringLiteral("-r") << QString::number(p.outFps, 'f', 3)
         << QStringLiteral("-i") << QStringLiteral("pipe:0");
    if (withAudio)
        args << QStringLiteral("-i") << p.lanes[p.audioLane].path;
    if (withAudio) {
        args << QStringLiteral("-filter_complex")
             << buildAudioFilterChainRanges(audioRates, audioRanges, QStringLiteral("1:a"))
             << QStringLiteral("-map") << QStringLiteral("0:v")
             << QStringLiteral("-map") << QStringLiteral("[aout]");
    } else {
        args << QStringLiteral("-map") << QStringLiteral("0:v");
    }
    const QString encoder = pickH264Encoder(ffmpeg);
    args << QStringLiteral("-c:v") << encoder
         << QStringLiteral("-pix_fmt") << QStringLiteral("yuv420p");
    if (encoder == QStringLiteral("libx264"))
        args << QStringLiteral("-preset") << QStringLiteral("medium")
             << QStringLiteral("-crf") << QStringLiteral("18");
    else
        args << QStringLiteral("-b:v") << QStringLiteral("8M");
    if (withAudio)
        args << QStringLiteral("-c:a") << QStringLiteral("aac")
             << QStringLiteral("-b:a") << QStringLiteral("128k")
             << QStringLiteral("-shortest");
    args << p.outputPath;

    QProcess proc;
    proc.setProgram(ffmpeg);
    attachFfmpegStderrLog(&proc, &args, p.outputPath);   // 可能补 -nostats → 先于 setArguments
    proc.setArguments(args);
    proc.start();
    if (!proc.waitForStarted(10000)) {
        for (auto *d : decs) { if (d) { d->close(); delete d; } }
        fail(QStringLiteral("ffmpeg 启动失败：") + proc.errorString());
        return;
    }
    // ---- 布局：纯宫格，占满画布 ----
    // v3.0（用户拍板）：产物里**不再画底部覆盖条**（那一排 4 条时间轴没人看，
    // 还白白吃掉画面高度）。整块画布都留给视频。
    const int W = p.canvas.width(), H = p.canvas.height();
    const int pad = 8;
    const QRect gridRect(pad, pad, W - 2 * pad, H - 2 * pad);
    const int cols = (n <= 2) ? n : 2;
    const int rows = (n + cols - 1) / cols;
    const int cellW = gridRect.width() / cols;
    const int cellH = gridRect.height() / rows;

    const qint64 totalFrames = p.plan.outputFrameCount(p.outFps);
    // v3.0：覆盖条/游标移除后不再需要输出总时长
    QString errMsg;
    bool cancelled = false;
    qint64 k = 0;

    while (k < totalFrames) {
        if (m_cancelled) { cancelled = true; break; }
        const double wall = p.plan.sourceMsAtOutputFrame(k, p.outFps);

        const double outMs = double(k) * 1000.0 / p.outFps;

        QImage canvas(p.canvas, QImage::Format_RGBA8888);
        canvas.fill(Qt::black);
        {
            QPainter painter(&canvas);
            painter.setRenderHint(QPainter::SmoothPixmapTransform);
            // ---- 瓦片宫格 ----
            for (int i = 0; i < n; ++i) {
                // 窗位映射：与播放窗格同一份顺序（用户排的宫格顺序即导出顺序）
                const int cellIdx = gridCellIndex(i, p.laneCell, n);
                const int cx = gridRect.x() + (cellIdx % cols) * cellW;
                const int cy = gridRect.y() + (cellIdx / cols) * cellH;
                const QRect cell(cx + 2, cy + 2, cellW - 4, cellH - 4);
                const SyncLaneData &l = p.lanes[i];
                QImage frame;
                QString placeholder;
                if (!laneErr[i].isEmpty()) {
                    placeholder = laneErr[i];
                } else {
                    const qint64 stream = syncStreamOf(l, qint64(wall));
                    if (!syncLaneCovers(l, qint64(wall))) {
                        placeholder = QStringLiteral("该时刻无画面");
                    } else {
                        SeqDecoder *d = decs[i];
                        const qint64 discardBefore =
                            syncStreamOf(l, qMax(syncLaneWallStart(l), p.plan.aMs));
                        if (d && d->pullTo(stream, discardBefore, &m_cancelled)
                            && !d->cur.isNull() && d->curPtsMs >= stream - 1500.0)
                            frame = d->cur;
                        else
                            placeholder = QStringLiteral("该时刻无画面");
                    }
                }
                painter.fillRect(cell, QColor(10, 11, 14));
                if (!frame.isNull()) {
                    QImage scaled = frame.scaled(cell.size(), Qt::KeepAspectRatio,
                                                 Qt::SmoothTransformation);
                    painter.drawImage(cell.x() + (cell.width() - scaled.width()) / 2,
                                      cell.y() + (cell.height() - scaled.height()) / 2,
                                      scaled);
                } else {
                    painter.setPen(QColor(Theme::TextMuted));
                    painter.drawText(cell, Qt::AlignCenter, placeholder);
                }
                // 机位名角标
                painter.setPen(Qt::NoPen);
                painter.setBrush(QColor(0, 0, 0, 140));
                painter.drawRect(QRect(cell.left(), cell.top(), 110, 22));
                painter.setPen(Theme::DataPalette[i % Theme::DataPalette.size()]);
                painter.drawText(QRect(cell.left() + 6, cell.top(), 200, 22),
                                 Qt::AlignVCenter | Qt::AlignLeft, l.displayName);
                // 逐路放大镜 PIP（瓦片缩放状态随导出快照入格）
                if (i < p.laneZooms.size() && p.laneZooms[i].zoom > 1.0
                    && !frame.isNull()) {
                    const auto &zs = p.laneZooms[i];
                    const double half = 0.5 / zs.zoom;
                    const double cx = qBound(half, zs.center.x(), 1.0 - half);
                    const double cy = qBound(half, zs.center.y(), 1.0 - half);
                    const QRect src(int((cx - half) * frame.width()),
                                    int((cy - half) * frame.height()),
                                    int(2 * half * frame.width()),
                                    int(2 * half * frame.height()));
                    drawPipImage(painter, cell,
                                 frame.copy(src), zs.zoom);
                }
                painter.setPen(QPen(QColor(Theme::Border), 1));
                painter.setBrush(Qt::NoBrush);
                painter.drawRect(cell);
            }
            // v3.0：覆盖条与游标扫描线都已移除（用户：光标扫过整个画面，不需要）
            // ---- OSD ----
            if (p.burnOsd) {
                const double rate = p.plan.rateAtOutputMs(outMs);
                // v3.0（用户拍板）：当前倍速放在**画面左上角**，一眼可见
                {
                    QFont sf = painter.font();
                    sf.setPixelSize(28);
                    sf.setBold(true);
                    painter.setFont(sf);
                    const QString speedTxt =
                        QStringLiteral("%1x").arg(rate, 0, 'g', 3);
                    const int tw = painter.fontMetrics().horizontalAdvance(speedTxt);
                    // 让开机位名行（每格左上角 110x22 的名称条），
                    // 否则两行叠在一起互相遮挡
                    const QRect chip(gridRect.left() + 10, gridRect.top() + 34,
                                     tw + 24, 42);
                    painter.setPen(Qt::NoPen);
                    painter.setBrush(QColor(0, 0, 0, 160));
                    painter.drawRoundedRect(chip, 6, 6);
                    painter.setPen(QColor(Theme::Accent));
                    painter.drawText(chip, Qt::AlignCenter, speedTxt);
                }
                // 底部：时刻 + 案号（倍速已在左上角，这里不再重复）
                // v1.19.4（用户）：时刻标明口径。先判轴本体是否带日期（plan 起点
                // 是否为 2000 年后的 epoch）：带日期才谈得上「北京时间/墙钟」；
                // 纯临时路（tempOffset 相对轴）只报相对秒数，绝不打印 1970 日期。
                const bool axisHasDate = p.plan.aMs > 946684800000LL;
                bool beijingAxis = false;
                for (const auto &l : p.lanes)
                    if (l.calibrated && l.cal.isValid() && l.cal.dateKnown) {
                        beijingAxis = true;
                        break;
                    }
                QString osd;
                if (axisHasDate) {
                    osd = (beijingAxis ? QStringLiteral("北京时间 ")
                                       : QStringLiteral("墙钟 "))
                          + QDateTime::fromMSecsSinceEpoch(qint64(wall))
                                .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
                } else {
                    osd = QStringLiteral("未校时 · 相对墙钟 +%1s")
                              .arg(qMax<qint64>(0, qint64(wall) - p.plan.aMs) / 1000);
                }
                if (!p.caseLabel.isEmpty())
                    osd += QStringLiteral(" · 案件 %1").arg(p.caseLabel);
                QFont f = painter.font();
                f.setPixelSize(22);
                f.setBold(true);
                painter.setFont(f);
                const QRect osdRect(gridRect.left() + 8, gridRect.bottom() - 36,
                                    gridRect.width() - 16, 30);
                painter.setPen(Qt::NoPen);
                painter.setBrush(QColor(0, 0, 0, 140));
                painter.drawRoundedRect(osdRect.adjusted(-6, -2, 6, 2), 6, 6);
                painter.setPen(QColor(Theme::Accent));
                painter.drawText(osdRect, Qt::AlignVCenter | Qt::AlignLeft, osd);
            }
        }

        const QByteArray bytes(reinterpret_cast<const char *>(canvas.constBits()),
                               canvas.sizeInBytes());
        qint64 written = 0;
        while (written < bytes.size()) {
            const qint64 w = proc.write(bytes.constData() + written,
                                        bytes.size() - written);
            if (w < 0) { errMsg = QStringLiteral("ffmpeg 管道写入失败"); break; }
            written += w;
            if (m_cancelled) break;
        }
        // 背压（同单路版注释：防管道写缓冲无限膨胀）
        while (proc.bytesToWrite() > 256ll * 1024 * 1024 && !m_cancelled) {
            if (!proc.waitForBytesWritten(5000))
                break;
        }
        if (!errMsg.isEmpty() || m_cancelled)
            break;
        ++k;
        if (k % 5 == 0 || k == totalFrames)
            emit progress(int(k), int(totalFrames));
    }

    proc.closeWriteChannel();
    for (auto *d : decs) { if (d) { d->close(); delete d; } }
    if (cancelled || m_cancelled) {
        proc.kill();
        proc.waitForFinished(3000);
        QFile::remove(p.outputPath);
        emit finished(false, QStringLiteral("已取消"));
        return;
    }
    const bool finishOk = waitFfmpegFinishBounded(&proc);
    const bool ok = errMsg.isEmpty() && finishOk
        && proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0;
    if (!ok) {
        if (!finishOk)
            errMsg = QStringLiteral("ffmpeg 收尾超时（180s 未退出）：")
                     + ffmpegStderrTail(p.outputPath, 300);
        else if (errMsg.isEmpty())
            errMsg = QStringLiteral("ffmpeg 编码失败：")
                     + ffmpegStderrTail(p.outputPath, 500);
        QFile::remove(p.outputPath);
        fail(errMsg);
        return;
    }
    removeFfmpegStderrLog(p.outputPath);
    emit progress(int(totalFrames), int(totalFrames));
    emit finished(true, p.outputPath + audioNote);
}


// ---------------------------------------------------------------------------
// 合成导出 P1：多段序列模式（2026-09-03 拍板，取代分段导出入口）
// ---------------------------------------------------------------------------

qint64 SegmentExportEngine::composeSegOutFrames(const Params::ComposeSeg &seg,
                                                double outFps)
{
    if (seg.outMs <= seg.inMs || seg.rate <= 0.0 || outFps <= 0.0)
        return 0;
    const double outMs = double(seg.outMs - seg.inMs) / seg.rate;
    return qMax<qint64>(1, llround(outMs / 1000.0 * outFps));
}

QString SegmentExportEngine::buildAudioFilterChainMulti(
    const QVector<double> &rates,
    const QVector<QPair<qint64, qint64>> &streamRanges,
    const QStringList &inputLabels)
{
    const int n = streamRanges.size();
    QStringList parts;
    for (int i = 0; i < n; ++i) {
        const double r = (i < rates.size()) ? rates.at(i) : 1.0;
        const qint64 sMs = streamRanges[i].first, eMs = streamRanges[i].second;
        const double outDurS = (eMs - sMs) / 1000.0 / qMax(0.01, r);
        QString chain;
        const QString label = (i < inputLabels.size()) ? inputLabels.at(i) : QString();
        if (label.isEmpty()) {
            // 该段无音轨：anullsrc 补等长静音（长度 = 输出域时长）
            chain = QStringLiteral("anullsrc=r=48000:cl=stereo,atrim=start=0:end=%1,"
                                   "asetpts=PTS-STARTPTS")
                        .arg(outDurS, 0, 'f', 3);
        } else {
            chain = QStringLiteral("[%1]atrim=start=%2:end=%3,asetpts=PTS-STARTPTS")
                        .arg(label)
                        .arg(sMs / 1000.0, 0, 'f', 3)
                        .arg(eMs / 1000.0, 0, 'f', 3);
            for (const QString &at : atempoChain(r))
                chain += QLatin1Char(',') + at;
        }
        // 全分支统一 48k 立体声 s16（异构源 concat 防御：8k 单声道 DVR 也能拼）
        chain += QStringLiteral(",aresample=48000:out_chlayout=stereo:osf=s16[a%1]").arg(i);
        parts << chain;
    }
    QStringList inputs;
    for (int i = 0; i < n; ++i)
        inputs << QStringLiteral("[a%1]").arg(i);
    parts << QStringLiteral("%1concat=n=%2:v=0:a=1[aout]")
                 .arg(inputs.join(QString()), QString::number(n));
    return parts.join(QStringLiteral(";"));
}

QString SegmentExportEngine::buildAudioFilterChainV2(
    const QVector<QVector<AudioSegPart>> &segs)
{
    QStringList parts;
    QStringList segLabels;
    for (int i = 0; i < segs.size(); ++i) {
        const auto &sp = segs[i];
        QStringList subLabels;
        for (int j = 0; j < sp.size(); ++j) {
            const AudioSegPart &pt = sp[j];
            const QString out = (sp.size() == 1)
                ? QStringLiteral("[a%1]").arg(i)
                : QStringLiteral("[a%1_%2]").arg(i).arg(j);
            QString chain;
            if (pt.inputLabel.isEmpty()) {
                // 静音片：anullsrc 补等长（长度 = 区间 / rate，输出域）
                const double durS = (pt.outMs - pt.inMs) / 1000.0 / qMax(0.01, pt.rate);
                chain = QStringLiteral("anullsrc=r=48000:cl=stereo,atrim=start=0:end=%1,"
                                       "asetpts=PTS-STARTPTS")
                            .arg(durS, 0, 'f', 3);
            } else {
                chain = QStringLiteral("[%1]atrim=start=%2:end=%3,asetpts=PTS-STARTPTS")
                            .arg(pt.inputLabel)
                            .arg(pt.inMs / 1000.0, 0, 'f', 3)
                            .arg(pt.outMs / 1000.0, 0, 'f', 3);
                for (const QString &at : atempoChain(pt.rate))
                    chain += QLatin1Char(',') + at;
            }
            // 全分支统一 48k 立体声 s16（异构源 concat 防御）
            chain += QStringLiteral(",aresample=48000:out_chlayout=stereo:osf=s16") + out;
            parts << chain;
            subLabels << out;
        }
        if (sp.size() == 1) {
            segLabels << QStringLiteral("[a%1]").arg(i);
        } else {
            const QString segOut = QStringLiteral("[as%1]").arg(i);
            parts << QStringLiteral("%1concat=n=%2:v=0:a=1%3")
                         .arg(subLabels.join(QString()), QString::number(sp.size()), segOut);
            segLabels << segOut;
        }
    }
    // apad：音频快于画面耗尽时补静音，避免 -shortest 把画面一并截断。
    // 实测（2026-09-11 潮州饶平案）：源音频轨短于视频（前处理产物音频比视频短 83s），
    // 段区间末尾超出音频末尾 → 音频图提前结束 → -shortest 把整段切掉 22%
    // （图谱条游标只走到 78%）。画面帧数才是主，音频不够就补静音。
    parts << QStringLiteral("%1concat=n=%2:v=0:a=1,apad[aout]")
                 .arg(segLabels.join(QString()), QString::number(segs.size()));
    return parts.join(QStringLiteral(";"));
}

void SegmentExportEngine::runCompose()
{
    const Params &p = m_params;
    auto fail = [this](const QString &msg) {
        emit finished(false, QLatin1String(kErrPrefix) + msg);
    };

    // ---- 源清单（去重，首见序）+ 音频探测 ----
    QStringList uniqFiles;
    QStringList uniqLabels;   // 与 uniqFiles 同序（机位名/文件名：缺失报错可读性）
    auto addUniqSource = [&](const QString &path, const QString &label) {
        const int idx = uniqFiles.indexOf(path);
        if (idx < 0) {
            uniqFiles << path;
            uniqLabels << label;
        } else if (!label.isEmpty() && uniqLabels.at(idx).isEmpty()) {
            uniqLabels[idx] = label;
        }
    };
    for (const auto &s : p.segments) {
        if (s.isLanes())
            for (const auto &l : s.lanes)
                addUniqSource(l.path, l.displayName);
        else
            addUniqSource(s.sourcePath, QFileInfo(s.sourcePath).fileName());
    }
    // 源存在性预检：缺文件立即类型化报错（不把不存在的 -i 交给 ffmpeg，
    // 否则只能靠它的报错——而那条报错此前会被无人读的 stderr 管道吞成假死）
    {
        QString missingErr;
        if (!checkSourcesExist(uniqFiles, &missingErr, uniqLabels)) {
            fail(missingErr);
            return;
        }
    }
    QHash<QString, bool> hasAudioOf;
    for (const QString &f : uniqFiles) {
        bool has = false;
        AVFormatContext *probe = nullptr;
        if (avformat_open_input(&probe, f.toUtf8().constData(), nullptr, nullptr) >= 0) {
            if (avformat_find_stream_info(probe, nullptr) >= 0)
                for (unsigned i = 0; i < probe->nb_streams; ++i)
                    if (probe->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                        has = true;
                        break;
                    }
            avformat_close_input(&probe);
        }
        hasAudioOf.insert(f, has);
    }
    const bool anyAudio = std::any_of(p.segments.begin(), p.segments.end(),
                                      [&](const Params::ComposeSeg &s) {
                                          if (s.isLanes())
                                              return s.audioLane >= 0
                                                  && s.audioLane < s.lanes.size()
                                                  && hasAudioOf.value(
                                                      s.lanes[s.audioLane].path, false);
                                          return hasAudioOf.value(s.sourcePath, false);
                                      });

    // ---- ffmpeg 编码子进程（rawvideo 管道 + 多源音频 concat）----
    const QString ffmpeg = ToolPaths::findFfmpegPath();
    QStringList args;
    args << QStringLiteral("-y")
         << QStringLiteral("-f") << QStringLiteral("rawvideo")
         << QStringLiteral("-pix_fmt") << QStringLiteral("rgba")
         << QStringLiteral("-s")
         << QStringLiteral("%1x%2").arg(p.canvas.width()).arg(p.canvas.height())
         << QStringLiteral("-r") << QString::number(p.outFps, 'f', 3)
         << QStringLiteral("-i") << QStringLiteral("pipe:0");
    if (anyAudio)
        for (const QString &f : uniqFiles)
            args << QStringLiteral("-i") << f;
    if (anyAudio) {
        // P2.6：分段音频部件模型——单视频段 1 片；宫格段按主听路覆盖细分为
        // 「静音头/有源中/静音尾」（部分覆盖不再整段静音）
        QVector<QVector<AudioSegPart>> segParts;
        for (const auto &s : p.segments) {
            QVector<AudioSegPart> sp;
            if (s.isLanes()) {
                AudioSegPart mid;
                bool midOk = false;
                if (s.audioLane >= 0 && s.audioLane < s.lanes.size()) {
                    const SyncLaneData &al = s.lanes[s.audioLane];
                    if (hasAudioOf.value(al.path, false)) {
                        const qint64 covA = qMax(s.inMs, syncLaneWallStart(al));
                        const qint64 covB = qMin(s.outMs, syncLaneWallEnd(al));
                        if (covB > covA) {
                            const qint64 ss = syncStreamOf(al, covA);
                            const qint64 se = syncStreamOf(al, covB);
                            if (ss >= 0 && se > ss) {
                                if (covA > s.inMs)   // 盲区头
                                    sp << AudioSegPart{QString(), s.inMs, covA, s.rate};
                                mid.inputLabel = QStringLiteral("%1:a")
                                    .arg(uniqFiles.indexOf(al.path) + 1);
                                mid.inMs = ss; mid.outMs = se; mid.rate = s.rate;
                                sp << mid;
                                midOk = true;
                                if (covB < s.outMs)  // 盲区尾
                                    sp << AudioSegPart{QString(), covB, s.outMs, s.rate};
                            }
                        }
                    }
                }
                if (!midOk)   // 完全未覆盖/无音轨 → 整段静音片
                    sp = {AudioSegPart{QString(), s.inMs, s.outMs, s.rate}};
            } else {
                sp << AudioSegPart{
                    hasAudioOf.value(s.sourcePath, false)
                        ? QStringLiteral("%1:a").arg(uniqFiles.indexOf(s.sourcePath) + 1)
                        : QString(),
                    s.inMs, s.outMs, s.rate};
            }
            segParts << sp;
        }
        args << QStringLiteral("-filter_complex")
             << buildAudioFilterChainV2(segParts)
             << QStringLiteral("-map") << QStringLiteral("0:v")
             << QStringLiteral("-map") << QStringLiteral("[aout]");
    } else {
        args << QStringLiteral("-map") << QStringLiteral("0:v");
    }
    const QString encoder = pickH264EncoderFast(ffmpeg);
    args << QStringLiteral("-c:v") << encoder
         << QStringLiteral("-pix_fmt") << QStringLiteral("yuv420p");
    args << h264QualityArgsFast(encoder);
    if (anyAudio)
        args << QStringLiteral("-c:a") << QStringLiteral("aac")
             << QStringLiteral("-b:a") << QStringLiteral("128k")
             << QStringLiteral("-shortest");
    args << p.outputPath;

    QProcess proc;
    proc.setProgram(ffmpeg);
    attachFfmpegStderrLog(&proc, &args, p.outputPath);   // 可能补 -nostats → 先于 setArguments
    proc.setArguments(args);
    proc.start();
    if (!proc.waitForStarted(10000)) {
        fail(QStringLiteral("ffmpeg 启动失败：") + proc.errorString());
        return;
    }

    // ---- 布局：多段模式无图表面板，视频区满幅 ----
    QRect videoRect, chartRect, specRect;
    layoutRects(p.canvas, false, false, &videoRect, &chartRect, &specRect);

    qint64 totalFrames = 0;
    for (const auto &s : p.segments)
        totalFrames += composeSegOutFrames(s, p.outFps);
    qint64 doneFrames = 0;
    QString errMsg;
    bool cancelled = false;

    // ---- 逐段解码-合成-写管道 ----
    for (int si = 0; si < p.segments.size() && !cancelled && errMsg.isEmpty(); ++si) {
        const Params::ComposeSeg &seg = p.segments.at(si);
        if (seg.isLanes()) {
            // ---- P1.5 多通道宫格段：逐路 SeqDecoder + 宫格绘制 ----
            // （瓦片画法与 runMultiCam 孪生——刻意不共改其冻结路径；多段模式无覆盖条）
            const int ln = seg.lanes.size();
            QVector<SeqDecoder *> decs(ln, nullptr);
            QVector<QString> laneErr(ln);
            for (int i = 0; i < ln; ++i) {
                const SyncLaneData &l = seg.lanes[i];
                const qint64 ws = qMax(syncLaneWallStart(l), seg.inMs);
                const qint64 streamStart = qMax<qint64>(0, syncStreamOf(l, ws));
                auto *d = new SeqDecoder;
                QString err;
                if (!d->open(l.path, streamStart, &err)) {
                    laneErr[i] = err;
                    d->close();
                    delete d;
                    continue;
                }
                decs[i] = d;
            }
            bool anyOk = false;
            for (auto *d : decs)
                if (d) anyOk = true;
            if (!anyOk) {
                for (auto *d : decs) if (d) { d->close(); delete d; }
                errMsg = QStringLiteral("多通道段 %1：所有机位均无法解码").arg(si + 1);
                break;
            }
            // P2 布局：0=均分宫格；1=主听路大窗（左 2/3）+其余右侧纵列
            // v1.18.x（真机反馈）：时间轴示意（覆盖条）改放**最下方**——宫格上收让位，
            // 不再压住瓦片顶部的机位名/画面（原条带画在 videoRect 顶部）
            const int stripH = 8 + ln * 6 + 9;                 // 条带本体 + 留白
            const QRect gridRect(videoRect.x(), videoRect.y(), videoRect.width(),
                                 videoRect.height() - stripH);
            const QRect stripRect(videoRect.x() + 6, gridRect.bottom() + 4,
                                  videoRect.width() - 12, stripH - 6);
            const bool mainBig = (seg.gridLayout == 1) && ln >= 2;
            const int cols = (ln <= 2) ? ln : 2;
            const int rows = (ln + cols - 1) / cols;
            const int cellW = gridRect.width() / cols;
            const int cellH = gridRect.height() / rows;
            const int mainW = gridRect.width() * 2 / 3;
            const int sideW = gridRect.width() - mainW;
            const int sideH = (ln > 1) ? gridRect.height() / (ln - 1) : 0;
            auto cellRectOf = [&](int i) -> QRect {
                if (mainBig) {
                    const int main = qBound(0, seg.audioLane, ln - 1);
                    if (i == main)
                        return QRect(gridRect.x() + 2, gridRect.y() + 2,
                                     mainW - 4, gridRect.height() - 4);
                    int order = 0;
                    for (int j = 0; j < ln; ++j) {
                        if (j == main) continue;
                        if (j == i)
                            return QRect(gridRect.x() + mainW + 2,
                                         gridRect.y() + order * sideH + 2,
                                         sideW - 4, sideH - 4);
                        ++order;
                    }
                }
                // P2.13（2026-09-28 用户拍板「每个视频自由选窗位」）：均分宫格按
                // seg.laneCell（第 i 路 → 格子序号）摆放；空/越界走原顺序（向后兼容）
                int cellIdx = i;
                if (i < seg.laneCell.size()) {
                    const int c = seg.laneCell.at(i);
                    if (c >= 0 && c < ln)
                        cellIdx = c;
                }
                const int cx = gridRect.x() + (cellIdx % cols) * cellW;
                const int cy = gridRect.y() + (cellIdx / cols) * cellH;
                return QRect(cx + 2, cy + 2, cellW - 4, cellH - 4);
            };
            int calLane = -1;   // 校正时间基准路：首条已校时路
            for (int i = 0; i < ln; ++i)
                if (seg.lanes[i].calibrated) { calLane = i; break; }

            const qint64 segFrames = composeSegOutFrames(seg, p.outFps);
            for (qint64 k = 0; k < segFrames; ++k) {
                if (m_cancelled) { cancelled = true; break; }
                const double wall = seg.inMs + double(k) * seg.rate * 1000.0 / p.outFps;

                QImage canvas(p.canvas, QImage::Format_RGBA8888);
                canvas.fill(Qt::black);
                {
                    QPainter painter(&canvas);
                    painter.setRenderHint(QPainter::SmoothPixmapTransform);
                    // ---- 瓦片宫格 ----
                    for (int i = 0; i < ln; ++i) {
                        const QRect cell = cellRectOf(i);
                        const SyncLaneData &l = seg.lanes[i];
                        QImage frame;
                        QString placeholder;
                        if (!laneErr[i].isEmpty()) {
                            placeholder = laneErr[i];
                        } else if (!syncLaneCovers(l, qint64(wall))) {
                            placeholder = QStringLiteral("该时刻无画面");
                        } else {
                            SeqDecoder *d = decs[i];
                            const qint64 stream = syncStreamOf(l, qint64(wall));
                            const qint64 discardBefore = syncStreamOf(
                                l, qMax(syncLaneWallStart(l), seg.inMs));
                            if (d && d->pullTo(stream, discardBefore, &m_cancelled)
                                && !d->cur.isNull() && d->curPtsMs >= stream - 1500.0)
                                frame = d->cur;
                            else
                                placeholder = QStringLiteral("该时刻无画面");
                        }
                        painter.fillRect(cell, QColor(10, 11, 14));
                        if (!frame.isNull()) {
                            QImage scaled = frame.scaled(cell.size(), Qt::KeepAspectRatio,
                                                         Qt::SmoothTransformation);
                            painter.drawImage(cell.x() + (cell.width() - scaled.width()) / 2,
                                              cell.y() + (cell.height() - scaled.height()) / 2,
                                              scaled);
                        } else {
                            painter.setPen(QColor(Theme::TextMuted));
                            painter.drawText(cell, Qt::AlignCenter, placeholder);
                        }
                        painter.setPen(Qt::NoPen);
                        painter.setBrush(QColor(0, 0, 0, 140));
                        painter.drawRect(QRect(cell.left(), cell.top(), 130, 22));
                        painter.setPen(QColor(Theme::DataPalette[i % Theme::DataPalette.size()]));
                        painter.drawText(QRect(cell.left() + 6, cell.top(), 240, 22),
                                         Qt::AlignVCenter | Qt::AlignLeft, l.displayName);
                        painter.setPen(QPen(QColor(Theme::Border), 1));
                        painter.setBrush(Qt::NoBrush);
                        painter.drawRect(cell);
                    }
                    // ---- P2.6 覆盖条（时间轴示意）：每路一行（灰底+彩色覆盖区间），
                    // 白线=当前时刻。v1.18.x：固定在最下方（真机反馈）----
                    {
                        painter.setPen(Qt::NoPen);
                        painter.setBrush(QColor(0, 0, 0, 130));
                        painter.drawRoundedRect(stripRect, 4, 4);
                        const double span = double(qMax<qint64>(1, seg.outMs - seg.inMs));
                        for (int i = 0; i < ln; ++i) {
                            const SyncLaneData &l = seg.lanes[i];
                            const int ry = stripRect.y() + 4 + i * 6;
                            painter.setBrush(QColor(70, 73, 82));
                            painter.drawRect(stripRect.x() + 6, ry, stripRect.width() - 12, 3);
                            const double a = double(qMax(syncLaneWallStart(l), seg.inMs)
                                                    - seg.inMs) / span;
                            const double b = double(qMin(syncLaneWallEnd(l), seg.outMs)
                                                    - seg.inMs) / span;
                            if (b > a) {
                                painter.setBrush(QColor(Theme::DataPalette[
                                    i % Theme::DataPalette.size()]));
                                painter.drawRect(stripRect.x() + 6 + int(a * (stripRect.width() - 12)),
                                                 ry, int((b - a) * (stripRect.width() - 12)), 3);
                            }
                        }
                        const double cx = (wall - seg.inMs) / span;
                        painter.fillRect(stripRect.x() + 6 + int(cx * (stripRect.width() - 12)),
                                         stripRect.y() + 2, 2, stripRect.height() - 4,
                                         QColor(255, 255, 255));
                    }
                    // ---- 信息角标（校正时间=基准路墙钟→北京时间）----
                    if (p.burnOsd) {
                        QString timeStr;
                        if (calLane >= 0) {
                            const SyncLaneData &cl = seg.lanes[calLane];
                            // v1.19.4：基准路已校时 →「北京时间 …」；只对钟点未对日期
                            // 则降级为「监控时间 h:mm:ss」（不硬贴 1970 日期）
                            timeStr = osdTimeLabel(cl.cal,
                                                   syncStreamOf(cl, qint64(wall)));
                        } else {
                            timeStr = QStringLiteral("未校时 · 墙钟 %1s")
                                          .arg(qint64(wall) / 1000);
                        }
                        QString osd = QStringLiteral("%1x · %2")
                                          .arg(seg.rate, 0, 'g', 3).arg(timeStr);
                        if (!p.caseLabel.isEmpty())
                            osd += QStringLiteral(" · 案件 %1").arg(p.caseLabel);
                        QFont f = painter.font();
                        f.setPixelSize(22);
                        f.setBold(true);
                        painter.setFont(f);
                        const QRect osdRect(gridRect.left() + 12, gridRect.bottom() - 40,
                                            gridRect.width() - 24, 32);
                        painter.setPen(Qt::NoPen);
                        painter.setBrush(QColor(0, 0, 0, 140));
                        painter.drawRoundedRect(osdRect.adjusted(-6, -2, 6, 2), 6, 6);
                        painter.setPen(QColor(Theme::Accent));
                        painter.drawText(osdRect, Qt::AlignVCenter | Qt::AlignLeft, osd);
                    }
                }
                const QByteArray bytes(reinterpret_cast<const char *>(canvas.constBits()),
                                       canvas.sizeInBytes());
                qint64 written = 0;
                while (written < bytes.size()) {
                    const qint64 w = proc.write(bytes.constData() + written,
                                                bytes.size() - written);
                    if (w < 0) { errMsg = QStringLiteral("ffmpeg 管道写入失败"); break; }
                    written += w;
                    if (m_cancelled) break;
                }
                while (proc.bytesToWrite() > 256ll * 1024 * 1024 && !m_cancelled)
                    if (!proc.waitForBytesWritten(5000))
                        break;
                ++doneFrames;
                if ((doneFrames & 7) == 0)
                    emit progress(int(doneFrames), int(totalFrames));
            }
            for (auto *d : decs)
                if (d) { d->close(); delete d; }
            continue;   // 下一片段
        }
        AVFormatContext *fmt = nullptr;
        if (avformat_open_input(&fmt, seg.sourcePath.toUtf8().constData(),
                                nullptr, nullptr) < 0) {
            errMsg = QStringLiteral("无法打开源文件：%1").arg(seg.sourcePath);
            break;
        }
        if (avformat_find_stream_info(fmt, nullptr) < 0) {
            avformat_close_input(&fmt);
            errMsg = QStringLiteral("流信息读取失败：%1").arg(seg.sourcePath);
            break;
        }
        int vstream = -1;
        for (unsigned i = 0; i < fmt->nb_streams; ++i)
            if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                vstream = int(i);
                break;
            }
        if (vstream < 0) {
            avformat_close_input(&fmt);
            errMsg = QStringLiteral("无视频流：%1").arg(seg.sourcePath);
            break;
        }
        const AVCodec *codec = avcodec_find_decoder(
            fmt->streams[vstream]->codecpar->codec_id);
        AVCodecContext *dec = codec ? avcodec_alloc_context3(codec) : nullptr;
        if (!dec || avcodec_parameters_to_context(dec, fmt->streams[vstream]->codecpar) < 0
            || avcodec_open2(dec, codec, nullptr) < 0) {
            if (dec) avcodec_free_context(&dec);
            avformat_close_input(&fmt);
            errMsg = QStringLiteral("解码器打开失败：%1").arg(seg.sourcePath);
            break;
        }
        const AVRational tb = fmt->streams[vstream]->time_base;
        dec->pkt_timebase = tb;
        // start_time 归一（v1.15.3 冻结根因同款：DVR 包时间戳非 0 起算）
        const qint64 startMs = (fmt->start_time != AV_NOPTS_VALUE)
            ? fmt->start_time / 1000 : 0;
        const qint64 seekUs = startMs * 1000LL + seg.inMs * 1000LL;
        if (avformat_seek_file(fmt, -1, INT64_MIN, seekUs, seekUs,
                               AVSEEK_FLAG_BACKWARD) < 0)
            av_seek_frame(fmt, vstream,
                          av_rescale_q(startMs + seg.inMs, AVRational{1, 1000}, tb),
                          AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(dec);

        SwsContext *sws = nullptr;
        AVPacket *pkt = av_packet_alloc();
        AVFrame *fr = av_frame_alloc();
        QImage curFrame;
        double curPtsMs = -1.0;
        bool eof = false;

        auto pullNext = [&]() -> bool {
            while (!eof) {
                if (m_cancelled) return false;
                if (av_read_frame(fmt, pkt) < 0) {
                    av_packet_unref(pkt);
                    avcodec_send_packet(dec, nullptr);
                    eof = true;
                    continue;
                }
                if (pkt->stream_index != vstream) { av_packet_unref(pkt); continue; }
                // 以包时间戳为准（HEVC 帧时间戳不随帧推进机型防御，同 run()）
                const int64_t pktMs = (pkt->dts != AV_NOPTS_VALUE)
                    ? av_rescale_q(pkt->dts, tb, AVRational{1, 1000}) - startMs
                    : (pkt->pts != AV_NOPTS_VALUE
                           ? av_rescale_q(pkt->pts, tb, AVRational{1, 1000}) - startMs
                           : AV_NOPTS_VALUE);
                if (avcodec_send_packet(dec, pkt) < 0) { av_packet_unref(pkt); continue; }
                av_packet_unref(pkt);
                while (avcodec_receive_frame(dec, fr) == 0) {
                    const double ms = (pktMs != AV_NOPTS_VALUE) ? double(pktMs) : -1.0;
                    if (ms < seg.inMs - 1.0) { av_frame_unref(fr); continue; }
                    sws = sws_getCachedContext(sws, fr->width, fr->height,
                                               AVPixelFormat(fr->format),
                                               fr->width, fr->height, AV_PIX_FMT_RGBA,
                                               SWS_BILINEAR, nullptr, nullptr, nullptr);
                    if (!sws) { av_frame_unref(fr); continue; }
                    QImage img(fr->width, fr->height, QImage::Format_RGBA8888);
                    uint8_t *dst[4] = {img.bits(), nullptr, nullptr, nullptr};
                    int dstStride[4] = {int(img.bytesPerLine()), 0, 0, 0};
                    sws_scale(sws, fr->data, fr->linesize, 0, fr->height, dst, dstStride);
                    curFrame = img;
                    curPtsMs = ms;
                    av_frame_unref(fr);
                    return true;
                }
            }
            return false;
        };

        // 段校正时间（无校正 → 流内时间回落）
        const TimeCalibration cal = p.calibrationByPath.value(seg.sourcePath);

        // P2：分析成果烧录（ROI + 曲线滚动条；数据自 .vla 一次性载入）
        const ComposeOverlay overlay = (seg.burnRoi || seg.burnChart)
            ? loadComposeOverlay(p.vlaPathByPath.value(
                  seg.sourcePath, seg.sourcePath + QStringLiteral(".vla")))
            : ComposeOverlay{};
        const bool stripOn = seg.burnChart && overlay.hasData();
        // v1.18.x 所见即所得：放大镜取景仅烧录到它所属源的单视频段
        // （多源合成时若逐段都烧，取景坐标会错配到别的视频上）
        const bool segMagnifier = p.magnifierPip && !p.magnifierSrcRect.isNull()
            && (p.magnifierSourcePath.isEmpty()
                || p.magnifierSourcePath == seg.sourcePath);
        QRect segVideoRect = videoRect;
        QRect stripRect;
        if (stripOn) {
            stripRect = QRect(videoRect.x(), videoRect.bottom() - 158,
                              videoRect.width(), 158);
            segVideoRect.setBottom(stripRect.top() - 4);
        }

        const qint64 segFrames = composeSegOutFrames(seg, p.outFps);
        for (qint64 k = 0; k < segFrames; ++k) {
            if (m_cancelled) { cancelled = true; break; }
            const double target = seg.inMs + double(k) * seg.rate * 1000.0 / p.outFps;
            while ((curPtsMs < 0.0 || curPtsMs < target - 0.5) && !eof) {
                if (!pullNext())
                    break;
            }
            if (curFrame.isNull()) {
                if (!pullNext() || curFrame.isNull()) {
                    errMsg = QStringLiteral("源解码失败（段 %1 起点后无可用帧）").arg(si + 1);
                    break;
                }
            }

            QImage canvas(p.canvas, QImage::Format_RGBA8888);
            canvas.fill(Qt::black);
            {
                QPainter painter(&canvas);
                painter.setRenderHint(QPainter::SmoothPixmapTransform);
                QImage scaled = curFrame.scaled(segVideoRect.size(), Qt::KeepAspectRatio,
                                                Qt::SmoothTransformation);
                const int vx = segVideoRect.x() + (segVideoRect.width() - scaled.width()) / 2;
                const int vy = segVideoRect.y() + (segVideoRect.height() - scaled.height()) / 2;
                // 放大镜同框（左原图/右放大，与主界面顶行所见同款）；
                // 未启用则回落满幅居中——videoDisp 为左半实际显示矩形（ROI/标注按它映射）
                QRect videoDisp(vx, vy, scaled.width(), scaled.height());
                bool magDrawn = false;
                if (segMagnifier) {
                    QRect leftRect;
                    magDrawn = drawMagnifierSplit(painter, segVideoRect, curFrame,
                                                  p.magnifierSrcRect, p.magnifierRotation,
                                                  p.magnifierZoom, p.magnifierLut,
                                                  &leftRect,
                                                  (seg.burnRoi && overlay.loaded)
                                                      ? &overlay.roi : nullptr);
                    if (magDrawn)
                        videoDisp = leftRect;
                }
                if (!magDrawn)
                    painter.drawImage(vx, vy, scaled);
                // P2：ROI 烧录（源像素坐标→实际显示矩形映射）
                // v1.19.4：左半画框；亮度数值走底部读数行；放大镜右半由
                // drawMagnifierSplit 一并绘制
                if (seg.burnRoi && overlay.loaded)
                    drawRoiOverlay(painter, videoDisp, curFrame.size(), overlay.roi);
                // P2.7：标注轨（聚光灯/箭头/字幕，源域时刻驱动）
                if (!seg.annos.isEmpty())
                    drawAnnotations(painter, videoDisp, curFrame, seg.annos, qint64(target));

                if (p.burnOsd) {
                    // v1.19.4（用户）：时刻标明口径（北京时间/监控时间/流内时间）
                    const QString timeStr = osdTimeLabel(cal, qint64(target));
                    // v1.19.5（用户）：ROI 读数分段着色（与画面 ROI 框同色）
                    QVector<QPair<QString, QColor>> osdRuns;
                    osdRuns.append(qMakePair(QStringLiteral("%1x · %2")
                                                 .arg(seg.rate, 0, 'g', 3).arg(timeStr),
                                             QColor(Theme::Accent)));
                    if (seg.burnRoi && overlay.loaded && overlay.roi.hasLum()) {
                        const auto roiRuns = roiReadoutRuns(overlay.roi, qint64(target));
                        if (!roiRuns.isEmpty()) {
                            osdRuns.append(qMakePair(QStringLiteral(" · "),
                                                     QColor(Theme::Accent)));
                            for (int i = 0; i < roiRuns.size(); ++i) {
                                if (i > 0)
                                    osdRuns.append(qMakePair(QStringLiteral("  "),
                                                             QColor(Theme::Accent)));
                                osdRuns.append(roiRuns[i]);
                            }
                        }
                    }
                    if (!p.caseLabel.isEmpty())
                        osdRuns.append(qMakePair(QStringLiteral(" · 案件 %1")
                                                     .arg(p.caseLabel),
                                                 QColor(Theme::Accent)));
                    const QRect osdRect(segVideoRect.left() + 12,
                                        segVideoRect.bottom() - 40,
                                        segVideoRect.width() - 24, 32);
                    drawOsdRuns(painter, osdRect, osdRuns);
                }
            // 演示片角标已按用户拍板取消（2026-09-24：“不喜欢这句话，文字删掉”）——
            // 不再在画面上烧「分析演示材料 · 非原始证据」；证据口径由「证据原始片段」
            // （无损直拷 + .forensic.json）承担，演示片仍带左下时间/案件 OSD
                // P2：曲线滚动条（跟随游标，窗口 30s）
                if (stripOn)
                    drawChartStrip(painter, stripRect, overlay, qint64(target),
                                   seg.inMs, seg.outMs);
            }
            const QByteArray bytes(reinterpret_cast<const char *>(canvas.constBits()),
                                   canvas.sizeInBytes());
            qint64 written = 0;
            while (written < bytes.size()) {
                const qint64 w = proc.write(bytes.constData() + written,
                                            bytes.size() - written);
                if (w < 0) { errMsg = QStringLiteral("ffmpeg 管道写入失败"); break; }
                written += w;
                if (m_cancelled) break;
            }
            while (proc.bytesToWrite() > 256ll * 1024 * 1024 && !m_cancelled)
                if (!proc.waitForBytesWritten(5000))
                    break;
            ++doneFrames;
            if ((doneFrames & 7) == 0)
                emit progress(int(doneFrames), int(totalFrames));
        }

        if (sws) sws_freeContext(sws);
        av_packet_free(&pkt);
        av_frame_free(&fr);
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
    }

    proc.closeWriteChannel();
    const bool finishOk = waitFfmpegFinishBounded(&proc);
    const bool procOk = (finishOk && proc.exitStatus() == QProcess::NormalExit
                         && proc.exitCode() == 0);

    if (cancelled || m_cancelled) {
        QFile::remove(p.outputPath);
        removeFfmpegStderrLog(p.outputPath);
        emit finished(false, QStringLiteral("已取消"));
        return;
    }
    if (!errMsg.isEmpty()) {
        QFile::remove(p.outputPath);
        fail(errMsg);
        return;
    }
    if (!procOk) {
        QFile::remove(p.outputPath);
        fail(QStringLiteral("ffmpeg ")
             + (finishOk ? QStringLiteral("编码失败：") 
                         : QStringLiteral("收尾超时（180s 未退出）："))
             + ffmpegStderrTail(p.outputPath, 400));
        return;
    }
    removeFfmpegStderrLog(p.outputPath);
    emit progress(int(totalFrames), int(totalFrames));
    emit finished(true, p.outputPath + (anyAudio ? QString() : QStringLiteral("（无音轨）")));
}

// ---------------------------------------------------------------------------
// 合成导出 P1：证据模式（无损直拷 + 侧车清单 JSON；像素零改动）
// ---------------------------------------------------------------------------

QJsonObject SegmentExportEngine::buildEvidenceManifest(
    const QString &appVersion, const QString &caseNo,
    const QString &opName, const QString &opOrg,
    const QVector<Params::ComposeSeg> &segs, const QStringList &sourceSha256,
    const QString &outFileName, const QString &outSha256, qint64 outBytes)
{
    QJsonArray arr;
    for (int i = 0; i < segs.size(); ++i) {
        QJsonObject o;
        o.insert(QStringLiteral("source"), segs[i].sourcePath);
        o.insert(QStringLiteral("source_name"), QFileInfo(segs[i].sourcePath).fileName());
        o.insert(QStringLiteral("in_ms"), double(segs[i].inMs));
        o.insert(QStringLiteral("out_ms"), double(segs[i].outMs));
        o.insert(QStringLiteral("source_sha256"),
                 i < sourceSha256.size() ? sourceSha256.at(i) : QString());
        arr.append(o);
    }
    QJsonObject op;
    op.insert(QStringLiteral("name"), opName);
    op.insert(QStringLiteral("org"), opOrg);
    QJsonObject out;
    out.insert(QStringLiteral("file"), outFileName);
    out.insert(QStringLiteral("sha256"), outSha256);
    out.insert(QStringLiteral("bytes"), double(outBytes));
    QJsonObject root;
    root.insert(QStringLiteral("tool"), QStringLiteral("LumenArc"));
    root.insert(QStringLiteral("tool_version"), appVersion);
    root.insert(QStringLiteral("kind"), QStringLiteral("evidence_segment_export"));
    root.insert(QStringLiteral("created_utc"),
                QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    root.insert(QStringLiteral("case_no"), caseNo);
    root.insert(QStringLiteral("operator"), op);
    root.insert(QStringLiteral("segments"), arr);
    root.insert(QStringLiteral("output"), out);
    root.insert(QStringLiteral("integrity_note"),
                QStringLiteral("无损直拷（-c copy），像素零改动；剪辑点按关键帧对齐，"
                               "实际出入点可能落在最近关键帧。"));
    return root;
}

namespace {
/// 流式 SHA-256（8MB 块，可取消）；失败/取消返回空串
QString sha256OfFile(const QString &path, volatile bool *cancelled)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QString();
    QCryptographicHash h(QCryptographicHash::Sha256);
    while (!f.atEnd()) {
        if (cancelled && *cancelled)
            return QString();
        h.addData(f.read(8ll * 1024 * 1024));
    }
    return QString::fromLatin1(h.result().toHex());
}
} // namespace

void SegmentExportEngine::runEvidenceCopy()
{
    const Params &p = m_params;
    auto fail = [this](const QString &msg) {
        emit finished(false, QLatin1String(kErrPrefix) + msg);
    };
    const QString ffmpeg = ToolPaths::findFfmpegPath();
    const QFileInfo outInfo(p.outputPath);
    QDir outDir = outInfo.dir();
    const QString tmpDir = outInfo.absolutePath() + QStringLiteral("/.la_evidence_tmp_%1")
        .arg(QDateTime::currentMSecsSinceEpoch());
    if (!outDir.mkpath(tmpDir)) {
        fail(QStringLiteral("临时目录创建失败"));
        return;
    }
    auto cleanup = [&]() {
        QDir d(tmpDir);
        d.removeRecursively();
    };

    // ---- 逐段直拷（关键帧对齐，侧车已声明）----
    QStringList parts;
    // 源存在性预检：证据直拷逐段 -i，缺一即整单不可信
    {
        QStringList srcPaths, srcLabels;
        for (const auto &s : p.segments) {
            srcPaths << s.sourcePath;
            srcLabels << QFileInfo(s.sourcePath).fileName();
        }
        QString missingErr;
        if (!checkSourcesExist(srcPaths, &missingErr, srcLabels)) {
            cleanup();
            fail(missingErr);
            return;
        }
    }
    for (int i = 0; i < p.segments.size(); ++i) {
        const auto &seg = p.segments.at(i);
        const QString tmp = QStringLiteral("%1/part%2.mp4")
                                .arg(tmpDir).arg(i, 3, 10, QLatin1Char('0'));
        QStringList args;
        args << QStringLiteral("-y")
             << QStringLiteral("-ss") << QString::number(seg.inMs / 1000.0, 'f', 3)
             << QStringLiteral("-to") << QString::number(seg.outMs / 1000.0, 'f', 3)
             << QStringLiteral("-i") << seg.sourcePath
             << QStringLiteral("-map") << QStringLiteral("0")
             << QStringLiteral("-c") << QStringLiteral("copy")
             << QStringLiteral("-avoid_negative_ts") << QStringLiteral("make_zero")
             << tmp;
        QProcess proc;
        proc.setProgram(ffmpeg);
        attachFfmpegStderrLog(&proc, &args, p.outputPath);   // 可能补 -nostats → 先于 setArguments
        proc.setArguments(args);
        proc.start();
        if (!proc.waitForStarted(10000)) {
            cleanup();
            fail(QStringLiteral("ffmpeg 启动失败：") + proc.errorString());
            return;
        }
        while (!proc.waitForFinished(500)) {
            if (m_cancelled) {
                proc.kill();
                proc.waitForFinished(3000);
                cleanup();
                QFile::remove(p.outputPath);
                emit finished(false, QStringLiteral("已取消"));
                return;
            }
        }
        if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
            const QString tail = ffmpegStderrTail(p.outputPath, 300);
            cleanup();
            fail(QStringLiteral("直拷失败（段 %1）：%2").arg(i + 1).arg(tail));
            return;
        }
        parts << tmp;
        emit progress(70 * (i + 1) / (p.segments.size() + 1), 100);
    }

    // ---- 多段 concat（同参数流直拷合并）----
    if (parts.size() > 1) {
        const QString listFile = tmpDir + QStringLiteral("/concat.txt");
        QFile lf(listFile);
        if (!lf.open(QIODevice::WriteOnly | QIODevice::Text)) {
            cleanup();
            fail(QStringLiteral("concat 清单写入失败"));
            return;
        }
        for (const QString &pt : parts) {
            QString esc = pt;
            esc.replace(QLatin1Char('\''), QLatin1String("'\\''"));
            lf.write(QStringLiteral("file '%1'\n").arg(esc).toUtf8());
        }
        lf.close();
        QStringList catArgs;
        catArgs << QStringLiteral("-y") << QStringLiteral("-nostats")
                << QStringLiteral("-f") << QStringLiteral("concat")
                << QStringLiteral("-safe") << QStringLiteral("0")
                << QStringLiteral("-i") << listFile
                << QStringLiteral("-c") << QStringLiteral("copy")
                << p.outputPath;
        QProcess proc;
        proc.setProgram(ffmpeg);
        attachFfmpegStderrLog(&proc, &catArgs, p.outputPath);
        proc.setArguments(catArgs);
        proc.start();
        while (!proc.waitForFinished(500)) {
            if (m_cancelled) {
                proc.kill();
                proc.waitForFinished(3000);
                cleanup();
                QFile::remove(p.outputPath);
                emit finished(false, QStringLiteral("已取消"));
                return;
            }
        }
        if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
            const QString tail = ffmpegStderrTail(p.outputPath, 300);
            cleanup();
            fail(QStringLiteral("拼接失败：") + tail);
            return;
        }
    } else if (!QFile::rename(parts.first(), p.outputPath)) {
        cleanup();
        fail(QStringLiteral("产物落盘失败（重命名）"));
        return;
    }
    emit progress(75, 100);
    removeFfmpegStderrLog(p.outputPath);   // 成功不留旁车（失败保留：拼接/直拷日志）

    // ---- 完整性哈希（源 + 产物）----
    QStringList srcHashes;
    for (const auto &seg : p.segments) {
        const QString h = sha256OfFile(seg.sourcePath, &m_cancelled);
        if (m_cancelled) {
            cleanup();
            QFile::remove(p.outputPath);
            emit finished(false, QStringLiteral("已取消"));
            return;
        }
        srcHashes << h;
        emit progress(75 + 20 * srcHashes.size() / (p.segments.size() + 1), 100);
    }
    const QString outHash = sha256OfFile(p.outputPath, &m_cancelled);
    emit progress(98, 100);

    // ---- 侧车清单 ----
    const QJsonObject manifest = buildEvidenceManifest(
        QStringLiteral(APP_VERSION), p.caseLabel,
        p.operatorName, p.operatorOrg,
        p.segments, srcHashes, outInfo.fileName(), outHash,
        outInfo.exists() ? outInfo.size() : 0);
    const QString sidecar = p.outputPath + QStringLiteral(".forensic.json");
    QFile sf(sidecar);
    if (sf.open(QIODevice::WriteOnly | QIODevice::Text)) {
        sf.write(QJsonDocument(manifest).toJson(QJsonDocument::Indented));
        sf.close();
    }
    cleanup();
    emit progress(100, 100);
    emit finished(true, p.outputPath);
}
