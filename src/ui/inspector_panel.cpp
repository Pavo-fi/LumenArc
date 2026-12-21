/**
 * @file ui/inspector_panel.cpp
 * @brief 前端 V2 骨架：检视器实现
 */
#include "ui/inspector_panel.h"

#include "i18n.h"
#include "theme.h"

#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QFrame>
#include <QVBoxLayout>

namespace ui {

namespace {

QString fmtMs(qint64 ms)
{
    if (ms < 0)
        ms = 0;
    const qint64 h = ms / 3600000;
    const qint64 m = (ms / 60000) % 60;
    const qint64 s = (ms / 1000) % 60;
    const qint64 f = ms % 1000;
    return QStringLiteral("%1:%2:%3.%4")
        .arg(h, 2, 10, QLatin1Char('0'))
        .arg(m, 2, 10, QLatin1Char('0'))
        .arg(s, 2, 10, QLatin1Char('0'))
        .arg(f, 3, 10, QLatin1Char('0'));
}

QString fmtLen(qint64 ms)
{
    if (ms <= 0)
        return QStringLiteral("--");
    const qint64 m = ms / 60000;
    const qint64 s = (ms / 1000) % 60;
    return QStringLiteral("%1:%2").arg(m).arg(s, 2, 10, QLatin1Char('0'));
}

} // namespace

InspectorPanel::InspectorPanel(QWidget *parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("inspectorPanel"));
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    // ---- v2.5：整块可滚动 ----
    // 左侧栏改成 案件 70% : 检视器 30% 后，检视器高度只剩 ~270px，
    // 「事实常驻 + 工具常驻底部」会把事实区压成 0 —— 所以整块一起滚。
    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);   // 一律换行，不横向滚
    auto *body = new QWidget(scroll);
    auto *lay = new QVBoxLayout(body);
    lay->setContentsMargins(10, 4, 8, 8);
    lay->setSpacing(4);

    addSection(lay, lang(QStringLiteral("素材"), QStringLiteral("Source")));
    m_name = addRow(lay, lang(QStringLiteral("名称"), QStringLiteral("Name")));
    {   // 分辨率 | 帧率 → 并行（省一整行）
        auto *row = new QWidget(body);
        auto *h = new QHBoxLayout(row);
        h->setContentsMargins(0, 0, 0, 0);
        h->setSpacing(8);
        h->addWidget(makeCell(row, lang(QStringLiteral("分辨率"), QStringLiteral("Size")),
                              false, &m_size), 1);
        h->addWidget(makeCell(row, lang(QStringLiteral("帧率"), QStringLiteral("FPS")),
                              false, &m_fps), 1);
        lay->addWidget(row);
    }
    m_dur = addRow(lay, lang(QStringLiteral("时长"), QStringLiteral("Length")));

    addSection(lay, lang(QStringLiteral("时间基准"), QStringLiteral("Time base")));
    {   // 校时 | 游标 → 并行
        auto *row = new QWidget(body);
        auto *h = new QHBoxLayout(row);
        h->setContentsMargins(0, 0, 0, 0);
        h->setSpacing(8);
        h->addWidget(makeCell(row, lang(QStringLiteral("校时"), QStringLiteral("Calibration")),
                              true, &m_cal), 1);
        h->addWidget(makeCell(row, lang(QStringLiteral("游标"), QStringLiteral("Cursor")),
                              true, &m_cursor), 1);
        lay->addWidget(row);
    }

    addSection(lay, lang(QStringLiteral("区域"), QStringLiteral("Regions")));
    m_roi = addRow(lay, lang(QStringLiteral("ROI"), QStringLiteral("ROI")), true);

    // ---- 分隔线 ----
    auto *sep = new QFrame(body);
    sep->setFrameShape(QFrame::HLine);
    sep->setFixedHeight(1);
    sep->setStyleSheet(QStringLiteral("background:%1;border:0;").arg(Theme::Border));
    lay->addWidget(sep);

    // ---- 工具区（随整块一起滚）----
    auto *toolsHost = new QWidget(body);
    auto *tlay = new QVBoxLayout(toolsHost);
    tlay->setContentsMargins(0, 5, 0, 0);
    tlay->setSpacing(3);

    // 工具：容器留空，由 MainWindow 把「分析与标注」整行的真控件收进来
    // —— 同一批指针，不重建，所以启用态/勾选态与工具栏时代完全一致。
    addSectionL1(tlay, lang(QStringLiteral("工具"), QStringLiteral("Tool")));
    m_toolLay = new QVBoxLayout();
    m_toolLay->setContentsMargins(0, 0, 0, 0);
    m_toolLay->setSpacing(4);
    tlay->addLayout(m_toolLay);

    // 截图叠加：这一栏只是标题（本身不是开关），下面是 截取 / 编辑 / 放置
    addSection(tlay, lang(QStringLiteral("截图叠加"), QStringLiteral("Overlay")), 6);
    m_captureLay = new QVBoxLayout();
    m_captureLay->setContentsMargins(0, 0, 0, 0);
    m_captureLay->setSpacing(4);
    tlay->addLayout(m_captureLay);

    // 显示栏：快照/画面调节 由 MainWindow 追加（自动排在放大镜之前）
    addSection(tlay, lang(QStringLiteral("显示"), QStringLiteral("Display")), 6);
    m_displayLay = new QVBoxLayout();
    m_displayLay->setContentsMargins(0, 0, 0, 0);
    m_displayLay->setSpacing(4);
    tlay->addLayout(m_displayLay);
    {
        const QString css = QStringLiteral(
            "QPushButton{background:%1;color:%2;border:1px solid %3;border-radius:4px;"
            "font-size:11px;padding:2px 0;}"
            "QPushButton:hover{border-color:%4;}"
            "QPushButton:checked{color:%5;border-color:%5;}")
            .arg(Theme::BgCard, Theme::TextSecond, Theme::Border,
                 Theme::Accent, Theme::Accent);
        m_magBtn = new QPushButton(lang(QStringLiteral("放大镜"), QStringLiteral("Magnifier")), this);
        m_magBtn->setCheckable(true);
        m_magBtn->setCursor(Qt::PointingHandCursor);
        m_magBtn->setFocusPolicy(Qt::NoFocus);
        m_magBtn->setStyleSheet(css);
        m_displayLay->addWidget(m_magBtn);
        connect(m_magBtn, &QPushButton::toggled, this, &InspectorPanel::magnifierToggled);
    }
    lay->addWidget(toolsHost);
    lay->addStretch(1);

    scroll->setWidget(body);
    outer->addWidget(scroll, 1);

    // 初始空态
    setSource(QString(), 0, 0, 0.0, 0);
    setCalibration(lang(QStringLiteral("未校时"), QStringLiteral("None")), false);
    setCursor(0);
    setRoi(0, 0);
}

