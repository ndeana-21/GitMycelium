#include "ui/diff_view.h"

#include <QLabel>
#include <QScrollBar>
#include <QSignalSpy>
#include <QTextBlock>
#include <QTextEdit>
#include <QToolButton>
#include <QtTest>

using namespace gk;

namespace {

FileDiff diffWithHunks(int hunks) {
    FileDiff diff;
    diff.oldPath = "file.txt";
    diff.newPath = "file.txt";
    for (int i = 0; i < hunks; ++i) {
        DiffHunk hunk;
        hunk.oldStart = i * 10 + 1;
        hunk.oldLines = 1;
        hunk.newStart = i * 10 + 1;
        hunk.newLines = 1;

        DiffLine context;
        context.kind = DiffLineKind::Context;
        context.text = "unchanged line";
        context.oldLine = i * 10 + 1;
        context.newLine = i * 10 + 1;

        DiffLine removed;
        removed.kind = DiffLineKind::Removed;
        removed.text = "old text number " + std::to_string(i);
        removed.oldLine = i * 10 + 2;

        DiffLine added;
        added.kind = DiffLineKind::Added;
        added.text = "new text number " + std::to_string(i);
        added.newLine = i * 10 + 2;

        hunk.lines = {context, removed, added};
        diff.hunks.push_back(hunk);
        diff.added += 1;
        diff.removed += 1;
    }
    return diff;
}

DiffView::Document documentWith(int hunks) {
    DiffView::Document document;
    document.path = QStringLiteral("file.txt");
    document.diff = diffWithHunks(hunks);
    document.revisionContent = "new text number 0\n";
    document.hasRevision = true;
    document.contentLabel = QStringLiteral("HEAD");
    return document;
}

} // namespace

class DiffViewTest : public QObject {
    Q_OBJECT

private slots:
    void contextAndSignsStayOutOfTheCode();
    void largeGapsCanBeReadInPages();
    void blameGroupsAdjacentLinesByTheirFullCommit();
    void blameArrivesWithoutMovingTheCode();
    void countsEveryHunk();
    void boundsLongDeletions();
    void arrowWalksForwardAndWraps();
    void arrowWalksBackwardFromTheEnd();
    void switchingToFileViewHidesTheChanges();
    void hunkNavigationDoesNothingWithoutHunks();
    void stagingControlReportsTheHunk();
    void stagingControlReportsALine();
    void aCommitsDiffOffersNoStaging();
    void splitViewKeepsTheTwoPanesAligned();
    void wrappedRowsStayAlignedWhenResized();
    void splitViewShowsAMessageWhenThereIsNoLineDiff();
    void discardControlReportsTheHunk();
    void wrapCanBeToggled();
    void theMinimapMarksChangesAndHidesInTheFileView();
    void theExternalButtonReportsThePath();
};

void DiffViewTest::boundsLongDeletions() {
    DiffView view;
    auto doc = documentWith(1);
    auto& lines = doc.diff.hunks.front().lines;
    for (int n : {4999, 5000, 5001}) {
        lines.assign(n, DiffLine{DiffLineKind::Removed, "gone"});
        view.show(doc);
        QString text;
        for (auto* pane : view.findChildren<QTextEdit*>()) {
            if (pane->toPlainText().contains("gone")) {
                text = pane->toPlainText();
            }
        }
        QCOMPARE(text.count("gone"), std::min(n, 5000));
        QCOMPARE(text.contains("diff truncated"), n > 5000);
        QCOMPARE(view.document().diff.hunks.front().lines.size(), std::size_t(n));
    }
    doc.staging = DiffView::Staging::Stage;
    lines[4999] = {DiffLineKind::Added, "visible"};
    lines[5000] = {DiffLineKind::Added, "hidden"};
    view.show(doc);
    QSignalSpy staged(&view, &DiffView::changeStagedRequested);
    view.requestLineStaging(0, 4999);
    QCOMPARE(staged.size(), 1);
    QCOMPARE(staged.first().at(2).value<QVector<int>>(), QVector<int>{4999});
    bool found = false;
    for (auto* pane : view.findChildren<QTextEdit*>()) {
        const auto text = pane->toPlainText();
        found |= text.contains("visible");
        QVERIFY(!text.contains("hidden"));
    }
    QVERIFY(found);
}

