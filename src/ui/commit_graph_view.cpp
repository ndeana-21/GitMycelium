#include "ui/commit_graph_view.h"

#include "ui/avatar_store.h"
#include "ui/drop_point.h"

#include "model/commit_model.h"
#include "ui/graph_delegate.h"
#include "ui/ref_pill_layout.h"
#include "ui/refs_delegate.h"
#include "ui/themed_icons.h"

#include "theme/theme.h"

#include <QApplication>
#include <QCursor>
#include <QDateTime>
#include <QDrag>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFontMetrics>
#include <QHeaderView>
#include <QHideEvent>
#include <QItemSelectionModel>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QKeyEvent>
#include <QPushButton>
#include <QPaintEvent>
#include <QResizeEvent>
#include <QThread>
#include <QScrollBar>
#include <QTimer>
#include <QToolButton>

#include <algorithm>
#include <cstdio>

namespace gk {

CommitGraphView::CommitGraphView(QWidget* parent) : QTreeView(parent) {
    connect(verticalScrollBar(), &QScrollBar::valueChanged, this,
            &CommitGraphView::fetchIfNearEnd);
    connect(verticalScrollBar(), &QScrollBar::rangeChanged, this,
            &CommitGraphView::fetchIfNearEnd);
    setAcceptDrops(true);
    setDropIndicatorShown(true);
    setDragEnabled(true);
    setDragDropMode(QAbstractItemView::DragDrop);
    setDefaultDropAction(Qt::MoveAction);
    // The pointer has to be followed without a button held down: the hover badge has no
    // click to hang it off.
    setMouseTracking(true);

    // Over the right end of the headings, where it does not move with the columns.
    m_columnsButton = new QToolButton(header());
    m_columnsButton->setObjectName(QStringLiteral("graphColumnsButton"));
    m_columnsButton->setAutoRaise(true);
    m_columnsButton->setCursor(Qt::ArrowCursor);
    m_columnsButton->setToolTip(QStringLiteral("Columns"));
    setThemedIcon(m_columnsButton, Icon::Gear, IconTint::Dim);
    connect(m_columnsButton, &QToolButton::clicked, this, [this] {
        emit columnsMenuRequested(
            m_columnsButton->mapToGlobal(QPoint(0, m_columnsButton->height())));
    });

    // A picture that arrives repaints the nodes; one update covers a burst of them.
    connect(&AvatarStore::instance(), &AvatarStore::avatarReady, this,
            [this] { viewport()->update(); });

    m_flightTimer = new QTimer(this);
    m_flightTimer->setInterval(16);
    connect(m_flightTimer, &QTimer::timeout, this, &CommitGraphView::advanceFlight);

    // The graph's own motion — fades, glides, the checkout pulse — on a timer of its own,
    // so it runs whether or not a badge is in the air.
    m_animTimer = new QTimer(this);
    m_animTimer->setInterval(16);
    connect(m_animTimer, &QTimer::timeout, this, &CommitGraphView::advanceAnimation);

    // A child of the viewport, clamped into it when the badge is near the edge. A
    // popup would be dismissed by the release that ended the drag.
    m_panel = new GraphOperationPanel(viewport());
    connect(m_panel, &GraphOperationPanel::chosen, this, [this](RefOperation operation) {
        const QString source = m_flightSource;
        const QString target = m_flightTarget;
        logBadgeFlow(QStringLiteral("view: chosen %1 — %2 onto %3")
                         .arg(static_cast<int>(operation))
                         .arg(source, target));
        finishFlight();
        switch (operation) {
        case RefOperation::Merge:
            logBadgeFlow(QStringLiteral("view: emitting mergeRequested %1 -> %2")
                             .arg(source, target));
            emit mergeRequested(source, target);
            break;
        case RefOperation::Rebase:
            logBadgeFlow(QStringLiteral("view: emitting rebaseRequested %1 -> %2")
                             .arg(source, target));
            emit rebaseRequested(source, target);
            break;
        case RefOperation::Squash:
            logBadgeFlow(QStringLiteral("view: emitting squashRequested %1 -> %2")
                             .arg(source, target));
            emit squashRequested(source, target);
            break;
        case RefOperation::Checkout:
            emit checkoutTargetRequested(target);
            break;
        case RefOperation::InteractiveRebase:
            logBadgeFlow(QStringLiteral("view: emitting interactiveRebaseRequested %1 -> %2")
                             .arg(source, target));
            emit interactiveRebaseRequested(source, target);
            break;
        }
    });
    connect(m_panel, &GraphOperationPanel::dismissed, this, [this] {
        // Nothing was chosen, but the badge still has to come home — this is the path
        // that used to leave it hanging.
        finishFlight();
    });
}

void CommitGraphView::setAnimationsEnabled(bool on) {
    m_animationsEnabled = on;
    if (!on) {
        clearAnimation();
    }
}

void CommitGraphView::clearAnimation() {
    m_animation.clear();
    m_animationEnd = 0;
    m_ghosts.clear();
    m_capturePending = false;
    if (m_animTimer) {
        m_animTimer->stop();
    }
    viewport()->update();
}

void CommitGraphView::setBusy(bool busy) {
    if (m_busy == busy) {
        return;
    }
    m_busy = busy;
    if (busy) {
        startAnimationTimer();
    } else if (m_animation.empty() && m_animTimer) {
        m_animTimer->stop();
    }
    viewport()->update();
}

void CommitGraphView::setModel(QAbstractItemModel* model) {
    if (model == this->model()) {
        // `setModel` is called again when the window rebinds its views, and it is the
        // same model. Falling through would disconnect every connection from the model
        // to this view — including the ones QTreeView made — and then
        // QAbstractItemView::setModel would return early because the model has not
        // changed, so nothing would be reconnected. The view then stops reacting to
        // the model: rows appear and disappear and the layout never learns, which is
        // the "the graph shows nothing until I reopen the repository" bug.
        return;
    }
    if (QAbstractItemModel* previous = this->model()) {
        if (!m_panel->isHidden()) {
            m_panel->dismiss(QStringLiteral("repository changed"));
            finishFlight(true);
        }
        disconnect(previous, nullptr, this, nullptr);
    }
    QTreeView::setModel(model);
    if (!model) {
        return;
    }
    connect(model, &QAbstractItemModel::modelAboutToBeReset, this,
            &CommitGraphView::onModelAboutToBeReset);
    connect(model, &QAbstractItemModel::modelReset, this, &CommitGraphView::onModelReset);
    connect(model, &QAbstractItemModel::rowsAboutToBeInserted, this,
            &CommitGraphView::onRowsAboutToBeInserted);
    connect(model, &QAbstractItemModel::rowsInserted, this, &CommitGraphView::onRowsInserted);
    connect(model, &QAbstractItemModel::rowsAboutToBeRemoved, this,
            &CommitGraphView::onRowsAboutToBeRemoved);
    connect(model, &QAbstractItemModel::rowsRemoved, this, &CommitGraphView::onRowsRemoved);
    // Queued, so the check runs after the insertion has finished, not inside it.
    connect(model, &QAbstractItemModel::rowsInserted, this, &CommitGraphView::fetchIfNearEnd,
            Qt::QueuedConnection);
    connect(model, &QAbstractItemModel::modelReset, this, &CommitGraphView::fetchIfNearEnd,
            Qt::QueuedConnection);
}

void CommitGraphView::fetchIfNearEnd() {
    auto* commits = qobject_cast<CommitModel*>(model());
    if (!commits || !commits->canLoadMore()) {
        return;
    }
    // The scrollbar is only right once pending rows are laid out; read before that, a
    // page that just landed looks like the end of the history and asks for another.
    executeDelayedItemsLayout();
    const QScrollBar* bar = verticalScrollBar();
    if (bar->maximum() - bar->value() <= 2 * std::max(1, bar->pageStep())) {
        commits->fetchMore(QModelIndex());
    }
}

std::vector<GraphRowKey> CommitGraphView::animationRows() const {
    std::vector<GraphRowKey> out;
    auto* model = qobject_cast<CommitModel*>(this->model());
    if (!model) {
        return out;
    }
    const int rows = std::min(m_animationEnd, model->rowCount());
    for (int row = m_animationFirst; row < rows; ++row) {
        if (!model->isTimelineRow(row)) {
            const GraphNode* node = model->graphNodeAt(row);
            out.push_back({model->commitAt(row)->id, row, node ? node->lane : 0});
        }
    }
    return out;
}

std::set<std::string> CommitGraphView::animationLabels() const {
    std::set<std::string> out;
    auto* model = qobject_cast<CommitModel*>(this->model());
    if (!model) {
        return out;
    }
    const int rows = std::min(m_animationEnd, model->rowCount());
    for (int row = m_animationFirst; row < rows; ++row) {
        for (const RefInfo& ref : model->refsAt(row)) {
            out.insert(ref.shortName);
        }
    }
    return out;
}

QString CommitGraphView::animationHead() const {
    auto* model = qobject_cast<CommitModel*>(this->model());
    return model ? QString::fromStdString(model->headTipId()) : QString();
}

void CommitGraphView::captureGhosts() {
    m_ghosts.clear();
    auto* model = qobject_cast<CommitModel*>(this->model());
    if (!model) {
        return;
    }
    // Compare the same window on both sides of a change, including rows moving into view.
    const QRect viewportRect = viewport()->rect();
    const int first = std::max(0, indexAt(viewportRect.topLeft()).row());
    const int screen = viewportRect.height() / std::max(1, theme::rowHeight()) + 2;
    const int start = std::max(0, first - screen);
    const int end = first + 2 * screen;
    const bool moved = start != m_animationFirst || end != m_animationEnd;
    m_animationFirst = start;
    m_animationEnd = end;
    if (model->rowCount() == 0) {
        m_animation.clear();
        return;
    }
    // Ref metadata can arrive before the rows. Keep the previous labels in this window.
    if (moved) {
        m_animation.baseline(animationRows(), animationLabels(), animationHead().toStdString());
    }
    for (int row = first; row < model->rowCount(); ++row) {
        const QModelIndex index = model->index(row, CommitModel::Graph);
        const QRect rect = visualRect(index);
        if (rect.top() > viewportRect.bottom()) {
            break;
        }
        if (!rect.intersects(viewportRect)) {
            continue;
        }
        const QString oid = commitIdAtRow(row);
        if (oid.isEmpty()) {
            continue;
        }
        const GraphNode* node = model->graphNodeAt(row);
        Ghost ghost;
        ghost.pixmap = viewport()->grab(rect);
        ghost.rect = rect;
        ghost.lane = node ? node->lane : 0;
        m_ghosts[oid.toStdString()] = std::move(ghost);
    }
}

void CommitGraphView::observeAnimation() {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    m_animation.observe(animationRows(), animationLabels(), animationHead().toStdString(), now);
    m_capturePending = false;
    m_lastAnimationTrace = formatTransitions();
    if (!m_animationsEnabled || m_animation.empty()) {
        m_ghosts.clear();
        return;
    }
    startAnimationTimer();
}

void CommitGraphView::startAnimationTimer() {
    if (!m_animationsEnabled || !m_animTimer) {
        return;
    }
    if (!m_animTimer->isActive()) {
        m_animTimer->start();
    }
}

void CommitGraphView::advanceAnimation() {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const bool more = m_animation.advance(now);
    if (more) {
        for (auto it = m_ghosts.begin(); it != m_ghosts.end();) {
            if (!m_animation.find(it->first, GraphMotion::Move) &&
                !m_animation.find(it->first, GraphMotion::Vanish)) {
                it = m_ghosts.erase(it);
            } else {
                ++it;
            }
        }
    } else {
        m_ghosts.clear();
        if (!m_busy) {
            m_animTimer->stop();
        }
    }
    viewport()->update();
}

void CommitGraphView::onModelAboutToBeReset() {
    // The overlay points at rows that are about to be replaced; its coordinates
    // would be stale, so it goes with them.
    clearHoverExpansion();
    m_scrollBeforeReset = verticalScrollBar()->value();
    if (!m_animationsEnabled) {
        return;
    }
    // The rows are still in place; a reset empties them and the first page arrives a
    // moment later, so the change is measured across that gap.
    captureGhosts();
    m_capturePending = true;
}

void CommitGraphView::onModelReset() {
    // A refresh in place swaps the rows in one reset, so the change is measured
    // across it; a plain reset leaves no rows and waits for the first page.
    auto* commits = qobject_cast<CommitModel*>(model());
    if (!commits || commits->realRowCount() == 0) {
        return;
    }
    // The reader stays where they were; the range is known once the rows are laid out.
    const int scroll = m_scrollBeforeReset;
    QTimer::singleShot(0, this, [this, scroll] { verticalScrollBar()->setValue(scroll); });
    if (m_capturePending) {
        observeAnimation();
    }
}

void CommitGraphView::onRowsAboutToBeInserted(const QModelIndex& parent, int first, int last) {
    Q_UNUSED(parent);
    Q_UNUSED(last);
    if (!m_animationsEnabled || first != 0 || m_capturePending) {
        return;
    }
    // The working-tree row is appearing (staging, a fresh change): its arrival at row 0
    // is the signal, a page appended at the tail is not.
    captureGhosts();
    m_capturePending = true;
}

void CommitGraphView::onRowsInserted(const QModelIndex& parent, int first, int last) {
    Q_UNUSED(parent);
    Q_UNUSED(first);
    Q_UNUSED(last);
    if (m_animationsEnabled && m_capturePending) {
        observeAnimation();
    } else {
        m_animationEnd = 0;
    }
}

void CommitGraphView::onRowsAboutToBeRemoved(const QModelIndex& parent, int first, int last) {
    Q_UNUSED(parent);
    Q_UNUSED(last);
    if (!m_animationsEnabled || first != 0 || m_capturePending) {
        return;
    }
    captureGhosts();
    m_capturePending = true;
}

void CommitGraphView::onRowsRemoved(const QModelIndex& parent, int first, int last) {
    Q_UNUSED(parent);
    Q_UNUSED(first);
    Q_UNUSED(last);
    if (m_animationsEnabled && m_capturePending) {
        observeAnimation();
    }
}

double CommitGraphView::animationFadeAlpha(const QString& oid) const {
    if (!m_animationsEnabled || m_animation.empty()) {
        return 1.0;
    }
    const GraphTransition* appear = m_animation.find(oid.toStdString(), GraphMotion::Appear);
    if (!appear) {
        return 1.0;
    }
    return GraphAnimation::progress(*appear, QDateTime::currentMSecsSinceEpoch());
}

bool CommitGraphView::animationIsMorphing(const QString& oid) const {
    if (!m_animationsEnabled || m_animation.empty()) {
        return false;
    }
    const auto id = oid.toStdString();
    return m_ghosts.contains(id) && m_animation.find(id, GraphMotion::Move);
}

double CommitGraphView::animationLabelAlpha(const QString& name) const {
    if (!m_animationsEnabled || m_animation.empty()) {
        return 1.0;
    }
    const GraphTransition* in =
        m_animation.findLabel(name.toStdString(), GraphMotion::LabelIn);
    if (!in) {
        return 1.0;
    }
    return GraphAnimation::progress(*in, QDateTime::currentMSecsSinceEpoch());
}

QStringList CommitGraphView::animationForDiagnostics() const {
    return formatTransitions();
}

QStringList CommitGraphView::formatTransitions() const {
    QStringList report;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (const GraphTransition& t : m_animation.transitions()) {
        const double p = GraphAnimation::progress(t, now);
        QString what;
        switch (t.motion) {
        case GraphMotion::Appear: what = QStringLiteral("appear"); break;
        case GraphMotion::Vanish: what = QStringLiteral("vanish"); break;
        case GraphMotion::Move: what = QStringLiteral("move"); break;
        case GraphMotion::Pulse: what = QStringLiteral("pulse"); break;
        case GraphMotion::LabelIn: what = QStringLiteral("label-in"); break;
        case GraphMotion::LabelOut: what = QStringLiteral("label-out"); break;
        }
        const QString id = !t.oid.empty()
                               ? QString::fromStdString(t.oid).left(10)
                               : QStringLiteral("label:%1")
                                     .arg(QString::fromStdString(t.label));
        report << QStringLiteral("%1 %2 row %3->%4 lane %5->%6 p=%7")
                      .arg(what, id)
                      .arg(t.fromRow)
                      .arg(t.toRow)
                      .arg(t.fromLane)
                      .arg(t.toLane)
                      .arg(p, 0, 'f', 2);
    }
    return report;
}

void CommitGraphView::paintAnimation(QPainter& painter) const {
    if (!m_animationsEnabled) {
        return;
    }
    auto* model = qobject_cast<CommitModel*>(this->model());
    if (!model) {
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const QRect viewportRect = viewport()->rect();

    painter.save();
    painter.setClipRect(viewportRect, Qt::IntersectClip);

    if (m_busy) {
        const qreal phase = double(now % 1000) / 1000.0;
        const int y = viewportRect.top() + int(phase * viewportRect.height());
        QColor band = theme::accent();
        band.setAlpha(26);
        painter.fillRect(QRect(viewportRect.left(), y - 14, viewportRect.width(), 28), band);
    }

    for (const auto& [oid, ghost] : m_ghosts) {
        const GraphTransition* move = m_animation.find(oid, GraphMotion::Move);
        const GraphTransition* vanish = m_animation.find(oid, GraphMotion::Vanish);
        if (!move && !vanish) {
            continue;
        }
        const GraphTransition& t = move ? *move : *vanish;
        const double p = GraphAnimation::progress(t, now);

        QPoint target = ghost.rect.topLeft();
        if (move) {
            int newTop = ghost.rect.top();
            int newLeft = ghost.rect.left();
            const int newRow = model->rowForCommit(QString::fromStdString(oid));
            if (newRow >= 0) {
                const QRect rect = visualRect(model->index(newRow, CommitModel::Graph));
                newTop = rect.top();
                newLeft = rect.left();
            }
            const double laneShift =
                (t.fromLane - t.toLane) * double(GraphDelegate::laneWidth()) * (1.0 - p);
            target.setX(newLeft + int(laneShift));
            target.setY(int(newTop + (ghost.rect.top() - newTop) * (1.0 - p)));
        }
        painter.setOpacity(move ? 1.0 : (1.0 - p));
        painter.drawPixmap(target, ghost.pixmap);
    }
    painter.setOpacity(1.0);

    for (const GraphTransition& t : m_animation.transitions()) {
        if (t.motion == GraphMotion::Pulse) {
            paintPulse(painter, t);
        }
    }
    painter.restore();
}

void CommitGraphView::paintPulse(QPainter& painter, const GraphTransition& pulse) const {
    auto* model = qobject_cast<CommitModel*>(this->model());
    if (!model) {
        return;
    }
    const int row = model->rowForCommit(QString::fromStdString(pulse.oid));
    if (row < 0) {
        return;
    }
    const GraphNode* node = model->graphNodeAt(row);
    if (!node) {
        return;
    }
    const QRect rect = visualRect(model->index(row, CommitModel::Graph));
    if (!rect.intersects(viewport()->rect())) {
        return;
    }
    const qreal x = rect.left() + GraphDelegate::lanePadding() +
                    GraphDelegate::laneWidth() * node->lane;
    const qreal y = rect.center().y();
    const double p = GraphAnimation::progress(pulse, QDateTime::currentMSecsSinceEpoch());
    const double radius = double(GraphDelegate::nodeRadius()) + 2.0 + 11.0 * p;
    QColor colour = theme::accent();
    colour.setAlphaF(qBound(0.0, 1.0 - p, 1.0) * 0.9);
    QPen pen(colour);
    pen.setWidthF(2.0);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);
    painter.drawEllipse(QPointF(x, y), radius, radius);
}

QStringList CommitGraphView::simulateBranchDrop(const QString& source, const QString& target,
                                                const QString& pick) {
    QStringList report;
    bool rebased = false;
    bool merged = false;
    bool checkedOut = false;
    const QMetaObject::Connection r = connect(this, &CommitGraphView::rebaseRequested, this,
                                              [&rebased](const QString&, const QString&) {
                                                  rebased = true;
                                              });
    const QMetaObject::Connection m = connect(this, &CommitGraphView::mergeRequested, this,
                                              [&merged](const QString&, const QString&) {
                                                  merged = true;
                                              });
    const QMetaObject::Connection c = connect(this, &CommitGraphView::checkoutTargetRequested, this,
                                              [&checkedOut](const QString&) { checkedOut = true; });
    bool interactive = false;
    const QMetaObject::Connection i =
        connect(this, &CommitGraphView::interactiveRebaseRequested, this,
                [&interactive](const QString&, const QString&) { interactive = true; });

    QRect pill;
    const QPoint home = homeOf(target, QPoint(320, 120));
    pill = m_vacatedPill.isNull() ? QRect(home.x() - 40, home.y() - 10, 80, 20) : m_vacatedPill;

    RefModel::DraggedRef drag;
    drag.shortName = source;
    drag.kind = RefKind::LocalBranch;
    beginFlight(drag, target, pill);
    report << QStringLiteral("panel visible: %1").arg(m_panel->isVisible() ? QStringLiteral("yes")
                                                                          : QStringLiteral("no"));
    report << QStringLiteral("badge lifted: %1").arg(m_flight.lifted() ? QStringLiteral("yes")
                                                                      : QStringLiteral("no"));
    report << QStringLiteral("entries: %1")
                  .arg(m_panel->findChildren<QPushButton*>().size());
    report << QStringLiteral("preview: %1")
                  .arg(m_dropPreview.isEmpty() ? QStringLiteral("(none)") : m_dropPreview);

    if (!pick.isEmpty()) {
        QPushButton* hit = nullptr;
        for (QPushButton* button : m_panel->findChildren<QPushButton*>()) {
            if (button->isEnabled() && button->text().startsWith(pick)) {
                hit = button;
                break;
            }
        }
        report << QStringLiteral("button found: %1").arg(hit ? QStringLiteral("yes")
                                                             : QStringLiteral("no"));
        if (hit) {
            // Who is under the pointer matters more than whether the widget exists: a
            // button nobody can click looks exactly like a button that does nothing. This
            // is the hit test the platform would perform.
            const QPoint centre = hit->mapToGlobal(hit->rect().center());
            QWidget* under = QApplication::widgetAt(centre);
            report << QStringLiteral("under the button: %1 (button is %2)")
                          .arg(under ? QString::fromLatin1(under->metaObject()->className())
                                     : QStringLiteral("nothing"),
                               QString::fromLatin1(hit->metaObject()->className()));
            report << QStringLiteral("same widget: %1")
                          .arg(under == hit ? QStringLiteral("yes") : QStringLiteral("no"));
        }
        if (hit) {
            hit->click();
        }
        report << QStringLiteral("signals — rebase: %1 merge: %2 interactive: %3 checkout: %4")
                      .arg(rebased ? QStringLiteral("yes") : QStringLiteral("no"),
                           merged ? QStringLiteral("yes") : QStringLiteral("no"),
                           interactive ? QStringLiteral("yes") : QStringLiteral("no"),
                           checkedOut ? QStringLiteral("yes") : QStringLiteral("no"));
        // Let the return flight actually happen before asking whether it did: a report
        // taken mid-air says nothing.
        for (int waited = 0; waited < 400 && !m_flight.grounded(); waited += 20) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(20);
        }
        report << QStringLiteral("badge grounded: %1").arg(m_flight.grounded()
                                                               ? QStringLiteral("yes")
                                                               : QStringLiteral("no"));
    }

