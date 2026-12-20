#pragma once

#include <QDragMoveEvent>

namespace gk {

inline QDragMoveEvent dragMove(QPoint position, Qt::DropActions actions, const QMimeData* data) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 12, 0)
    return QDragMoveEvent(QPointF(position), actions, data, Qt::LeftButton, Qt::NoModifier);
#else
    return QDragMoveEvent(position, actions, data, Qt::LeftButton, Qt::NoModifier);
#endif
}

} // namespace gk
