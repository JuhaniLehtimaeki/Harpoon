#include "pkg/rpminspector.h"

#include <QFileInfo>
#include <QRegularExpression>

namespace Harpoon {

namespace {

QString field(const QString &value)
{
    return value == QLatin1String("(none)") ? QString() : value;
}

} // namespace

QString RpmInspector::queryFormat()
{
    // Tab-separated; SUMMARY is last so a tab inside it cannot shift fields.
    const QString sep = QStringLiteral("\\t");
    return QStringLiteral("@@%{NAME}") + sep + QStringLiteral("%{EPOCH}") + sep + QStringLiteral("%{VERSION}") + sep
           + QStringLiteral("%{RELEASE}") + sep + QStringLiteral("%{ARCH}") + sep + QStringLiteral("%{VENDOR}") + sep
           + QStringLiteral("%{SUMMARY}\\n");
}

QList<RpmInfo> RpmInspector::parse(const QByteArray &output)
{
    QList<RpmInfo> out;
    for (const QString &line : QString::fromUtf8(output).split(QLatin1Char('\n'))) {
        // Only lines we formatted; skips "package x is not installed" etc.
        if (!line.startsWith(QLatin1String("@@")))
            continue;
        QStringList f = line.mid(2).split(QLatin1Char('\t'));
        if (f.size() < 7)
            continue;
        while (f.size() > 7)
            f[6] += QLatin1Char('\t') + f.takeAt(7);
        RpmInfo info;
        info.name = f.at(0);
        info.evr.epoch = field(f.at(1)).toInt();
        info.evr.version = f.at(2);
        info.evr.release = field(f.at(3));
        info.arch = field(f.at(4));
        info.vendor = field(f.at(5));
        info.summary = field(f.at(6));
        if (!info.name.isEmpty())
            out << info;
    }
    return out;
}

bool isValidRpmName(const QString &name)
{
    static const QRegularExpression pattern(QStringLiteral("^[A-Za-z0-9_+][A-Za-z0-9._+-]{0,127}$"));
    return pattern.match(name).hasMatch();
}

Result<RpmInfo> RpmInspector::inspectFile(const QString &path) const
{
    if (!QFileInfo(path).isFile())
        return Result<RpmInfo>::failure(Error::make(Error::Package, QStringLiteral("File not found: %1").arg(path)));
    const ProcessResult r = m_runner.run(QStringLiteral("rpm"),
                                         {QStringLiteral("-qp"), QStringLiteral("--nosignature"),
                                          QStringLiteral("--qf"), queryFormat(), QStringLiteral("--"), path});
    if (!r.started)
        return Result<RpmInfo>::failure(Error::make(Error::Package, QStringLiteral("Could not run rpm")));
    const QList<RpmInfo> infos = parse(r.standardOutput);
    if (r.exitCode != 0 || infos.size() != 1)
        return Result<RpmInfo>::failure(Error::make(
            Error::Package, QStringLiteral("Not a valid RPM package: %1 %2")
                                .arg(QFileInfo(path).fileName(), QString::fromUtf8(r.standardError).trimmed())));
    return Result<RpmInfo>::success(infos.first());
}

Result<QStringList> RpmInspector::filesOf(const QString &path) const
{
    if (!QFileInfo(path).isFile())
        return Result<QStringList>::failure(Error::make(Error::Package, QStringLiteral("File not found: %1").arg(path)));
    const ProcessResult r = m_runner.run(QStringLiteral("rpm"), {QStringLiteral("-qpl"), QStringLiteral("--nosignature"),
                                                                 QStringLiteral("--"), path});
    if (!r.started || r.exitCode != 0)
        return Result<QStringList>::failure(Error::make(
            Error::Package, QStringLiteral("Could not list the files of %1").arg(QFileInfo(path).fileName())));
    QStringList files;
    for (const QByteArray &line : r.standardOutput.split('\n'))
        if (line.startsWith('/'))
            files << QString::fromUtf8(line);
    return Result<QStringList>::success(files);
}

namespace {

// The names in rpm's list of capabilities of a package file ("rpm -qp
// <option>"): the first word of each line, without files, rpmlib(...) and
// anything that is not a valid package name.
Result<QStringList> capabilityNames(ProcessRunner &runner, const QString &path, const QString &option,
                                    const QString &what)
{
    if (!QFileInfo(path).isFile())
        return Result<QStringList>::failure(Error::make(Error::Package, QStringLiteral("File not found: %1").arg(path)));
    const ProcessResult r = runner.run(QStringLiteral("rpm"), {QStringLiteral("-qp"), QStringLiteral("--nosignature"),
                                                               option, QStringLiteral("--"), path});
    if (!r.started || r.exitCode != 0)
        return Result<QStringList>::failure(Error::make(
            Error::Package, QStringLiteral("Could not list the %1 of %2").arg(what, QFileInfo(path).fileName())));
    QStringList names;
    for (const QByteArray &line : r.standardOutput.split('\n')) {
        const QString name = QString::fromUtf8(line.trimmed()).section(QLatin1Char(' '), 0, 0);
        if (isValidRpmName(name) && !names.contains(name))
            names << name;
    }
    return Result<QStringList>::success(names);
}

} // namespace

Result<QStringList> RpmInspector::requiresOf(const QString &path) const
{
    return capabilityNames(m_runner, path, QStringLiteral("--requires"), QStringLiteral("requirements"));
}

Result<QStringList> RpmInspector::providesOf(const QString &path) const
{
    return capabilityNames(m_runner, path, QStringLiteral("--provides"), QStringLiteral("provides"));
}

Result<QStringList> RpmInspector::conflictsOf(const QString &path) const
{
    return capabilityNames(m_runner, path, QStringLiteral("--conflicts"), QStringLiteral("conflicts"));
}

namespace {

// rpm reports "not installed" on stdout with exit code 1 (the count of
// misses for several names); a broken or locked database says "error:" on
// stderr. That must not read as "nothing installed": the app would offer
// fresh installs and skip the reinstall and downgrade checks.
Error databaseError(const ProcessResult &r)
{
    for (const QByteArray &line : r.standardError.split('\n'))
        if (line.trimmed().startsWith("error:"))
            return Error::make(Error::Package,
                               QStringLiteral("rpm could not read the package database: %1")
                                   .arg(QString::fromUtf8(line.trimmed().mid(6)).trimmed()));
    return Error();
}

} // namespace

Result<QList<RpmInfo>> RpmInspector::queryInstalled(const QString &name) const
{
    // Not a package name: nothing can be installed under it, and it must not
    // be passed to rpm (where "--eval=%(...)" would run a command).
    if (!isValidRpmName(name))
        return Result<QList<RpmInfo>>::success(QList<RpmInfo>());
    const ProcessResult r = m_runner.run(QStringLiteral("rpm"), {QStringLiteral("-q"), QStringLiteral("--qf"),
                                                                 queryFormat(), QStringLiteral("--"), name});
    if (!r.started)
        return Result<QList<RpmInfo>>::failure(Error::make(Error::Package, QStringLiteral("Could not run rpm")));
    const Error broken = databaseError(r);
    if (!broken.ok())
        return Result<QList<RpmInfo>>::failure(broken);
    // Exit code 1 with no output lines means "not installed".
    QList<RpmInfo> infos;
    for (const RpmInfo &info : parse(r.standardOutput))
        if (info.name == name)
            infos << info;
    return Result<QList<RpmInfo>>::success(infos);
}

namespace {

QStringList validNames(const QStringList &names)
{
    QStringList valid;
    for (const QString &name : names)
        if (isValidRpmName(name) && !valid.contains(name))
            valid << name;
    return valid;
}

QStringList batchQuery(const QStringList &valid)
{
    return QStringList{QStringLiteral("-q"), QStringLiteral("--qf"), RpmInspector::queryFormat(), QStringLiteral("--")}
           + valid;
}

Result<QHash<QString, RpmInfo>> batchResult(const ProcessResult &r, const QStringList &valid)
{
    if (!r.started)
        return Result<QHash<QString, RpmInfo>>::failure(Error::make(Error::Package, QStringLiteral("Could not run rpm")));
    const Error broken = databaseError(r);
    if (!broken.ok())
        return Result<QHash<QString, RpmInfo>>::failure(broken);
    // Exit code 1 only says some were not installed; the lines say which were.
    QHash<QString, RpmInfo> out;
    for (const RpmInfo &info : RpmInspector::parse(r.standardOutput)) {
        if (!valid.contains(info.name))
            continue;
        const auto it = out.constFind(info.name);
        if (it == out.constEnd() || compareEvr(info.evr, it->evr) > 0)
            out.insert(info.name, info);
    }
    return Result<QHash<QString, RpmInfo>>::success(out);
}

} // namespace

Result<QHash<QString, RpmInfo>> RpmInspector::installedPackages(const QStringList &names) const
{
    const QStringList valid = validNames(names);
    if (valid.isEmpty())
        return Result<QHash<QString, RpmInfo>>::success(QHash<QString, RpmInfo>());
    return batchResult(m_runner.run(QStringLiteral("rpm"), batchQuery(valid)), valid);
}

void RpmInspector::installedPackagesAsync(QObject *context, const QStringList &names,
                                          std::function<void(const Result<QHash<QString, RpmInfo>> &)> done) const
{
    const QStringList valid = validNames(names);
    if (valid.isEmpty()) {
        done(Result<QHash<QString, RpmInfo>>::success(QHash<QString, RpmInfo>()));
        return;
    }
    m_runner.runAsync(context, QStringLiteral("rpm"), batchQuery(valid),
                      [valid, done](const ProcessResult &r) { done(batchResult(r, valid)); });
}

Result<QStringList> RpmInspector::requiredBy(const QString &name) const
{
    if (!isValidRpmName(name))
        return Result<QStringList>::success(QStringList());
    const ProcessResult p = m_runner.run(QStringLiteral("rpm"),
                                         {QStringLiteral("-q"), QStringLiteral("--provides"), QStringLiteral("--"), name});
    if (!p.started)
        return Result<QStringList>::failure(Error::make(Error::Package, QStringLiteral("Could not run rpm")));
    const Error broken = databaseError(p);
    if (!broken.ok())
        return Result<QStringList>::failure(broken);
    // "name = 1.0-1", "libfoo.so.1()(64bit)": the capability is the first
    // word. Like names, nothing that rpm could read as an option or a macro.
    QStringList capabilities{name};
    if (p.exitCode == 0) {
        for (const QByteArray &line : p.standardOutput.split('\n')) {
            const QString capability = QString::fromUtf8(line.trimmed()).section(QLatin1Char(' '), 0, 0);
            if (!capability.isEmpty() && !capability.startsWith(QLatin1Char('-'))
                && !capability.contains(QLatin1Char('%')) && !capabilities.contains(capability))
                capabilities << capability;
        }
    }
    const ProcessResult r = m_runner.run(QStringLiteral("rpm"), QStringList{QStringLiteral("-q"), QStringLiteral("--qf"),
                                                                             queryFormat(), QStringLiteral("--whatrequires"),
                                                                             QStringLiteral("--")}
                                                                     + capabilities);
    if (!r.started)
        return Result<QStringList>::failure(Error::make(Error::Package, QStringLiteral("Could not run rpm")));
    const Error failed = databaseError(r);
    if (!failed.ok())
        return Result<QStringList>::failure(failed);
    // Exit code 1 says only that some capability has no package requiring it.
    QStringList names;
    for (const RpmInfo &info : parse(r.standardOutput))
        if (!names.contains(info.name))
            names << info.name;
    return Result<QStringList>::success(names);
}

Result<RpmInfo> RpmInspector::installedPackage(const QString &name) const
{
    const auto all = queryInstalled(name);
    if (!all.ok())
        return Result<RpmInfo>::failure(all.error);
    RpmInfo best;
    for (const RpmInfo &info : all.value)
        if (best.name.isEmpty() || compareEvr(info.evr, best.evr) > 0)
            best = info;
    return Result<RpmInfo>::success(best);
}

} // namespace Harpoon
