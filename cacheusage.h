#pragma once

#include <QHash>
#include <QString>

// GNU find prints device, inode, link count and allocated KiB. Cache
// deletion precedes the thumbnail scan, so the latter sees remaining links.
inline const QString cacheUsageFormat = QStringLiteral("%D:%i %n %k\\n");

inline quint64 reclaimableCacheKiB(const QString &output)
{
    QHash<QString, quint64> seen;
    quint64 total = 0;
    for (const auto line : QStringView(output).tokenize(u'\n')) {
        const auto fields = line.split(u' ');
        if (fields.size() != 3) {
            continue;
        }
        const auto links = fields[1].toULongLong();
        // Links outside the selection keep the allocation alive.
        if (links == 1 || (links > 1 && ++seen[fields[0].toString()] == links)) {
            total += fields[2].toULongLong();
        }
    }
    return total;
}
