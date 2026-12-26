#include "ui/diff_view.h"

#include "core/diff_rows.h"
#include "model/text_encoding.h"
#include "theme/icons.h"
#include "theme/theme.h"
#include "ui/diff_minimap.h"
#include "ui/diff_pane.h"
#include "ui/elided_label.h"
#include "ui/skeleton.h"
#include "ui/themed_icons.h"

#include <QAbstractTextDocumentLayout>
#include <QButtonGroup>
#include <QComboBox>
#include <QHBoxLayout>
#include <QMenu>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QShortcut>
#include <QSplitter>
#include <QStackedWidget>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <array>

namespace gk {
namespace {

int firstLine(int start, int count) {
    // In a zero-length range Git names the line before the insertion.
    return count == 0 ? start + 1 : start;
}

} // namespace

DiffView::DiffView(QWidget* parent) : QWidget(parent) {
    buildUi();
    fitToolbar();
    auto* split = new QShortcut(QKeySequence(QStringLiteral("Ctrl+Alt+S")), this);
    connect(split, &QShortcut::activated, this, [this] { setSplitView(!splitView()); });
}

void DiffView::buildUi() {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    auto* bar = new QWidget(this);
    m_bar = bar;
    auto* barLayout = new QHBoxLayout(bar);
    barLayout->setContentsMargins(6, 4, 6, 4);
    barLayout->setSpacing(6);

    m_pathLabel = new ElidedLabel(bar);
    m_pathLabel->setTextFormat(Qt::PlainText);
    m_pathLabel->setStyleSheet(QStringLiteral("color: %1;").arg(theme::text().name()));
    barLayout->addWidget(m_pathLabel);

    m_diffMode = new QToolButton(bar);
    m_diffMode->setText(QStringLiteral("Diff View"));
    setThemedIcon(m_diffMode, Icon::FileModified);
    m_diffMode->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_diffMode->setCheckable(true);
    m_diffMode->setChecked(true);
    m_splitMode = new QToolButton(bar);
    m_splitMode->setText(QStringLiteral("Split View"));
    setThemedIcon(m_splitMode, Icon::Split);
    m_splitMode->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_splitMode->setCheckable(true);
    m_splitMode->setToolTip(QStringLiteral("Side by side (Ctrl+Alt+S)"));
    m_fileMode = new QToolButton(bar);
    m_fileMode->setText(QStringLiteral("File View"));
    setThemedIcon(m_fileMode, Icon::FileCode);
    m_fileMode->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_fileMode->setCheckable(true);
    m_blameMode = new QToolButton(bar);
    m_blameMode->setText(QStringLiteral("Blame"));
    setThemedIcon(m_blameMode, Icon::Eye);
    m_blameMode->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_blameMode->setCheckable(true);
    m_blameMode->setToolTip(QStringLiteral("Who last changed each line"));
    auto* modes = new QButtonGroup(bar);
    modes->setExclusive(true);
    modes->addButton(m_diffMode);
    modes->addButton(m_splitMode);
    modes->addButton(m_fileMode);
    modes->addButton(m_blameMode);
    barLayout->addWidget(m_diffMode);
    barLayout->addWidget(m_splitMode);
    barLayout->addWidget(m_fileMode);
    barLayout->addWidget(m_blameMode);

    m_previous = new QToolButton(bar);
    setThemedIcon(m_previous, Icon::ChevronUp);
    m_previous->setToolTip(QStringLiteral("Previous change"));
    m_next = new QToolButton(bar);
    setThemedIcon(m_next, Icon::ChevronDown);
    m_next->setToolTip(QStringLiteral("Next change"));
    barLayout->addWidget(m_previous);
    barLayout->addWidget(m_next);

    m_wrapMode = new QToolButton(bar);
    m_wrapMode->setText(QStringLiteral("Wrap"));
    setThemedIcon(m_wrapMode, Icon::Wrap);
    m_wrapMode->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_wrapMode->setCheckable(true);
    m_wrapMode->setToolTip(QStringLiteral("Soft-wrap long lines"));
    barLayout->addWidget(m_wrapMode);

    m_external = new QToolButton(bar);
    m_external->setText(QStringLiteral("External"));
    setThemedIcon(m_external, Icon::Monitor);
    m_external->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_external->setObjectName(QStringLiteral("externalDiff"));
    m_external->setToolTip(QStringLiteral("Open this file in the external diff tool (diff.tool)"));
    barLayout->addWidget(m_external);
    connect(m_external, &QToolButton::clicked, this, [this] {
        if (!m_document.path.isEmpty()) {
            emit externalDiffRequested(m_document.path);
        }
    });

    barLayout->addStretch(1);
    m_encoding = new QComboBox(bar);
    m_encoding->addItem(QStringLiteral("Auto"), QString());
    for (const QString& codec : TextEncoding::codecs()) {
        m_encoding->addItem(codec, codec);
    }
    m_encoding->setToolTip(QStringLiteral("Encoding of the file's bytes"));
    m_encoding->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_encoding->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    m_encoding->setMinimumContentsLength(11);
    barLayout->addWidget(m_encoding);

    m_close = new QToolButton(bar);
    m_close->setObjectName(QStringLiteral("diffClose"));
    setThemedIcon(m_close, Icon::Close);
    m_close->setToolTip(QStringLiteral("Back to the graph (Esc)"));
    barLayout->addWidget(m_close);
    connect(m_close, &QToolButton::clicked, this, &DiffView::closeRequested);

    layout->addWidget(bar);

    m_pages = new QStackedWidget(this);

    m_skeleton = new Skeleton(m_pages, Skeleton::Shape::List);

    m_text = new DiffPane(this, DiffPane::Unified);
    m_pages->addWidget(m_text);

    m_splitter = new QSplitter(Qt::Horizontal, this);
    m_alignment = new QTimer(this);
    m_alignment->setSingleShot(true);
    connect(m_alignment, &QTimer::timeout, this, &DiffView::alignSplitRows);
    m_textLeft = new DiffPane(this, DiffPane::Left);
    m_textRight = new DiffPane(this, DiffPane::Right);
    for (auto* pane : {m_textLeft, m_textRight}) {
        connect(pane->horizontalScrollBar(), &QScrollBar::rangeChanged, this, [this] { m_alignment->start(); });
    }
    m_splitter->addWidget(m_textLeft);
    m_splitter->addWidget(m_textRight);
    m_splitter->setChildrenCollapsible(false);
    m_pages->addWidget(m_splitter);

    {
        auto* centre = new QHBoxLayout();
        centre->setContentsMargins(0, 0, 0, 0);
        centre->setSpacing(0);
        centre->addWidget(m_pages, 1);
        m_minimap = new DiffMinimap(this);
        m_minimap->setVisible(false);
        centre->addWidget(m_minimap);
        layout->addLayout(centre, 1);
    }

    connect(m_textLeft->verticalScrollBar(), &QScrollBar::valueChanged, this,
            [this] { syncScrollFrom(m_textLeft); });
    connect(m_textRight->verticalScrollBar(), &QScrollBar::valueChanged, this,
            [this] { syncScrollFrom(m_textRight); });

    connect(m_minimap, &DiffMinimap::scrubbed, this, [this](qreal fraction) {
        DiffPane* active = splitView() ? m_textLeft : m_text;
        QScrollBar* bar = active->verticalScrollBar();
        const int total = bar->maximum() + bar->pageStep();
        if (total <= 0) {
            return;
        }
        const int value = static_cast<int>(fraction * total - bar->pageStep() / 2.0);
        bar->setValue(std::clamp(value, 0, bar->maximum()));
    });
    for (DiffPane* browser : {m_text, m_textLeft, m_textRight}) {
        connect(browser, &QWidget::customContextMenuRequested, this,
                [this, browser](const QPoint& pos) { showHunkMenu(browser, pos); });
        connect(browser->verticalScrollBar(), &QScrollBar::valueChanged, this,
                [this, browser] {
                    if (browser == (splitView() ? m_textLeft : m_text)) {
                        updateMinimapViewport();
                        if (!m_rebuilding && !loading()) {
                            emit positionChanged();
                        }
                    }
                });
        connect(browser->verticalScrollBar(), &QScrollBar::rangeChanged, this,
                [this] { updateMinimapViewport(); });
    }

    connect(modes, &QButtonGroup::buttonToggled, this, [this](QAbstractButton* button, bool on) {
        if (!on) {
            return;
        }
        m_mode = button == m_blameMode ? Mode::Blame
               : button == m_fileMode ? Mode::File
               : button == m_splitMode ? Mode::Split : Mode::Unified;
        m_blameRequested = false;
        rebuild();
        requestBlame();
        emit modeChanged();
    });
    connect(m_wrapMode, &QToolButton::toggled, this, [this](bool on) { setWrap(on); });
    connect(m_previous, &QToolButton::clicked, this, [this] { goToPreviousChange(); });
    connect(m_next, &QToolButton::clicked, this, [this] { goToNextChange(); });
    connect(m_encoding, &QComboBox::currentIndexChanged, this, [this](int index) {
        m_codec = m_encoding->itemData(index).toString();
        emit codecChosen(m_codec);
        rebuild();
    });
}

void DiffView::setCodec(const QString& codec) {
    m_codec = codec;
    const int index = m_encoding->findData(codec);
    if (index >= 0 && index != m_encoding->currentIndex()) {
        const QSignalBlocker blocker(m_encoding);
        m_encoding->setCurrentIndex(index);
    }
}

void DiffView::goToNextChange() {
    gotoChange(1);
}

void DiffView::goToPreviousChange() {
    gotoChange(-1);
}

void DiffView::setMode(Mode mode) {
    switch (mode) {
    case Mode::Unified: m_diffMode->setChecked(true); break;
    case Mode::Split: m_splitMode->setChecked(true); break;
    case Mode::File: m_fileMode->setChecked(true); break;
    case Mode::Blame: m_blameMode->setChecked(true); break;
    }
}

void DiffView::setBlame(std::vector<BlameLine> lines) {
    m_blameByLine.clear();
    m_blameByLine.reserve(std::min<int>(kMaxLines, lines.size()));
    for (BlameLine& line : lines) {
        if (line.finalLine > 0 && line.finalLine <= kMaxLines) {
            m_blameByLine.insert(line.finalLine, std::move(line));
        }
    }
    if (blameView()) {
        m_text->resetControls();
    }
}

void DiffView::requestBlame() {
    if (!blameView() || !isVisible() || loading() || m_blameRequested || !m_blameByLine.isEmpty() ||
        m_document.path.isEmpty() || m_document.contentDeferred || !m_contentLines) {
        return;
    }
    m_blameRequested = true;
    if (m_document.staging != Staging::None && (m_document.diff.kind == ChangeKind::Untracked ||
                                                m_document.diff.kind == ChangeKind::Added)) {
        for (int i = 1; i <= std::min(kMaxLines, m_contentLines); ++i) {
            m_blameByLine.insert(i, BlameLine{{}, {}, {}, 0, i, 0, true});
        }
        m_text->resetControls();
        return;
    }
    emit blameRequested(m_document.path, std::min(kMaxLines, m_contentLines));
}

void DiffView::setWrap(bool on) {
    m_wrap = on;
    if (m_wrapMode && m_wrapMode->isChecked() != on) {
        const QSignalBlocker block(m_wrapMode);
        m_wrapMode->setChecked(on);
    }
    const QTextEdit::LineWrapMode mode = on ? QTextEdit::WidgetWidth : QTextEdit::NoWrap;
    for (DiffPane* browser : {m_text, m_textLeft, m_textRight}) {
        browser->setLineWrapMode(mode);
    }
    rebuild();
}

int DiffView::splitPaneBlocks(int pane) const {
    DiffPane* browser = pane == 0 ? m_textLeft : m_textRight;
    return browser ? browser->document()->blockCount() : 0;
}

bool DiffView::minimapVisible() const {
    // `isVisible()` is false while the window has never been shown; `isHidden()` is the
    // question asked here.
    return m_minimap && !m_minimap->isHidden();
}

int DiffView::minimapMarkCount() const {
    return m_minimap ? m_minimap->markCount() : 0;
}

void DiffView::requestHunkStaging(int hunkIndex) {
    emitStaging(hunkIndex, {});
}

void DiffView::requestLineStaging(int hunkIndex, int lineIndex) {
    emitStaging(hunkIndex, {lineIndex});
}

void DiffView::requestHunkDiscard(int hunkIndex) {
    emitDiscard(hunkIndex, {});
}

void DiffView::requestLineDiscard(int hunkIndex, int lineIndex) {
    emitDiscard(hunkIndex, {lineIndex});
}

void DiffView::show(Document document) {
    m_skeleton->setActive(false);
    m_blameByLine.clear();
    m_document = std::move(document);
    m_expanded.clear();
    const auto& bytes = m_document.hasWorking ? m_document.workingContent : m_document.revisionContent;
    m_contentLines = static_cast<int>(std::count(bytes.begin(), bytes.end(), '\n')) +
                     (!bytes.empty() && bytes.back() != '\n');
    m_currentHunk = -1;
    m_blameRequested = false;
    rebuild();
    emit documentShown();
    requestBlame();
}

DiffView::Position DiffView::position() const {
    auto* pane = splitView() ? m_textLeft : m_text;
    return {pane->verticalScrollBar()->value(), m_expanded};
}

void DiffView::restorePosition(const Position& position) {
    if (loading()) {
        return;
    }
    if (m_expanded != position.expanded) {
        m_expanded = position.expanded;
        rebuild();
    }
    auto* pane = splitView() ? m_textLeft : m_text;
    pane->verticalScrollBar()->setValue(position.scroll);
}

void DiffView::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    requestBlame();
}