void DiffViewTest::contextAndSignsStayOutOfTheCode() {
    DiffView view;
    view.resize(1050, 550);
    DiffView::Document doc;
    doc.path = "file.cpp";
    doc.hasRevision = true;
    doc.revisionContent = "first\r\n\tkeep\r\n\tnew\r\nadded\r\n\tgap\r\n<gap &>\r\n    end\r\nlast";
    doc.staging = DiffView::Staging::Stage;
    doc.offerDiscard = true;
    doc.diff.hunks = {{2, 2, 2, 3, {{DiffLineKind::Context, "\tkeep", 2, 2},
                                     {DiffLineKind::Removed, "\told", 3, -1},
                                     {DiffLineKind::Added, "\tnew", -1, 3},
                                     {DiffLineKind::Added, "added", -1, 4}}},
                      {6, 1, 7, 1, {{DiffLineKind::Removed, "    old end", 6, -1},
                                     {DiffLineKind::Added, "    end", -1, 7}}}};
    view.show(doc);
    view.setVisible(true);
    QVERIFY(QTest::qWaitForWindowExposed(&view));

    const auto button = [&](const char* name, const QString& text, int index = 0) -> QToolButton* {
        for (auto* b : view.findChildren<QToolButton*>(name)) {
            if (b->isVisible() && b->text().contains(text) && index-- == 0) {
                return b;
            }
        }
        return nullptr;
    };
    QTextEdit* pane = nullptr;
    for (auto* candidate : view.findChildren<QTextEdit*>()) {
        if (candidate->isVisible()) {
            pane = candidate;
        }
    }
    QVERIFY(pane);
    QVERIFY(!pane->toPlainText().contains("@@"));
    QVERIFY(!pane->toPlainText().contains("gap"));
    const auto x = [&](const QString& word) {
        auto cursor = pane->document()->find(word);
        cursor.setPosition(cursor.selectionStart());
        return pane->cursorRect(cursor).x();
    };
    QVERIFY(pane->toPlainText().contains("\tkeep\n\told\n\tnew\nadded"));
    QCOMPARE(x("keep"), x("old"));
    QCOMPARE(x("new"), x("keep"));
    QVERIFY(qAbs(x("old end") - x("new")) <= 1);

    QTRY_VERIFY(button("diffContext", "Show 2"));
    QTest::mouseClick(button("diffContext", "Show 2"), Qt::LeftButton);
    QTRY_VERIFY(pane->toPlainText().contains("added\n\n\tgap\n<gap &>"));
    QCOMPARE(view.document().diff.hunks[1].lines.size(), std::size_t(2));
    QSignalSpy staged(&view, &DiffView::changeStagedRequested);
    QSignalSpy discarded(&view, &DiffView::discardRequested);
    QTRY_VERIFY(button("diffStage", {}, 1));
    QTest::mouseClick(button("diffStage", {}, 1), Qt::LeftButton);
    QTest::mouseClick(button("diffDiscard", {}, 1), Qt::LeftButton);
    QCOMPARE(staged.size(), 1);
    QCOMPARE(staged.first()[1].toInt(), 1);
    QCOMPARE(discarded.size(), 1);
    QCOMPARE(discarded.first()[1].toInt(), 1);
    view.setSplitView(true);
    QCOMPARE(view.splitPaneBlocks(0), view.splitPaneBlocks(1));
    for (auto* p : view.findChildren<QTextEdit*>()) {
        if (p->isVisible()) {
            QVERIFY(p->toPlainText().contains("\tgap\n<gap &>"));
        }
    }
    QTRY_VERIFY(button("diffContext", "Hide 2", 1));
    QTest::mouseClick(button("diffContext", "Hide 2", 1), Qt::LeftButton);
    QCOMPARE(view.splitPaneBlocks(0), view.splitPaneBlocks(1));
    view.setSplitView(false);
    QVERIFY(!pane->toPlainText().contains("gap"));
    QTRY_VERIFY(button("diffContext", "Show 1", 1));
    QTest::mouseClick(button("diffContext", "Show 1", 1), Qt::LeftButton);
    QVERIFY(pane->toPlainText().endsWith("last"));
    QTRY_VERIFY(button("diffContext", "Show 1"));
    QTest::mouseClick(button("diffContext", "Show 1"), Qt::LeftButton);
    QVERIFY(pane->toPlainText().contains("first"));
}