void InspectorPanel::setMagnifierOn(bool on)
{
    if (m_magBtn)
        m_magBtn->setChecked(on);
}

QLabel *InspectorPanel::addSection(QVBoxLayout *lay, const QString &title, int topPad)
{
    auto *l = new QLabel(title, this);
    // L2 分区标题：小、暗、宽字距 —— 只做结构，不与数值抢视线
    l->setStyleSheet(QStringLiteral("color:%1;font-size:10px;letter-spacing:.8px;"
                                    "font-weight:600;background:transparent;"
                                    "padding-top:%2px;")
                         .arg(Theme::TextMuted).arg(topPad));
    lay->addWidget(l);
    return l;
}

QLabel *InspectorPanel::addSectionL1(QVBoxLayout *lay, const QString &title)
{
    // L1 一级标题：「检视器 / 工具 / 案件」同一套字号字重 —— 用户要求完全一致
    auto *l = new QLabel(title, this);
    l->setStyleSheet(QStringLiteral("color:%1;font-size:11px;font-weight:600;"
                                    "background:transparent;")
                         .arg(Theme::TextPrimary));
    lay->addWidget(l);
    return l;
}

void InspectorPanel::setRowText(QLabel *l, const QString &value, const QString &color)
{
    if (!l)
        return;
    if (l->property("inline").toBool()) {
        // 短读数（校时/游标/ROI）：键小灰 + 值同行，省一整行高度
        const QString key = l->property("k").toString();
        l->setText(QStringLiteral(
            "<span style='color:%1;font-size:10px;'>%2</span>"
            "<span style='color:%3;font-size:12px;font-weight:600;'>&nbsp;&nbsp;%4</span>")
            .arg(Theme::TextMuted, key.toHtmlEscaped(), color, value.toHtmlEscaped()));
    } else {
        // v1.19.3（用户：检视器里名称显示不全）：主读数行允许换行，并挂完整文本
        // 到 tooltip——文件名几十个字符，单行硬裁等于看不见是哪路。
        l->setToolTip(value);   // 完整文本挂 tooltip（名称行另有省略号处理）
        // 主读数（名称/分辨率/帧率/时长）：键做行首说明，值独占一行、最大最亮
        l->setStyleSheet(QStringLiteral("color:%1;font-size:13px;font-weight:600;"
                                        "background:transparent;")
                             .arg(color));
        l->setText(value);
    }
}

