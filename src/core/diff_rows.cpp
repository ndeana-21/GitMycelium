#include "core/diff_rows.h"

#include <algorithm>

namespace gk {

std::vector<DiffRow> alignedRows(const DiffHunk& hunk, std::size_t limit) {
    std::vector<DiffRow> rows;
    rows.reserve(std::min(hunk.lines.size(), limit));

    const std::vector<DiffLine>& lines = hunk.lines;
    std::size_t index = 0;
    while (index < lines.size() && rows.size() < limit) {
        if (lines[index].kind == DiffLineKind::Context) {
            DiffRow row;
            row.left = static_cast<int>(index);
            row.right = static_cast<int>(index);
            rows.push_back(row);
            ++index;
            continue;
        }

        // A block of removals followed by a block of additions is one edit seen from
        // both sides. Pair them by position; the excess lines stand alone.
        const std::size_t removedStart = index;
        while (index < lines.size() && lines[index].kind == DiffLineKind::Removed) {
            ++index;
        }
        const std::size_t addedStart = index;
        while (index < lines.size() && lines[index].kind == DiffLineKind::Added) {
            ++index;
        }
        const std::size_t removedCount = addedStart - removedStart;
        const std::size_t addedCount = index - addedStart;
        const auto count = std::min(std::max(removedCount, addedCount), limit - rows.size());
        for (std::size_t i = 0; i < count; ++i) {
            rows.push_back({i < removedCount ? static_cast<int>(removedStart + i) : -1,
                            i < addedCount ? static_cast<int>(addedStart + i) : -1});
        }
    }
    return rows;
}

} // namespace gk