void DiffView::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    fitToolbar();
}

void DiffView::fitToolbar() {
    const std::array<QToolButton*, 6> worded{m_diffMode, m_splitMode, m_fileMode,
                                            m_blameMode, m_wrapMode, m_external};
    const auto setCompact = [&](bool compact) {
        for (QToolButton* button : worded) {
            button->setToolButtonStyle(compact ? Qt::ToolButtonIconOnly
                                               : Qt::ToolButtonTextBesideIcon);
        }
    };
    if (m_fullBarWidth == 0) {
        // The bar's floor is its icon-only width, so the pane, and the window, can be
        // narrower than the words on the buttons.
        setCompact(true);
        const int compactWidth = m_bar->layout()->minimumSize().width();
        setCompact(false);
        m_fullBarWidth = m_bar->layout()->minimumSize().width();
        m_bar->setMinimumWidth(compactWidth);
    }
    const bool compact = width() < m_fullBarWidth;
    if (compact != (worded.front()->toolButtonStyle() == Qt::ToolButtonIconOnly)) {
        setCompact(compact);
    }
}

void DiffView::clear() {
    m_skeleton->setActive(false);
    m_blameByLine.clear();
    m_document = Document{};
    m_expanded.clear();
    m_contentLines = 0;
    m_currentHunk = -1;
    rebuild();
}