    disconnect(r);
    disconnect(m);
    disconnect(c);
    disconnect(i);
    return report;
}

void CommitGraphView::beginFlight(const RefModel::DraggedRef& source, const QString& target,
                                  const QRect& targetPill) {
    const QFontMetrics metrics(font());
    const int badgeWidth = badgeWidthFor(source.shortName, metrics);
    const QPoint anchor = parkedBadgeCentre(targetPill, badgeWidth);
    const QPoint fallback = viewport()->mapFromGlobal(lastDropPoint());
    m_flightSource = source.shortName;
    m_flightTarget = target;
    m_vacatedPill = QRect();
    m_flight.lift(source.shortName, homeOf(source.shortName, fallback), anchor);

    m_dropPreview.clear();
    // The list opens to the right of the badge, itself to the right of the branch it was
    // dropped on. A child of the viewport: a popup here is closed by the mouse release
    // that ended the drag, before anyone can read it.
    m_panel->present(source.shortName, target, listTopLeft(anchor, badgeWidth), viewport()->rect(),
                     true);
    emit dropOperationsOpened(source.shortName, target);
    m_flightTimer->start();
    viewport()->update();
}

void CommitGraphView::setDropPreview(const QString& text, bool warns) {
    m_dropPreview = text;
    if (!m_panel->isHidden()) {
        m_panel->setPreview(text, warns, viewport()->rect());
    }
}