void DiffViewTest::largeGapsCanBeReadInPages() {
    DiffView view;
    view.resize(870, 400);
    auto doc = documentWith(1);
    doc.diff.hunks = {{5001, 0, 5002, 1, {{DiffLineKind::Added, "inserted", -1, 5002}}}};
    doc.revisionContent.clear();
    for (int i = 1; i <= 5001; ++i) {
        doc.revisionContent += "context " + std::to_string(i) + "\n";
    }
    doc.revisionContent += "inserted\n";
    view.show(doc);
    view.setVisible(true);
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    auto* open = view.findChild<QToolButton*>("diffContext");
    QVERIFY(open);
    QTest::mouseClick(open, Qt::LeftButton);
    const auto page = [&](const QString& name) -> QToolButton* {
        for (auto* b : view.findChildren<QToolButton*>("contextPage")) {
            if (b->isVisible() && b->isEnabled() && b->text() == name) {
                return b;
            }
        }
        return nullptr;
    };
    QTRY_VERIFY(page("Next"));
    auto* pane = page("Next")->parentWidget()->parentWidget();
    auto* code = qobject_cast<QTextEdit*>(pane);
    QVERIFY(code);
    QVERIFY(code->toPlainText().contains("context 5000\n"));
    QVERIFY(!code->toPlainText().contains("context 5001"));
    QTest::mouseClick(page("Next"), Qt::LeftButton);
    QTRY_VERIFY(page("Previous"));
    QCOMPARE(code->toPlainText(), "\ncontext 5001\n\ninserted");
    QTest::mouseClick(page("Previous"), Qt::LeftButton);
    QTRY_VERIFY(page("Next"));
    QVERIFY(code->toPlainText().contains("context 1\n"));
}

void DiffViewTest::blameGroupsAdjacentLinesByTheirFullCommit() {
    DiffView view;
    view.resize(850, 400);
    auto doc = documentWith(1);
    doc.revisionContent = "a\nb\nc\nd\ne\nf\n";
    view.show(doc);
    view.setBlameView(true);
    const std::string a(40, 'a');
    const std::string b = a.substr(0, 39) + "b";
    view.setBlame({{a, "Alex", "one", 0, 2}, {b, "Alex", "two", 0, 3},
                   {a, "Alex", "one", 0, 1}, {a, "Alex", "one", 0, 4},
                   {{}, {}, {}, 0, 5, 0, true}, {{}, {}, {}, 0, 6, 0, true}});
    view.setVisible(true);
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    QTRY_COMPARE(view.findChildren<QToolButton*>("blameCommit").size(), 3);
    QCOMPARE(view.findChildren<QLabel*>("blameUncommitted").size(), 1);
    QSignalSpy activated(&view, &DiffView::commitActivated);
    const auto buttons = view.findChildren<QToolButton*>("blameCommit");
    for (auto* button : buttons) {
        QTest::mouseClick(button, Qt::LeftButton);
    }
    QCOMPARE(activated.size(), 3);
    QCOMPARE(activated.at(0).first().toString().toStdString(), a);
    QCOMPARE(activated.at(1).first().toString().toStdString(), b);
    QCOMPARE(activated.at(2).first().toString().toStdString(), a);
}

void DiffViewTest::blameArrivesWithoutMovingTheCode() {
    DiffView view;
    view.resize(870, 400);
    auto doc = documentWith(1);
    std::vector<BlameLine> lines;
    for (int i = 1; i <= 100; ++i) {
        doc.revisionContent += "more code\n";
        lines.push_back({std::string(40, 'b'), "Alex", "initial", 0, i});
    }
    QSignalSpy requested(&view, &DiffView::blameRequested);
    view.setBlameView(true);
    view.show(doc);
    QCOMPARE(requested.size(), 0);
    view.setVisible(true);
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    QCOMPARE(requested.size(), 1);
    for (auto* pane : view.findChildren<QTextEdit*>()) {
        if (!pane->isVisible()) {
            continue;
        }
        auto* bar = pane->verticalScrollBar();
        bar->setValue(115);
        view.setBlame(std::move(lines));
        QTRY_COMPARE(view.findChildren<QToolButton*>("blameCommit").size(), 1);
        QCOMPARE(bar->value(), 115);
        auto* label = view.findChild<QToolButton*>("blameCommit");
        QVERIFY(label->mapTo(pane, QPoint()).y() >= pane->viewport()->y());
    }
    doc.diff.kind = ChangeKind::Untracked;
    doc.staging = DiffView::Staging::Stage;
    view.show(doc);
    QTRY_COMPARE(view.findChildren<QLabel*>("blameUncommitted").size(), 1);
    QCOMPARE(requested.size(), 1);
}