void DiffView::refreshTheme() {
    m_fullBarWidth = 0;
    fitToolbar();
    m_pathLabel->setStyleSheet(QStringLiteral("color: %1;").arg(theme::text().name()));
    if (!m_document.path.isEmpty()) {
        rebuild();
    }
}

QString DiffView::decodeBytes(const std::string& bytes) const {
    return TextEncoding::decode(bytes, m_codec);
}

void DiffView::rebuild() {
    QScopedValueRollback building(m_rebuilding, true);
    m_hunkBlocks.clear();
    if (splitView() && m_pages->currentWidget() == m_text) {
        m_text->reset();
        m_text->clear();
    } else if (!splitView() && m_pages->currentWidget() == m_splitter) {
        for (auto* pane : {m_textLeft, m_textRight}) {
            pane->reset();
            pane->clear();
        }
    }
    m_pages->setCurrentWidget(splitView() ? static_cast<QWidget*>(m_splitter) : m_text);
    if (m_document.path.isEmpty()) {
        m_pathLabel->setFullText(QString());
        showMessage(QStringLiteral("Select a file to see its changes"));
        return;
    }

    if (m_document.contentDeferred && (fileView() || blameView())) {
        emit contentRequested(m_document.path);
        return;
    }
    m_encoding->setEnabled(!m_document.contentDeferred);
    if (!m_document.contentDeferred) {
        const std::string& probe = m_document.hasRevision ? m_document.revisionContent
                                                          : m_document.workingContent;
        const QString detected = TextEncoding::detect(probe, m_document.hasWorking
                                                                ? QString()
                                                                : QStringLiteral("UTF-8"));
        // On Auto the picker shows what the bytes turned out to be rather than the word
        // "Auto": an encoding the reader never chose is still one they need to be able
        // to see, and it is the answer to "why does this file look like that".
        if (m_codec.isEmpty()) {
            const int shown = m_encoding->findData(detected);
            if (shown >= 0 && shown != m_encoding->currentIndex()) {
                const QSignalBlocker blocker(m_encoding);
                m_encoding->setCurrentIndex(shown);
            }
        }
        m_encoding->setToolTip(m_codec.isEmpty() ? QStringLiteral("Detected as %1").arg(detected)
                                                 : QStringLiteral("Read as %1").arg(m_codec));
    }

    m_pathLabel->setFullText(m_document.path);
    if (!m_document.contentLabel.isEmpty()) {
        m_pathLabel->setToolTip(m_document.path + QLatin1Char('\n') + m_document.contentLabel);
    }

    m_fileMode->setEnabled(m_document.contentDeferred || m_document.hasRevision || m_document.hasWorking);
    const bool navigating = !fileView() && !blameView() && !m_document.diff.hunks.empty();
    m_previous->setEnabled(navigating);
    m_next->setEnabled(navigating);

    if (fileView() || blameView()) {
        renderContent();
    } else if (m_document.diff.binary) {
        showMessage(QStringLiteral("Binary file — no line diff available."));
    } else if (m_document.diff.hunks.empty()) {
        showMessage(QStringLiteral("No changes."));
    } else {
        renderChanges();
    }
}

