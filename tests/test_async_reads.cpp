/// Reads the window must not wait for. A refresh reads one snapshot on a worker and
/// the session answers from it until the next write; the window shows skeleton rows
/// for what has not arrived yet and never blocks behind a history page.

#include "git/cli.h"
#include "git/repository.h"
#include "repo/repo_session.h"
#include "ui/commit_details_panel.h"
#include "ui/commit_graph_view.h"
#include "ui/conflict_view.h"
#include "ui/graph_operation_panel.h"
#include "ui/file_history_dialog.h"
#include "ui/diff_view.h"
#include "ui/working_tree_panel.h"
#include "ui/main_window.h"
#include "ui/rebase_editor.h"
#include "model/commit_model.h"
#include "graph/graph_layout.h"

#include <QCheckBox>
#include <QDir>
#include <QFile>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTreeView>
#include <QTextBrowser>
#include <QTimer>
#include <QToolButton>
#include <QtTest>

#include <algorithm>

using namespace gk;

namespace {

bool git(const QString& dir, const QStringList& args) {
    std::vector<std::string> argv;
    argv.reserve(static_cast<std::size_t>(args.size()));
    for (const QString& a : args) {
        argv.push_back(a.toStdString());
    }
    return runGit(argv, dir.toStdString()).exitCode == 0;
}

bool writeFile(const QString& path, const QString& content) {
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    return file.write(content.toUtf8()) == content.toUtf8().size();
}

#ifndef Q_OS_WIN
// Only the GUI test can release the hook. If a slot waits on Git, the hook times out.
bool installWaitingHook(const QString& repo, const QString& hook) {
    const auto path = repo + "/.git/hooks/" + hook;
    return writeFile(path, "#!/bin/sh\n"
        "touch .git/" + hook + ".waiting\n"
        "for i in 1 2 3 4 5 6 7 8 9 10; do\n"
        "  test -f .git/" + hook + ".ready && exit 0\n"
        "  sleep 0.2\n"
        "done\n"
        "touch .git/" + hook + ".expired\nexit 1\n") &&
        QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}
#endif

bool hasBranch(const std::vector<RefInfo>& refs, const std::string& name) {
    return std::any_of(refs.begin(), refs.end(), [&](const RefInfo& ref) {
        return ref.kind == RefKind::LocalBranch && ref.shortName == name;
    });
}

class DialogHandler : public QObject {
public:
    DialogHandler() { qApp->installEventFilter(this); }
    int histories = 0;
    int editors = 0;

    bool eventFilter(QObject* obj, QEvent* event) override {
        if (event->type() == QEvent::Show) {
            if (auto* history = qobject_cast<FileHistoryDialog*>(obj)) {
                ++histories;
                QTimer::singleShot(0, history, &QDialog::reject);
            } else if (auto* editor = qobject_cast<RebaseEditor*>(obj)) {
                ++editors;
                QTimer::singleShot(0, editor, &QDialog::accept);
            }
        }
        return false;
    }
};

bool allReady(const QStringList& state) {
    return std::none_of(state.begin(), state.end(),
                        [](const QString& line) { return line.endsWith(QStringLiteral("loading")); });
}

} // namespace

class AsyncReadsTest : public QObject {
    Q_OBJECT

private:
    std::unique_ptr<QTemporaryDir> m_config;
    std::unique_ptr<QTemporaryDir> m_dir;
    QString m_repo;

private slots:
    void initTestCase();
    void init();

    void theSnapshotAnswersUntilAWrite();
    void aRetiredSnapshotIsNotServed();
    void aRequestedSnapshotArrivesOnAWorker();
    void anAsyncReadComesBackOnTheReceiversThread();
    void aNewTabShowsSkeletonsUntilItsSnapshotLands();
    void aCommitsFilesLoadBehindASkeleton();
    void aTabShownBeforeComesBackWithoutSkeletons();
    void aCheckoutRunsOnAWorker();
    void commitPushAndPullKeepProcessingEvents();
    void failedCommitDoesNotPushOrLoseTheDraft();
    void aDropChecksThenMergesOnAWorker();
    void aRebaseRunsOnAWorker_data();
    void aRebaseRunsOnAWorker();
    void linkedWorktreeChangesArriveAfterTheSnapshot();
    void binaryContentWaitsForFileView();
    void blameAndHistoryFollowTheSelectedFile();
    void mouseHistoryFollowsBlameToTheCommitAndBack();
    void mouseHistoryRemembersTheFileAndTheIndexSide();
    void commitDetailsShowTrailersAndLinkBothParents();
    void anUntrackedFileDiffsWithoutWalkingTheTree();
    void anEditMadeOutsideReachesTheOpenDiff();
    void aStashMadeOutsideReloadsTheGraph();
    void aStashMadeInTheWindowReloadsTheGraph();
    void aTabSwitchDoesNotKeepTheOtherTabsFile();
    void unchangedGroupsKeepTheirSelection();
    void stagingMovesTheFileAtOnce();
    void thePanelStashesTheUnstagedFirst();
};

void AsyncReadsTest::initTestCase() {
    m_config = std::make_unique<QTemporaryDir>();
    QVERIFY(m_config->isValid());
    qputenv("XDG_CONFIG_HOME", m_config->path().toUtf8());
    Repository::initLibrary();
}

void AsyncReadsTest::init() {
    m_dir = std::make_unique<QTemporaryDir>();
    QVERIFY(m_dir->isValid());
    m_repo = QDir(m_dir->path()).filePath(QStringLiteral("repo"));
    QVERIFY(QDir().mkpath(m_repo));
    QVERIFY(git(m_repo, {"init", "-q", "-b", "main"}));
    QVERIFY(writeFile(QDir(m_repo).filePath(QStringLiteral("f.txt")), QStringLiteral("one\n")));
    QVERIFY(git(m_repo, {"add", "-A"}));
    QVERIFY(git(m_repo, {"commit", "-qm", "first"}));
    QVERIFY(writeFile(QDir(m_repo).filePath(QStringLiteral("f.txt")), QStringLiteral("one\ntwo\n")));
    QVERIFY(git(m_repo, {"commit", "-qam", "second"}));
    QVERIFY(writeFile(QDir(m_repo).filePath(QStringLiteral("f.txt")), QStringLiteral("dirty\n")));
}

