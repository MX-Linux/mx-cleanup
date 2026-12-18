#pragma once

#include <QFile>
#include <QFileInfo>

// Unsuffixed names can also belong to a local administrator. Only adopt
// generated scripts or the single-line cron entry for the legacy script.
inline bool isGeneratedLegacySchedule(const QString &path, bool rebootEntry = false)
{
    const QFileInfo info(path);
    QFile file(path);
    if (info.isSymLink() || !info.isFile() || !file.open(QIODevice::ReadOnly)) {
        return false;
    }
    const auto header = file.read(4096);
    if (file.error() != QFileDevice::NoError) {
        return false;
    }
    if (rebootEntry) {
        return file.atEnd() && header.trimmed() == "@reboot root /usr/bin/mx-cleanup-script";
    }
    return header.split('\n').contains("# This file was created by MX Cleanup");
}