void CommitGraphView::finishFlight(bool immediately) {
    if (!m_flight.lifted()) {
        return;
    }
    if (immediately) {
        m_flight.landImmediately();
        m_flightTimer->stop();
    } else {
        m_flight.land();
        if (!m_flightTimer->isActive()) {
            m_flightTimer->start();
        }
    }
    if (m_panel->isVisible()) {
        // Closing it here would report a dismissal and call back into this function; the
        // panel's reported flag makes that a no-op, so the badge ends up home exactly once.
        m_panel->hide();
    }
    viewport()->update();
}

void CommitGraphView::advanceFlight() {
    m_flight.advance(m_flightTimer->interval());
    if (m_flight.grounded()) {
        m_flightTimer->stop();
        m_vacatedPill = QRect();
        viewport()->update();
        return;
    }
    // Repaint while the badge is moving, stop when it is parked: a full-viewport repaint
    // sixty times a second on a graph of a hundred thousand rows makes every click dead.
    if (!m_flight.flying()) {
        m_flightTimer->stop();
        viewport()->update();
        return;
    }
    viewport()->update();
}

QPoint CommitGraphView::homeOf(const QString& branch, const QPoint& fallback) {
    const auto* model = qobject_cast<const CommitModel*>(this->model());
    if (!model) {
        return fallback;
    }
    // The label lives on whichever loaded row carries it; a branch whose row is not
    // loaded has no row to come home to, so the drop point is the honest answer.
    const int rows = model->rowCount();
    for (int row = 0; row < rows; ++row) {
        // Through rowPills, not a private copy of the layout: a tracking badge widens a
        // pill, and a home computed without it would park the badge beside a pill that is
        // not there.
        for (const RefPill& pill : rowPills(row)) {
            if (pill.shortName == branch) {
                m_vacatedPill = pill.rect;
                return pill.rect.center();
            }
        }
    }
    return fallback;
}

void CommitGraphView::hideEvent(QHideEvent* event) {
    // The window is going away and no animation will ever run again: a badge left in the
    // air would be stuck there.
    finishFlight(true);
    QTreeView::hideEvent(event);
}

void CommitGraphView::scrollContentsBy(int dx, int dy) {
    QTreeView::scrollContentsBy(dx, dy);
    if (dy == 0 && dx == 0) {
        return;
    }
    // Ghosts live in viewport coordinates; once the rows move under them they point at the
    // wrong place, so they go. The hover overlay is viewport-anchored to a row the same way.
    m_ghosts.clear();
    clearHoverExpansion();
    if (m_animationsEnabled && !m_animation.empty()) {
        viewport()->update();
    }
}

void CommitGraphView::paintEvent(QPaintEvent* event) {
    QTreeView::paintEvent(event);

    QPainter animationPainter(viewport());
    paintAnimation(animationPainter);

    QPainter hoverPainter(viewport());
    paintHoverExpansion(hoverPainter);
    paintGhostBadge(hoverPainter);
    paintDropTarget(hoverPainter);

    if (!m_flight.lifted()) {
        return;
    }
    QPainter painter(viewport());
    // Cover the label the badge came from while it is elsewhere, so the journey reads as
    // one badge moving rather than two existing at once.
    if (!m_vacatedPill.isNull()) {
        painter.fillRect(m_vacatedPill, palette().base());
    }
    paintFlyingBadge(painter);
}