void AsyncReadsTest::theSnapshotAnswersUntilAWrite() {
    RepoSession session;
    QVERIFY(session.open(m_repo));
    QVERIFY(!session.snapshot());
    session.primeSnapshot();
    const auto snapshot = session.snapshot();
    QVERIFY(snapshot);
    QCOMPARE(snapshot->status.size(), std::size_t{1});
    QCOMPARE(session.status().size(), std::size_t{1});
    QCOMPARE(session.info().headBranch, std::string("main"));

    QString error;
    QVERIFY2(session.createBranch(QStringLiteral("topic"), QStringLiteral("HEAD"), &error),
             qPrintable(error));
    QVERIFY(!session.snapshot());
    QVERIFY(hasBranch(session.refs(), "topic"));
    session.primeSnapshot();
    QVERIFY(session.snapshot());
    QVERIFY(hasBranch(session.snapshot()->refs, "topic"));
}

void AsyncReadsTest::aRetiredSnapshotIsNotServed() {
    RepoSession session;
    QVERIFY(session.open(m_repo));
    session.primeSnapshot();
    QVERIFY(session.snapshot());
    QVERIFY(git(m_repo, {"commit", "-qam", "third"}));
    QCOMPARE(session.status().size(), std::size_t{1});
    session.invalidateSnapshot();
    QVERIFY(!session.snapshot());
    QCOMPARE(session.status().size(), std::size_t{0});
}

void AsyncReadsTest::aRequestedSnapshotArrivesOnAWorker() {
    RepoSession session;
    QVERIFY(session.open(m_repo));
    QSignalSpy ready(&session, &RepoSession::snapshotReady);
    session.requestSnapshot();
    session.requestSnapshot();
    QVERIFY(ready.wait(5000));
    QVERIFY(session.snapshot());
    QCOMPARE(session.snapshot()->info.headBranch, std::string("main"));
    // The second request, made while the first was reading, is one more read, not
    // a queue of them.
    QTest::qWait(300);
    QVERIFY(ready.size() <= 2);
}

void AsyncReadsTest::anAsyncReadComesBackOnTheReceiversThread() {
    RepoSession session;
    QVERIFY(session.open(m_repo));
    QObject receiver;
    QThread* answeredOn = nullptr;
    std::size_t files = 0;
    session.readAsync<std::size_t>(
        &receiver, [](RepoSession& s) { return s.status().size(); },
        [&](std::size_t count) {
            answeredOn = QThread::currentThread();
            files = count;
        });
    QTRY_VERIFY(answeredOn != nullptr);
    QCOMPARE(answeredOn, receiver.thread());
    QCOMPARE(files, std::size_t{1});
}

void AsyncReadsTest::aNewTabShowsSkeletonsUntilItsSnapshotLands() {
    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(m_repo));
    const QStringList before = window.loadingStateForDiagnostics();
    QVERIFY2(before.contains(QStringLiteral("refs: loading")), qPrintable(before.join(", ")));
    QVERIFY2(before.contains(QStringLiteral("branch: loading")), qPrintable(before.join(", ")));
    QVERIFY2(before.contains(QStringLiteral("changes: loading")), qPrintable(before.join(", ")));

    QTRY_VERIFY2_WITH_TIMEOUT(allReady(window.loadingStateForDiagnostics()),
                              qPrintable(window.loadingStateForDiagnostics().join(", ")), 5000);
    auto* branch = window.findChild<QLabel*>(QStringLiteral("statusBranch"));
    QVERIFY(branch);
    QVERIFY2(branch->text().contains(QStringLiteral("main")), qPrintable(branch->text()));
}

void AsyncReadsTest::aCommitsFilesLoadBehindASkeleton() {
    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(m_repo));
    QTRY_VERIFY_WITH_TIMEOUT(allReady(window.loadingStateForDiagnostics()), 5000);

    auto* graph = window.findChild<CommitGraphView*>();
    QVERIFY(graph && graph->model());
    graph->setCurrentIndex(graph->model()->index(1, 0));
    QVERIFY2(window.loadingStateForDiagnostics().contains(QStringLiteral("files: loading")),
             qPrintable(window.loadingStateForDiagnostics().join(", ")));
    QTRY_VERIFY_WITH_TIMEOUT(allReady(window.loadingStateForDiagnostics()), 5000);

    graph->setCurrentIndex(graph->model()->index(2, 0));
    graph->setCurrentIndex(graph->model()->index(0, 0));
    auto* diff = window.findChild<DiffView*>();
    QVERIFY(diff);
    QVERIFY(QThreadPool::globalInstance()->waitForDone(5000));
    QCoreApplication::processEvents();
    QTRY_VERIFY(allReady(window.loadingStateForDiagnostics()));
    QVERIFY(diff->document().staging != DiffView::Staging::None);
    QCOMPARE(diff->document().path, QStringLiteral("f.txt"));
}

void AsyncReadsTest::aTabShownBeforeComesBackWithoutSkeletons() {
    const QString other = QDir(m_dir->path()).filePath(QStringLiteral("other"));
    QVERIFY(git(m_dir->path(), {"clone", "-q", m_repo, other}));

    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(m_repo));
    QTRY_VERIFY_WITH_TIMEOUT(allReady(window.loadingStateForDiagnostics()), 5000);
    QVERIFY(window.openRepository(other));
    QTRY_VERIFY_WITH_TIMEOUT(allReady(window.loadingStateForDiagnostics()), 5000);

    window.tabsForDiagnostics(QStringLiteral("activate"), {QStringLiteral("0")});
    const QStringList state = window.loadingStateForDiagnostics();
    QVERIFY2(state.contains(QStringLiteral("refs: ready")), qPrintable(state.join(", ")));
    QVERIFY2(state.contains(QStringLiteral("branch: ready")), qPrintable(state.join(", ")));
    QCOMPARE(window.currentBranchName(), std::string("main"));
}