void DiffView::showMessage(const QString& text) {
    m_previous->setEnabled(false);
    m_next->setEnabled(false);
    auto* pane = splitView() ? m_textLeft : m_text;
    pane->reset();
    pane->append({DiffPane::Row::Notice}, text);
    pane->finish();
    if (splitView()) {
        m_textRight->reset();
        m_textRight->finish();
    }
    updateMinimap();
}

void DiffView::renderContent() {
    const auto& bytes = m_document.hasWorking ? m_document.workingContent : m_document.revisionContent;
    if (bytes.empty()) {
        showMessage(blameView() ? QStringLiteral("No blame for this file.")
                            : QStringLiteral("%1 has no content here.").arg(m_document.path));
        return;
    }
    m_text->reset();
    const QString text = decodeBytes(bytes);
    qsizetype start = 0;
    for (int line = 1; start < text.size(); ++line) {
        if (line > kMaxLines) {
            m_text->append({DiffPane::Row::Notice}, QStringLiteral("… file truncated at %1 lines").arg(kMaxLines));
            break;
        }
        const qsizetype end = text.indexOf(QLatin1Char('\n'), start);
        m_text->append({DiffPane::Row::Code, -1, -1, 0, line}, text.mid(start, end - start));
        if (end < 0) {
            break;
        }
        start = end + 1;
    }
    m_text->finish();
    updateMinimap();
}