int CommitGraphView::rowAtViewportPos(const QPoint& pos) const {
    const QModelIndex index = indexAt(pos);
    return index.isValid() ? index.row() : -1;
}

void CommitGraphView::setHoveredRow(int row) {
    if (m_hoverRow == row) {
        return;
    }
    m_hoverRow = row;
    viewport()->update();
}

void CommitGraphView::setHoverRowForDiagnostics(int row) {
    setHoveredRow(row);
    // The headless hover drives the whole chain: view → refHovered → model highlight →
    // delegate dimming. Marking only the row would test the badge and nothing else.
    setHoveredRef(row >= 0 ? highlightBranchAt(row) : QString());
}

void CommitGraphView::setHoverExpansionForDiagnostics(int row) {
    for (const RefPill& pill : rowPills(row)) {
        if (!pill.overflow && !pill.collapsedNames.isEmpty()) {
            updateHoverExpansion(pill.rect.center());
            return;
        }
    }
    clearHoverExpansion();
}

QStringList CommitGraphView::expandedBranchesForDiagnostics() const {
    QStringList names;
    for (const RefPill& pill : m_expandPills) {
        names << pill.shortName;
    }
    return names;
}

void CommitGraphView::mouseMoveEvent(QMouseEvent* event) {
    const QPoint pos = event->position().toPoint();
    setHoveredRow(rowAtViewportPos(pos));
    // The hover overlay reveals the branches a collapsed pill hides; it is recomputed
    // before the hovered reference, because a revealed pill is a label the pointer can be
    // on.
    updateHoverExpansion(pos);

    QString name;
    if (refAt(pos, &name)) {
        setHoveredRef(name);
    } else {
        const int row = rowAtViewportPos(pos);
        const HoverLabel label = row >= 0 ? hoverLabelAt(row) : HoverLabel{};
        setHoveredRef(label.valid ? label.text : QString());
    }

    QTreeView::mouseMoveEvent(event);
}

void CommitGraphView::setHoveredRef(const QString& name) {
    if (m_hoveredRef == name) {
        return;
    }
    m_hoveredRef = name;
    emit refHovered(name);
}

void CommitGraphView::leaveEvent(QEvent* event) {
    setHoveredRow(-1);
    setHoveredRef(QString());
    clearHoverExpansion();
    QTreeView::leaveEvent(event);
}

int CommitGraphView::nearestLabelledChildRow(int row) const {
    const auto* model = qobject_cast<const CommitModel*>(this->model());
    const GraphNode* start = model && row >= 0 ? model->graphNodeAt(row) : nullptr;
    if (!start) {
        return -1;
    }

    // A commit belongs to the line it is drawn on, and that line is named by the
    // topmost label on it: up the commit's lane for as long as the lane runs on above.
    // A line born as a merge's extra parent starts at the merge, so a branch that was
    // merged and deleted is no one's — the merge's branch is not its name.
    const int lane = start->lane;
    int owner = -1;
    for (int above = row - 1; above >= 0; --above) {
        const GraphNode* below = model->graphNodeAt(above + 1);
        if (!below || !below->activeLanesAbove.find(lane)) {
            break;
        }
        const GraphNode* candidate = model->graphNodeAt(above);
        if (candidate && candidate->type != GraphNodeType::Timeline && candidate->lane == lane &&
            !model->refsAt(above).empty()) {
            owner = above;
        }
    }
    return owner;
}

CommitGraphView::HoverLabel CommitGraphView::hoverLabelAt(int row) const {
    HoverLabel label;
    const auto* model = qobject_cast<const CommitModel*>(this->model());
    if (!model || row < 0) {
        return label;
    }
    if (!model->refsAt(row).empty()) {
        return label;
    }

    const int labelled = nearestLabelledChildRow(row);
    if (labelled < 0) {
        return label;
    }

    const std::vector<RefInfo>& refs = model->refsAt(labelled);
    const std::vector<RefPill> pills = rowPills(labelled);
    if (pills.empty() || pills.front().overflow) {
        return label;
    }

    label.valid = true;
    label.text = pills.front().shortName;
    label.colorIndex = model->refColorIndex(label.text);
    label.kind = RefKind::LocalBranch;
    for (const RefInfo& ref : refs) {
        if (QString::fromStdString(ref.shortName) == label.text) {
            label.kind = ref.kind;
            break;
        }
    }
    return label;
}

QString CommitGraphView::describeHover(int row) const {
    const auto* model = qobject_cast<const CommitModel*>(this->model());
    if (!model || row < 0 || row >= model->rowCount()) {
        return QStringLiteral("row %1: out of range").arg(row);
    }
    QStringList own;
    for (const RefInfo& ref : model->refsAt(row)) {
        own << QString::fromStdString(ref.shortName);
    }
    const HoverLabel label = hoverLabelAt(row);
    if (!own.isEmpty()) {
        return QStringLiteral("row %1: labels %2 — no badge").arg(row).arg(own.join(QLatin1Char(',')));
    }
    if (!label.valid) {
        return QStringLiteral("row %1: unlabelled — no badge").arg(row);
    }
    return QStringLiteral("row %1: unlabelled — badge \"%2\" colour %3")
        .arg(row)
        .arg(label.text)
        .arg(label.colorIndex);
}

QStringList CommitGraphView::hoverBranchesAt(int row) const {
    for (const RefPill& pill : rowPills(row)) {
        if (!pill.overflow && !pill.collapsedNames.isEmpty()) {
            return pill.collapsedNames;
        }
    }
    return {};
}

void CommitGraphView::clearHoverExpansion() {
    if (m_expandPills.empty() && m_expandRow < 0 && m_expandHovered.isEmpty()) {
        return;
    }
    m_expandPills.clear();
    m_expandRow = -1;
    m_expandSource.clear();
    m_expandHovered.clear();
    m_expandSourceRect = QRect();
    m_expandKeepOpen = QRect();
    m_expandHovering = false;
    viewport()->update();
}

void CommitGraphView::updateHoverExpansion(const QPoint& pos) {
    // The pointer inside the revealed stack highlights that branch. The pointer in
    // the gap between the pill and the stack keeps the overlay open but highlights
    // the source: the reader is on their way from one to the other, and closing here
    // is what made the stack impossible to reach.
    if (!m_expandPills.empty()) {
        if (const RefPill* hit = RefPillLayout::hitTest(m_expandPills, pos)) {
            m_expandHovering = true;
            if (m_expandHovered != hit->shortName) {
                m_expandHovered = hit->shortName;
                viewport()->update();
            }
            return;
        }
        if (m_expandKeepOpen.contains(pos)) {
            m_expandHovering = true;
            if (m_expandHovered != m_expandSource) {
                m_expandHovered = m_expandSource;
                viewport()->update();
            }
            return;
        }
    }
    m_expandHovering = false;

    const QModelIndex index = indexAt(pos);
    const int row = index.isValid() ? index.row() : -1;
    RefPill source;
    bool found = false;
    if (row >= 0) {
        for (const RefPill& pill : rowPills(row)) {
            if (pill.rect.contains(pos) && !pill.overflow && !pill.collapsedNames.isEmpty()) {
                source = pill;
                found = true;
                break;
            }
        }
    }
    if (!found) {
        if (!m_expandPills.empty()) {
            clearHoverExpansion();
        }
        return;
    }
    if (m_expandRow == row && m_expandSource == source.shortName) {
        return;
    }
    m_expandRow = row;
    m_expandSource = source.shortName;
    m_expandHovered = source.shortName;

    const auto* model = qobject_cast<const CommitModel*>(this->model());
    const QFont font = theme::labelFont();
    const QFontMetrics metrics(font);
    const int pad = 6;
    const int iconRoom = 14;
    const int pillH = std::max(14, metrics.height() + 6);

    const int remoteRoom = source.collapsedWithRemote.isEmpty() ? 0 : 13;
    int width = 0;
    for (const QString& name : source.collapsedNames) {
        const QString tracking =
            RefPillLayout::trackingText(model ? model->refTrackingFlags(name) : 0);
        const int badgeRoom = tracking.isEmpty() ? 0 : metrics.horizontalAdvance(tracking) + 4;
        width = std::max(width, metrics.horizontalAdvance(name) + 2 * pad + iconRoom +
                                    remoteRoom + badgeRoom);
    }
    width += 2;
    // At least as wide as the pill it opens from, so the stack lines up with it and the
    // pointer can travel straight down without leaving the keep-open region.
    width = std::max(width, source.rect.width());
    const int x = source.rect.left();
    int y = source.rect.bottom() + 2;
    const int totalH = static_cast<int>(source.collapsedNames.size()) * pillH + 2;
    if (y + totalH > viewport()->height() - 2) {
        y = source.rect.top() - 2 - totalH;
    }
    y = std::max(y, 2);

    m_expandPills.clear();
    for (const QString& name : source.collapsedNames) {
        RefKind kind = RefKind::LocalBranch;
        int colorIndex = 0;
        if (model) {
            for (const RefInfo& ref : model->refsAt(row)) {
                if (QString::fromStdString(ref.shortName) == name) {
                    kind = ref.kind;
                    colorIndex = model->refColorIndex(name);
                    break;
                }
            }
        }
        const QString tracking =
            RefPillLayout::trackingText(model ? model->refTrackingFlags(name) : 0);
        const int badgeW = tracking.isEmpty() ? 0 : metrics.horizontalAdvance(tracking);
        const int badgeRoom = badgeW > 0 ? badgeW + 4 : 0;
        const bool hasKindIcon = kind == RefKind::LocalBranch || kind == RefKind::RemoteBranch;
        const int iconSide = std::min(11, std::max(6, pillH - 5));

        RefPill pill;
        pill.shortName = name;
        pill.hasRemote = source.collapsedWithRemote.contains(name);
        const int icons = iconRoom + (pill.hasRemote ? remoteRoom : 0);
        pill.text = metrics.elidedText(name, Qt::ElideRight, width - 2 * pad - icons - badgeRoom);
        pill.colorIndex = colorIndex;
        pill.kind = kind;
        pill.rect = QRect(x, y, width, pillH);
        pill.textRect = QRect(x + pad, y, width - 2 * pad - icons - badgeRoom, pillH);
        int right = x + width - pad;
        if (pill.hasRemote) {
            pill.remoteRect =
                QRect(right - iconSide, y + (pillH - iconSide) / 2, iconSide, iconSide);
            right -= iconSide + 2;
        }
        if (hasKindIcon) {
            pill.iconRect = QRect(right - iconSide, y + (pillH - iconSide) / 2, iconSide, iconSide);
            right -= iconSide + 2;
        }
        if (badgeW > 0) {
            pill.trackingText = tracking;
            pill.badgeRect = QRect(right - badgeW, y, badgeW, pillH);
        }
        m_expandPills.push_back(pill);
        y += pillH;
    }

    m_expandSourceRect = source.rect;
    QRect panel = m_expandPills.front().rect;
    for (const RefPill& pill : m_expandPills) {
        panel = panel.united(pill.rect);
    }
    m_expandKeepOpen = source.rect.united(panel.adjusted(-4, -4, 4, 4));
    viewport()->update();
}

