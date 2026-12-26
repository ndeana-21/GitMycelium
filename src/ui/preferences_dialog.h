#pragma once

#include <QDialog>
#include <QKeySequence>
#include <QList>
#include <QString>
#include <QStringList>

#include <vector>

class QCheckBox;
class QComboBox;
class QKeySequenceEdit;
class QLabel;
class QLineEdit;
class QListWidget;
class QSpinBox;
class QTreeWidget;

namespace gk {

/// Git-backed values arrive together. Tool suggestions can arrive later.
struct GitPreferences {
    bool rerere = false;
    bool rerereAutoupdate = false;
    bool sign = false;
    QString signingKey;
    QString format;
    QString gpgProgram;
    QString diffTool;
    QString mergeTool;

    bool operator==(const GitPreferences&) const = default;
};

/// One bindable command in the Keymap page: what to call it, the sequence it ships
/// with, and the sequence it has now. The dialog edits `sequence`; the window turns
/// the difference back into an override.
struct KeymapRow {
    QString id;
    QString title;
    QString category;
    QKeySequence defaultSequence;
    QKeySequence sequence;
};

/// Settings that outlive one operation: which way the window looks and what it
/// does without asking. Values are read from `QSettings` when the dialog opens
/// and written back on accept; the window re-reads and applies them afterwards,
/// so `QSettings` stays the one source of truth. Repository-scoped pages are
/// disabled while no repository is open: a setting with no repository to key it
/// by would be a setting nobody can find again.
class PreferencesDialog : public QDialog {
    Q_OBJECT

public:
    PreferencesDialog(const QString& repositoryPath, const QStringList& remoteNames,
                      const QList<KeymapRow>& keymapRows = {},
                      const QStringList& reservedShortcuts = {}, QWidget* parent = nullptr);

    void setGitPreferences(const GitPreferences& preferences);
    GitPreferences gitPreferences() const;
    void setToolSuggestions(bool merge, const std::vector<QString>& names);

    /// The keymap rows with their edited sequences. The window compares each to its
    /// default and stores an override only where it differs.
    QList<KeymapRow> keymapRows() const { return m_keymapRows; }

    /// Validates the keymap before the dialog closes: a duplicate or a reserved
    /// combination is refused here, so a profile is never left with two commands
    /// fighting over one key. Public because it overrides a public slot.
    void accept() override;

    /// Reads the edited sequences and returns the first problem, or empty. Exposed
    /// so the check can be asserted without a modal dialog standing in the way.
    QString keymapProblem();

signals:
    void gitPreferencesRequested();
    void toolSuggestionsRequested();

private:
    QWidget* buildAppearancePage();
    QWidget* buildGraphPage();
    QWidget* buildConflictsPage();
    QWidget* buildRepositoryPage();
    QWidget* buildSigningPage();
    QWidget* buildToolsPage();
    QWidget* buildKeymapPage();
    void populateKeymap();
    void save();

    QString m_repositoryPath;
    QStringList m_remoteNames;
    QWidget* m_signingPage = nullptr;
    QWidget* m_toolsPage = nullptr;
    QLabel* m_toolStatus = nullptr;
    int m_pendingSuggestions = 2;

    QCheckBox* m_animateBox = nullptr;
    QCheckBox* m_foldMergedBox = nullptr;
    QCheckBox* m_mergedRemoteLabelsBox = nullptr;
    QCheckBox* m_avatarsBox = nullptr;
    QCheckBox* m_updateCheckBox = nullptr;
    QComboBox* m_themeBox = nullptr;
    QSpinBox* m_zoomBox = nullptr;
    QComboBox* m_dateFormatBox = nullptr;
    QCheckBox* m_preflightBox = nullptr;
    QCheckBox* m_rerereBox = nullptr;
    QCheckBox* m_rerereAutoupdateBox = nullptr;
    QCheckBox* m_autoFetchBox = nullptr;
    QCheckBox* m_autoFetchAllBox = nullptr;
    QListWidget* m_autoFetchRemotesList = nullptr;
    QCheckBox* m_submoduleBox = nullptr;
    QCheckBox* m_submoduleRemoteBox = nullptr;
    QCheckBox* m_signCommitBox = nullptr;
    QLineEdit* m_signingKeyEdit = nullptr;
    QComboBox* m_signingFormatBox = nullptr;
    QLineEdit* m_gpgProgramEdit = nullptr;
    QComboBox* m_diffToolBox = nullptr;
    QComboBox* m_mergeToolBox = nullptr;

    QList<KeymapRow> m_keymapRows;
    QStringList m_reservedShortcuts;
    QTreeWidget* m_keymapTree = nullptr;
    QList<QKeySequenceEdit*> m_keymapEditors;
};

} // namespace gk
