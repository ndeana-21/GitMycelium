#include "ui/diff_pane.h"

#include "model/word_diff.h"
#include "theme/icons.h"
#include "theme/theme.h"
#include "ui/diff_view.h"
#include "ui/elided_label.h"

#include <QAbstractTextDocumentLayout>
#include <QDateTime>
#include <QHBoxLayout>
#include <QPainter>
#include <QScrollBar>
#include <QTextBlock>
#include <QTimer>
#include <QToolButton>

#include <algorithm>

namespace gk {
namespace {

QString rangeText(int start, int count) {
    if (!count) {
        return QStringLiteral("—");
    }
    return count == 1 ? QString::number(start) : QStringLiteral("%1–%2").arg(start).arg(start + count - 1);
}

QColor blameColor(const BlameLine& blame) {
    return blame.uncommitted ? theme::modified()
                             : theme::branchColor(QString::fromStdString(blame.commit).left(6).toInt(nullptr, 16));
}

QColor mix(const QColor& base, const QColor& tint) {
    return QColor::fromRgbF(base.redF() * .7 + tint.redF() * .3,
                            base.greenF() * .7 + tint.greenF() * .3,
                            base.blueF() * .7 + tint.blueF() * .3);
}

} // namespace

DiffPane::DiffPane(DiffView* view, Side side)
    : QTextBrowser(view), m_view(view), m_side(side), m_gutter(new QWidget(this)) {
    setOpenLinks(false);
    setLineWrapMode(QTextEdit::NoWrap);
    setContextMenuPolicy(Qt::CustomContextMenu);
    setLayoutDirection(Qt::LeftToRight);
    m_gutter->installEventFilter(this);
}

void DiffPane::reset() {
    m_rows.clear();
    m_text.clear();
    m_states.clear();
    m_first = m_last = -1;
    resetControls();
    setExtraSelections({});
}

void DiffPane::resetControls() {
    for (auto* control : std::as_const(m_controls)) {
        control->hide();
        control->deleteLater();
    }
    m_controls.clear();
    viewport()->update();
}

void DiffPane::append(Row row, QString text) {
    if (!m_rows.isEmpty()) {
        m_text += QLatin1Char('\n');
    }
    // A Git line must stay one block, including files with embedded paragraph separators.
    if (text.endsWith(QLatin1Char('\r'))) {
        text.chop(1);
    }
    text.replace(QLatin1Char('\r'), QChar(0x240d));
    text.replace(QChar::ParagraphSeparator, QChar::LineSeparator);
    m_text += text;
    m_rows.push_back(row);
}

void DiffPane::finish() {
    setFont(theme::monoFont());
    setTabStopDistance(4 * QFontMetricsF(font()).horizontalAdvance(QLatin1Char(' ')));
    int largest = 0;
    for (const Row& row : std::as_const(m_rows)) {
        largest = std::max({largest, row.oldLine, row.newLine});
    }
    const int digit = fontMetrics().horizontalAdvance(QLatin1Char('9'));
    const bool diff = !m_view->fileView() && !m_view->blameView();
    m_numberWidth = digit * std::max(2, int(QString::number(largest).size())) + theme::scaledPixels(14);
    m_signWidth = diff ? theme::scaledPixels(20) : 0;
    m_blameWidth = m_view->blameView() ? digit * 25 + theme::scaledPixels(16) : 0;
    const int columns = diff && m_side == Unified ? 2 : 1;
    const bool gutter = largest || (diff && !m_rows.isEmpty() && m_rows.front().type != Row::Notice);
    const int width = gutter ? columns * m_numberWidth + m_signWidth + m_blameWidth : 0;
    setViewportMargins(width, 0, 0, 0);
    m_gutter->setGeometry(contentsRect().left(), viewport()->y(), width, viewport()->height());
    m_gutter->update();

    setPlainText(m_text);
    m_text.clear();
    QTextCursor cursor(document());
    cursor.beginEditBlock();
    QTextBlockFormat format;
    format.setLayoutDirection(Qt::LeftToRight);
    format.setLineHeight(theme::scaledPixels(20), QTextBlockFormat::MinimumHeight);
    cursor.select(QTextCursor::Document);
    cursor.setBlockFormat(format);
    format.setLineHeight(theme::rowHeight(), QTextBlockFormat::MinimumHeight);
    for (int i = 0; i < m_rows.size(); ++i) {
        const auto type = m_rows.at(i).type;
        if (type == Row::Header || type == Row::Gap) {
            cursor.setPosition(document()->findBlockByNumber(i).position());
            cursor.setBlockFormat(format);
        }
    }
    cursor.endEditBlock();
    verticalScrollBar()->setValue(0);
    horizontalScrollBar()->setValue(0);
    viewport()->update();
}

void DiffPane::resizeEvent(QResizeEvent* event) {
    QTextBrowser::resizeEvent(event);
    m_gutter->setGeometry(contentsRect().left(), viewport()->y(), viewportMargins().left(),
                          viewport()->height());
    if (m_side != Unified && m_view->wrapEnabled()) {
        m_view->m_alignment->start();
    }
}

int DiffPane::top(const QTextBlock& block) const {
    return qRound(document()->documentLayout()->blockBoundingRect(block).top())
           + (theme::scaledPixels(20) - fontMetrics().height()) / 2
           - verticalScrollBar()->value();
}

int DiffPane::rowHeight(const QTextBlock& block) const {
    const auto next = block.next();
    if (next.isValid()) {
        return top(next) - top(block);
    }
    return std::max(theme::scaledPixels(20), qRound(block.layout()->boundingRect().height()))
           + qRound(block.blockFormat().bottomMargin());
}

void DiffPane::paintEvent(QPaintEvent* event) {
    // During incremental layout a hit above the first line can return the last laid-out block.
    const int first = verticalScrollBar()->value() <= document()->documentMargin()
                          ? 0 : cursorForPosition(QPoint(0, 0)).blockNumber();
    const int last = std::min(int(m_rows.size()) - 1,
                              cursorForPosition(QPoint(0, viewport()->height())).blockNumber());
    if (first != m_first || last != m_last) {
        m_first = first;
        m_last = last;
        highlight(first, last);
    }
    {
        QPainter painter(viewport());
        auto block = document()->findBlockByNumber(first);
        for (int i = first; i <= last && block.isValid(); ++i, block = block.next()) {
            const Row& row = m_rows.at(i);
            if (row.kind != DiffLineKind::Context || row.type == Row::Filler) {
                const QColor background = row.kind == DiffLineKind::Added ? theme::diffAddedBg()
                                          : row.kind == DiffLineKind::Removed ? theme::diffRemovedBg()
                                                                            : theme::panel();
                painter.fillRect(0, top(block), viewport()->width(), rowHeight(block), background);
            }
        }
    }
    QTextBrowser::paintEvent(event);
    positionControls(first, last);
    m_gutter->update();
}

void DiffPane::highlight(int first, int last) {
    const Language language = languageForPath(m_view->document().path);
    QList<ExtraSelection> spans;
    const int start = std::min(first, int(m_states.size()));
    HighlightState state = start ? m_states.at(start - 1) : HighlightState{};
    QTextBlock block = document()->findBlockByNumber(start);
    for (int i = start; i <= last && block.isValid(); ++i, block = block.next()) {
        const Row& row = m_rows.at(i);
        if (row.type == Row::Header || row.type == Row::Gap) {
            state = {};
        }
        QVector<SyntaxRun> runs;
        if (row.type == Row::Code) {
            runs = highlightLine(block.text(), language, state);
        }
        if (i == m_states.size()) {
            m_states.push_back(state);
        }
        if (i < first) {
            continue;
        }
        const auto select = [&](int begin, int length) -> QTextCharFormat& {
            auto& span = spans.emplaceBack();
            span.cursor = QTextCursor(block);
            span.cursor.setPosition(block.position() + begin);
            span.cursor.setPosition(block.position() + begin + length, QTextCursor::KeepAnchor);
            return span.format;
        };
        if (row.type == Row::Notice) {
            select(0, block.length() - 1).setForeground(theme::textDim());
        }
        if (row.partner >= 0) {
            const bool added = row.kind == DiffLineKind::Added;
            const QColor bg = added ? theme::diffAddedBg() : theme::diffRemovedBg();
            const QColor fg = added ? theme::diffAddedFg() : theme::diffRemovedFg();
            const auto& hunk = m_view->document().diff.hunks[row.hunk];
            const QString other = m_view->decodeBytes(hunk.lines[row.partner].text);
            const auto words = added ? wordDiff(other, block.text()) : wordDiff(block.text(), other);
            for (auto [at, length] : emphasisRanges(added ? words.after : words.before)) {
                select(at, length).setBackground(mix(bg, fg));
            }
        }
        for (const auto& run : runs) {
            select(run.begin, run.length).setForeground(run.colour);
        }
    }
    setExtraSelections(spans);
}

bool DiffPane::eventFilter(QObject* object, QEvent* event) {
    if (object == m_gutter && event->type() == QEvent::Paint) {
        paintGutter();
        return true;
    }
    return QTextBrowser::eventFilter(object, event);
}

void DiffPane::paintGutter() {
    QPainter painter(m_gutter);
    painter.setFont(font());
    painter.fillRect(m_gutter->rect(), theme::panel());
    painter.setPen(theme::border());
    painter.drawLine(m_gutter->width() - 1, 0, m_gutter->width() - 1, m_gutter->height());
    QTextBlock block = document()->findBlockByNumber(m_first);
    for (int i = m_first; i >= 0 && i <= m_last && block.isValid(); ++i, block = block.next()) {
        const Row& row = m_rows.at(i);
        const int y = top(block);
        const int height = rowHeight(block);
        if (m_blameWidth) {
            const auto it = m_view->m_blameByLine.constFind(row.newLine);
            if (it != m_view->m_blameByLine.cend()) {
                painter.fillRect(0, y, theme::scaledPixels(3), height, blameColor(it.value()));
            }
        }
        const bool changed = row.kind != DiffLineKind::Context;
        const bool added = row.kind == DiffLineKind::Added;
        const QColor fg = added ? theme::diffAddedFg() : theme::diffRemovedFg();
        const int baseline = cursorRect(QTextCursor(block)).top();
        if (changed) {
            painter.fillRect(0, y, m_gutter->width(), height,
                             added ? theme::diffAddedBg() : theme::diffRemovedBg());
            painter.fillRect(0, y, theme::scaledPixels(3), height, fg);
            painter.setPen(fg);
            painter.drawText(m_gutter->width() - m_signWidth, baseline, m_signWidth,
                             fontMetrics().height(), Qt::AlignCenter,
                             added ? QStringLiteral("+") : QStringLiteral("−"));
        }
        painter.setPen(changed ? fg : theme::textDim());
        int x = m_blameWidth;
        const auto number = [&](int line) {
            if (line > 0) {
                painter.drawText(x, baseline, m_numberWidth - theme::scaledPixels(7),
                                 fontMetrics().height(), Qt::AlignRight | Qt::AlignVCenter,
                                 QString::number(line));
            }
            x += m_numberWidth;
        };
        if (m_signWidth && m_side != Right) {
            number(row.oldLine);
        }
        if (m_side != Left) {
            number(row.newLine);
        }
    }
}

QWidget* DiffPane::makeBlameLabel(const BlameLine& blame) {
    if (blame.uncommitted || blame.commit.empty()) {
        auto* pending = new QLabel(QStringLiteral("Not committed"), this);
        pending->setObjectName(QStringLiteral("blameUncommitted"));
        pending->setStyleSheet(QStringLiteral("color: %1").arg(theme::modified().name()));
        return pending;
    }
    const QString id = QString::fromStdString(blame.commit);
    const QString author = QString::fromStdString(blame.author);
    const QColor color = blameColor(blame);
    auto* group = new QWidget(this);
    auto* layout = new QHBoxLayout(group);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(theme::scaledPixels(7));
    auto* label = new QToolButton(group);
    label->setObjectName(QStringLiteral("blameCommit"));
    label->setFont(font());
    label->setText(id.left(8));
    label->setStyleSheet(QStringLiteral(
        "QToolButton { padding: 0px 5px; color: %1; background: %2; border-radius: %3px; }"
        "QToolButton:hover, QToolButton:focus { background: %4; color: %5; }")
        .arg(theme::branchLabelText(color).name(), theme::branchLabelFill(color).name(QColor::HexArgb))
        .arg(theme::radiusSmall()).arg(color.name(), theme::textOn(color).name()));
    label->setToolTip(QStringLiteral("Show %1 in the graph\n%2 · %3\n%4")
                         .arg(id, author, QDateTime::fromSecsSinceEpoch(blame.whenUnix).toString(Qt::ISODate),
                              QString::fromStdString(blame.summary)));
    label->setAccessibleName(QStringLiteral("Show commit %1 by %2").arg(id, author));
    label->setCursor(Qt::PointingHandCursor);
    connect(label, &QToolButton::clicked, m_view, [view = m_view, id] { emit view->commitActivated(id); });
    layout->addWidget(label);
    auto* name = new ElidedLabel(group);
    name->setTextFormat(Qt::PlainText);
    name->setFullText(author);
    layout->addWidget(name, 1);
    return group;
}

QWidget* DiffPane::makeHeader(const Row& row) {
    auto* bar = new QWidget(this);
    bar->setAttribute(Qt::WA_StyledBackground);
    bar->setObjectName(QStringLiteral("diffHeader"));
    bar->setStyleSheet(QStringLiteral("QWidget#diffHeader { background: %1; }")
                           .arg(theme::surfaceAlt().name()));
    auto* layout = new QHBoxLayout(bar);
    layout->setContentsMargins(6, 0, 6, 0);
    layout->setSpacing(theme::scaledPixels(8));
    const auto button = [&](const QString& name, const QString& text, Icon glyph, const QColor& tint) {
        auto* b = new QToolButton(bar);
        b->setObjectName(name);
        b->setText(text);
        b->setToolTip(text);
        b->setAccessibleName(text);
        b->setFont(font());
        b->setCursor(Qt::PointingHandCursor);
        b->setIcon(icon(glyph, tint, theme::iconSize()));
        b->setIconSize(QSize(theme::scaledPixels(14), theme::scaledPixels(14)));
        b->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        if (m_side == Left && name != QStringLiteral("diffContext")) {
            b->setText(text.section(QLatin1Char(' '), 0, 0));
        }
        b->setStyleSheet(QStringLiteral(
            "QToolButton { color: %1; padding: 2px 5px; }"
            "QToolButton:hover, QToolButton:focus { background: %2; }")
            .arg(tint.name(), theme::borderStrong().name()));
        layout->addWidget(b);
        return b;
    };
    const int index = row.hunk;
    if (row.hidden) {
        const bool expanded = m_view->m_expanded.contains(index);
        const QString action = expanded ? QStringLiteral("Hide") : QStringLiteral("Show");
        QString title = row.hidden == 1 ? action + QStringLiteral(" 1 line")
                                        : action + QStringLiteral(" %1 lines").arg(row.hidden);
        const int offset = m_view->m_expanded.value(index);
        if (expanded && row.hidden > DiffView::kMaxLines) {
            title += QStringLiteral(" · %1/%2").arg(offset / DiffView::kMaxLines + 1)
                                              .arg((row.hidden - 1) / DiffView::kMaxLines + 1);
        }
        auto* toggle = button("diffContext", title, expanded ? Icon::ChevronUp : Icon::ChevronDown,
                              theme::accentAlt());
        connect(toggle, &QToolButton::clicked, this, [this, index] { m_view->toggleContext(index); });
        if (expanded && row.hidden > DiffView::kMaxLines) {
            const auto page = [&](int delta, Icon arrow, const QString& text) {
                const int next = offset + delta * DiffView::kMaxLines;
                auto* b = button("contextPage", text, arrow, theme::text());
                b->setEnabled(next >= 0 && next < row.hidden);
                connect(b, &QToolButton::clicked, this,
                        [this, index, next] { m_view->toggleContext(index, next); });
            };
            page(-1, Icon::ChevronUp, QStringLiteral("Previous"));
            page(1, Icon::ChevronDown, QStringLiteral("Next"));
        }
    }
    if (row.type == Row::Gap) {
        layout->addStretch();
        return bar;
    }
    const auto& hunk = m_view->document().diff.hunks[index];
    const QString before = rangeText(hunk.oldStart, hunk.oldLines);
    const QString after = rangeText(hunk.newStart, hunk.newLines);
    QString range = m_side == Left ? before : after;
    if (m_side == Unified) {
        if (before != after) {
            range = before + QStringLiteral(" → ") + after;
        }
        range.prepend(hunk.oldLines == 1 && hunk.newLines == 1 ? QStringLiteral("Line ")
                                                               : QStringLiteral("Lines "));
    }
    auto* title = new ElidedLabel(bar);
    title->setFont(font());
    title->setStyleSheet(QStringLiteral("color: %1").arg(theme::textDim().name()));
    title->setFullText(range);
    layout->addWidget(title, 1);
    const auto& doc = m_view->document();
    if (doc.staging != DiffView::Staging::None && m_side != Right) {
        const bool stage = doc.staging == DiffView::Staging::Stage;
        auto* move = button("diffStage", stage ? QStringLiteral("Stage hunk") : QStringLiteral("Unstage hunk"),
                            stage ? Icon::Plus : Icon::Undo, theme::diffAddedFg());
        connect(move, &QToolButton::clicked, this, [this, index] { m_view->requestHunkStaging(index); });
        if (doc.offerDiscard) {
            auto* discard = button("diffDiscard", "Discard hunk", Icon::Trash, theme::diffRemovedFg());
            connect(discard, &QToolButton::clicked, this, [this, index] { m_view->requestHunkDiscard(index); });
        }
    }
    return bar;
}

void DiffPane::positionControls(int first, int last) {
    // Limit real, focusable controls to the viewport, including the first visible part of a blame run.
    QHash<int, QWidget*> visible;
    QTextBlock block = document()->findBlockByNumber(first);
    const auto blameAt = [this](int line) -> const BlameLine* {
        const auto it = m_view->m_blameByLine.constFind(line);
        return it == m_view->m_blameByLine.cend() ? nullptr : &it.value();
    };
    const auto sameGroup = [](const BlameLine* a, const BlameLine* b) {
        return a && b && a->commit == b->commit && a->uncommitted == b->uncommitted;
    };
    const BlameLine* previous = nullptr;
    for (int i = first; i <= last && block.isValid(); ++i, block = block.next()) {
        const Row& row = m_rows.at(i);
        const bool header = row.type == Row::Header || row.type == Row::Gap;
        const BlameLine* blame = m_blameWidth ? blameAt(row.newLine) : nullptr;
        const bool repeated = sameGroup(blame, previous);
        previous = blame;
        if (!header && (!blame || repeated)) {
            continue;
        }
        QWidget* control = m_controls.take(i);
        if (!control) {
            control = header ? makeHeader(row) : makeBlameLabel(*blame);
        }
        const int left = contentsRect().left();
        int y = viewport()->y() + top(block);
        if (header) {
            control->setGeometry(left, y, viewport()->geometry().right() + 1 - left, theme::rowHeight());
        } else {
            if (y < viewport()->y() && (sameGroup(blame, blameAt(row.newLine + 1)) ||
                                        top(block) + rowHeight(block) >= theme::scaledPixels(20))) {
                y = viewport()->y();
            }
            control->setGeometry(left + theme::scaledPixels(7), y + 1,
                                 m_blameWidth - theme::scaledPixels(10), theme::scaledPixels(20) - 2);
        }
        if (header) {
            const bool compact = control->width() < theme::scaledPixels(355);
            for (auto* b : control->findChildren<QToolButton*>()) {
                const bool context = b->objectName() == QStringLiteral("diffContext");
                const bool iconOnly = compact && (!context || control->width() < theme::scaledPixels(220));
                b->setToolButtonStyle(iconOnly ? Qt::ToolButtonIconOnly : Qt::ToolButtonTextBesideIcon);
            }
        }
        const QRect clip = control->geometry().intersected(
            QRect(left, viewport()->y(), viewport()->geometry().right() + 1 - left, viewport()->height()));
        if (clip.size() != control->size()) {
            control->setMask(clip.translated(-control->pos()));
        } else if (!control->mask().isEmpty()) {
            control->clearMask();
        }
        control->setVisible(!clip.isEmpty());
        visible.insert(i, control);
    }
    for (auto* control : std::as_const(m_controls)) {
        control->hide();
        control->deleteLater();
    }
    m_controls = std::move(visible);
}

} // namespace gk