void DiffView::renderChanges() {
    using Row = DiffPane::Row;
    DiffPane* pane = splitView() ? m_textLeft : m_text;
    pane->reset();
    if (splitView()) {
        m_textRight->reset();
    }
    const auto both = [&](Row row, const QString& text = {}) {
        pane->append(row, text);
        if (splitView()) {
            m_textRight->append(row, text);
        }
    };
    const auto& bytes = m_document.hasWorking ? m_document.workingContent : m_document.revisionContent;
    int nextOld = 1;
    int nextNew = 1;
    int scanned = 1;
    std::size_t offset = 0;
    const auto gap = [&](int index, int count, bool tail) {
        if (m_expanded.value(index, -1) >= count) {
            m_expanded.remove(index);
        }
        const bool open = m_expanded.contains(index);
        if (count > 0 && (open || tail)) {
            both({Row::Gap, index, -1, 0, 0, -1, count});
        }
        if (count > 0 && open) {
            const int from = m_expanded.value(index);
            const int end = std::min(count, from + kMaxLines);
            while (scanned < nextNew + end && offset < bytes.size()) {
                const std::size_t nl = bytes.find('\n', offset);
                if (scanned >= nextNew + from) {
                    const int old = nextOld + (scanned - nextNew);
                    both({Row::Code, -1, -1, old, scanned}, decodeBytes(bytes.substr(offset, nl - offset)));
                }
                offset = nl == std::string::npos ? bytes.size() : nl + 1;
                ++scanned;
            }
        }
        if (!tail) {
            m_hunkBlocks.push_back(pane->rows().size());
            both({Row::Header, index, -1, 0, 0, -1, open ? 0 : count});
        }
    };

    int emitted = 0;
    bool truncated = false;
    for (int hi = 0; hi < changeCount(); ++hi) {
        if (emitted == kMaxLines) {
            truncated = true;
            break;
        }
        const DiffHunk& hunk = m_document.diff.hunks[hi];
        const int oldStart = firstLine(hunk.oldStart, hunk.oldLines);
        const int newStart = firstLine(hunk.newStart, hunk.newLines);
        const int skipped = newStart - nextNew;
        const bool available = skipped > 0 && skipped == oldStart - nextOld
                               && newStart - 1 <= m_contentLines;
        gap(hi, available ? skipped : 0, false);
        nextOld = oldStart + hunk.oldLines;
        nextNew = newStart + hunk.newLines;

        const auto append = [&](DiffPane* target, int index, int partner) {
            if (index < 0) {
                target->append({Row::Filler, hi});
                return;
            }
            const auto& line = hunk.lines[index];
            target->append({Row::Code, hi, index, line.oldLine, line.newLine,
                            partner == index ? -1 : partner, 0, line.kind}, decodeBytes(line.text));
        };
        const int room = kMaxLines - emitted;
        const auto aligned = alignedRows(hunk, room + 1);
        if (splitView()) {
            for (const DiffRow& row : aligned) {
                if (emitted == kMaxLines) {
                    truncated = true;
                    break;
                }
                append(pane, row.left, row.right);
                append(m_textRight, row.right, row.left);
                ++emitted;
            }
        } else {
            const int shown = std::min<int>(room, hunk.lines.size());
            QVector<int> partner(shown, -1);
            for (const DiffRow& row : aligned) {
                if (row.left >= 0 && row.left < shown) {
                    partner[row.left] = row.right;
                }
                if (row.right >= 0 && row.right < shown) {
                    partner[row.right] = row.left;
                }
            }
            for (int i = 0; i < shown; ++i) {
                append(pane, i, partner.at(i));
            }
            emitted += shown;
            truncated = shown < static_cast<int>(hunk.lines.size());
        }
    }
    if (truncated) {
        both({Row::Notice}, QStringLiteral("… diff truncated at %1 lines").arg(kMaxLines));
    } else if (nextNew <= m_contentLines) {
        gap(changeCount(), m_contentLines - nextNew + 1, true);
    }
    pane->finish();
    if (splitView()) {
        m_textRight->finish();
        m_alignment->start();
    }
    updateMinimap();
}