void CommitGraphView::hoverMoveForDiagnostics(const QPoint& viewportPos) {
    updateHoverExpansion(viewportPos);
}

void CommitGraphView::pressRefForDiagnostics(const QPoint& viewportPos) {
    m_pressPos = viewportPos;
    m_pressedRefValid = false;
    QString focused;
    if (const RefInfo* ref = refAt(viewportPos, &focused)) {
        m_pressedRef = *ref;
        m_pressedRefValid = true;
    }
}

QRect CommitGraphView::hoverExpansionPillRect(const QString& branch) const {
    for (const RefPill& pill : m_expandPills) {
        if (pill.shortName == branch) {
            return pill.rect;
        }
    }
    return {};
}

void CommitGraphView::paintHoverExpansion(QPainter& painter) {
    if (m_expandPills.empty()) {
        return;
    }
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);
    QRect panel = m_expandPills.front().rect;
    for (const RefPill& pill : m_expandPills) {
        panel = panel.united(pill.rect);
    }
    panel.adjust(-3, -3, 3, 3);
    painter.setPen(QPen(theme::border(), 1));
    painter.setBrush(theme::surface());
    painter.drawRoundedRect(panel, 4, 4);

    const QFont font = theme::labelFont();
    for (const RefPill& pill : m_expandPills) {
        paintRefPill(&painter, pill, font);
        if (pill.shortName == m_expandHovered) {
            painter.setPen(QPen(theme::branchColor(pill.colorIndex), 2));
            painter.setBrush(Qt::NoBrush);
            painter.drawRoundedRect(pill.rect.adjusted(0, 0, -1, -1), 3, 3);
        }
    }
    painter.restore();
}

int CommitGraphView::ghostBadgeRow() const {
    // The pointer on the reveal overlay is asking about the branches under this
    // commit, not which branch contains it: no ghost badge while it is there.
    if (m_expandHovering) {
        return -1;
    }
    if (m_hoverRow >= 0 && hoverLabelAt(m_hoverRow).valid) {
        return m_hoverRow;
    }
    // No pointer on a ghost row: the current row's own badge is still useful, and
    // it is the one a double-click can act on without hunting for the pointer.
    const QModelIndex current = currentIndex();
    if (current.isValid() && hoverLabelAt(current.row()).valid) {
        return current.row();
    }
    return -1;
}

bool CommitGraphView::ghostBadgePill(int row, RefPill* out) const {
    const auto* model = qobject_cast<const CommitModel*>(this->model());
    if (!model || row < 0 || !out) {
        return false;
    }
    const HoverLabel label = hoverLabelAt(row);
    if (!label.valid) {
        return false;
    }
    const QModelIndex index = model->index(row, CommitModel::Refs);
    if (!index.isValid()) {
        return false;
    }
    // Laid out by the same code the delegate uses, over a single label, so the badge
    // lands exactly where a real one would sit — tracking badge included.
    const QRect cell = visualRect(index).adjusted(2, 0, -2, 0);
    const QVariantList trackings{model->refTrackingFlags(label.text)};
    const std::vector<RefPill> pills = RefPillLayout::arrange(
        {label.text}, {label.colorIndex}, {static_cast<int>(label.kind)}, trackings, cell,
        QString(), QString(), model->refIcons());
    if (pills.empty()) {
        return false;
    }
    *out = pills.front();
    return true;
}

QString CommitGraphView::ghostBranchAt(int row) const {
    const HoverLabel label = hoverLabelAt(row);
    return label.valid ? label.text : QString();
}

QString CommitGraphView::highlightBranchAt(int row) const {
    const auto* model = qobject_cast<const CommitModel*>(this->model());
    if (!model || row < 0) {
        return QString();
    }
    const std::vector<RefInfo>& refs = model->refsAt(row);
    if (!refs.empty()) {
        for (const RefInfo& ref : refs) {
            if (QString::fromStdString(ref.shortName) == model->headBranchName()) {
                return QString::fromStdString(ref.shortName);
            }
        }
        return QString::fromStdString(refs.front().shortName);
    }
    const HoverLabel label = hoverLabelAt(row);
    return label.valid ? label.text : QString();
}

void CommitGraphView::activateGhostAt(int row) {
    const HoverLabel label = hoverLabelAt(row);
    if (!label.valid) {
        return;
    }
    // Exactly the signal a double-click on the label emits: the window owns what a
    // checkout means, and a second path to it would be a second set of rules.
    emit branchCheckoutRequested(label.text, label.kind);
}

void CommitGraphView::paintGhostBadge(QPainter& painter) {
    const int row = ghostBadgeRow();
    if (row < 0) {
        return;
    }
    const HoverLabel label = hoverLabelAt(row);
    RefPill pill;
    if (!ghostBadgePill(row, &pill)) {
        return;
    }

    const QColor branch = theme::branchColor(label.colorIndex);
    QColor fill = theme::branchLabelFill(branch);
    QColor border = theme::branchLabelBorder(branch);
    QColor text = theme::branchLabelText(branch);
    fill.setAlpha(120);
    border.setAlpha(150);
    text.setAlpha(170);

    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);
    const QFont font = theme::labelFont();
    painter.setFont(font);

    painter.setPen(Qt::NoPen);
    painter.setBrush(fill);
    painter.drawRoundedRect(pill.rect, 3, 3);
    QPen outline(border);
    outline.setWidth(1);
    if (label.kind == RefKind::RemoteBranch) {
        outline.setStyle(Qt::DashLine);
    } else if (label.kind == RefKind::Tag) {
        outline.setStyle(Qt::DotLine);
    }
    painter.setPen(outline);
    painter.setBrush(Qt::NoBrush);
    painter.drawRoundedRect(pill.rect.adjusted(0, 0, -1, -1), 3, 3);
    painter.setPen(text);
    painter.drawText(pill.textRect, Qt::AlignVCenter | Qt::AlignLeft, pill.text);
    painter.restore();
}

void CommitGraphView::selectRowsForDiagnostics(const QVector<int>& rows) {
    if (!selectionModel() || !model()) {
        return;
    }
    QItemSelection selection;
    for (const int row : rows) {
        if (row < 0 || row >= model()->rowCount()) {
            continue;
        }
        const QModelIndex index = model()->index(row, 0);
        selection.select(index, index);
    }
    // The current index goes first, and without touching the selection. QTreeView::
    // setCurrentIndex() works out a selection command for a click that never happened, and
    // for an extended selection that command is ClearAndSelect — so setting it afterwards
    // leaves exactly one row selected, which is what a multi-row check kept reporting.
    if (!rows.isEmpty() && rows.first() >= 0 && rows.first() < model()->rowCount()) {
        selectionModel()->setCurrentIndex(model()->index(rows.first(), 0),
                                          QItemSelectionModel::NoUpdate);
    }
    selectionModel()->select(selection, QItemSelectionModel::ClearAndSelect |
                                             QItemSelectionModel::Rows);
}

QVector<int> CommitGraphView::selectedRows() const {
    QVector<int> rows;
    if (!selectionModel()) {
        return rows;
    }
    // Read from the selected indexes rather than from selectedRows(): the latter asks
    // whether every column of the row is selected, which is a question about the model's
    // drag flags, not about what the reader has highlighted.
    for (const QModelIndex& index : selectionModel()->selectedIndexes()) {
        if (index.isValid() && index.column() == 0) {
            rows.push_back(index.row());
        }
    }
    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    return rows;
}