void AsyncReadsTest::aCheckoutRunsOnAWorker() {
    QVERIFY(git(m_repo, {"checkout", "-q", "--", "f.txt"}));
    QVERIFY(git(m_repo, {"branch", "topic", "HEAD~1"}));
    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(m_repo));
    QTRY_VERIFY_WITH_TIMEOUT(allReady(window.loadingStateForDiagnostics()), 5000);

#ifndef Q_OS_WIN
    QVERIFY(installWaitingHook(m_repo, "post-checkout"));
#endif
    window.commandPaletteForDiagnostics(QStringLiteral("Checkout topic"), true);
#ifndef Q_OS_WIN
    QTRY_VERIFY(QFile::exists(m_repo + "/.git/post-checkout.waiting"));
    QCOMPARE(window.currentBranchName(), std::string("main"));
    QVERIFY(!QFile::exists(m_repo + "/.git/post-checkout.expired"));
    QVERIFY(writeFile(m_repo + "/.git/post-checkout.ready", ""));
#endif
    QTRY_COMPARE_WITH_TIMEOUT(window.currentBranchName(), std::string("topic"), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(allReady(window.loadingStateForDiagnostics()), 5000);
    auto* branch = window.findChild<QLabel*>(QStringLiteral("statusBranch"));
    QTRY_VERIFY_WITH_TIMEOUT(branch->text().contains(QStringLiteral("topic")), 5000);
}

void AsyncReadsTest::anUntrackedFileDiffsWithoutWalkingTheTree() {
    QVERIFY(writeFile(QDir(m_repo).filePath(QStringLiteral("new.txt")),
                      QStringLiteral("alpha\nbeta")));
    RepoSession session;
    QVERIFY(session.open(m_repo));
    const FileDiff diff = session.workdirFileDiff(QStringLiteral("new.txt"));
    QCOMPARE(diff.kind, ChangeKind::Untracked);
    QCOMPARE(diff.added, 2);
    QCOMPARE(diff.hunks.size(), std::size_t{1});
    QCOMPARE(diff.hunks.front().lines.back().text, std::string("beta"));
    QVERIFY(diff.hunks.front().lines.back().noNewline);
    QCOMPARE(diff.newMode, 0100644);
}