QWidget *InspectorPanel::makeCell(QWidget *parent, const QString &key, bool inlineRow,
                                   QLabel **valOut)
{
    if (inlineRow) {
        // 短读数：键小灰 + 值同行
        auto *row = new QLabel(parent);
        row->setTextFormat(Qt::RichText);
        row->setWordWrap(true);
        row->setTextInteractionFlags(Qt::TextSelectableByMouse);
        row->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);
        row->setMinimumWidth(0);
        row->setObjectName(QStringLiteral("inspInline"));
        row->setProperty("k", key);
        row->setProperty("inline", true);
        setRowText(row, QStringLiteral("—"), Theme::TextPrimary);
        if (valOut)
            *valOut = row;
        return row;
    }

    // 主读数：键一行小字说明，值一行大字
    auto *host = new QWidget(parent);
    auto *v = new QVBoxLayout(host);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(0);
    auto *k = new QLabel(key, host);
    k->setStyleSheet(QStringLiteral("color:%1;font-size:10px;background:transparent;")
                         .arg(Theme::TextMuted));
    v->addWidget(k);
    auto *val = new QLabel(host);
    val->setWordWrap(true);
    val->setTextFormat(Qt::PlainText);
    val->setTextInteractionFlags(Qt::TextSelectableByMouse);
    val->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Minimum);   // 不撑宽，只换行
    val->setObjectName(QStringLiteral("inspVal"));
    val->setProperty("k", key);
    val->setProperty("inline", false);
    v->addWidget(val);
    if (valOut)
        *valOut = val;
    return host;
}

QLabel *InspectorPanel::addRow(QVBoxLayout *lay, const QString &key, bool inlineRow)
{
    QLabel *val = nullptr;
    lay->addWidget(makeCell(this, key, inlineRow, &val));
    return val;
}

bool InspectorPanel::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_name && event->type() == QEvent::Resize)
        updateSourceNameElide();
    return QWidget::eventFilter(watched, event);
}

void InspectorPanel::updateSourceNameElide()
{
    if (!m_name || m_sourceNameFull.isEmpty())
        return;
    // v1.19.4（用户三次反馈「名称不全」）：真正的坑在这里——QLabel 的 wordWrap
    // 只在**空格/中日韩字**处断行，而监控文件名是一整串没有空格的
    // `068_029 H1C2J029_001_2026-11-14-14-47-00_...`，除了第一个空格之外
    // 整串都算一个"长单词"，Qt 不会在单词内部折断，于是超出部分被裁掉。
    // 修法：显示串里在分隔符（_ - . / 空格）后面插入零宽空格（U+200B），
    // 让每段都成为可断点；tooltip 与复制出去的原名仍是干净的原串。
    QString visual;
    visual.reserve(m_sourceNameFull.size() + 24);
    for (const QChar c : m_sourceNameFull) {
        visual.append(c);
        if (c == QLatin1Char('_') || c == QLatin1Char('-') || c == QLatin1Char('.')
            || c == QLatin1Char('/') || c == QLatin1Char(' ') || c == QLatin1Char('\\'))
            visual.append(QChar(0x200B));
    }
    const int avail = qMax(80, this->width() - 24);
    m_name->setWordWrap(true);
    m_name->setMaximumWidth(avail);
    m_name->setMaximumHeight(QWIDGETSIZE_MAX);
    if (m_name->text() != visual)
        m_name->setText(visual);
}
void InspectorPanel::setSource(const QString &name, int w, int h, double fps, qint64 durationMs)
{
    // v1.19.4（用户连报三次「素材名称显示不全」）：名称换行整条显示——
    // 关键是把标签最大宽钉成面板可用宽（随 resize 重算）。前两版只开 wordWrap
    // 不管用：面板在滚动区里，QLabel 按未换行的 sizeHint 把父容器撑宽再被裁掉。
    m_sourceNameFull = name.isEmpty()
        ? lang(QStringLiteral("未打开"), QStringLiteral("None")) : name;
    setRowText(m_name, m_sourceNameFull, Theme::TextPrimary);
    if (m_name) {
        m_name->setWordWrap(true);
        m_name->setToolTip(m_sourceNameFull);
        m_name->installEventFilter(this);
    }
    updateSourceNameElide();
    setRowText(m_size, w > 0 && h > 0 ? QStringLiteral("%1×%2").arg(w).arg(h)
                                      : QStringLiteral("—"), Theme::TextPrimary);
    setRowText(m_fps, fps > 0.0 ? QStringLiteral("%1").arg(fps, 0, 'f', 2)
                                : QStringLiteral("—"), Theme::TextPrimary);
    setRowText(m_dur, fmtLen(durationMs), Theme::TextPrimary);
}

void InspectorPanel::setCalibration(const QString &state, bool ok)
{
    if (!m_cal)
        return;
    setRowText(m_cal, state, ok ? Theme::Success : Theme::TextSecond);
}

