/**
 * @file ui/inspector_panel.h
 * @brief 前端 V2 骨架：检视器（当前上下文，随选中对象变化）
 *
 * 原型的核心结构之一：每个工作区都有一块「上下文」。
 * 本面板只**展示**（由 MainWindow 推送事实）+ 发起「工具/显示」请求，
 * 不自己持有任何领域状态（见 docs/FRONTEND_V2_IA_CN.md §5 两条铁律）。
 */
#pragma once

#include <QLabel>

#include <QWidget>
#include <QList>
#include <QString>

class QScrollArea;

class QLabel;
class QPushButton;
class QVBoxLayout;
class QGridLayout;

namespace ui {

/// 检视器：素材 / 时间基准 / 游标 / ROI / 工具 / 显示
class InspectorPanel : public QWidget
{
    Q_OBJECT

public:
    explicit InspectorPanel(QWidget *parent = nullptr);

    // ---- 事实推送（MainWindow →）----
    void setSource(const QString &name, int w, int h, double fps, qint64 durationMs);
    void setCalibration(const QString &state, bool ok);
    void setCursor(qint64 ms);
    /// 游标行文本由主窗格式化好再传（校时后是墙钟，本面板不做换算）；
    /// tip 非空时同时作为悬浮提示（放流内时间，便于对照）。
    void setCursorTimeText(const QString &text, const QString &tip = QString());
    void setRoi(int rects, int polys);
    void setMagnifier(bool on);

    /// v2.0：把主窗口「分析与标注」整行的真控件收进「工具」区。
    /// 传进来的 widget 由本面板接管布局（reparent），启用态/勾选态与原来完全一致。
    void addToolGroup(const QString &label, const QList<QWidget *> &widgets,
                      bool primary = false);
    /// 「截图叠加」栏：截取/编辑/放置（栏标题本身不可点）
    void setCaptureWidgets(const QList<QWidget *> &widgets);
    /// 「显示」栏：快照/画面调节（自动排在放大镜之前）
    void setDisplayWidgets(const QList<QWidget *> &widgets);
    /// 自检用：等价于点/不点「放大镜」按钮
    void setMagnifierOn(bool on);

signals:
    void magnifierToggled(bool on);

public:
    /// 自检用：名称标签当前高度（验证折行是否真的生效）
    int sourceNameHeightForTest() const { return m_name ? m_name->height() : 0; }
    /// 自检用：名称标签的行距（1 行高）
    int sourceNameLineSpacingForTest() const { return m_name ? m_name->fontMetrics().lineSpacing() : 0; }

protected:
    /// 名称行随宽度重算省略（v1.19.3）
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    QLabel *addSection(QVBoxLayout *lay, const QString &title, int topPad = 12);
    /// L1 一级标题（检视器 / 工具）—— 与「案件：XXX」同字号同字重
    QLabel *addSectionL1(QVBoxLayout *lay, const QString &title);
    QLabel *addRow(QVBoxLayout *lay, const QString &key, bool inlineRow = false);
    /// 造一个「键 + 值」单元格：inlineRow=false → 键一行、值一行；true → 键值同行
    QWidget *makeCell(QWidget *parent, const QString &key, bool inlineRow,
                      QLabel **valOut = nullptr);

    QLabel *m_name = nullptr;
    QString m_sourceNameFull;      ///< 名称原文（折行显示用）
    void updateSourceNameElide();  ///< 按控件宽度折行（分隔符处插入零宽空格）
    QLabel *m_size = nullptr;
    QLabel *m_fps = nullptr;
    QLabel *m_dur = nullptr;
    QLabel *m_cal = nullptr;
    QLabel *m_cursor = nullptr;
    QLabel *m_roi = nullptr;
    QVBoxLayout *m_toolLay = nullptr;      ///< 「工具」区容器（依次追加分组）
    QVBoxLayout *m_captureLay = nullptr;   ///< 「截图叠加」栏
    QVBoxLayout *m_displayLay = nullptr;   ///< 「显示」栏
    QPushButton *m_magBtn = nullptr;

    QGridLayout *makeChipGrid(const QList<QWidget *> &widgets, bool primary);
    /// 行渲染：键（小灰）+ 值（大亮）内联在一行富文本里 —— 值自然换行，永远不被裁
    void setRowText(QLabel *l, const QString &value, const QString &color);
};

} // namespace ui