void DiffView::toggleContext(int gap, int offset) {
    if (loading() || blameView() || fileView()) {
        return;
    }
    DiffPane* pane = splitView() ? m_textLeft : m_text;
    const int top = pane->verticalScrollBar()->value();
    if (offset < 0 && m_expanded.contains(gap)) {
        m_expanded.remove(gap);
    } else {
        m_expanded.insert(gap, std::max(offset, 0));
    }
    m_hunkBlocks.clear();
    {
        QScopedValueRollback building(m_rebuilding, true);
        renderChanges();
        pane->verticalScrollBar()->setValue(top);
    }
    emit positionChanged();
}

void DiffView::gotoChange(int delta) {
    if (m_hunkBlocks.isEmpty() || fileView() || blameView()) {
        return;
    }
    const int count = m_hunkBlocks.size();
    if (m_currentHunk < 0) {
        m_currentHunk = delta > 0 ? 0 : count - 1;
    } else {
        m_currentHunk = (m_currentHunk + delta + count) % count;
    }
    auto* pane = splitView() ? m_textLeft : m_text;
    const auto block = pane->document()->findBlockByNumber(m_hunkBlocks.at(m_currentHunk));
    pane->setTextCursor(QTextCursor(block));
    auto* bar = pane->verticalScrollBar();
    bar->setValue(bar->value() + pane->cursorRect().top() - theme::rowHeight());
}