std::vector<Oid> CommitGraphView::selectedCommitIds() const {
    std::vector<Oid> ids;
    if (!model()) {
        return ids;
    }
    for (const int row : selectedRows()) {
        // The working-tree row is not a commit: it carries no id any operation can
        // act on, and including it would make every batch command fail on it.
        if (model()->index(row, 0).data(CommitModel::WipRole).toBool()) {
            continue;
        }
        const QString id = model()->index(row, 0).data(CommitModel::CommitIdRole).toString();
        if (!id.isEmpty()) {
            ids.push_back(id.toStdString());
        }
    }
    return ids;
}

void CommitGraphView::paintFlyingBadge(QPainter& painter) {
    const auto* model = qobject_cast<const CommitModel*>(this->model());
    if (!model || m_flightSource.isEmpty()) {
        return;
    }
    const QPoint centre = m_flight.position();
    const QFontMetrics metrics(painter.font());
    const int width = badgeWidthFor(m_flightSource, metrics);
    const int height = metrics.height() + 4;
    const QRect pill(centre.x() - width / 2, centre.y() - height / 2, width, height);

    const int colourIndex = model->refColorIndex(m_flightSource);
    const QColor branch = theme::branchColor(colourIndex);
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(theme::branchLabelBorder(branch));
    painter.setBrush(theme::branchLabelFill(branch));
    painter.drawRoundedRect(pill, 3, 3);
    painter.setPen(theme::branchLabelText(branch));
    painter.drawText(pill, Qt::AlignCenter, m_flightSource);
    painter.restore();
}

void CommitGraphView::setAcceptedMimeType(const QString& mimeType) {
    m_acceptedMimeType = mimeType;
}

std::vector<RefPill> CommitGraphView::rowPills(int row) const {
    const auto* model = qobject_cast<const CommitModel*>(this->model());
    if (!model || row < 0 || row >= model->rowCount()) {
        return {};
    }
    if (model->refsAt(row).empty()) {
        return {};
    }
    const QModelIndex index = model->index(row, CommitModel::Refs);
    if (!index.isValid()) {
        return {};
    }
    // The model owns the four parallel lists, and the delegate paints from the same
    // call: the pill that is drawn and the pill that is hit-tested are one
    // computation, whatever the tracking badge does to the width.
    const CommitModel::RefPillData data = model->refPillData(row);
    const QRect cell = visualRect(index).adjusted(2, 0, -2, 0);
    const QString head = model->data(index, CommitModel::RefsHeadRole).toString();
    return RefPillLayout::arrange(data.labels, data.colors, data.kinds, data.trackings, cell, head,
                                  model->focusedBranch(), model->refIcons());
}

const RefInfo* CommitGraphView::refAt(const QPoint& viewportPos, QString* shortNameOut) const {
    const auto* model = qobject_cast<const CommitModel*>(this->model());
    if (!model) {
        return nullptr;
    }

    // A revealed branch from the hover overlay is a label like any other: drag and
    // double-click have to resolve it, and it lives above the row it belongs to.
    if (!m_expandPills.empty()) {
        if (const RefPill* hit = RefPillLayout::hitTest(m_expandPills, viewportPos)) {
            if (!hit->shortName.isEmpty()) {
                if (shortNameOut) {
                    *shortNameOut = hit->shortName;
                }
                for (const RefInfo& ref : model->refsAt(m_expandRow)) {
                    if (QString::fromStdString(ref.shortName) == hit->shortName) {
                        return &ref;
                    }
                }
                return nullptr;
            }
        }
    }

    const QModelIndex index = indexAt(viewportPos);
    if (!index.isValid() || index.column() != CommitModel::Refs) {
        return nullptr;
    }
    const std::vector<RefInfo>& refs = model->refsAt(index.row());
    if (refs.empty()) {
        return nullptr;
    }

    const std::vector<RefPill> pills = rowPills(index.row());
    const RefPill* hit = RefPillLayout::hitTest(pills, viewportPos);
    if (!hit || hit->overflow) {
        return nullptr;
    }
    if (shortNameOut) {
        *shortNameOut = hit->shortName;
    }
    for (const RefInfo& ref : refs) {
        if (QString::fromStdString(ref.shortName) == hit->shortName) {
            return &ref;
        }
    }
    return nullptr;
}

void CommitGraphView::contextMenuEvent(QContextMenuEvent* event) {
    const QModelIndex index = indexAt(event->pos());
    if (!index.isValid()) {
        return;
    }
    const auto* model = qobject_cast<const CommitModel*>(this->model());
    const CommitInfo* commit = model ? model->commitAt(index.row()) : nullptr;
    if (!commit) {
        return;
    }
    // The menu acts on what is selected, so a right-click inside the selection leaves it
    // exactly as it is: setCurrentIndex() here would compute the selection command of a
    // click that carried a selection flag, and for an extended selection that command is
    // ClearAndSelect — it threw away every other commit the reader had picked. Outside the
    // selection the row becomes the only selected one, deliberately: the menu is about the
    // commit under the cursor then, and acting on a selection that points elsewhere is the
    // one outcome worse than losing it. Neither branch goes through setCurrentIndex().
    const bool insideSelection = selectionModel() && selectionModel()->isSelected(index);
    if (selectionModel()) {
        if (insideSelection) {
            selectionModel()->setCurrentIndex(index, QItemSelectionModel::NoUpdate);
        } else {
            QItemSelection only(index, index);
            selectionModel()->select(only, QItemSelectionModel::ClearAndSelect |
                                               QItemSelectionModel::Rows);
            selectionModel()->setCurrentIndex(index, QItemSelectionModel::NoUpdate);
        }
    }
    emit commitContextMenuRequested(QString::fromStdString(commit->id), event->globalPos());
}

void CommitGraphView::openContextMenuAt(int row) {
    if (!model() || row < 0 || row >= model()->rowCount()) {
        return;
    }
    const QRect rect = visualRect(model()->index(row, CommitModel::Message));
    const QPoint pos = rect.center();
    QMouseEvent press(QEvent::MouseButtonPress, pos, viewport()->mapToGlobal(pos),
                      Qt::RightButton, Qt::RightButton, Qt::NoModifier);
    QCoreApplication::sendEvent(viewport(), &press);
    QContextMenuEvent menuEvent(QContextMenuEvent::Mouse, pos, viewport()->mapToGlobal(pos));
    contextMenuEvent(&menuEvent);
}

void CommitGraphView::mouseDoubleClickEvent(QMouseEvent* event) {
    const QPoint pos = event->position().toPoint();
    QString name;
    const RefInfo* ref = refAt(pos, &name);
    if (ref && (ref->kind == RefKind::LocalBranch || ref->kind == RefKind::RemoteBranch)) {
        // Only the label does this. A double-click on the row is left to the base
        // class, so the deliberate gesture of opening something never turns into
        // moving the working tree.
        emit branchCheckoutRequested(name, ref->kind);
        return;
    }

    const int row = rowAtViewportPos(pos);
    if (row >= 0 && row == ghostBadgeRow()) {
        RefPill pill;
        if (ghostBadgePill(row, &pill) && pill.rect.contains(pos)) {
            activateGhostAt(row);
            return;
        }
    }
    QTreeView::mouseDoubleClickEvent(event);
}

QString CommitGraphView::commitIdAtRow(int row) const {
    if (!model() || row < 0 || row >= model()->rowCount()) {
        return QString();
    }
    return model()->index(row, 0).data(CommitModel::CommitIdRole).toString();
}

QString CommitGraphView::navigate(const QString& direction) {
    const int row = currentIndex().row();
    if (row < 0 || !model()) {
        return QString();
    }

    if (direction == QLatin1String("start")) {
        return commitIdAtRow(row);
    }

    if (direction == QLatin1String("tip")) {
        if (model()->rowCount() > 0) {
            setCurrentIndex(model()->index(0, 0));
        }
        return commitIdAtRow(currentIndex().row());
    }

    if (direction == QLatin1String("parent")) {
        // The first parent is the commit the reader followed to get here; the row for it
        // can be anywhere below, so the whole loaded range is searched rather than
        // assuming the next row.
        const auto* commit = static_cast<CommitModel*>(model())->commitAt(row);
        if (!commit || commit->parents.empty()) {
            return QString();
        }
        const QString wanted = QString::fromStdString(commit->parents.front());
        for (int candidate = 0; candidate < model()->rowCount(); ++candidate) {
            if (commitIdAtRow(candidate) == wanted) {
                setCurrentIndex(model()->index(candidate, 0));
                return wanted;
            }
        }
        return QString();
    }

    if (direction == QLatin1String("child")) {
        // The graph is newest first, so a child of this commit lies above it. The nearest
        // one above is the first found walking up; where a commit has several children,
        // this picks the one closest in the drawing, which is the one a reader is looking
        // at.
        const QString wanted = commitIdAtRow(row);
        if (wanted.isEmpty()) {
            return QString();
        }
        for (int candidate = row - 1; candidate >= 0; --candidate) {
            const auto* commit = static_cast<CommitModel*>(model())->commitAt(candidate);
            if (!commit) {
                continue;
            }
            for (const std::string& parent : commit->parents) {
                if (QString::fromStdString(parent) == wanted) {
                    setCurrentIndex(model()->index(candidate, 0));
                    return commitIdAtRow(candidate);
                }
            }
        }
        return QString();
    }

    return QString();
}