namespace {

CommitModel* modelOf(MainWindow& window) {
    auto* view = window.findChild<CommitGraphView*>();
    return view ? qobject_cast<CommitModel*>(view->model()) : nullptr;
}

QString revParse(const QString& dir, const QString& revision) {
    return QString::fromStdString(
               runGit({"rev-parse", revision.toStdString()}, dir.toStdString()).out)
        .trimmed();
}

bool diffShows(const DiffView* view, const std::string& text) {
    for (const DiffHunk& hunk : view->document().diff.hunks) {
        for (const DiffLine& line : hunk.lines) {
            if (line.text == text) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

void AsyncReadsTest::commitPushAndPullKeepProcessingEvents() {
#ifdef Q_OS_WIN
    QSKIP("The hook fixture uses POSIX shell permissions.");
#else
    const QString remote = m_dir->filePath("remote");
    QVERIFY(git(m_repo, {"clone", "-q", "--bare", ".", remote}));
    QVERIFY(git(m_repo, {"remote", "add", "origin", remote}));
    QVERIFY(git(m_repo, {"add", "f.txt"}));
    for (const QString& hook : QStringList{"pre-commit", "pre-push", "post-merge"}) {
        QVERIFY(installWaitingHook(m_repo, hook));
    }
    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(m_repo));
    QTRY_VERIFY(allReady(window.loadingStateForDiagnostics()));
    auto* panel = window.findChild<WorkingTreePanel*>();
    QVERIFY(panel);
    QTRY_COMPARE(panel->stagedCount(), 1);
    auto* push = panel->findChild<QCheckBox*>("pushAfterCommit");
    QVERIFY(push);
    push->setChecked(true);
    panel->setCommitMessage("third");
    const auto oldHead = revParse(m_repo, "HEAD");
    emit panel->commitRequested(panel->commitMessage());
    QTRY_VERIFY(QFile::exists(m_repo + "/.git/pre-commit.waiting"));
    QCOMPARE(window.currentBranchName(), std::string("main"));
    QCOMPARE(revParse(m_repo, "HEAD"), oldHead);
    emit panel->commitRequested(panel->commitMessage());
    panel->setCommitMessage("next draft");
    QVERIFY(writeFile(m_repo + "/.git/pre-commit.ready", ""));
    QTRY_VERIFY(QFile::exists(m_repo + "/.git/pre-push.waiting"));
    QVERIFY(window.syncRunningForDiagnostics());
    const auto committed = revParse(m_repo, "HEAD");
    QVERIFY(committed != oldHead);
    QCOMPARE(revParse(m_repo, "HEAD~1"), oldHead);
    QCOMPARE(revParse(remote, "HEAD"), oldHead);
    QCOMPARE(panel->commitMessage(), QString("next draft"));
    QVERIFY(writeFile(m_repo + "/.git/pre-push.ready", ""));
    QTRY_VERIFY(!window.syncRunningForDiagnostics());
    QCOMPARE(revParse(remote, "HEAD"), committed);

    const QString other = m_dir->filePath("other");
    QVERIFY(git(m_repo, {"clone", "-q", remote, other}));
    QVERIFY(git(other, {"commit", "--allow-empty", "-qm", "fourth"}));
    QVERIFY(git(other, {"push", "-q", "origin", "main"}));
    window.commandPaletteForDiagnostics("Pull", true);
    QTRY_VERIFY(QFile::exists(m_repo + "/.git/post-merge.waiting"));
    QVERIFY(window.syncRunningForDiagnostics());
    QVERIFY(!QFile::exists(m_repo + "/.git/post-merge.expired"));
    QVERIFY(writeFile(m_repo + "/.git/post-merge.ready", ""));
    QTRY_VERIFY(!window.syncRunningForDiagnostics());
    QCOMPARE(revParse(m_repo, "HEAD"), revParse(remote, "HEAD"));
    QTRY_VERIFY(modelOf(window)->rowForCommit(revParse(remote, "HEAD")) >= 0);
#endif
}

void AsyncReadsTest::failedCommitDoesNotPushOrLoseTheDraft() {
#ifdef Q_OS_WIN
    QSKIP("The hook fixture uses POSIX shell permissions.");
#else
    const QString remote = m_dir->filePath("remote");
    QVERIFY(git(m_repo, {"clone", "-q", "--bare", ".", remote}));
    QVERIFY(git(m_repo, {"remote", "add", "origin", remote}));
    QVERIFY(git(m_repo, {"add", "f.txt"}));
    const auto reject = m_repo + "/.git/hooks/pre-commit";
    const auto pushHook = m_repo + "/.git/hooks/pre-push";
    QVERIFY(writeFile(reject, "#!/bin/sh\nexit 1\n"));
    const auto receive = remote + "/hooks/pre-receive";
    QVERIFY(writeFile(pushHook, "#!/bin/sh\ntouch .git/push-attempted\n"));
    QVERIFY(writeFile(receive, "#!/bin/sh\ntouch refused\nexit 1\n"));
    for (const auto& path : {reject, pushHook, receive}) {
        QVERIFY(QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }

    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(m_repo));
    QTRY_VERIFY(allReady(window.loadingStateForDiagnostics()));
    auto* panel = window.findChild<WorkingTreePanel*>();
    QVERIFY(panel);
    QTRY_COMPARE(panel->stagedCount(), 1);
    auto* push = panel->findChild<QCheckBox*>("pushAfterCommit");
    QVERIFY(push);
    push->setChecked(true);
    const auto before = revParse(m_repo, "HEAD");
    panel->setCommitMessage("try again");
    emit panel->commitRequested(panel->commitMessage());
    QTRY_VERIFY(window.notificationsForDiagnostics({}).join('\n').contains("Cannot commit"));
    QCOMPARE(panel->commitMessage(), QString("try again"));
    QCOMPARE(revParse(m_repo, "HEAD"), before);
    QVERIFY(!window.syncRunningForDiagnostics());
    QVERIFY(!QFile::exists(m_repo + "/.git/push-attempted"));

    QVERIFY(QFile::remove(reject));
    emit panel->commitRequested(panel->commitMessage());
    QTRY_VERIFY(window.notificationsForDiagnostics({}).join('\n').contains("push failed"));
    QVERIFY(QFile::exists(m_repo + "/.git/push-attempted"));
    QVERIFY(QFile::exists(remote + "/refused"));
    QVERIFY(revParse(m_repo, "HEAD") != before);
    QCOMPARE(revParse(remote, "HEAD"), before);
    QVERIFY(panel->commitMessage().isEmpty());
#endif
}

void AsyncReadsTest::aDropChecksThenMergesOnAWorker() {
    QVERIFY(git(m_repo, {"checkout", "-qb", "topic"}));
    QVERIFY(git(m_repo, {"commit", "-qam", "topic change"}));
    QVERIFY(git(m_repo, {"checkout", "-q", "main"}));
    QVERIFY(writeFile(m_repo + "/f.txt", "main change\n"));
    QVERIFY(git(m_repo, {"commit", "-qam", "main change"}));

    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(m_repo));
    QTRY_VERIFY(allReady(window.loadingStateForDiagnostics()));
    auto* graph = window.findChild<CommitGraphView*>();
    auto* editor = window.findChild<ConflictView*>();
    QVERIFY(graph && editor);
    graph->simulateBranchDrop("topic", "main");
    auto* panel = graph->findChild<GraphOperationPanel*>();
    QVERIFY(panel && !panel->isHidden());
    QPushButton* merge = nullptr;
    for (auto* button : panel->findChildren<QPushButton*>()) {
        if (button->text().startsWith("Merge ")) {
            merge = button;
        }
    }
    QVERIFY(merge && !merge->isEnabled());
    QTRY_VERIFY(merge->isEnabled());
    const auto labels = panel->findChildren<QLabel*>();
    QVERIFY(std::any_of(labels.begin(), labels.end(), [](const QLabel* label) {
        return label->text().contains("f.txt");
    }));

    merge->click();
    QVERIFY(graph->busy());
    emit graph->rebaseRequested("topic", "main");
    QTRY_VERIFY(!graph->busy());
    QTRY_COMPARE(editor->unresolvedRegionCount(), 1);
    QCOMPARE(editor->currentPath(), QStringLiteral("f.txt"));
    QCOMPARE(revParse(m_repo, "MERGE_HEAD"), revParse(m_repo, "topic"));
    QVERIFY(editor->setRegionChoice(0, "ours"));
    editor->reload();
    QTRY_VERIFY(editor->isEnabled());
    QCOMPARE(editor->assembledText(), QStringLiteral("main change\n"));

    QSignalSpy completed(editor, &ConflictView::mergeCompleted);
    QVERIFY(QMetaObject::invokeMethod(editor, "onSaveClicked"));
    QVERIFY(!editor->isEnabled());
    QTRY_COMPARE(editor->conflictCount(), 0);
    QVERIFY(editor->isEnabled());
    QVERIFY(QMetaObject::invokeMethod(editor, "completeMerge"));
    QVERIFY(!editor->isEnabled());
    QTRY_COMPARE(completed.size(), 1);
    QCOMPARE(revParse(m_repo, "HEAD^2"), revParse(m_repo, "topic"));
    QCOMPARE(runGit({"show", "HEAD:f.txt"}, m_repo.toStdString()).out, std::string("main change\n"));
}

void AsyncReadsTest::aRebaseRunsOnAWorker_data() {
    QTest::addColumn<bool>("interactive");
    QTest::newRow("switch tabs while rebasing") << false;
    QTest::newRow("interactive plan") << true;
}

void AsyncReadsTest::aRebaseRunsOnAWorker() {
    QFETCH(bool, interactive);
    QVERIFY(git(m_repo, {"checkout", "-qb", "topic"}));
    QVERIFY(git(m_repo, {"commit", "-qam", "topic change"}));
    QVERIFY(writeFile(m_repo + "/f.txt", "more\n"));
    QVERIFY(git(m_repo, {"commit", "-qam", "second topic change"}));
    QVERIFY(git(m_repo, {"checkout", "-q", "main"}));
    QVERIFY(writeFile(m_repo + "/g.txt", "main change\n"));
    QVERIFY(git(m_repo, {"add", "g.txt"}));
    QVERIFY(git(m_repo, {"commit", "-qm", "main change"}));
    const auto other = m_dir->filePath("other");
    QVERIFY(git(m_dir->path(), {"clone", "-q", m_repo, other}));
    const auto main = revParse(m_repo, "main");

    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(other));
    QTRY_VERIFY(allReady(window.loadingStateForDiagnostics()));
    QVERIFY(window.openRepository(m_repo));
    QTRY_VERIFY(allReady(window.loadingStateForDiagnostics()));
    auto* graph = window.findChild<CommitGraphView*>();
    QVERIFY(graph);
    DialogHandler dialogs;
    if (interactive) {
        emit graph->interactiveRebaseRequested("topic", "main");
        QCOMPARE(dialogs.editors, 0);
        QTRY_COMPARE(dialogs.editors, 1);
        QTRY_COMPARE(revParse(m_repo, "topic~2"), main);
    } else {
#ifndef Q_OS_WIN
        QVERIFY(installWaitingHook(m_repo, "pre-rebase"));
#endif
        emit graph->rebaseRequested("topic", "main");
        QVERIFY(graph->busy());
#ifndef Q_OS_WIN
        QTRY_VERIFY(QFile::exists(m_repo + "/.git/pre-rebase.waiting"));
        QCOMPARE(window.currentBranchName(), std::string("main"));
        QVERIFY(!QFile::exists(m_repo + "/.git/pre-rebase.expired"));
        QVERIFY(writeFile(m_repo + "/.git/pre-rebase.ready", ""));
#endif
    }
    window.tabsForDiagnostics("activate", {"0"});
    QTRY_COMPARE(revParse(m_repo, "topic~2"), main);
    QTRY_VERIFY(allReady(window.loadingStateForDiagnostics()));
    QCOMPARE(window.currentBranchName(), std::string("main"));
    QCOMPARE(revParse(other, "HEAD"), main);
    window.tabsForDiagnostics("activate", {"1"});
    QTRY_COMPARE(window.currentBranchName(), std::string("topic"));
    QTRY_VERIFY(!graph->busy());
}

void AsyncReadsTest::linkedWorktreeChangesArriveAfterTheSnapshot() {
    const auto other = m_dir->filePath("linked");
    QVERIFY(git(m_repo, {"worktree", "add", "-q", "--detach", other}));
    QVERIFY(writeFile(other + "/f.txt", "edit\n"));
    RepoSession session;
    QVERIFY(session.open(m_repo));
    QStringList events;
    connect(&session, &RepoSession::snapshotReady, this, [&] { events << "main"; });
    connect(&session, &RepoSession::linkedWorktreesReady, this, [&] { events << "linked"; });
    session.requestSnapshot();
    QTRY_COMPARE(events, QStringList({"main", "linked"}));
    const auto previous = session.snapshot();
    QVERIFY(previous);
    QCOMPARE(previous->linkedWip.size(), std::size_t{1});
    QCOMPARE(previous->linkedWip.front().unstaged, 1);
    QCOMPARE(session.worktreeWip().size(), std::size_t{2});

    QVERIFY(git(other, {"checkout", "--", "f.txt"}));
    events.clear();
    session.requestSnapshot();
    QTRY_COMPARE(events, QStringList({"main", "linked"}));
    QCOMPARE(session.worktreeWip().size(), std::size_t{1});
    QVERIFY(session.snapshot()->linkedWip.empty());
    QCOMPARE(previous->linkedWip.size(), std::size_t{1});
}

void AsyncReadsTest::binaryContentWaitsForFileView() {
    const QByteArray bytes("a\0b\0c", 5);
    QFile file(m_repo + "/f.txt");
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(file.write(bytes), bytes.size());
    file.close();
    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(m_repo));
    auto* diff = window.findChild<DiffView*>();
    QVERIFY(diff);
    QTRY_VERIFY(diff->document().diff.binary);
    QVERIFY(diff->document().contentDeferred);
    QVERIFY(diff->document().workingContent.empty());
    QSignalSpy requested(diff, &DiffView::contentRequested);
    diff->setFileView(true);
    QTRY_VERIFY(diff->document().hasWorking);
    QCOMPARE(requested.size(), 1);
    QCOMPARE(diff->document().workingContent, bytes.toStdString());
    auto* panel = window.findChild<WorkingTreePanel*>();
    QVERIFY(panel);
    emit panel->stageRequested({"f.txt"});
    QTRY_COMPARE(runGit({"show", ":f.txt"}, m_repo.toStdString()).out, bytes.toStdString());
}

