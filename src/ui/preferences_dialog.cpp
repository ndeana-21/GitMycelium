#include "ui/preferences_dialog.h"

#include "ui/settings_store.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QKeySequenceEdit>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QSpinBox>
#include <QTabWidget>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QVBoxLayout>

namespace gk {

PreferencesDialog::PreferencesDialog(const QString& repositoryPath, const QStringList& remoteNames,
                                     const QList<KeymapRow>& keymapRows,
                                     const QStringList& reservedShortcuts, QWidget* parent)
    : QDialog(parent),
      m_repositoryPath(repositoryPath),
      m_remoteNames(remoteNames),
      m_keymapRows(keymapRows),
      m_reservedShortcuts(reservedShortcuts) {
    setWindowTitle(QStringLiteral("Preferences"));
    setModal(true);
    resize(640, 560);

    auto* tabs = new QTabWidget(this);
    tabs->addTab(buildAppearancePage(), QStringLiteral("Appearance"));
    tabs->addTab(buildGraphPage(), QStringLiteral("Graph"));
    const int conflictsTab = tabs->addTab(buildConflictsPage(), QStringLiteral("Conflicts"));
    const int repositoryTab = tabs->addTab(buildRepositoryPage(), QStringLiteral("Repository"));
    m_signingPage = buildSigningPage();
    m_toolsPage = buildToolsPage();
    const int signingTab = tabs->addTab(m_signingPage, QStringLiteral("Git"));
    const int toolsTab = tabs->addTab(m_toolsPage, QStringLiteral("Tools"));
    const int keymapTab = tabs->addTab(buildKeymapPage(), QStringLiteral("Keymap"));

    m_signingPage->setEnabled(false);
    m_toolsPage->setEnabled(false);
    connect(tabs, &QTabWidget::currentChanged, this, [=, this](int index) {
        if (index == keymapTab && m_keymapEditors.isEmpty()) {
            populateKeymap();
        }
        if (index == conflictsTab || index == signingTab || index == toolsTab) {
            emit gitPreferencesRequested();
        }
        if (index == toolsTab) {
            emit toolSuggestionsRequested();
        }
    });

    if (m_repositoryPath.isEmpty()) {
        for (const int index : {conflictsTab, repositoryTab, signingTab, toolsTab}) {
            tabs->setTabEnabled(index, false);
            tabs->setTabToolTip(index, QStringLiteral("Open a repository to change these"));
        }
    }

    auto* buttons =
        new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    auto* layout = new QVBoxLayout(this);
    layout->addWidget(tabs, 1);
    layout->addWidget(buttons);

    connect(this, &QDialog::accepted, this, &PreferencesDialog::save);
}

QWidget* PreferencesDialog::buildAppearancePage() {
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    auto* note = new QLabel(
        QStringLiteral("The theme and the text size apply as soon as you press OK."), page);
    note->setWordWrap(true);
    note->setEnabled(false);
    layout->addWidget(note);

    auto* form = new QFormLayout;
    m_themeBox = new QComboBox(page);
    m_themeBox->setObjectName(QStringLiteral("theme"));
    m_themeBox->addItem(QStringLiteral("Dark"), QStringLiteral("dark"));
    m_themeBox->addItem(QStringLiteral("Light"), QStringLiteral("light"));
    const QString theme =
        SettingsStore().stringValue(SettingsStore::globalKey(QStringLiteral("theme")),
                                    QStringLiteral("dark"));
    m_themeBox->setCurrentIndex(theme.compare(QStringLiteral("light"), Qt::CaseInsensitive) == 0
                                    ? 1
                                    : 0);
    form->addRow(QStringLiteral("Theme"), m_themeBox);

    m_zoomBox = new QSpinBox(page);
    m_zoomBox->setObjectName(QStringLiteral("zoom"));
    m_zoomBox->setRange(50, 250);
    m_zoomBox->setSingleStep(10);
    m_zoomBox->setSuffix(QStringLiteral("%"));
    m_zoomBox->setValue(
        SettingsStore().intValue(SettingsStore::globalKey(QStringLiteral("zoom")), 100));
    form->addRow(QStringLiteral("Text size"), m_zoomBox);

    m_dateFormatBox = new QComboBox(page);
    m_dateFormatBox->setObjectName(QStringLiteral("dateFormat"));
    m_dateFormatBox->addItem(QStringLiteral("ISO (2026-01-31 14:05)"), QStringLiteral("iso"));
    m_dateFormatBox->addItem(QStringLiteral("European (31.01.2026 14:05)"),
                             QStringLiteral("european"));
    m_dateFormatBox->addItem(QStringLiteral("US (01/31/2026 2:05 PM)"), QStringLiteral("us"));
    m_dateFormatBox->addItem(QStringLiteral("Relative (3 h ago)"), QStringLiteral("relative"));
    const QString dateFormat =
        SettingsStore().stringValue(SettingsStore::globalKey(QStringLiteral("commit-date-format")),
                                    QStringLiteral("iso"));
    const int dateIndex = m_dateFormatBox->findData(dateFormat);
    m_dateFormatBox->setCurrentIndex(dateIndex >= 0 ? dateIndex : 0);
    form->addRow(QStringLiteral("Date format"), m_dateFormatBox);

    m_updateCheckBox = new QCheckBox(QStringLiteral("Check for updates when GitMycelium starts"), page);
    m_updateCheckBox->setObjectName(QStringLiteral("updateCheck"));
    m_updateCheckBox->setToolTip(QStringLiteral(
        "At most once a day, asks the GitHub release page for a newer build. Nothing is "
        "downloaded until you choose to install it."));
    m_updateCheckBox->setChecked(
        SettingsStore().boolValue(SettingsStore::globalKey(QStringLiteral("updates/check")), true));
    form->addRow(QStringLiteral("Updates"), m_updateCheckBox);
    layout->addLayout(form);
    layout->addStretch(1);
    return page;
}

QWidget* PreferencesDialog::buildGraphPage() {
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    m_animateBox = new QCheckBox(QStringLiteral("Animate the commit graph"), page);
    m_animateBox->setObjectName(QStringLiteral("animateGraph"));
    m_animateBox->setToolTip(
        QStringLiteral("Morph rows when the graph changes. Off keeps every frame still."));
    m_animateBox->setChecked(
        SettingsStore().boolValue(SettingsStore::globalKey(QStringLiteral("graph/animate")), true));
    layout->addWidget(m_animateBox);

    m_foldMergedBox =
        new QCheckBox(QStringLiteral("Hide the commits of merged branches"), page);
    m_foldMergedBox->setObjectName(QStringLiteral("foldMergedBranches"));
    m_foldMergedBox->setToolTip(QStringLiteral(
        "A branch merged into the main branch that is gone, or only left on a remote, "
        "shows as its merge commit alone."));
    m_foldMergedBox->setChecked(!SettingsStore().boolValue(
        SettingsStore::globalKey(QStringLiteral("showMergedCommits")), true));
    layout->addWidget(m_foldMergedBox);

    m_mergedRemoteLabelsBox =
        new QCheckBox(QStringLiteral("Label remote branches already on the main line"), page);
    m_mergedRemoteLabelsBox->setObjectName(QStringLiteral("mergedRemoteLabels"));
    m_mergedRemoteLabelsBox->setToolTip(QStringLiteral(
        "Off: a remote branch whose tip is a commit of the main branch carries no label."));
    m_mergedRemoteLabelsBox->setChecked(SettingsStore().boolValue(
        SettingsStore::globalKey(QStringLiteral("showMergedRemotes")), false));
    layout->addWidget(m_mergedRemoteLabelsBox);

    m_avatarsBox = new QCheckBox(QStringLiteral("Show authors' pictures"), page);
    m_avatarsBox->setObjectName(QStringLiteral("avatars"));
    m_avatarsBox->setToolTip(QStringLiteral(
        "From GitHub for a GitHub no-reply address, otherwise from Gravatar, which is sent "
        "a SHA-256 hash of the author's email. Off: initials."));
    m_avatarsBox->setChecked(
        SettingsStore().boolValue(SettingsStore::globalKey(QStringLiteral("avatars")), true));
    layout->addWidget(m_avatarsBox);
    layout->addStretch(1);
    return page;
}

QWidget* PreferencesDialog::buildConflictsPage() {
    const SettingsStore store(m_repositoryPath);
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    m_preflightBox = new QCheckBox(QStringLiteral("Check for conflicts before merging"), page);
    m_preflightBox->setObjectName(QStringLiteral("preflight"));
    m_preflightBox->setToolTip(QStringLiteral(
        "Predict a merge with git merge-tree and warn before the working tree is touched."));
    m_preflightBox->setChecked(store.boolValue(store.repositoryKey(QStringLiteral("preflight"))));
    layout->addWidget(m_preflightBox);

    layout->addSpacing(8);
    m_rerereBox = new QCheckBox(QStringLiteral("Remember conflict resolutions (rerere)"), page);
    m_rerereBox->setObjectName(QStringLiteral("rerereEnabled"));
    m_rerereBox->setEnabled(false);
    layout->addWidget(m_rerereBox);

    m_rerereAutoupdateBox = new QCheckBox(QStringLiteral("  …and stage them automatically"), page);
    m_rerereAutoupdateBox->setObjectName(QStringLiteral("rerereAutoupdate"));
    m_rerereAutoupdateBox->setEnabled(false);
    layout->addWidget(m_rerereAutoupdateBox);
    connect(m_rerereBox, &QCheckBox::toggled, m_rerereAutoupdateBox, &QWidget::setEnabled);

    layout->addStretch(1);
    return page;
}

QWidget* PreferencesDialog::buildRepositoryPage() {
    const SettingsStore store(m_repositoryPath);
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    auto* fetchBox = new QGroupBox(QStringLiteral("Auto-fetch"), page);
    auto* fetchLayout = new QVBoxLayout(fetchBox);
    m_autoFetchBox = new QCheckBox(QStringLiteral("Fetch every 5 minutes"), fetchBox);
    m_autoFetchBox->setObjectName(QStringLiteral("autoFetchEnabled"));
    const QString fetchKey = store.repositoryKey(QStringLiteral("autofetch"));
    m_autoFetchBox->setChecked(store.boolValue(fetchKey + QStringLiteral("/enabled")));
    fetchLayout->addWidget(m_autoFetchBox);

    const QStringList watched = store.listValue(fetchKey + QStringLiteral("/remotes"));
    const bool watchAll = watched.isEmpty();
    m_autoFetchAllBox = new QCheckBox(QStringLiteral("Watch every remote"), fetchBox);
    m_autoFetchAllBox->setObjectName(QStringLiteral("autoFetchAll"));
    m_autoFetchAllBox->setChecked(watchAll);
    fetchLayout->addWidget(m_autoFetchAllBox);

    m_autoFetchRemotesList = new QListWidget(fetchBox);
    m_autoFetchRemotesList->setObjectName(QStringLiteral("autoFetchRemotes"));
    for (const QString& remote : m_remoteNames) {
        auto* item = new QListWidgetItem(remote, m_autoFetchRemotesList);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(watchAll || watched.contains(remote) ? Qt::Checked : Qt::Unchecked);
    }
    m_autoFetchRemotesList->setEnabled(!watchAll && !m_remoteNames.isEmpty());
    fetchLayout->addWidget(m_autoFetchRemotesList);
    if (m_remoteNames.isEmpty()) {
        auto* none = new QLabel(QStringLiteral("No remotes are configured."), fetchBox);
        none->setEnabled(false);
        fetchLayout->addWidget(none);
    }
    layout->addWidget(fetchBox);

    auto* submoduleBox = new QGroupBox(QStringLiteral("Submodules"), page);
    auto* submoduleLayout = new QVBoxLayout(submoduleBox);
    m_submoduleBox = new QCheckBox(
        QStringLiteral("Update after fetch, checkout or a finished merge"), submoduleBox);
    m_submoduleBox->setObjectName(QStringLiteral("submoduleAutoupdate"));
    const QString submoduleKey = store.repositoryKey(QStringLiteral("submodules"));
    m_submoduleBox->setChecked(store.boolValue(submoduleKey + QStringLiteral("/enabled")));
    submoduleLayout->addWidget(m_submoduleBox);
    m_submoduleRemoteBox =
        new QCheckBox(QStringLiteral("  …tracking the submodule's remote branch"), submoduleBox);
    m_submoduleRemoteBox->setObjectName(QStringLiteral("submoduleAutoupdateRemote"));
    m_submoduleRemoteBox->setChecked(store.boolValue(submoduleKey + QStringLiteral("/remote")));
    submoduleLayout->addWidget(m_submoduleRemoteBox);
    layout->addWidget(submoduleBox);

    connect(m_autoFetchAllBox, &QCheckBox::toggled, this, [this](bool all) {
        m_autoFetchRemotesList->setEnabled(!all && !m_remoteNames.isEmpty());
    });
    connect(m_submoduleBox, &QCheckBox::toggled, this,
            [this](bool on) { m_submoduleRemoteBox->setEnabled(on); });
    m_submoduleRemoteBox->setEnabled(m_submoduleBox->isChecked());

    layout->addStretch(1);
    return page;
}

QWidget* PreferencesDialog::buildSigningPage() {
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    auto* note = new QLabel(
        QStringLiteral("These live in this repository's git config. Signing runs through "
                       "git, so your gpg or ssh setup, key and agent are what apply."),
        page);
    note->setWordWrap(true);
    note->setEnabled(false);
    layout->addWidget(note);

    m_signCommitBox = new QCheckBox(QStringLiteral("Sign commits by default"), page);
    m_signCommitBox->setObjectName(QStringLiteral("signCommits"));
    layout->addWidget(m_signCommitBox);

    auto* form = new QFormLayout;

    m_signingKeyEdit = new QLineEdit(page);
    m_signingKeyEdit->setObjectName(QStringLiteral("signingKey"));
    m_signingKeyEdit->setPlaceholderText(QStringLiteral("key id, fingerprint or key file"));
    form->addRow(QStringLiteral("Signing key (user.signingkey)"), m_signingKeyEdit);

    m_signingFormatBox = new QComboBox(page);
    m_signingFormatBox->setObjectName(QStringLiteral("signingFormat"));
    m_signingFormatBox->addItem(QStringLiteral("git default"), QString());
    m_signingFormatBox->addItem(QStringLiteral("OpenPGP"), QStringLiteral("openpgp"));
    m_signingFormatBox->addItem(QStringLiteral("SSH"), QStringLiteral("ssh"));
    form->addRow(QStringLiteral("Format (gpg.format)"), m_signingFormatBox);

    m_gpgProgramEdit = new QLineEdit(page);
    m_gpgProgramEdit->setObjectName(QStringLiteral("gpgProgram"));
    m_gpgProgramEdit->setPlaceholderText(QStringLiteral("gpg"));
    form->addRow(QStringLiteral("GPG program (gpg.program)"), m_gpgProgramEdit);

    layout->addLayout(form);
    layout->addStretch(1);
    return page;
}

QWidget* PreferencesDialog::buildToolsPage() {
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    auto* note = new QLabel(
        QStringLiteral("The tool must be installed and on your PATH; git invokes it. The "
                       "choice is written into this repository's git config. Leave it on "
                       "\"git default\" to let git pick."),
        page);
    note->setWordWrap(true);
    note->setEnabled(false);
    layout->addWidget(note);

    auto* form = new QFormLayout;

    m_diffToolBox = new QComboBox(page);
    m_diffToolBox->setObjectName(QStringLiteral("diffTool"));
    m_diffToolBox->setEditable(true);
    m_diffToolBox->addItem(QStringLiteral("git default"), QString());
    form->addRow(QStringLiteral("Diff tool (diff.tool)"), m_diffToolBox);

    m_mergeToolBox = new QComboBox(page);
    m_mergeToolBox->setObjectName(QStringLiteral("mergeTool"));
    m_mergeToolBox->setEditable(true);
    m_mergeToolBox->addItem(QStringLiteral("git default"), QString());
    form->addRow(QStringLiteral("Merge tool (merge.tool)"), m_mergeToolBox);

    layout->addLayout(form);
    m_toolStatus = new QLabel(QStringLiteral("Looking for available tools…"), page);
    m_toolStatus->setEnabled(false);
    layout->addWidget(m_toolStatus);
    layout->addStretch(1);
    return page;
}

void PreferencesDialog::setGitPreferences(const GitPreferences& preferences) {
    m_rerereBox->setChecked(preferences.rerere);
    m_rerereBox->setEnabled(true);
    m_rerereAutoupdateBox->setChecked(preferences.rerereAutoupdate);
    m_signCommitBox->setChecked(preferences.sign);
    m_signingKeyEdit->setText(preferences.signingKey);
    if (m_signingFormatBox->findData(preferences.format) < 0) {
        m_signingFormatBox->addItem(preferences.format, preferences.format);
    }
    m_signingFormatBox->setCurrentIndex(m_signingFormatBox->findData(preferences.format));
    m_gpgProgramEdit->setText(preferences.gpgProgram);
    if (!preferences.diffTool.isEmpty()) {
        m_diffToolBox->setCurrentText(preferences.diffTool);
    }
    if (!preferences.mergeTool.isEmpty()) {
        m_mergeToolBox->setCurrentText(preferences.mergeTool);
    }
    m_signingPage->setEnabled(true);
    m_toolsPage->setEnabled(true);
}

GitPreferences PreferencesDialog::gitPreferences() const {
    const auto tool = [](const QComboBox* box) {
        const QString text = box->currentText().trimmed();
        return text == QStringLiteral("git default") ? QString() : text;
    };
    GitPreferences values;
    values.rerere = m_rerereBox->isChecked();
    values.rerereAutoupdate = m_rerereAutoupdateBox->isChecked();
    values.sign = m_signCommitBox->isChecked();
    values.signingKey = m_signingKeyEdit->text().trimmed();
    values.format = m_signingFormatBox->currentData().toString();
    values.gpgProgram = m_gpgProgramEdit->text().trimmed();
    values.diffTool = tool(m_diffToolBox);
    values.mergeTool = tool(m_mergeToolBox);
    return values;
}

void PreferencesDialog::setToolSuggestions(bool merge, const std::vector<QString>& names) {
    // Append only: the user may have started typing while git was looking for tools.
    QComboBox* box = merge ? m_mergeToolBox : m_diffToolBox;
    for (const QString& name : names) {
        box->addItem(name, name);
    }
    if (--m_pendingSuggestions == 0) {
        m_toolStatus->hide();
    }
}

QWidget* PreferencesDialog::buildKeymapPage() {
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    auto* note = new QLabel(
        QStringLiteral("Click a shortcut and press a new combination. An empty field restores the "
                       "command's default; changes apply when you press OK."),
        page);
    note->setWordWrap(true);
    note->setEnabled(false);
    layout->addWidget(note);

    m_keymapTree = new QTreeWidget(page);
    m_keymapTree->setColumnCount(2);
    m_keymapTree->setHeaderLabels({QStringLiteral("Command"), QStringLiteral("Shortcut")});
    m_keymapTree->setRootIsDecorated(false);
    m_keymapTree->setUniformRowHeights(true);
    m_keymapTree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_keymapTree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    layout->addWidget(m_keymapTree, 1);
    return page;
}

void PreferencesDialog::populateKeymap() {
    for (const KeymapRow& row : m_keymapRows) {
        auto* item = new QTreeWidgetItem(m_keymapTree);
        item->setText(0, row.category.isEmpty()
                             ? row.title
                             : QStringLiteral("%1: %2").arg(row.category, row.title));
        item->setData(0, Qt::UserRole, row.id);
        auto* edit = new QKeySequenceEdit(row.sequence, m_keymapTree);
        edit->setObjectName(row.id);
        edit->setClearButtonEnabled(true);
        m_keymapTree->setItemWidget(item, 1, edit);
        m_keymapEditors.append(edit);
    }
}

QString PreferencesDialog::keymapProblem() {
    for (int i = 0; i < m_keymapRows.size() && i < m_keymapEditors.size(); ++i) {
        m_keymapRows[i].sequence = m_keymapEditors.at(i)->keySequence();
    }
    for (int i = 0; i < m_keymapRows.size(); ++i) {
        const QKeySequence sequence = m_keymapRows.at(i).sequence;
        if (sequence.isEmpty()) {
            continue;
        }
        const QString text = sequence.toString(QKeySequence::PortableText);
        if (m_reservedShortcuts.contains(text)) {
            return QStringLiteral("%1 is used by the window itself.").arg(text);
        }
        for (int j = i + 1; j < m_keymapRows.size(); ++j) {
            if (m_keymapRows.at(j).sequence.toString(QKeySequence::PortableText) == text) {
                return QStringLiteral("%1 is already bound to \"%2\".")
                    .arg(text, m_keymapRows.at(j).title);
            }
        }
    }
    return {};
}

void PreferencesDialog::accept() {
    // Refuse a clash before anything is written: the dialog staying open is the only
    // way to tell the reader which pair collides.
    const QString problem = keymapProblem();
    if (!problem.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Cannot save shortcuts"), problem);
        return;
    }
    QDialog::accept();
}

void PreferencesDialog::save() {
    SettingsStore store(m_repositoryPath);
    store.setBool(SettingsStore::globalKey(QStringLiteral("graph/animate")),
                  m_animateBox->isChecked());
    store.setBool(SettingsStore::globalKey(QStringLiteral("showMergedCommits")),
                  !m_foldMergedBox->isChecked());
    store.setBool(SettingsStore::globalKey(QStringLiteral("showMergedRemotes")),
                  m_mergedRemoteLabelsBox->isChecked());
    store.setBool(SettingsStore::globalKey(QStringLiteral("avatars")), m_avatarsBox->isChecked());
    store.setString(SettingsStore::globalKey(QStringLiteral("theme")),
                    m_themeBox->currentData().toString());
    store.setInt(SettingsStore::globalKey(QStringLiteral("zoom")), m_zoomBox->value());
    store.setString(SettingsStore::globalKey(QStringLiteral("commit-date-format")),
                    m_dateFormatBox->currentData().toString());
    store.setBool(SettingsStore::globalKey(QStringLiteral("updates/check")),
                  m_updateCheckBox->isChecked());
    if (m_repositoryPath.isEmpty()) {
        return;
    }

    store.setBool(store.repositoryKey(QStringLiteral("preflight")), m_preflightBox->isChecked());

    store.setBool(store.repositoryKey(QStringLiteral("autofetch")) + QStringLiteral("/enabled"),
                  m_autoFetchBox->isChecked());
    // Empty means "every remote", which is what the menu already stores when the
    // reader names all of them; keep the two spellings the same value.
    QStringList chosen;
    if (!m_autoFetchAllBox->isChecked()) {
        for (int i = 0; i < m_autoFetchRemotesList->count(); ++i) {
            QListWidgetItem* item = m_autoFetchRemotesList->item(i);
            if (item->checkState() == Qt::Checked) {
                chosen << item->text();
            }
        }
    }
    store.setList(store.repositoryKey(QStringLiteral("autofetch")) + QStringLiteral("/remotes"),
                  chosen);

    store.setBool(store.repositoryKey(QStringLiteral("submodules")) + QStringLiteral("/enabled"),
                  m_submoduleBox->isChecked());
    store.setBool(store.repositoryKey(QStringLiteral("submodules")) + QStringLiteral("/remote"),
                  m_submoduleRemoteBox->isChecked());
    store.sync();
}

} // namespace gk
