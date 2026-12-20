#pragma once

#include "core/types.h"

#include <QDialog>
#include <QString>

#include <vector>

class QLabel;
class QListWidget;

namespace gk {

class FileHistoryDialog : public QDialog {
    Q_OBJECT

public:
    FileHistoryDialog(const QString& path, QWidget* parent = nullptr);

    void append(const std::vector<FileHistoryEntry>& entries, bool done);
    QString selectedCommit() const;

private:
    QString m_path;
    QLabel* m_header = nullptr;
    QListWidget* m_list = nullptr;
};

} // namespace gk