void DiffView::showHunkMenu(DiffPane* pane, const QPoint& pos) {
    if (loading()) {
        return;
    }
    const auto row = pane->rows().value(pane->cursorForPosition(pos).blockNumber());
    QMenu menu(this);
    if (m_document.staging != Staging::None && row.hunk >= 0 && row.type != DiffPane::Row::Gap) {
        const bool stage = m_document.staging == Staging::Stage;
        const auto addActions = [&](const QString& unit, const QVector<int>& lines) {
            menu.addAction(stage ? QStringLiteral("Stage %1").arg(unit) : QStringLiteral("Unstage %1").arg(unit),
                           this, [this, row, lines] { emitStaging(row.hunk, lines); });
            if (stage && m_document.offerDiscard) {
                menu.addAction(QStringLiteral("Discard %1").arg(unit), this,
                               [this, row, lines] { emitDiscard(row.hunk, lines); });
            }
        };
        addActions(QStringLiteral("hunk"), {});
        if (row.line >= 0 && row.kind != DiffLineKind::Context) {
            addActions(QStringLiteral("line"), {row.line});
        }
        menu.addSeparator();
    }
    auto* copy = menu.addAction(QStringLiteral("Copy"), pane, &QTextEdit::copy);
    copy->setEnabled(pane->textCursor().hasSelection());
    menu.addAction(QStringLiteral("Select All"), pane, &QTextEdit::selectAll);
    connect(pane->document(), &QTextDocument::contentsChanged, &menu, &QMenu::close);
    menu.exec(pane->viewport()->mapToGlobal(pos));
}