void AsyncReadsTest::blameAndHistoryFollowTheSelectedFile() {
    QVERIFY(writeFile(m_repo + "/z.txt", "second path\n"));
    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(m_repo));
    auto* diff = window.findChild<DiffView*>();
    auto* panel = window.findChild<WorkingTreePanel*>();
    QVERIFY(diff && panel);
    QTRY_COMPARE(diff->document().path, QStringLiteral("f.txt"));
    window.showDiffPage();
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    QSignalSpy requests(diff, &DiffView::blameRequested);
    window.commandPaletteForDiagnostics("Toggle Blame", true);
    QTRY_VERIFY(diff->findChild<QLabel*>("blameUncommitted"));
    QCOMPARE(diff->findChild<QLabel*>("blameUncommitted")->text(), "Not committed");
    QCOMPARE(requests.size(), 1);
    diff->setBlameView(false);

    DialogHandler dialogs;
    const QString history = "File History of the Viewed File";
    window.commandPaletteForDiagnostics(history, true);
    QCOMPARE(dialogs.histories, 0);
    QTRY_COMPARE(dialogs.histories, 1);
    window.commandPaletteForDiagnostics(history, true);
    QVERIFY(panel->selectPath("z.txt", false));
    QTRY_COMPARE(diff->document().path, QStringLiteral("z.txt"));
    QVERIFY(QThreadPool::globalInstance()->waitForDone(5000));
    QCoreApplication::processEvents();
    QCOMPARE(dialogs.histories, 1);
}

