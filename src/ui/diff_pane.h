#pragma once

#include "core/types.h"
#include "ui/syntax_highlight.h"

#include <QTextBrowser>

namespace gk {

class DiffView;

class DiffPane : public QTextBrowser {
public:
    enum Side { Unified, Left, Right };

    struct Row {
        enum Type { Code, Filler, Header, Gap, Notice } type = Code;
        int hunk = -1;
        int line = -1;
        int oldLine = 0;
        int newLine = 0;
        int partner = -1;
        int hidden = 0;
        DiffLineKind kind = DiffLineKind::Context;
    };

    DiffPane(DiffView* view, Side side);
    void reset();
    void resetControls();
    void append(Row row, QString text = {});
    void finish();
    const QVector<Row>& rows() const { return m_rows; }

protected:
    void paintEvent(QPaintEvent* event) override;
    bool eventFilter(QObject* object, QEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;

private:
    void highlight(int first, int last);
    void paintGutter();
    void positionControls(int first, int last);
    QWidget* makeHeader(const Row& row);
    QWidget* makeBlameLabel(const BlameLine& blame);
    int top(const QTextBlock& block) const;
    int rowHeight(const QTextBlock& block) const;

    DiffView* m_view;
    Side m_side;
    QWidget* m_gutter;
    int m_numberWidth = 0;
    int m_blameWidth = 0;
    int m_signWidth = 0;
    QVector<Row> m_rows;
    QString m_text;
    QHash<int, QWidget*> m_controls;
    QVector<HighlightState> m_states;
    int m_first = -1;
    int m_last = -1;
};

} // namespace gk