void DiffView::alignSplitRows() {
    if (!splitView()) {
        return;
    }
    // A horizontal bar on one side alone offsets the last rows at the end of the scroll.
    const bool overflow = m_textLeft->horizontalScrollBar()->maximum() > 0 ||
                          m_textRight->horizontalScrollBar()->maximum() > 0;
    for (auto* pane : {m_textLeft, m_textRight}) {
        pane->setHorizontalScrollBarPolicy(overflow ? Qt::ScrollBarAlwaysOn : Qt::ScrollBarAsNeeded);
    }
    if (!m_wrap || m_hunkBlocks.isEmpty()) {
        return;
    }
    // Measure both layouts before adding space below the shorter side of each pair.
    auto* left = m_textLeft->document();
    auto* right = m_textRight->document();
    left->documentLayout()->documentSize();
    right->documentLayout()->documentSize();
    QTextCursor a(left), b(right);
    a.beginEditBlock();
    b.beginEditBlock();
    const auto pad = [](QTextCursor& cursor, const QTextBlock& block, qreal space) {
        auto format = block.blockFormat();
        if (format.bottomMargin() != space) {
            format.setBottomMargin(space);
            cursor.setPosition(block.position());
            cursor.setBlockFormat(format);
        }
    };
    for (auto l = left->lastBlock(), r = right->lastBlock(); l.isValid() && r.isValid();
         l = l.previous(), r = r.previous()) {
        const qreal delta = l.layout()->boundingRect().height() - r.layout()->boundingRect().height();
        pad(a, l, std::max(-delta, 0.0));
        pad(b, r, std::max(delta, 0.0));
    }
    a.endEditBlock();
    b.endEditBlock();
    syncScrollFrom(m_textLeft);
}

void DiffView::syncScrollFrom(DiffPane* source) {
    if (m_syncingScroll || !splitView()) {
        return;
    }
    DiffPane* other = source == m_textLeft ? m_textRight : m_textLeft;
    m_syncingScroll = true;
    other->verticalScrollBar()->setValue(source->verticalScrollBar()->value());
    m_syncingScroll = false;
}

void DiffView::updateMinimap() {
    QVector<bool> marks;
    if (!blameView() && !fileView() && !m_hunkBlocks.isEmpty()) {
        const auto& rows = (splitView() ? m_textLeft : m_text)->rows();
        marks.reserve(rows.size());
        for (const auto& row : rows) {
            marks.push_back(row.kind != DiffLineKind::Context || row.type == DiffPane::Row::Filler);
        }
    }
    m_minimap->setMarks(marks);
    m_minimap->setVisible(!marks.isEmpty());
    updateMinimapViewport();
}

void DiffView::updateMinimapViewport() {
    DiffPane* active = splitView() ? m_textLeft : m_text;
    const QScrollBar* bar = active->verticalScrollBar();
    const int total = bar->maximum() + bar->pageStep();
    if (total <= 0) {
        m_minimap->setViewport(0.0, 1.0);
        return;
    }
    m_minimap->setViewport(static_cast<qreal>(bar->value()) / total,
                           static_cast<qreal>(bar->pageStep()) / total);
}

void DiffView::emitStaging(int hunkIndex, const QVector<int>& lines) {
    if (loading() || m_document.staging == Staging::None || m_document.path.isEmpty()) {
        return;
    }
    if (hunkIndex < 0 || static_cast<std::size_t>(hunkIndex) >= m_document.diff.hunks.size()) {
        return;
    }
    emit changeStagedRequested(m_document.path, hunkIndex, lines,
                               m_document.staging == Staging::Stage);
}

void DiffView::emitDiscard(int hunkIndex, const QVector<int>& lines) {
    if (loading() || !m_document.offerDiscard || m_document.path.isEmpty()) {
        return;
    }
    if (hunkIndex < 0 || static_cast<std::size_t>(hunkIndex) >= m_document.diff.hunks.size()) {
        return;
    }
    emit discardRequested(m_document.path, hunkIndex, lines);
}

void DiffView::setLoading(bool loading) {
    m_skeleton->setActive(loading);
}

bool DiffView::loading() const {
    return m_skeleton->isActive();
}

} // namespace gk