void CommitGraphView::keyPressEvent(QKeyEvent* event) {
    QString direction;
    if (event->modifiers() == Qt::AltModifier && event->key() == Qt::Key_Up) {
        direction = QStringLiteral("parent");
    } else if (event->modifiers() == Qt::AltModifier && event->key() == Qt::Key_Down) {
        direction = QStringLiteral("child");
    } else if (event->modifiers() == Qt::ControlModifier && event->key() == Qt::Key_Home) {
        direction = QStringLiteral("tip");
    }
    if (!direction.isEmpty()) {
        if (!navigate(direction).isEmpty()) {
            return;
        }
    }
    QTreeView::keyPressEvent(event);
}

void CommitGraphView::mousePressEvent(QMouseEvent* event) {
    m_pressPos = event->position().toPoint();
    // A press is what a drag starts from, so the label under it is captured here and
    // survives the hover overlay closing as the pointer moves.
    m_pressedRefValid = false;
    // A click anywhere in the graph outside the open list closes it, and that is a
    // dismissal like any other: the badge is waiting to come home.
    if (m_panel->isVisible() && !m_panel->geometry().contains(m_pressPos)) {
        m_panel->dismiss(QStringLiteral("press in the graph"));
        finishFlight();
        return;
    }
    if (event->button() == Qt::RightButton) {
        // A right-click inside the selection opens the menu for what is selected. Qt's
        // default would collapse the selection to the row under the cursor first, and the
        // menu would then be built for one commit while the reader had picked five.
        const QModelIndex pressed = indexAt(m_pressPos);
        if (pressed.isValid() && selectionModel() && selectionModel()->isSelected(pressed)) {
            return;
        }
    }
    if (event->button() == Qt::LeftButton) {
        QString focused;
        if (const RefInfo* ref = refAt(m_pressPos, &focused)) {
            m_pressedRef = *ref;
            m_pressedRefValid = true;
            emit refFocused(focused);
        }
    }
    QTreeView::mousePressEvent(event);
}

void CommitGraphView::mouseReleaseEvent(QMouseEvent* event) {
    m_pressedRefValid = false;
    QTreeView::mouseReleaseEvent(event);
}

void CommitGraphView::startDrag(Qt::DropActions supportedActions) {
    Q_UNUSED(supportedActions);

    QString shortName;
    const RefInfo* ref = nullptr;
    if (m_pressedRefValid) {
        shortName = QString::fromStdString(m_pressedRef.shortName);
        ref = &m_pressedRef;
    } else {
        ref = refAt(m_pressPos, &shortName);
    }
    if (!ref) {
        startCommitDrag();
        return;
    }
    if (ref->fullName.rfind("refs/stash", 0) == 0) {
        // A stash is not a branch: nothing merges it, rebases it or moves it by
        // dropping.
        return;
    }

    auto* data = RefModel::mimeDataForRef(*ref);
    if (!data) {
        return;
    }

    auto* drag = new QDrag(this);
    drag->setMimeData(data);

    // Qt draws nothing during a drag unless the QDrag carries a pixmap. Without
    // it the user drags an invisible thing with no idea what they picked up.
    const auto* model = qobject_cast<const CommitModel*>(this->model());
    const int colorIndex = model ? model->refColorIndex(shortName) : 0;
    const QPixmap chip = RefsDelegate::dragPixmap(shortName, colorIndex, ref->kind);
    drag->setPixmap(chip);
    const QSizeF logical = chip.deviceIndependentSize();
    drag->setHotSpot(QPoint(static_cast<int>(logical.width() / 2.0),
                            static_cast<int>(logical.height() / 2.0)));

    m_dragInFlight = drag;
    drag->exec(Qt::MoveAction);
    stopDragScroll();
}

void CommitGraphView::startCommitDrag() {
    const auto* model = qobject_cast<const CommitModel*>(this->model());
    const QModelIndex pressed = indexAt(m_pressPos);
    if (!model || !pressed.isValid() || model->isWipRow(pressed.row()) ||
        model->isTimelineRow(pressed.row())) {
        return;
    }
    QStringList ids;
    if (selectionModel() && selectionModel()->isSelected(pressed)) {
        for (const Oid& id : selectedCommitIds()) {
            ids << QString::fromStdString(id);
        }
    }
    const CommitInfo* commit = model->commitAt(pressed.row());
    if (ids.isEmpty() && commit) {
        ids << QString::fromStdString(commit->id);
    }
    if (ids.isEmpty()) {
        return;
    }
    auto* data = new QMimeData;
    data->setData(QString::fromLatin1(kCommitsMimeType), ids.join(QLatin1Char('\n')).toUtf8());
    auto* drag = new QDrag(this);
    drag->setMimeData(data);
    const QString caption =
        ids.size() == 1 && commit
            ? QFontMetrics(theme::labelFont())
                  .elidedText(QString::fromStdString(commit->id).left(7) + QLatin1Char(' ') +
                                  QString::fromStdString(commit->summary),
                              Qt::ElideRight, 260)
            : QStringLiteral("%1 commits").arg(ids.size());
    const QPixmap chip = RefsDelegate::dragPixmap(caption, 0, RefKind::Other);
    drag->setPixmap(chip);
    const QSizeF logical = chip.deviceIndependentSize();
    drag->setHotSpot(QPoint(static_cast<int>(logical.width() / 2.0),
                            static_cast<int>(logical.height() / 2.0)));
    m_dragInFlight = drag;
    drag->exec(Qt::CopyAction);
    stopDragScroll();
}

void CommitGraphView::updateGeometries() {
    QTreeView::updateGeometries();
    if (!m_columnsButton) {
        return;
    }
    const int side = std::max(12, header()->height() - 4);
    m_columnsButton->setIconSize(QSize(side - 6, side - 6));
    m_columnsButton->setGeometry(header()->width() - side - 2, (header()->height() - side) / 2,
                                 side, side);
    m_columnsButton->setVisible(!header()->isHidden());
    m_columnsButton->raise();
}

QRect CommitGraphView::workingTreeDropRect(const QPoint& pos) const {
    const auto* model = qobject_cast<const CommitModel*>(this->model());
    const QModelIndex row = indexAt(pos);
    // This checkout's own row: another worktree's changes are not where a drop lands.
    if (!model || !row.isValid() || row.row() != model->wipRow()) {
        return QRect();
    }
    const QRect message = visualRect(model->index(row.row(), CommitModel::Message));
    const QRect cell = message.isValid() ? message : visualRect(row);
    const int width = std::min(cell.width(), theme::scaledPixels(160));
    return QRect(cell.left() + 2, cell.top() + 2, width, cell.height() - 4);
}

QString CommitGraphView::localBranchAt(const QPoint& pos, QRect* pill) const {
    QString name;
    const RefInfo* ref = refAt(pos, &name);
    if (!ref || ref->kind != RefKind::LocalBranch) {
        return QString();
    }
    if (const QModelIndex row = indexAt(pos); row.isValid() && pill) {
        for (const RefPill& candidate : rowPills(row.row())) {
            if (candidate.shortName == name) {
                *pill = candidate.rect;
            }
        }
    }
    return name;
}

void CommitGraphView::dragEnterEvent(QDragEnterEvent* event) {
    m_dragScrollOutside = false;
    if (!m_dragInFlight && event->source()) {
        // A drag from another widget (the branch rail) ends where it began; holding its
        // QDrag tells the scroll past the edge when it is over.
        const QList<QDrag*> drags = event->source()->findChildren<QDrag*>();
        if (!drags.isEmpty()) {
            m_dragInFlight = drags.back();
        }
    }
    if (event->mimeData()->hasFormat(QString::fromLatin1(kCommitsMimeType))) {
        event->acceptProposedAction();
        return;
    }
    QTreeView::dragEnterEvent(event);
}

void CommitGraphView::dragMoveEvent(QDragMoveEvent* event) {
    updateDragScroll(event->position().toPoint().y());
    if (const QByteArray commits =
            event->mimeData()->data(QString::fromLatin1(kCommitsMimeType));
        !commits.isEmpty()) {
        QRect pill;
        const QString branch = localBranchAt(event->position().toPoint(), &pill);
        const int count = static_cast<int>(commits.count('\n')) + 1;
        if (branch.isEmpty()) {
            const QRect wip = workingTreeDropRect(event->position().toPoint());
            if (wip.isNull()) {
                setDropTarget(QString(), QRect());
                event->ignore();
                return;
            }
            setDropTarget(QStringLiteral("//wip"), wip,
                          count == 1 ? QStringLiteral("Release: apply its changes here, unstaged")
                                     : QStringLiteral("Release: apply %1 commits' changes here, "
                                                      "unstaged")
                                           .arg(count));
            event->acceptProposedAction();
            return;
        }
        setDropTarget(branch, pill,
                      count == 1 ? QStringLiteral("Release: cherry-pick onto %1").arg(branch)
                                 : QStringLiteral("Release: cherry-pick %1 commits onto %2")
                                       .arg(count)
                                       .arg(branch));
        event->acceptProposedAction();
        return;
    }
    if (!m_acceptedMimeType.isEmpty() &&
        !event->mimeData()->hasFormat(m_acceptedMimeType)) {
        event->ignore();
        return;
    }
    const QString source = RefModel::decode(event->mimeData()).shortName;
    if (source.isEmpty()) {
        event->ignore();
        return;
    }

    QString target;
    const QPoint pos = event->position().toPoint();
    const RefInfo* ref = refAt(pos, &target);
    if (ref && ref->fullName.rfind("refs/stash", 0) == 0) {
        setDropTarget(QString(), QRect());
        event->ignore();
        return;
    }
    if (ref) {
        if (target == source) {
            setDropTarget(QString(), QRect());
            event->ignore();
            return;
        }
        QRect pillRect;
        if (const QModelIndex row = indexAt(pos); row.isValid()) {
            for (const RefPill& pill : rowPills(row.row())) {
                if (pill.shortName == target) {
                    pillRect = pill.rect;
                }
            }
        }
        setDropTarget(target, pillRect);
    } else {
        setDropTarget(QString(), QRect());
        if (!indexAt(pos).isValid()) {
            event->ignore();
            return;
        }
    }
    event->acceptProposedAction();
}