void DiffViewTest::countsEveryHunk() {
    DiffView view;
    view.show(documentWith(3));
    QCOMPARE(view.changeCount(), 3);
    QCOMPARE(view.currentChange(), -1);
}

void DiffViewTest::arrowWalksForwardAndWraps() {
    DiffView view;
    view.show(documentWith(3));

    view.goToNextChange();
    QCOMPARE(view.currentChange(), 0);
    view.goToNextChange();
    QCOMPARE(view.currentChange(), 1);
    view.goToNextChange();
    QCOMPARE(view.currentChange(), 2);
    view.goToNextChange();
    QCOMPARE(view.currentChange(), 0);
}

void DiffViewTest::arrowWalksBackwardFromTheEnd() {
    DiffView view;
    view.show(documentWith(2));

    view.goToPreviousChange();
    QCOMPARE(view.currentChange(), 1);
    view.goToPreviousChange();
    QCOMPARE(view.currentChange(), 0);
    view.goToPreviousChange();
    QCOMPARE(view.currentChange(), 1);
}

void DiffViewTest::switchingToFileViewHidesTheChanges() {
    DiffView view;
    view.show(documentWith(2));
    QCOMPARE(view.changeCount(), 2);

    view.setFileView(true);
    view.goToNextChange();
    QCOMPARE(view.currentChange(), -1);

    view.setFileView(false);
    view.goToNextChange();
    QCOMPARE(view.currentChange(), 0);
}

void DiffViewTest::stagingControlReportsTheHunk() {
    DiffView view;
    DiffView::Document document = documentWith(1);
    document.staging = DiffView::Staging::Stage;
    view.show(document);

    QSignalSpy spy(&view, &DiffView::changeStagedRequested);
    view.requestHunkStaging(0);
    QCOMPARE(spy.count(), 1);
    const QList<QVariant> args = spy.takeFirst();
    QCOMPARE(args.at(0).toString(), QStringLiteral("file.txt"));
    QCOMPARE(args.at(1).toInt(), 0);
    QCOMPARE(args.at(2).value<QVector<int>>().size(), 0);
    QCOMPARE(args.at(3).toBool(), true);
}

void DiffViewTest::stagingControlReportsALine() {
    DiffView view;
    DiffView::Document document = documentWith(1);
    document.staging = DiffView::Staging::Stage;
    view.show(document);

    QSignalSpy spy(&view, &DiffView::changeStagedRequested);
    view.requestLineStaging(0, 2);
    QCOMPARE(spy.count(), 1);
    const QList<QVariant> args = spy.takeFirst();
    QCOMPARE(args.at(2).value<QVector<int>>(), QVector<int>{2});
    QCOMPARE(args.at(3).toBool(), true);
}

void DiffViewTest::aCommitsDiffOffersNoStaging() {
    DiffView view;
    view.show(documentWith(1)); // no staging side: a commit's diff

    QSignalSpy spy(&view, &DiffView::changeStagedRequested);
    view.requestHunkStaging(0);
    QCOMPARE(spy.count(), 0);
}

void DiffViewTest::splitViewKeepsTheTwoPanesAligned() {
    DiffView view;
    view.resize(800, 400);
    view.show(documentWith(3));
    view.setSplitView(true);
    QVERIFY(view.splitView());

    // Every aligned row is one line on each side; if the panes disagree, a change
    // would not sit across from its counterpart and the view is worthless.
    const int left = view.splitPaneBlocks(0);
    QVERIFY(left > 0);
    QCOMPARE(view.splitPaneBlocks(1), left);

    view.goToNextChange();
    QCOMPARE(view.currentChange(), 0);

    view.setSplitView(false);
    QVERIFY(!view.splitView());
}