void AsyncReadsTest::mouseHistoryFollowsBlameToTheCommitAndBack() {
    QVERIFY(writeFile(m_repo + "/a.txt", "selected first\n"));
    QVERIFY(writeFile(m_repo + "/f.txt", QString("prefix\n").repeated(80) + "one\ntwo\n"));
    QVERIFY(git(m_repo, {"add", "-A"}));
    QVERIFY(git(m_repo, {"commit", "-qm", "prepend lines"}));
    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(m_repo));
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* graph = window.findChild<CommitGraphView*>();
    auto* diff = window.findChild<DiffView*>();
    const auto base = revParse(m_repo, "HEAD~2");
    const auto tip = revParse(m_repo, "HEAD");
    QTRY_VERIFY(allReady(window.loadingStateForDiagnostics()));
    auto* model = modelOf(window);
    QTRY_VERIFY(model->rowForCommit(base) >= 0);
    window.selectCommitRow(model->rowForCommit(base));
    window.selectCommitRow(model->rowForCommit(tip));
    QTest::mouseClick(graph->viewport(), Qt::BackButton);
    QCOMPARE(graph->currentIndex().row(), model->rowForCommit(base));
    QTest::mouseClick(graph->viewport(), Qt::ForwardButton);
    QCOMPARE(graph->currentIndex().row(), model->rowForCommit(tip));
    QTRY_VERIFY(allReady(window.loadingStateForDiagnostics()) && diff->document().path == "a.txt");
    auto* panel = window.findChild<CommitDetailsPanel*>();
    QVERIFY(panel->selectPath("f.txt", false));
    window.showDiffPage();
    QTRY_VERIFY(diffShows(diff, "two"));
    diff->setBlameView(true);
    for (auto* pane : diff->findChildren<QTextBrowser*>()) {
        if (pane->isVisible()) {
            pane->verticalScrollBar()->setValue(pane->verticalScrollBar()->maximum());
        }
    }
    const auto scroll = diff->position().scroll;
    QVERIFY(scroll > 0);
    QTRY_COMPARE(diff->findChildren<QToolButton*>("blameCommit").size(), 3);
    for (auto* badge : diff->findChildren<QToolButton*>("blameCommit")) {
        if (badge->text() == base.left(8)) {
            QTest::mouseClick(badge, Qt::LeftButton);
            break;
        }
    }
    QVERIFY(graph->isVisible());
    QCOMPARE(graph->currentIndex().row(), model->rowForCommit(base));
    QTest::mouseClick(graph->viewport(), Qt::BackButton);
    QVERIFY(window.diffPageVisible() && diff->blameView());
    QCOMPARE(graph->currentIndex().row(), model->rowForCommit(tip));
    QTRY_VERIFY(allReady(window.loadingStateForDiagnostics()) && diffShows(diff, "two"));
    QTRY_COMPARE(diff->findChildren<QToolButton*>("blameCommit").size(), 3);
    QCOMPARE(diff->document().path, "f.txt");
    QCOMPARE(diff->position().scroll, scroll);
    QTest::mouseClick(diff, Qt::ForwardButton);
    QVERIFY(graph->isVisible());
    QCOMPARE(graph->currentIndex().row(), model->rowForCommit(base));
    QTest::mouseClick(graph->viewport(), Qt::BackButton);
    diff->setSplitView(true);
    QTest::mouseClick(diff, Qt::ForwardButton);
    QVERIFY(window.diffPageVisible() && diff->splitView());
}

void AsyncReadsTest::mouseHistoryRemembersTheFileAndTheIndexSide() {
    QVERIFY(git(m_repo, {"add", "f.txt"}));
    QVERIFY(writeFile(m_repo + "/f.txt", "working\n"));
    QVERIFY(writeFile(m_repo + "/z.txt", "another\n"));
    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(m_repo));
    auto* diff = window.findChild<DiffView*>();
    auto* panel = window.findChild<WorkingTreePanel*>();
    QTRY_VERIFY(allReady(window.loadingStateForDiagnostics()));
    QVERIFY(panel->selectPath("f.txt", true));
    window.showDiffPage();
    QVERIFY(panel->selectPath("f.txt", false));
    QVERIFY(panel->selectPath("z.txt", false));
    QTest::mouseClick(diff, Qt::BackButton);
    QTRY_VERIFY(diffShows(diff, "working"));
    QCOMPARE(diff->document().staging, DiffView::Staging::Stage);
    QTest::mouseClick(diff, Qt::BackButton);
    QTRY_COMPARE(diff->document().staging, DiffView::Staging::Unstage);
    QVERIFY(diffShows(diff, "dirty"));
    QTest::mouseClick(diff, Qt::ForwardButton);
    QTest::mouseClick(diff, Qt::ForwardButton);
    QTRY_COMPARE(diff->document().path, "z.txt");
    QVERIFY(diffShows(diff, "another"));
}

