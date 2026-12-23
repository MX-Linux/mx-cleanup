// Copyright (C) 2026 MX Authors. License: GPL-3.0-or-later
#include "helperlib.h"
#include "cacheusage.h"

#include <QDir>
#include <QFile>
#include <QUuid>

#include <cerrno>
#include <ctime>
#include <filesystem>
#include <string_view>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace fs = std::filesystem;

QStringList cacheFindArgs(const QString &cachePath, bool remove, int days)
{
    // -delete implies -depth, so -prune cannot protect these subtrees.
    QStringList args {cachePath, "-mindepth", "1", "!", "-path", cachePath + "/thumbnails*",
                      "!", "-path", cachePath + "/paru/*", "!", "-path", cachePath + "/yay/*"};
    if (days > 0) {
        args << "-atime" << QString("+%1").arg(days) << "-mtime" << QString("+%1").arg(days);
    }
    args << "-type" << "f";
    args << (remove ? QStringList {"-delete"} : QStringList {"-printf", cacheUsageFormat});
    return args;
}

namespace
{
// Best effort: neither helper shares a lock with MX Cleanup. Look again
// immediately before moving a clone, since a scan can take some time.
bool buildActive(const QString &procRoot)
{
    const QDir proc(procRoot);
    if (!proc.isReadable()) {
        return true;
    }
    for (const auto &pid : proc.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Unsorted)) {
        if (!pid.toUInt()) {
            continue;
        }
        QFile comm(proc.filePath(pid + "/comm"));
        if (!comm.open(QIODevice::ReadOnly)) {
            continue; // Exited or hidden by procfs.
        }
        const auto name = comm.readLine().trimmed();
        if (name == "paru" || name == "yay" || name == "makepkg") {
            return true;
        }
        // makepkg is a bash script and may appear under its interpreter.
        if (name == "bash" || name == "sh") {
            QFile cmdline(proc.filePath(pid + "/cmdline"));
            if (cmdline.open(QIODevice::ReadOnly)) {
                for (const auto &arg : cmdline.read(4096).split('\0')) {
                    if (arg == "makepkg" || arg.endsWith("/makepkg")) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

struct statx metadata(const fs::path &path)
{
    struct statx st {};
    if (::statx(AT_FDCWD, path.c_str(), AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS | STATX_MNT_ID, &st) != 0) {
        throw fs::filesystem_error("statx", path, std::error_code(errno, std::generic_category()));
    }
    return st;
}

bool eligible(const fs::path &package, const struct statx &parent, time_t cutoff, bool detached, QByteArray *usage)
{
    // Never descend into mounted build inputs, including same-device bind mounts.
    const auto root = metadata(package);
    if (!S_ISDIR(root.stx_mode) || root.stx_mnt_id != parent.stx_mnt_id) {
        return false;
    }
    // Leave helper state and unrelated directories alone.
    if (!detached && !fs::is_directory(fs::symlink_status(package / ".git"))
        && !fs::is_regular_file(fs::symlink_status(package / "PKGBUILD"))) {
        return false;
    }
    for (const auto &entry : fs::recursive_directory_iterator(package)) {
        const auto st = metadata(entry.path());
        if (st.stx_mnt_id != parent.stx_mnt_id) {
            return false;
        }
        // Traversal itself can refresh directory atimes. Check leaf entries
        // only, without following symlinks or reading the contents of files.
        if (S_ISDIR(st.stx_mode)) {
            continue;
        }
        if ((!S_ISREG(st.stx_mode) && !S_ISLNK(st.stx_mode))
            || (cutoff && (st.stx_atime.tv_sec >= cutoff || st.stx_mtime.tv_sec >= cutoff))) {
            return false;
        }
        if (usage && S_ISREG(st.stx_mode)) {
            // Match find's %D:%i %n %k so links shared with ordinary cache
            // files count only when all links are selected.
            *usage += QByteArray::number(makedev(st.stx_dev_major, st.stx_dev_minor)) + ':'
                      + QByteArray::number(st.stx_ino) + ' ' + QByteArray::number(st.stx_nlink) + ' '
                      + QByteArray::number((st.stx_blocks + 1) / 2) + '\n';
        }
    }
    return true;
}

// A previous run may have been interrupted after the atomic rename.
bool isDetached(const std::string &name)
{
    constexpr std::string_view prefix = ".mx-cleanup-";
    return name.starts_with(prefix) && name.size() == prefix.size() + 32
           && name.find_first_not_of("0123456789abcdef", prefix.size()) == std::string::npos;
}

// Build trees (notably Go module caches) may contain read-only directories.
// Only change permissions on real directories after detaching the package.
void makeWritable(const fs::path &path)
{
    const auto st = metadata(path);
    if (!S_ISDIR(st.stx_mode) || (st.stx_mode & S_IRWXU) == S_IRWXU || st.stx_uid != geteuid()) {
        return;
    }
    const int fd = ::open(path.c_str(), O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        throw fs::filesystem_error("open", path, std::error_code(errno, std::generic_category()));
    }
    const int result = ::fchmod(fd, st.stx_mode | S_IRWXU);
    const int error = errno;
    ::close(fd);
    if (result != 0) {
        throw fs::filesystem_error("fchmod", path, std::error_code(error, std::generic_category()));
    }
}

void discard(fs::path path, bool detached)
{
    if (!detached) {
        // A timeout must not leave a partial .git at the path paru/yay reuse.
        const auto suffix = QUuid::createUuid().toString(QUuid::Id128).toStdString();
        const auto target = path.parent_path() / (".mx-cleanup-" + suffix);
        fs::rename(path, target);
        path = target;
    }
    makeWritable(path);
    for (const auto &child : fs::recursive_directory_iterator(path)) {
        if (fs::is_directory(child.symlink_status())) {
            makeWritable(child.path());
        }
    }
    fs::remove_all(path);
}
}

bool cleanAurCaches(const QString &cachePath, bool remove, int days, QByteArray &usage, const QString &procRoot)
{
    const fs::path cache(QFile::encodeName(cachePath).constData());
    // GNU find -atime +N and -mtime +N require N+1 complete 24-hour periods.
    const time_t cutoff = days ? std::time(nullptr) - (days + 1) * 86400LL : 0;
    bool ok = true;
    if (buildActive(procRoot)) {
        return true;
    }
    for (const auto &helper : {cache / "paru", cache / "yay"}) {
        try {
            const auto base = helper == cache / "paru" ? helper / "clone" : helper;
            if (!fs::is_directory(fs::symlink_status(cache)) || !fs::is_directory(fs::symlink_status(helper))
                || !fs::is_directory(fs::symlink_status(base))) {
                continue;
            }
            const auto parent = metadata(base);
            if (!(parent.stx_mask & STATX_MNT_ID)) {
                continue;
            }
            for (const auto &entry : fs::directory_iterator(base)) {
                const auto &path = entry.path();
                const auto name = path.filename().string();
                const bool detached = isDetached(name);
                if (name.starts_with('.') && !detached) {
                    continue;
                }
                QByteArray packageUsage;
                try {
                    if (!eligible(path, parent, detached ? 0 : cutoff, detached, remove ? nullptr : &packageUsage)) {
                        continue;
                    }
                } catch (const fs::filesystem_error &error) {
                    // An unreadable pkg/ or a disappearing build is not safe to delete.
                    if (error.code() != std::errc::permission_denied
                        && error.code() != std::errc::no_such_file_or_directory) {
                        printError(QString::fromLocal8Bit(error.what()));
                        ok = false;
                    }
                    continue;
                }
                if (!remove) {
                    usage += packageUsage;
                } else if (buildActive(procRoot)) {
                    return ok;
                } else {
                    try {
                        discard(path, detached);
                    } catch (const fs::filesystem_error &error) {
                        printError(QString::fromLocal8Bit(error.what()));
                        ok = false;
                    }
                }
            }
        } catch (const fs::filesystem_error &error) {
            printError(QString::fromLocal8Bit(error.what()));
            ok = false;
        }
    }
    return ok;
}