void DiffViewTest::wrappedRowsStayAlignedWhenResized() {
    DiffView view;
    view.resize(850, 550);
    auto doc = documentWith(1);
    auto& hunk = doc.diff.hunks.front();
    hunk.lines[1].text = std::string(182, 'x');
    hunk.lines.push_back({DiffLineKind::Context, "after long removal", 3, 3});
    hunk.lines.push_back({DiffLineKind::Added, std::string(120, 'y'), -1, 4});
    hunk.lines.push_back({DiffLineKind::Context, "after long addition", 4, 5});
    view.setSplitView(true);
    view.setWrap(true);
    view.show(doc);
    view.setVisible(true);
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    QList<QTextEdit*> panes;
    for (auto* p : view.findChildren<QTextEdit*>()) {
        if (p->isVisible()) {
            panes << p;
        }
    }
    QCOMPARE(panes.size(), 2);
    const auto y = [&](int side, const QString& text) {
        auto* p = panes.at(side);
        return p->cursorRect(p->document()->find(text)).y();
    };
    for (int width : {850, 1250, 730}) {
        view.resize(width, 550);
        QTRY_COMPARE(y(0, "after long removal"), y(1, "after long removal"));
        QTRY_COMPARE(y(0, "after long addition"), y(1, "after long addition"));
    }
    view.setWrap(false);
    QTRY_COMPARE(y(0, "after long addition"), y(1, "after long addition"));
    hunk.lines[4].text = "short";
    for (int i = 0; i < 50; ++i) {
        hunk.lines.push_back({DiffLineKind::Context, "more", i + 5, i + 6});
    }
    view.show(doc);
    QTRY_COMPARE(panes[0]->verticalScrollBar()->maximum(), panes[1]->verticalScrollBar()->maximum());
    panes[0]->verticalScrollBar()->setValue(panes[0]->verticalScrollBar()->maximum());
    QCOMPARE(y(0, "after long addition"), y(1, "after long addition"));
}

void DiffViewTest::splitViewShowsAMessageWhenThereIsNoLineDiff() {
    DiffView view;
    DiffView::Document binary = documentWith(1);
    binary.diff.binary = true;
    binary.diff.hunks.clear();

    view.setSplitView(true);
    view.show(binary);
    QVERIFY(view.splitView());
    QVERIFY(view.splitPaneBlocks(0) >= 1);
}

void DiffViewTest::discardControlReportsTheHunk() {
    DiffView view;
    DiffView::Document document = documentWith(1);
    document.staging = DiffView::Staging::Stage;
    document.offerDiscard = true;
    view.show(document);

    QSignalSpy spy(&view, &DiffView::discardRequested);
    view.requestHunkDiscard(0);
    QCOMPARE(spy.count(), 1);
    const QList<QVariant> args = spy.takeFirst();
    QCOMPARE(args.at(0).toString(), QStringLiteral("file.txt"));
    QCOMPARE(args.at(1).toInt(), 0);

    DiffView plain;
    plain.show(documentWith(1));
    QSignalSpy none(&plain, &DiffView::discardRequested);
    plain.requestHunkDiscard(0);
    QCOMPARE(none.count(), 0);
}

void DiffViewTest::wrapCanBeToggled() {
    DiffView view;
    view.show(documentWith(1));
    QVERIFY(!view.wrapEnabled());
    view.setWrap(true);
    QVERIFY(view.wrapEnabled());
    view.setWrap(false);
    QVERIFY(!view.wrapEnabled());
}

void DiffViewTest::theMinimapMarksChangesAndHidesInTheFileView() {
    DiffView view;
    view.show(documentWith(2));
    QVERIFY(view.minimapVisible());
    QVERIFY(view.minimapMarkCount() > 0);

    view.setFileView(true);
    QVERIFY(!view.minimapVisible());

    view.setFileView(false);
    QVERIFY(view.minimapVisible());
}

void DiffViewTest::hunkNavigationDoesNothingWithoutHunks() {
    DiffView view;
    DiffView::Document document;
    document.path = QStringLiteral("empty.txt");
    view.show(document);

    QCOMPARE(view.changeCount(), 0);
    view.goToNextChange();
    QCOMPARE(view.currentChange(), -1);
}

void DiffViewTest::theExternalButtonReportsThePath() {
    DiffView view;
    view.show(documentWith(1));
    QSignalSpy requested(&view, &DiffView::externalDiffRequested);
    auto* button = view.findChild<QToolButton*>(QStringLiteral("externalDiff"));
    QVERIFY(button);
    button->click();
    QCOMPARE(requested.count(), 1);
    QCOMPARE(requested.first().first().toString(), QStringLiteral("file.txt"));
}

QTEST_MAIN(DiffViewTest)
#include "test_diff_view.moc"