void AsyncReadsTest::commitDetailsShowTrailersAndLinkBothParents() {
    QVERIFY(git(m_repo, {"checkout", "-qb", "topic"}));
    QVERIFY(git(m_repo, {"commit", "-qam", "topic change"}));
    QVERIFY(git(m_repo, {"checkout", "-q", "main"}));
    const QString message = "Integrate topic\n\nBody <literal> & text\n\n"
                            "Co-authored-by: Alex <alex@example.com>\n"
                            "co-authored-by: Bob <bob@example.com>\nReviewed-by: Sam <sam@example.com>";
    QVERIFY(git(m_repo, {"merge", "--no-ff", "-qm", message, "topic"}));
    const auto head = revParse(m_repo, "HEAD");
    const auto first = revParse(m_repo, "HEAD^1");
    const auto second = revParse(m_repo, "HEAD^2");
    const auto tree = revParse(m_repo, "HEAD^{tree}");
    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(m_repo));
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* model = modelOf(window);
    QTRY_VERIFY(model->rowForCommit(head) >= 0);
    window.selectCommitRow(model->rowForCommit(head));
    auto* panel = window.findChild<CommitDetailsPanel*>();
    auto* metadata = panel->findChild<QTextBrowser*>("commitMetadata");
    auto* editor = panel->findChild<QPlainTextEdit*>("commitMessage");
    QVERIFY(metadata && editor);
    QTRY_VERIFY(metadata->isVisible() && metadata->toPlainText().contains(tree));
    const auto text = metadata->toPlainText();
    QVERIFY2(text.count("Co-author") == 2, qPrintable(text));
    QVERIFY(text.contains("Alex <alex@example.com>") && text.contains("Bob <bob@example.com>"));
    QVERIFY(text.contains("Reviewed-by") && text.contains("Sam <sam@example.com>"));
    QVERIFY(text.contains("Committer") && text.contains("Authored") && text.contains("Committed"));
    QVERIFY(text.contains(head));
    QVERIFY(text.contains(first) && text.contains(second));
    QCOMPARE(editor->toPlainText(), message + '\n');
    auto cursor = metadata->document()->find(second);
    cursor.setPosition(cursor.selectionStart() + 2);
    metadata->setTextCursor(cursor);
    metadata->ensureCursorVisible();
    QTest::mouseClick(metadata->viewport(), Qt::LeftButton, Qt::NoModifier,
                      metadata->cursorRect(cursor).center());
    auto* graph = window.findChild<CommitGraphView*>();
    QCOMPARE(graph->currentIndex().row(), model->rowForCommit(second));
    QTest::mouseClick(graph->viewport(), Qt::BackButton);
    QCOMPARE(graph->currentIndex().row(), model->rowForCommit(head));
}

void AsyncReadsTest::anEditMadeOutsideReachesTheOpenDiff() {
    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(m_repo));
    QTRY_VERIFY_WITH_TIMEOUT(allReady(window.loadingStateForDiagnostics()), 5000);
    auto* diff = window.findChild<DiffView*>();
    QVERIFY(diff);
    QTRY_VERIFY_WITH_TIMEOUT(diffShows(diff, "dirty"), 5000);

    auto* model = modelOf(window);
    QVERIFY(model);
    const auto generation = model->generation();
    // Saved by another program, in place: the watcher sees the content change, the
    // refresh keeps the file chosen and reads its diff again.
    QVERIFY(writeFile(QDir(m_repo).filePath(QStringLiteral("f.txt")),
                      QStringLiteral("edited elsewhere\n")));
    QTRY_VERIFY_WITH_TIMEOUT(diffShows(diff, "edited elsewhere"), 8000);
    QCOMPARE(model->generation(), generation);
    QCOMPARE(diff->document().path, QStringLiteral("f.txt"));
}

void AsyncReadsTest::aStashMadeOutsideReloadsTheGraph() {
    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(m_repo));
    QTRY_VERIFY_WITH_TIMEOUT(allReady(window.loadingStateForDiagnostics()), 5000);
    CommitModel* model = modelOf(window);
    QVERIFY(model);
    QTRY_VERIFY_WITH_TIMEOUT(model->rowForCommit(revParse(m_repo, QStringLiteral("HEAD"))) >= 0,
                             5000);

    QVERIFY(git(m_repo, {"stash", "push", "-q"}));
    const QString stash = revParse(m_repo, QStringLiteral("refs/stash"));
    QVERIFY(!stash.isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(model->rowForCommit(stash) >= 0, 8000);
    QTRY_COMPARE_WITH_TIMEOUT(model->wipRow(), -1, 5000);
}