void CommitGraphView::dragLeaveEvent(QDragLeaveEvent* event) {
    setDropTarget(QString(), QRect());
    // Left through the top or the bottom: the history goes on that way, so the graph
    // keeps scrolling while the drag stays out there.
    m_dragScrollOutside = m_dragScrollStep != 0 && m_dragInFlight;
    if (!m_dragScrollOutside) {
        stopDragScroll();
    }
    QTreeView::dragLeaveEvent(event);
}

int CommitGraphView::dragScrollStepAt(int y) const {
    const int zone = std::max(theme::scaledPixels(28), theme::rowHeight() * 3 / 2);
    const int height = viewport()->height();
    // Faster the deeper into the band, and faster still past the edge, capped so the
    // reader can still stop on a row.
    const auto step = [zone](int depth) {
        return std::min(theme::rowHeight() * 2, 2 + depth * depth / std::max(1, zone));
    };
    if (y < zone) {
        return -step(zone - y);
    }
    if (y > height - zone) {
        return step(y - (height - zone));
    }
    return 0;
}

void CommitGraphView::updateDragScroll(int y) {
    m_dragScrollOutside = false;
    m_dragScrollStep = dragScrollStepAt(y);
    if (m_dragScrollStep == 0) {
        stopDragScroll();
        return;
    }
    if (!m_dragScroll) {
        m_dragScroll = new QTimer(this);
        m_dragScroll->setInterval(16);
        connect(m_dragScroll, &QTimer::timeout, this, &CommitGraphView::onDragScrollTick);
    }
    if (!m_dragScroll->isActive()) {
        m_dragScroll->start();
    }
}

void CommitGraphView::stopDragScroll() {
    m_dragScrollStep = 0;
    m_dragScrollCarry = 0;
    m_dragScrollOutside = false;
    if (m_dragScroll) {
        m_dragScroll->stop();
    }
}

void CommitGraphView::onDragScrollTick() {
    if (m_dragScrollOutside) {
        // No drag events reach a widget the drag has left; the cursor is read instead,
        // and only while the drag is alive and the pointer is above or below the graph.
        const QPoint at = viewport()->mapFromGlobal(QCursor::pos());
        const bool besideIt = at.x() >= 0 && at.x() < viewport()->width();
        const bool pastAnEdge = at.y() < 0 || at.y() >= viewport()->height();
        if (!m_dragInFlight || !besideIt || !pastAnEdge) {
            stopDragScroll();
            return;
        }
        m_dragScrollStep = dragScrollStepAt(at.y());
    }
    QScrollBar* bar = verticalScrollBar();
    const int before = bar->value();
    if (verticalScrollMode() == QAbstractItemView::ScrollPerPixel) {
        bar->setValue(before + m_dragScrollStep);
    } else {
        // The bar counts rows: the pixels add up until they make one.
        m_dragScrollCarry += m_dragScrollStep;
        const int rows = m_dragScrollCarry / std::max(1, theme::rowHeight());
        m_dragScrollCarry -= rows * std::max(1, theme::rowHeight());
        bar->setValue(before + rows);
    }
    if (bar->value() != before) {
        // The rows moved under a pointer that did not: the label it was over is gone
        // until the next move says what is there now.
        setDropTarget(QString(), QRect());
    }
}

void CommitGraphView::setDropTarget(const QString& name, const QRect& pill,
                                    const QString& hint) {
    if (name == m_dropTarget && pill == m_dropTargetRect && hint == m_dropHint) {
        return;
    }
    m_dropHint = hint;
    m_dropTarget = name;
    m_dropTargetRect = name.isEmpty() ? QRect() : pill;
    if (!m_dropPulse) {
        m_dropPulse = new QVariantAnimation(this);
        m_dropPulse->setStartValue(0.0);
        m_dropPulse->setKeyValueAt(0.5, 1.0);
        m_dropPulse->setEndValue(0.0);
        m_dropPulse->setDuration(900);
        m_dropPulse->setLoopCount(-1);
        m_dropPulse->setEasingCurve(QEasingCurve::InOutSine);
        connect(m_dropPulse, &QVariantAnimation::valueChanged, this,
                [this] { viewport()->update(); });
    }
    if (m_dropTargetRect.isNull()) {
        m_dropPulse->stop();
    } else if (m_animationsEnabled && m_dropPulse->state() != QAbstractAnimation::Running) {
        m_dropPulse->start();
    }
    viewport()->update();
}

void CommitGraphView::paintDropTarget(QPainter& painter) {
    if (m_dropTargetRect.isNull()) {
        return;
    }
    const qreal pulse =
        m_dropPulse && m_dropPulse->state() == QAbstractAnimation::Running
            ? m_dropPulse->currentValue().toReal()
            : 1.0;
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);
    QColor glow = theme::accent();
    glow.setAlphaF(0.18 + 0.22 * pulse);
    const qreal spread = 2.0 + 3.0 * pulse;
    painter.setPen(Qt::NoPen);
    painter.setBrush(glow);
    painter.drawRoundedRect(QRectF(m_dropTargetRect).adjusted(-spread, -spread, spread, spread),
                            4 + spread, 4 + spread);
    QPen outline(theme::accent(), 2.0);
    painter.setPen(outline);
    painter.setBrush(Qt::NoBrush);
    painter.drawRoundedRect(QRectF(m_dropTargetRect).adjusted(-1.5, -1.5, 1.5, 1.5), 4, 4);

    const QString hint = m_dropHint.isEmpty()
                             ? QStringLiteral("Release: merge / rebase onto %1").arg(m_dropTarget)
                             : m_dropHint;
    const QFont font = theme::labelFont();
    const QFontMetrics metrics(font);
    QRect box(m_dropTargetRect.right() + 8, m_dropTargetRect.top(),
              metrics.horizontalAdvance(hint) + 12, m_dropTargetRect.height());
    if (box.right() > viewport()->width() - 2) {
        box.moveRight(viewport()->width() - 2);
        box.moveTop(m_dropTargetRect.bottom() + 4);
    }
    painter.setPen(Qt::NoPen);
    painter.setBrush(theme::surfaceAlt());
    painter.drawRoundedRect(box, 3, 3);
    painter.setPen(theme::accent());
    painter.setFont(font);
    painter.drawText(box, Qt::AlignCenter, hint);
    painter.restore();
}

void CommitGraphView::dropEvent(QDropEvent* event) {
    setDropTarget(QString(), QRect());
    stopDragScroll();
    // The menu for this drop opens where the drop is. The cursor position is not a
    // reliable answer while a drag is in flight.
    rememberDropPoint(viewport()->mapToGlobal(event->position().toPoint()));

    if (const QByteArray commits =
            event->mimeData()->data(QString::fromLatin1(kCommitsMimeType));
        !commits.isEmpty()) {
        const QStringList ids =
            QString::fromUtf8(commits).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        const QString branch = localBranchAt(event->position().toPoint(), nullptr);
        if (branch.isEmpty()) {
            if (workingTreeDropRect(event->position().toPoint()).isNull()) {
                event->ignore();
                return;
            }
            event->acceptProposedAction();
            emit commitsDroppedOnWorkingTree(ids);
            return;
        }
        event->acceptProposedAction();
        emit commitsDroppedOnBranch(ids, branch);
        return;
    }

    const RefModel::DraggedRef source = RefModel::decode(event->mimeData());
    if (source.shortName.isEmpty()) {
        event->ignore();
        return;
    }

    const QPoint pos = event->position().toPoint();

    QString target;
    if (refAt(pos, &target)) {
        if (target == source.shortName) {
            event->ignore();
            return;
        }
        event->acceptProposedAction();
        QString pinned;
        const RefInfo* landed = refAt(pos, &pinned);
        QRect pillRect;
        if (landed) {
            const QModelIndex row = indexAt(pos);
            if (row.isValid()) {
                // Through rowPills: the badge the delegate draws changes the pill's
                // width, and the badge must park beside the pill that is really there.
                for (const RefPill& pill : rowPills(row.row())) {
                    if (pill.shortName == target) {
                        pillRect = pill.rect;
                    }
                }
            }
        }
        if (!pillRect.isNull()) {
            beginFlight(source, target, pillRect);
            return;
        }
        emit refDroppedOnRef(source, target);
        return;
    }

    const QModelIndex index = indexAt(pos);
    if (!index.isValid()) {
        event->ignore();
        return;
    }
    const auto* model = qobject_cast<const CommitModel*>(this->model());
    const CommitInfo* commit = model ? model->commitAt(index.row()) : nullptr;
    if (!commit) {
        event->ignore();
        return;
    }

    event->acceptProposedAction();
    emit refDroppedOnCommit(source, QString::fromStdString(commit->id));
}

} // namespace gk
