/**********************************************************************
 *  helper.cpp
 **********************************************************************
 * Copyright (C) 2026-2026 MX Authors
 *
 * Authors: Adrian
 *          MX Linux <http://mxlinux.org>
 *          OpenAI Codex
 *
 * This is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this package. If not, see <http://www.gnu.org/licenses/>.
 **********************************************************************/

// Privileged helper for mx-cleanup, run via pkexec. It only accepts a
// fixed set of named actions with validated arguments, never arbitrary
// commands, so a cached polkit authorization (auth_admin_keep) cannot
// be abused to run arbitrary code as root.

#include <algorithm>
#include <cerrno>
#include <cstdio>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>

#include "helperlib.h"
#include "helperdeadline.h"
#include "packagemanager.h"
#include "cacheusage.h"
#include "legacyschedule.h"
#include "usernameutils.h"

namespace
{
struct ProcessResult
{
    bool started = false;
    int exitCode = 1;
    QProcess::ExitStatus exitStatus = QProcess::NormalExit;
    QByteArray standardOutput;
    QByteArray standardError;
};

[[nodiscard]] QString resolveBinary(const QStringList &candidates)
{
    for (const QString &candidate : candidates) {
        const QFileInfo info(candidate);
        if (info.exists() && info.isExecutable()) {
            return candidate;
        }
    }
    return {};
}

[[nodiscard]] QString aptGetBinary()
{
    return resolveBinary({"/usr/bin/apt-get"});
}

[[nodiscard]] QString pacmanBinary()
{
    return resolveBinary({"/usr/bin/pacman"});
}

[[nodiscard]] QString findBinary()
{
    return resolveBinary({"/usr/bin/find", "/bin/find"});
}

[[nodiscard]] QString duBinary()
{
    return resolveBinary({"/usr/bin/du", "/bin/du"});
}

[[nodiscard]] QString pgrepBinary()
{
    return resolveBinary({"/usr/bin/pgrep", "/bin/pgrep"});
}

[[nodiscard]] QString runuserBinary()
{
    return resolveBinary({"/usr/sbin/runuser", "/sbin/runuser", "/usr/bin/runuser"});
}

[[nodiscard]] QString flatpakBinary()
{
    return resolveBinary({"/usr/bin/flatpak", "/bin/flatpak"});
}

[[nodiscard]] ProcessResult runProcess(const QString &program, const QStringList &args,
                                       const QByteArray &input = {},
                                       const QProcessEnvironment &environment = {})
{
    ProcessResult result;

    QProcess process;
    if (!environment.isEmpty()) {
        process.setProcessEnvironment(environment);
    }
    process.start(program, args, input.isEmpty() ? QIODevice::ReadOnly : QIODevice::ReadWrite);
    if (!process.waitForStarted()) {
        result.standardError = QString("Failed to start %1").arg(program).toUtf8();
        result.exitCode = 127;
        return result;
    }

    result.started = true;
    if (!input.isEmpty()) {
        process.write(input);
        process.closeWriteChannel();
    }
    process.waitForFinished(-1);
    result.exitStatus = process.exitStatus();
    result.exitCode = process.exitCode();
    result.standardOutput = process.readAllStandardOutput();
    result.standardError = process.readAllStandardError();
    return result;
}

[[nodiscard]] int relayResult(const ProcessResult &result)
{
    writeAndFlush(stdout, result.standardOutput);
    writeAndFlush(stderr, result.standardError);
    if (!result.started) {
        return result.exitCode;
    }
    return result.exitStatus == QProcess::NormalExit ? result.exitCode : 1;
}

[[nodiscard]] int runRequiredBinary(const QString &binary, const QString &name, const QStringList &args,
                                    const QByteArray &input = {})
{
    if (binary.isEmpty()) {
        printError(QString("Command is not available: %1").arg(name));
        return 127;
    }
    return relayResult(runProcess(binary, args, input));
}

// check
[[nodiscard]] int cmdCheck()
{
    return 0;
}

// purge-packages <package...>
[[nodiscard]] int cmdPurgePackages(const QStringList &packages)
{
    if (packages.isEmpty()) {
        printError(QStringLiteral("No packages specified"));
        return 1;
    }
    for (const QString &package : packages) {
        if (!validPackageName(package)) {
            printError(QString("Invalid package name: %1").arg(package));
            return 1;
        }
    }
    return runRequiredBinary(aptGetBinary(), "apt-get", QStringList {"purge", "-y", "--"} + packages);
}

// APT can flag packages as essential in the repository even when dpkg
// doesn't. Split only on that specific refusal, before making any changes.
[[nodiscard]] int screenResidualPackages(const QStringList &patterns, QStringList &safe)
{
    // Some translations localize even the option name in APT's diagnostic.
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("LC_ALL", "C");
    const auto result = runProcess(aptGetBinary(), QStringList {"-s", "purge", "-y", "--"} + patterns,
                                   {}, environment);
    if (!result.started || result.exitStatus != QProcess::NormalExit) {
        return relayResult(result);
    }
    if (result.exitCode == 0) {
        safe += patterns;
        return 0;
    }
    if (!result.standardError.contains("--allow-remove-essential")) {
        return relayResult(result);
    }
    if (patterns.size() == 1) {
        return 0;
    }
    const auto middle = patterns.size() / 2;
    const int status = screenResidualPackages(patterns.mid(0, middle), safe);
    return status == 0 ? screenResidualPackages(patterns.mid(middle), safe) : status;
}

[[nodiscard]] int cmdPurgeResidual(bool simulate)
{
    const auto query = runProcess(
        "/usr/bin/dpkg-query", {"-W", R"(-f=${db:Status-Abbrev}\t${Package}\t${Architecture}\t${Essential}\t${Protected}\t${Important}\n)"});
    if (!query.started || query.exitStatus != QProcess::NormalExit || query.exitCode != 0) {
        return relayResult(query);
    }
    QStringList patterns;
    QString nativeArch;
    for (const auto &line : query.standardOutput.split('\n')) {
        const auto fields = line.split('\t');
        if (fields.size() != 6 || fields[0] != "rc " || fields[1] == "apt" || fields[3] != "no"
            || (!fields[4].isEmpty() && fields[4] != "no") || (!fields[5].isEmpty() && fields[5] != "no")) {
            continue;
        }
        const QString name = QString::fromLatin1(fields[1]);
        QString arch = QString::fromLatin1(fields[2]);
        // APT indexes Architecture: all packages under the native architecture.
        if (arch == "all") {
            if (nativeArch.isEmpty()) {
                const auto dpkg = runProcess("/usr/bin/dpkg", {"--print-architecture"});
                if (!dpkg.started || dpkg.exitStatus != QProcess::NormalExit || dpkg.exitCode != 0) {
                    return relayResult(dpkg);
                }
                nativeArch = QString::fromLatin1(dpkg.standardOutput.trimmed());
            }
            arch = nativeArch;
        }
        if (!validPackageName(name + ':' + arch)) {
            printError(QStringLiteral("Invalid residual package"));
            return 1;
        }
        // Recheck the state under APT's lock in case of a concurrent reinstall.
        patterns << QString("?and(?config-files,?exact-name(%1),?architecture(%2))").arg(name, arch);
    }
    if (patterns.isEmpty()) {
        return 0;
    }
    QStringList safe;
    const int status = screenResidualPackages(patterns, safe);
    if (status != 0 || safe.isEmpty()) {
        return status;
    }
    QStringList args {"purge", "-y", "--"};
    if (simulate) {
        args.prepend("-s");
    }
    return runRequiredBinary(aptGetBinary(), "apt-get", args + safe);
}

// read-settings <user>: print the user's mx-cleanup settings file to stdout
[[nodiscard]] int cmdReadSettings(const QString &user)
{
    UserInfo info;
    if (!lookupUser(user, &info)) {
        return 1;
    }
    const QString homeDir = homeDirForUser(user);
    if (homeDir.isEmpty()) {
        return 1;
    }
    const int dirFd = openSettingsDirFd(homeDir, false, info.uid, info.gid);
    if (dirFd < 0) {
        if (errno == ENOENT) {
            return 0;
        }
        printError(QString("Failed to open settings directory for %1").arg(user));
        return 1;
    }
    const int fd = ::openat(dirFd, "mx-cleanup.conf", O_RDONLY | O_NOFOLLOW | O_NOCTTY | O_NONBLOCK);
    const int openError = errno;
    ::close(dirFd);
    if (fd < 0) {
        if (openError == ENOENT) {
            return 0;
        }
        printError(QString("Failed to open settings file for %1").arg(user));
        return 1;
    }
    struct stat st {};
    if (::fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        printError(QString("Invalid settings file for %1").arg(user));
        ::close(fd);
        return 1;
    }

    QByteArray content;
    char buffer[8192];
    for (;;) {
        const ssize_t bytes = ::read(fd, buffer, sizeof(buffer));
        if (bytes == 0) {
            break; // EOF
        }
        if (bytes < 0) {
            if (errno == EINTR) {
                continue;
            }
            printError(QString("Failed to read settings file for %1").arg(user));
            ::close(fd);
            return 1;
        }
        if (content.size() + bytes > kMaxSettingsBytes) {
            printError(QString("Settings file for %1 exceeds the %2 byte limit").arg(user).arg(kMaxSettingsBytes));
            ::close(fd);
            return 1;
        }
        content.append(buffer, static_cast<int>(bytes));
    }
    ::close(fd);
    writeAndFlush(stdout, content);
    return 0;
}

// write-settings <user>: write stdin to the user's mx-cleanup settings file
[[nodiscard]] int cmdWriteSettings(const QString &user)
{
    UserInfo info;
    if (!lookupUser(user, &info)) {
        return 1;
    }
    const QString homeDir = homeDirForUser(user);
    if (homeDir.isEmpty()) {
        return 1;
    }

    QFile input;
    if (!input.open(0, QIODevice::ReadOnly)) {
        printError(QStringLiteral("Failed to read settings content"));
        return 1;
    }
    QByteArray content;
    char buffer[8192];
    qint64 bytesRead = 0;
    while ((bytesRead = input.read(buffer, sizeof(buffer))) > 0) {
        if (content.size() + bytesRead > kMaxSettingsBytes) {
            printError(QString("Settings content for %1 exceeds the %2 byte limit").arg(user).arg(kMaxSettingsBytes));
            return 1;
        }
        content.append(buffer, static_cast<int>(bytesRead));
    }
    if (bytesRead < 0) {
        printError(QStringLiteral("Failed to read settings content"));
        return 1;
    }

    const int dirFd = openSettingsDirFd(homeDir, true, info.uid, info.gid);
    if (dirFd < 0) {
        printError(QString("Failed to create settings directory for %1").arg(user));
        return 1;
    }

    // Write to a temp name first and rename over the real file, both relative to
    // the already-verified dirFd, so a crash or interrupted write can never leave
    // mx-cleanup.conf truncated or partially written.
    const QByteArray tmpName = QString(".mx-cleanup.%1.tmp").arg(::getpid()).toUtf8();
    ::unlinkat(dirFd, tmpName.constData(), 0);
    const int fd = ::openat(dirFd, tmpName.constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
    if (fd < 0) {
        printError(QString("Failed to create a temporary settings file for %1").arg(user));
        ::close(dirFd);
        return 1;
    }

    qint64 offset = 0;
    while (offset < content.size()) {
        const ssize_t written = ::write(fd, content.constData() + offset, static_cast<size_t>(content.size() - offset));
        if (written < 0) {
            printError(QString("Failed to write settings file for %1").arg(user));
            ::close(fd);
            ::unlinkat(dirFd, tmpName.constData(), 0);
            ::close(dirFd);
            return 1;
        }
        offset += written;
    }
    if (::fchmod(fd, 0644) < 0 || ::fchown(fd, info.uid, info.gid) < 0 || ::fsync(fd) < 0) {
        printError(QString("Failed to finalize settings file for %1").arg(user));
        ::close(fd);
        ::unlinkat(dirFd, tmpName.constData(), 0);
        ::close(dirFd);
        return 1;
    }
    ::close(fd);

    if (::renameat(dirFd, tmpName.constData(), dirFd, "mx-cleanup.conf") < 0) {
        printError(QString("Failed to replace settings file for %1").arg(user));
        ::unlinkat(dirFd, tmpName.constData(), 0);
        ::close(dirFd);
        return 1;
    }
    ::fsync(dirFd);
    ::close(dirFd);
    return 0;
}

// chown-settings <user>: give the user ownership of their settings dir/file
[[nodiscard]] int cmdChownSettings(const QString &user)
{
    UserInfo info;
    if (!lookupUser(user, &info)) {
        return 1;
    }
    const QString homeDir = homeDirForUser(user);
    if (homeDir.isEmpty()) {
        return 1;
    }
    const int dirFd = openSettingsDirFd(homeDir, false, info.uid, info.gid);
    if (dirFd < 0) {
        return 0; // no settings yet
    }
    if (::fchown(dirFd, info.uid, info.gid) < 0) {
        printError(QString("Failed to set ownership for settings directory for %1").arg(user));
        ::close(dirFd);
        return 1;
    }
    const int fileFd = ::openat(dirFd, "mx-cleanup.conf", O_RDONLY | O_NOFOLLOW | O_NOCTTY);
    ::close(dirFd);
    if (fileFd >= 0) {
        if (::fchown(fileFd, info.uid, info.gid) < 0) {
            printError(QString("Failed to set ownership for settings file for %1").arg(user));
            ::close(fileFd);
            return 1;
        }
        ::close(fileFd);
    }
    return 0;
}

// Removing a file that is already absent is a no-op, not a failure; only report
// an error when the file exists but ::remove() genuinely fails (e.g. permissions).
[[nodiscard]] bool removeScheduleFileIfPresent(const QString &path)
{
    if (!QFile::exists(path)) {
        return true;
    }
    if (!QFile::remove(path)) {
        printError(QString("Failed to remove %1").arg(path));
        return false;
    }
    return true;
}

// remove-schedule cron <period> [user] | remove-schedule script [user]
[[nodiscard]] int cmdRemoveSchedule(const QStringList &args)
{
    if (args.isEmpty()) {
        printError(QStringLiteral("Missing schedule kind"));
        return 1;
    }
    const QString kind = args.constFirst();
    QString base;
    QString user;
    if (kind == "cron") {
        if (args.size() < 2 || args.size() > 3) {
            printError(QStringLiteral("remove-schedule cron requires a period and optional user"));
            return 1;
        }
        if (!validPeriod(args.at(1))) {
            return 1;
        }
        base = cronEntryBase(args.at(1));
        user = args.value(2);
    } else if (kind == "script") {
        if (args.size() > 2) {
            printError(QStringLiteral("remove-schedule script takes an optional user"));
            return 1;
        }
        base = scriptFileBase();
        user = args.value(1);
    } else {
        printError(QString("Invalid schedule kind: %1").arg(kind));
        return 1;
    }

    if (user.isEmpty()) {
        const bool rebootEntry = kind == "cron" && args.at(1) == "@reboot";
        if (!isGeneratedLegacySchedule(base, rebootEntry)) {
            return 0;
        }
        return removeScheduleFileIfPresent(base) ? 0 : 1;
    }
    if (!lookupUser(user)) {
        return 1;
    }
    if (kind == "cron" && !removeScheduleFileIfPresent(base + userCronSuffix(user))) {
        return 1;
    }
    return removeScheduleFileIfPresent(base + '.' + userScheduleFileId(user)) ? 0 : 1;
}

// write-system-script [--logs old|all N] [--apt auto|full] [--purge] [--trash all N]
// Writes just the shared system-wide script (apt/purge/logs/trash-all). Used
// when the caller has no cron schedule of their own to carry it via
// write-schedule below, so those settings still persist for next launch
// instead of only ever reaching the (no longer authoritative) per-user
// QSettings file.
[[nodiscard]] int cmdWriteSystemScript(const QStringList &args)
{
    ScheduleOptions opts;
    if (!parseScheduleOptions(args, &opts)) {
        return 1;
    }
    if (!opts.user.isEmpty() || opts.cacheDays >= 0 || opts.thumbsDays >= 0 || opts.trashMode == "user"
        || opts.flatpak) {
        printError(QStringLiteral("write-system-script only accepts --logs, --apt, --purge, --trash all"));
        return 1;
    }
    return writeFileAsRoot(systemScriptPath(), generateSystemScript(opts).toLocal8Bit(), 0755) ? 0 : 1;
}

// write-schedule <period> [--user U] [--cache N] [--thumbs N] [--logs old|all N]
//                [--apt auto|full] [--purge] [--trash user|all N] [--flatpak]
// The helper composes the cleanup script itself from the validated options.
[[nodiscard]] int cmdWriteSchedule(const QStringList &args)
{
    if (args.isEmpty()) {
        printError(QStringLiteral("Missing schedule period"));
        return 1;
    }
    const QString period = args.constFirst();
    if (!validPeriod(period)) {
        return 1;
    }
    ScheduleOptions opts;
    if (!parseScheduleOptions(args.mid(1), &opts)) {
        return 1;
    }

    const QString fileId = userScheduleFileId(opts.user);
    if (!opts.user.isEmpty() && fileId.isEmpty()) {
        printError(QString("Cannot create a schedule filename for user: %1").arg(opts.user));
        return 1;
    }
    const QString suffix = fileId.isEmpty() ? QString() : '.' + fileId;
    const QString cronTarget = cronEntryBase(period) + userCronSuffix(opts.user);

    // Staged renames replace each target atomically. Removing targets
    // beforehand would only risk losing the previous schedule if a write
    // fails, and could delete an unrelated (e.g. unsuffixed) schedule file.
    // Superseded schedule files for other periods/users are cleaned up
    // explicitly via remove-schedule.
    QString scriptTarget = cronTarget;
    if (period == "@reboot") {
        scriptTarget = scriptFileBase() + suffix;
    }

    // Three files change together: this user's own script, its @reboot cron
    // entry (when applicable), and the shared system-wide script
    // (apt/purge/logs/trash-all -- "last write wins", the rule any single
    // shared setting follows). Stage all of them before committing any, so
    // every write/space failure aborts with every target untouched -- a
    // failed Apply can neither leave this user's schedule pointing at a
    // stale shared script nor change the shared script other users' schedules
    // invoke. Only a failure of a commit rename itself (exotic: target
    // directory removed mid-operation) can still end partially applied.
    StagedFile userScript;
    StagedFile cronEntry;
    StagedFile systemScript;
    const bool stagedAll
        = stageFileAsRoot(scriptTarget, generateUserScript(opts).toLocal8Bit(), 0755, &userScript)
          && (period != "@reboot"
              || stageFileAsRoot(cronTarget, QString("@reboot root %1\n").arg(scriptTarget).toLocal8Bit(), 0644,
                                 &cronEntry))
          && stageFileAsRoot(systemScriptPath(), generateSystemScript(opts).toLocal8Bit(), 0755, &systemScript);
    if (!stagedAll) {
        discardStagedFile(&userScript);
        discardStagedFile(&cronEntry);
        discardStagedFile(&systemScript);
        return 1;
    }

    // Commit the user script before the cron entry that references it.
    if (!commitStagedFile(&userScript)) {
        discardStagedFile(&cronEntry);
        discardStagedFile(&systemScript);
        return 1;
    }
    if (period == "@reboot" && !commitStagedFile(&cronEntry)) {
        discardStagedFile(&systemScript);
        return 1;
    }
    if (!commitStagedFile(&systemScript)) {
        return 1;
    }
    // Retire the ignored dotted entry only after all replacements are saved.
    return opts.user.isEmpty() || removeScheduleFileIfPresent(cronEntryBase(period) + suffix) ? 0 : 1;
}

[[nodiscard]] bool parseSizeOrDelete(const QString &mode, bool *isDelete)
{
    if (mode == "size") {
        *isDelete = false;
        return true;
    }
    if (mode == "delete") {
        *isDelete = true;
        return true;
    }
    printError(QString("Invalid mode: %1").arg(mode));
    return false;
}

// Run the entire per-account operation, including path checks, with that
// user's credentials. A direct unprivileged invocation can clean only itself.
int dispatchUserCleanup(const QString &action, const QStringList &args);

int relayCacheResult(ProcessResult &result, bool isDelete)
{
    if (!isDelete) {
        result.standardOutput = QByteArray::number(reclaimableCacheKiB(QString::fromLatin1(result.standardOutput))) + '\n';
    }
    return relayResult(result);
}

// clean-cache <size|delete> <user> <days>  (days 0 disables the age filter)
[[nodiscard]] int cmdCleanCache(const QStringList &args)
{
    bool isDelete = false;
    int days = 0;
    if (args.size() != 3 || !parseSizeOrDelete(args.at(0), &isDelete) || !lookupUser(args.at(1))
        || !parseDays(args.at(2), &days)) {
        return 1;
    }
    const QString cachePath = "/home/" + args.at(1) + "/.cache";
    if (!QFileInfo::exists(cachePath)) {
        return 0;
    }
    QStringList findArgs {cachePath, "-mindepth", "1", "!", "-path", cachePath + "/thumbnails*"};
    if (days > 0) {
        findArgs << "-atime" << QString("+%1").arg(days) << "-mtime" << QString("+%1").arg(days);
    }
    findArgs << "-type" << "f";
    if (isDelete) {
        findArgs << "-delete";
    } else {
        findArgs << "-printf" << cacheUsageFormat;
    }
    const QString find = findBinary();
    if (find.isEmpty()) {
        printError(QStringLiteral("Command is not available: find"));
        return 127;
    }
    auto result = runProcess(find, findArgs);
    // Flatpak owns this private subtree on some desktops. Match the GUI's
    // treatment of find errors there, while preserving all other failures.
    if (result.started && result.exitStatus == QProcess::NormalExit && result.exitCode == 1) {
        const QByteArray ignored = QFile::encodeName(cachePath + "/.flatpak-helper");
        const auto errors = result.standardError.trimmed().split('\n');
        if (std::all_of(errors.cbegin(), errors.cend(), [&](const auto &line) { return line.contains(ignored); })) {
            result.exitCode = 0;
            result.standardError.clear();
        }
    }
    return relayCacheResult(result, isDelete);
}

// clean-thumbnails <size|delete> <user> <days>
[[nodiscard]] int cmdCleanThumbnails(const QStringList &args)
{
    bool isDelete = false;
    int days = 0;
    if (args.size() != 3 || !parseSizeOrDelete(args.at(0), &isDelete) || !lookupUser(args.at(1))
        || !parseDays(args.at(2), &days)) {
        return 1;
    }
    const QString thumbsPath = "/home/" + args.at(1) + "/.cache/thumbnails";
    if (!QFileInfo::exists(thumbsPath)) {
        return 0;
    }
    QStringList findArgs {thumbsPath, "-mindepth", "1"};
    if (days > 0) {
        findArgs << "-atime" << QString("+%1").arg(days) << "-mtime" << QString("+%1").arg(days);
    }
    findArgs << "-type" << "f" << (isDelete ? QStringList {"-delete"} : QStringList {"-printf", cacheUsageFormat});
    const QString find = findBinary();
    if (find.isEmpty()) {
        printError(QStringLiteral("Command is not available: find"));
        return 127;
    }
    auto result = runProcess(find, findArgs);
    return relayCacheResult(result, isDelete);
}

// clean-logs <old|all> <size|delete> <days>
[[nodiscard]] int cmdCleanLogs(const QStringList &args)
{
    bool isDelete = false;
    int days = 0;
    if (args.size() != 3 || !parseSizeOrDelete(args.at(1), &isDelete) || !parseDays(args.at(2), &days)) {
        return 1;
    }
    const QString mode = args.at(0);
    QStringList findArgs;
    if (mode == "old") {
        findArgs << "/var/log" << "(" << "-name" << "*.gz" << "-o" << "-name" << "*.old" << "-o" << "-name"
                 << "*.[0-9]" << "-o" << "-name" << "*.[0-9].log" << ")";
    } else if (mode == "all") {
        findArgs << "/var/log" << "-type" << "f";
    } else {
        printError(QString("Invalid logs mode: %1").arg(mode));
        return 1;
    }
    if (days > 0) {
        findArgs << "-ctime" << QString("+%1").arg(days) << "-atime" << QString("+%1").arg(days);
    }
    if (mode == "old") {
        findArgs << "-type" << "f" << (isDelete ? QStringList {"-delete"} : QStringList {"-printf", "%k\n"});
    } else if (isDelete) {
        findArgs << "-exec" << "truncate" << "-s" << "0" << "{}" << "+";
    } else {
        findArgs << "-printf" << "%k\n";
    }
    return runRequiredBinary(findBinary(), "find", findArgs);
}

// clean-trash <size|delete> <@all|user> <days>
[[nodiscard]] int cmdCleanTrash(const QStringList &args)
{
    bool isDelete = false;
    int days = 0;
    if (args.size() != 3 || !parseSizeOrDelete(args.at(0), &isDelete) || !parseDays(args.at(2), &days)) {
        return 1;
    }
    const QString user = args.at(1);
    if (user == "@all") {
        const auto users = runProcess("/usr/bin/lslogins", {"--noheadings", "--notruncate", "-u", "-o", "user"});
        if (!users.started || users.exitStatus != QProcess::NormalExit || users.exitCode != 0) {
            return relayResult(users);
        }
        int status = 0;
        for (const auto &line : users.standardOutput.split('\n')) {
            const QString name = QString::fromLocal8Bit(line.trimmed());
            if (name.isEmpty() || name == "root" || !validUserNameSyntax(name)) {
                continue;
            }
            if (dispatchUserCleanup("clean-trash", {args.first(), name, args.last()}) != 0) {
                status = 1;
            }
        }
        return status;
    }
    if (!lookupUser(user)) {
        return 1;
    }
    const QString home = homeDirForUser(user);
    if (home.isEmpty()) {
        return 1;
    }
    quint64 sizeKiB = 0;
    if (!cleanTrashItems(home + "/.local/share/Trash", isDelete, days, &sizeKiB)) {
        return 1;
    }
    if (!isDelete) {
        writeAndFlush(stdout, QByteArray::number(sizeKiB) + '\n');
    }
    return 0;
}

int dispatchUserCleanup(const QString &action, const QStringList &args)
{
    if (args.size() != 3) {
        return 1;
    }
    const QString user = args.at(1);
    if (action == "clean-trash" && user == "@all") {
        return cmdCleanTrash(args);
    }
    UserInfo account;
    if (!lookupUser(user, &account) || account.uid == 0) {
        printError(QStringLiteral("A non-root cleanup account is required"));
        return 1;
    }
    if (geteuid() == 0) {
        return runRequiredBinary(runuserBinary(), "runuser",
                                 QStringList {"-u", user, "--", QCoreApplication::applicationFilePath(), action} + args);
    }
    if (geteuid() != account.uid) {
        printError(QStringLiteral("Cleanup must run as the selected user"));
        return 1;
    }
    if (action == "clean-cache") {
        return cmdCleanCache(args);
    }
    if (action == "clean-thumbnails") {
        return cmdCleanThumbnails(args);
    }
    return cmdCleanTrash(args);
}

// dir-size <apt-cache|pacman-cache|dpkg-info|flatpak-system> | dir-size flatpak-user <user>
[[nodiscard]] int cmdDirSize(const QStringList &args)
{
    if (args.isEmpty()) {
        printError(QStringLiteral("Missing dir-size key"));
        return 1;
    }
    const QString key = args.constFirst();
    QString path;
    if (key == "apt-cache") {
        path = QStringLiteral("/var/cache/apt/archives/");
    } else if (key == "pacman-cache") {
        path = QStringLiteral("/var/cache/pacman/pkg/");
    } else if (key == "dpkg-info") {
        path = QStringLiteral("/var/lib/dpkg/info/");
    } else if (key == "flatpak-system") {
        path = QStringLiteral("/var/lib/flatpak/");
    } else if (key == "flatpak-user") {
        if (args.size() != 2 || !lookupUser(args.at(1))) {
            return 1;
        }
        path = QString("/home/%1/.local/share/flatpak/").arg(args.at(1));
    } else {
        printError(QString("Invalid dir-size key: %1").arg(key));
        return 1;
    }
    return runRequiredBinary(duBinary(), "du", {"-s", path});
}

// list-flatpak-procs
[[nodiscard]] int cmdListFlatpakProcs()
{
    return runRequiredBinary(pgrepBinary(), "pgrep", {"-a", "flatpak"});
}

// clean-package-cache <auto|full>
[[nodiscard]] int cmdCleanPackageCache(const QString &mode)
{
    if (mode != "auto" && mode != "full") {
        printError(QString("Invalid package cache mode: %1").arg(mode));
        return 1;
    }
    if (isArchLinuxHost()) {
        if (mode == "auto") {
            return runRequiredBinary(pacmanBinary(), "pacman", {"-Sc", "--noconfirm"});
        }
        // -Scc's "remove ALL files from cache?" prompt defaults to No, so
        // --noconfirm would skip the cleanup; answer yes explicitly instead
        // (one prompt per cache dir plus one for unused sync databases).
        // Force the C locale so pacman accepts "y" rather than e.g. German "j".
        qputenv("LC_ALL", "C");
        return runRequiredBinary(pacmanBinary(), "pacman", {"-Scc"}, QByteArray("y\n").repeated(16));
    }
    return runRequiredBinary(aptGetBinary(), "apt-get", {mode == "auto" ? "autoclean" : "clean"});
}

// flatpak-cleanup-user <user>
[[nodiscard]] int cmdFlatpakCleanupUser(const QString &user)
{
    if (!lookupUser(user)) {
        return 1;
    }
    const QString runuser = runuserBinary();
    if (runuser.isEmpty()) {
        printError(QStringLiteral("Command is not available: runuser"));
        return 127;
    }
    const QString flatpak = flatpakBinary();
    if (flatpak.isEmpty()) {
        printError(QStringLiteral("Command is not available: flatpak"));
        return 127;
    }
    return relayResult(runProcess(
        runuser, {"-u", user, "--", flatpak, "uninstall", "--unused", "--delete-data", "--noninteractive"}));
}
}

static int runHelper(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    const QStringList arguments = app.arguments().mid(1);

    if (arguments.isEmpty()) {
        printError(QStringLiteral("Missing helper action"));
        return 1;
    }

    const QString action = arguments.constFirst();
    const QStringList args = arguments.mid(1);

    if (action == "check") {
        return cmdCheck();
    }
    if (action == "purge-residual" && (args.isEmpty() || args == QStringList {"--simulate"})) {
        return cmdPurgeResidual(!args.isEmpty());
    }
    if (action == "purge-packages") {
        return cmdPurgePackages(args);
    }
    if (action == "read-settings" && args.size() == 1) {
        return cmdReadSettings(args.constFirst());
    }
    if (action == "write-settings" && args.size() == 1) {
        return cmdWriteSettings(args.constFirst());
    }
    if (action == "chown-settings" && args.size() == 1) {
        return cmdChownSettings(args.constFirst());
    }
    if (action == "remove-schedule") {
        return cmdRemoveSchedule(args);
    }
    if (action == "write-schedule") {
        return cmdWriteSchedule(args);
    }
    if (action == "write-system-script") {
        return cmdWriteSystemScript(args);
    }
    if (action == "clean-cache" || action == "clean-thumbnails" || action == "clean-trash") {
        return dispatchUserCleanup(action, args);
    }
    if (action == "clean-logs") {
        return cmdCleanLogs(args);
    }
    if (action == "dir-size") {
        return cmdDirSize(args);
    }
    if (action == "list-flatpak-procs") {
        return cmdListFlatpakProcs();
    }
    if (action == "clean-package-cache" && args.size() == 1) {
        return cmdCleanPackageCache(args.constFirst());
    }
    if (action == "flatpak-cleanup-user" && args.size() == 1) {
        return cmdFlatpakCleanupUser(args.constFirst());
    }

    printError(QString("Unsupported helper action: %1").arg(action));
    return 1;
}

int main(int argc, char *argv[])
{
    const QByteArray action = argc > 1 ? argv[1] : "";
    // Never interrupt a package-manager transaction.
    if (action == "purge-packages" || action == "purge-residual" || action == "clean-package-cache"
        || action == "flatpak-cleanup-user") {
        return runHelper(argc, argv);
    }
    const bool diskScan = action.startsWith("clean-") || action == "dir-size";
    QDeadlineTimer deadline(diskScan ? kDiskScanTimeoutMs : kQuickTimeoutMs, Qt::PreciseTimer);
    if (argc >= 4 && QByteArray(argv[argc - 2]) == "--deadline-ms") {
        bool ok = false;
        const qint64 requested = QByteArray(argv[argc - 1]).toLongLong(&ok);
        if (!ok || requested < 0) {
            printError(QStringLiteral("Invalid helper deadline"));
            return 1;
        }
        deadline.setDeadline(qMin(deadline.deadline(), requested), Qt::PreciseTimer);
        argc -= 2;
        argv[argc] = nullptr;
    }
    return runWithDeadline(deadline, [&] { return runHelper(argc, argv); });
}