void InspectorPanel::setCursor(qint64 ms)
{
    setRowText(m_cursor, fmtMs(ms), Theme::TextPrimary);
    if (m_cursor && !m_cursor->toolTip().isEmpty())
        m_cursor->setToolTip(QString());   // 流内口径无对照需求：别留着上次的校时提示
}

void InspectorPanel::setCursorTimeText(const QString &text, const QString &tip)
{
    setRowText(m_cursor, text, Theme::TextPrimary);
    // 提示只在内容变了时写（本面板 500ms 刷一次，重复 setToolTip 会打断已弹出的提示）
    if (m_cursor && m_cursor->toolTip() != tip)
        m_cursor->setToolTip(tip);
}

void InspectorPanel::setRoi(int rects, int polys)
{
    setRowText(m_roi, QStringLiteral("%1 / %2").arg(rects).arg(polys),
               Theme::TextPrimary);
}

QGridLayout *InspectorPanel::makeChipGrid(const QList<QWidget *> &widgets, bool primary)
{
    // 紧凑 chip 样式：宽度交给网格拉伸，字号降一号，高度可控
    const QString chip = QStringLiteral(
        "QPushButton{background:%1;color:%2;border:1px solid %3;border-radius:4px;"
        "font-size:11px;padding:2px 0;min-width:0;}"
        "QPushButton:hover{border-color:%4;color:%5;}"
        "QPushButton:pressed{background:%6;}"
        "QPushButton:checked{background:%4;color:%7;border-color:%4;font-weight:600;}"
        "QPushButton:disabled{color:%8;border-color:%1;}")
        .arg(Theme::BgCard, Theme::TextSecond, Theme::Border, Theme::Accent,
             Theme::TextPrimary, Theme::BgPressed, Theme::AccentOnDark, Theme::TextMuted);
    const QString chipPrimary = QStringLiteral(
        "QPushButton{background:%1;color:%2;border:1px solid %1;border-radius:4px;"
        "font-size:11px;font-weight:600;padding:2px 0;min-width:0;}"
        "QPushButton:hover{background:%3;}"
        "QPushButton:pressed{background:%4;}"
        "QPushButton:disabled{background:%5;color:%6;border-color:%5;}")
        .arg(Theme::Accent, Theme::AccentOnDark, Theme::AccentHover,
             Theme::AccentPress, Theme::BgPressed, Theme::TextMuted);

    // 3 个控件就排一行（模式三连），其余一律两列
    const int cols = (widgets.size() >= 3) ? 3 : 2;
    auto *grid = new QGridLayout();
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setSpacing(3);

    for (int i = 0; i < widgets.size(); ++i) {
        QWidget *w = widgets.at(i);
        if (!w)
            continue;
        w->setParent(this);                     // 从工具栏/隐藏壳接管
        w->setCursor(Qt::PointingHandCursor);
        w->setFocusPolicy(Qt::NoFocus);         // 不抢全局快捷键
        w->setStyleSheet((primary && i == 0) ? chipPrimary : chip);
        w->setMinimumHeight(20);
        w->setMaximumHeight(24);
        const int row = i / cols;
        const int col = i % cols;
        const int span = (cols > 1 && i == widgets.size() - 1 && col == 0) ? cols : 1;
        grid->addWidget(w, row, col, 1, span);
        w->show();                              // setParent 会隐藏，必须显式 show
    }
    for (int c = 0; c < cols; ++c)
        grid->setColumnStretch(c, 1);
    return grid;
}

void InspectorPanel::addToolGroup(const QString &label, const QList<QWidget *> &widgets,
                                  bool primary)
{
    if (!m_toolLay || widgets.isEmpty())
        return;

    // 分组小标签（比分区标题小一号，不抢眼）
    if (!label.isEmpty()) {
        auto *sub = new QLabel(label, this);
        sub->setStyleSheet(QStringLiteral("color:%1;font-size:10px;letter-spacing:.6px;"
                                          "font-weight:600;background:transparent;")
                               .arg(Theme::TextMuted));
        m_toolLay->addWidget(sub);
    }
    m_toolLay->addLayout(makeChipGrid(widgets, primary));
}

void InspectorPanel::setCaptureWidgets(const QList<QWidget *> &widgets)
{
    if (!m_captureLay || widgets.isEmpty())
        return;
    m_captureLay->addLayout(makeChipGrid(widgets, false));
}

void InspectorPanel::setDisplayWidgets(const QList<QWidget *> &widgets)
{
    if (!m_displayLay || widgets.isEmpty())
        return;
    m_displayLay->insertLayout(0, makeChipGrid(widgets, false));   // 排在放大镜之前
}

void InspectorPanel::setMagnifier(bool on)
{
    if (!m_magBtn)
        return;
    QSignalBlocker b(m_magBtn);
    m_magBtn->setChecked(on);
}

} // namespace ui