void AsyncReadsTest::aStashMadeInTheWindowReloadsTheGraph() {
    MainWindow window;
    window.setHeadless(true);
    QVERIFY(window.openRepository(m_repo));
    CommitModel* model = modelOf(window);
    QVERIFY(model);
    QTRY_VERIFY_WITH_TIMEOUT(model->rowForCommit(revParse(m_repo, QStringLiteral("HEAD"))) >= 0,
                             5000);

    auto* panel = window.findChild<WorkingTreePanel*>();
    QVERIFY(panel);
    emit panel->stashAllRequested(QStringLiteral("from the window"));
    const QString stash = revParse(m_repo, QStringLiteral("refs/stash"));
    QVERIFY(!stash.isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(model->rowForCommit(stash) >= 0, 5000);
    // Drawn as a stash, not as a commit: its node and its label.
    QTRY_VERIFY_WITH_TIMEOUT(!model->isLoading(), 5000);
    const int row = model->rowForCommit(stash);
    QVERIFY(row >= 0);
    const GraphNode* node = model->graphNodeAt(row);
    QVERIFY(node);
    QVERIFY(!model->refsAt(row).empty());
    QCOMPARE(int(node->type), int(GraphNodeType::Stash));
    QVERIFY(model->refsAt(row).front().fullName.rfind("refs/stash", 0) == 0);
}

void AsyncReadsTest::aTabSwitchDoesNotKeepTheOtherTabsFile() {
    const QString other = QDir(m_dir->path()).filePath(QStringLiteral("other"));
    QVERIFY(QDir().mkpath(other));
    QVERIFY(git(other, {"init", "-q", "-b", "main"}));
    QVERIFY(writeFile(QDir(other).filePath(QStringLiteral("g.txt")), QStringLiteral("g\n")));
    QVERIFY(git(other, {"add", "-A"}));
    QVERIFY(git(other, {"commit", "-qm", "only"}));

    MainWindow window;
    window.setHeadless(true);
    QVERIFY(window.openRepository(m_repo));
    auto* diff = window.findChild<DiffView*>();
    QVERIFY(diff);
    QTRY_COMPARE_WITH_TIMEOUT(diff->document().path, QStringLiteral("f.txt"), 5000);

    QVERIFY(window.openRepository(other));
    QTRY_VERIFY_WITH_TIMEOUT(diff->document().path != QStringLiteral("f.txt"), 5000);
    QVERIFY(diff->document().diff.hunks.empty());

    window.tabsForDiagnostics(QStringLiteral("activate"), {QStringLiteral("0")});
    QTRY_COMPARE_WITH_TIMEOUT(diff->document().path, QStringLiteral("f.txt"), 5000);
    QVERIFY(diffShows(diff, "dirty"));
}

void AsyncReadsTest::unchangedGroupsKeepTheirSelection() {
    WorkingTreePanel panel;
    FileChange staged;
    staged.path = "one";
    staged.staged = true;
    FileChange unstaged;
    unstaged.path = "two";
    panel.setChanges({staged, unstaged});
    QVERIFY(panel.selectPath("two", false));
    auto* a = panel.findChild<QTreeView*>("stagedFiles");
    auto* b = panel.findChild<QTreeView*>("unstagedFiles");
    QVERIFY(a && b);
    QSignalSpy stagedResets(a->model(), &QAbstractItemModel::modelReset);
    QSignalSpy unstagedResets(b->model(), &QAbstractItemModel::modelReset);
    QSignalSpy selected(&panel, &WorkingTreePanel::fileSelected);
    panel.setChanges({staged, unstaged});
    QCOMPARE(stagedResets.size(), 0);
    QCOMPARE(unstagedResets.size(), 0);
    QCOMPARE(selected.size(), 1);
    QCOMPARE(selected.first().at(0).toString(), "two");
    staged.kind = ChangeKind::Deleted;
    panel.setChanges({staged, unstaged});
    QCOMPARE(stagedResets.size(), 1);
    QCOMPARE(unstagedResets.size(), 0);
    QVERIFY(b->selectionModel()->isSelected(b->currentIndex()));
    unstaged.staged = true;
    panel.setChanges({staged, unstaged});
    QCOMPARE(selected.last().at(0).toString(), "two");
    QVERIFY(selected.last().at(1).toBool());
    QVERIFY(a->selectionModel()->isSelected(a->currentIndex()));
}

void AsyncReadsTest::stagingMovesTheFileAtOnce() {
    QVERIFY(writeFile(QDir(m_repo).filePath(QStringLiteral("new.txt")), QStringLiteral("new\n")));
    MainWindow window;
    window.setHeadless(true);
    window.setAsyncReadsEnabled(true);
    QVERIFY(window.openRepository(m_repo));
    QTRY_VERIFY_WITH_TIMEOUT(allReady(window.loadingStateForDiagnostics()), 5000);
    auto* panel = window.findChild<WorkingTreePanel*>();
    QVERIFY(panel);
    QTRY_COMPARE_WITH_TIMEOUT(panel->unstagedCount(), 2, 5000);

    // On screen before git has written anything; the index catches up behind it.
    emit panel->stageRequested({QStringLiteral("f.txt"), QStringLiteral("new.txt")});
    QCOMPARE(panel->stagedCount(), 2);
    QCOMPARE(panel->unstagedCount(), 0);
    QTRY_COMPARE_WITH_TIMEOUT(
        QString::fromStdString(runGit({"diff", "--cached", "--name-only"}, m_repo.toStdString()).out)
            .trimmed(),
        QStringLiteral("f.txt\nnew.txt"), 5000);

    emit panel->unstageRequested({QStringLiteral("new.txt")});
    QCOMPARE(panel->stagedCount(), 1);
    QCOMPARE(panel->unstagedCount(), 1);
    QTRY_COMPARE_WITH_TIMEOUT(
        QString::fromStdString(runGit({"diff", "--cached", "--name-only"}, m_repo.toStdString()).out)
            .trimmed(),
        QStringLiteral("f.txt"), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(allReady(window.loadingStateForDiagnostics()), 5000);
    QCOMPARE(panel->stagedCount(), 1);
    QCOMPARE(panel->unstagedCount(), 1);
}

void AsyncReadsTest::thePanelStashesTheUnstagedFirst() {
    // f.txt is staged, g.txt has an unstaged change and new.txt is untracked.
    QVERIFY(writeFile(QDir(m_repo).filePath(QStringLiteral("g.txt")), QStringLiteral("g\n")));
    QVERIFY(git(m_repo, {"add", "g.txt"}));
    QVERIFY(git(m_repo, {"commit", "-qm", "g", "--", "g.txt"}));
    QVERIFY(git(m_repo, {"add", "f.txt"}));
    QVERIFY(writeFile(QDir(m_repo).filePath(QStringLiteral("g.txt")), QStringLiteral("g2\n")));
    QVERIFY(writeFile(QDir(m_repo).filePath(QStringLiteral("new.txt")), QStringLiteral("n\n")));
    const auto porcelain = [this] {
        return QString::fromStdString(
                   runGit({"status", "--porcelain", "--untracked-files=all"}, m_repo.toStdString()).out)
            .trimmed();
    };

    MainWindow window;
    window.setHeadless(true);
    QVERIFY(window.openRepository(m_repo));
    auto* panel = window.findChild<WorkingTreePanel*>();
    QVERIFY(panel);
    emit panel->stashAllRequested(QStringLiteral("unstaged"));
    QCOMPARE(porcelain(), QStringLiteral("M  f.txt"));
    QCOMPARE(panel->unstagedCount(), 0);
    QCOMPARE(panel->stagedCount(), 1);

    // Nothing unstaged left: the staged change is what goes.
    emit panel->stashAllRequested(QStringLiteral("staged"));
    QCOMPARE(porcelain(), QString());
    QCOMPARE(QString::fromStdString(runGit({"stash", "list", "--format=%s"}, m_repo.toStdString()).out)
                 .trimmed(),
             QStringLiteral("On main: staged\nOn main: unstaged"));
}

QTEST_MAIN(AsyncReadsTest)
#include "test_async_reads.moc"
