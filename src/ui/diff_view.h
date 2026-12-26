#pragma once

#include "core/types.h"

#include <QHash>
#include <QString>
#include <QVector>
#include <QWidget>

#include <string>

class QComboBox;
class QLabel;
class QSplitter;
class QStackedWidget;
class QTimer;
class QToolButton;

namespace gk {

class Skeleton;
class DiffMinimap;
class DiffPane;
class ElidedLabel;

class DiffView : public QWidget {
    Q_OBJECT

public:
    /// What a change can be moved between. A commit's diff has no side, and so
    /// offers no staging at all.
    enum class Staging { None, Stage, Unstage };

    struct Document {
        QString path;              ///< for the header; may carry a rename
        FileDiff diff;
        /// The file at the revision being viewed, when it exists there. For a
        /// staged working-tree diff this is the index's version.
        std::string revisionContent;
        bool hasRevision = false;
        std::string workingContent;
        bool hasWorking = false;
        bool contentDeferred = false;
        /// What the File View is showing: "HEAD", a short hash, "Index", "Working tree".
        QString contentLabel;
        Staging staging = Staging::None;
        /// True for the unstaged side of a working tree, where a change can also be
        /// thrown away. Discarding destroys content, so the caller confirms it.
        bool offerDiscard = false;
    };

    explicit DiffView(QWidget* parent = nullptr);

    void show(Document document);
    const Document& document() const { return m_document; }
    void setLoading(bool loading);
    bool loading() const;
    void clear();

    void refreshTheme();

    QString codec() const { return m_codec; }
    void setCodec(const QString& codec);
    enum class Mode { Unified, Split, File, Blame };
    struct Position {
        int scroll = 0;
        QHash<int, int> expanded;
    };
    Position position() const;
    void restorePosition(const Position& position);
    Mode mode() const { return m_mode; }
    void setMode(Mode mode);
    bool fileView() const { return m_mode == Mode::File; }
    bool splitView() const { return m_mode == Mode::Split; }
    bool blameView() const { return m_mode == Mode::Blame; }
    void setFileView(bool on) { setMode(on ? Mode::File : Mode::Unified); }
    void setSplitView(bool on) { setMode(on ? Mode::Split : Mode::Unified); }
    void setBlameView(bool on) { setMode(on ? Mode::Blame : Mode::Unified); }
    /// Supplies the blame for the file currently shown. The window fetches it, because
    /// the viewer holds no repository.
    void setBlame(std::vector<BlameLine> lines);
    bool wrapEnabled() const { return m_wrap; }
    void setWrap(bool on);
    /// Test seam: the number of rendered blocks on a split pane (0 = left, 1 = right).
    /// The two must agree, or a change would not line up with its counterpart.
    int splitPaneBlocks(int pane) const;
    bool minimapVisible() const;
    int minimapMarkCount() const;

    /// Reports a staging request as a click on a hunk's control would. Public so a
    /// test can drive what a mouse cannot be delivered to offscreen.
    void requestHunkStaging(int hunkIndex);
    void requestLineStaging(int hunkIndex, int lineIndex);
    void requestHunkDiscard(int hunkIndex);
    void requestLineDiscard(int hunkIndex, int lineIndex);

    /// Moves to the next or previous change, wrapping at the ends. These are what
    /// the arrows in the toolbar call, and they are public so the headless test can
    /// drive them: a click cannot be delivered to an offscreen window.
    void goToNextChange();
    void goToPreviousChange();
    int currentChange() const { return m_currentHunk; }
    int changeCount() const { return static_cast<int>(m_document.diff.hunks.size()); }

signals:
    void closeRequested();
    void modeChanged();
    void positionChanged();
    void documentShown();
    /// The user picked a codec. The caller remembers it: a project written in
    /// CP1251 is written in CP1251 in every file.
    void codecChosen(QString codec);
    /// The reader asked to move a hunk, or a set of its lines, between the index
    /// and the working tree. `lines` holds indices into the hunk's lines; empty
    /// means the whole hunk. `toIndex` is true for staging, false for unstaging.
    void changeStagedRequested(QString path, int hunkIndex, QVector<int> lines, bool toIndex);
    /// The reader asked to throw an unstaged change away. `lines` empty means the
    /// whole hunk. Separate from staging because it destroys the change — content
    /// the operation log cannot put back — and the window confirms it.
    void discardRequested(QString path, int hunkIndex, QVector<int> lines);
    /// Blame was switched on for the shown file; the window fetches it and calls
    /// setBlame(), because the viewer holds no repository.
    void blameRequested(QString path, int lineLimit);
    void contentRequested(QString path);
    void commitActivated(QString commit);
    /// The reader asked to open the shown file in the configured external diff tool.
    /// The window resolves which two revisions the viewer is showing.
    void externalDiffRequested(QString path);

protected:
    void resizeEvent(QResizeEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    /// The mode buttons drop their words when the pane is narrower than the bar
    /// with them, rather than holding the window wide.
    void fitToolbar();

    void buildUi();
    void rebuild();
    QString decodeBytes(const std::string& bytes) const;
    friend class DiffPane;
    static constexpr int kMaxLines = 5000;
    void renderChanges();
    void renderContent();
    void requestBlame();
    void toggleContext(int gap, int offset = -1);
    void gotoChange(int delta);
    void showMessage(const QString& text);
    void emitStaging(int hunkIndex, const QVector<int>& lines);
    void emitDiscard(int hunkIndex, const QVector<int>& lines);
    void showHunkMenu(DiffPane* pane, const QPoint& pos);
    /// Mirrors `source`'s vertical scroll onto the other split pane. Guarded so the
    /// two scrollbars do not drive each other forever.
    void syncScrollFrom(DiffPane* source);
    void alignSplitRows();
    void updateMinimap();
    void updateMinimapViewport();

    Document m_document;
    QString m_codec;
    Mode m_mode = Mode::Unified;
    bool m_wrap = false;
    bool m_syncingScroll = false;
    bool m_rebuilding = false;
    QHash<int, BlameLine> m_blameByLine;
    bool m_blameRequested = false;

    ElidedLabel* m_pathLabel = nullptr;
    QWidget* m_bar = nullptr;
    int m_fullBarWidth = 0;
    QComboBox* m_encoding = nullptr;
    QToolButton* m_close = nullptr;
    QToolButton* m_diffMode = nullptr;
    QToolButton* m_splitMode = nullptr;
    QToolButton* m_blameMode = nullptr;
    QToolButton* m_wrapMode = nullptr;
    QToolButton* m_fileMode = nullptr;
    QToolButton* m_external = nullptr;
    QToolButton* m_previous = nullptr;
    QToolButton* m_next = nullptr;
    QStackedWidget* m_pages = nullptr;
    Skeleton* m_skeleton = nullptr;
    QSplitter* m_splitter = nullptr;
    QTimer* m_alignment = nullptr;
    DiffMinimap* m_minimap = nullptr;
    DiffPane* m_text = nullptr;
    DiffPane* m_textLeft = nullptr;
    DiffPane* m_textRight = nullptr;

    QVector<int> m_hunkBlocks;
    int m_currentHunk = -1;
    QHash<int, int> m_expanded;
    int m_contentLines = 0;
};

} // namespace gk
