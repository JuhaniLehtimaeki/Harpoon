#pragma once

#include "model/error.h"
#include "pkg/processrunner.h"
#include "version/rpmversion.h"

#include <QHash>
#include <QList>

namespace Harpoon {

struct RpmInfo
{
    QString name;
    Evr evr;
    QString arch;
    QString vendor;  // empty when the package has none
    QString summary;

    QString nevra() const { return name + QLatin1Char('-') + evr.toString() + QLatin1Char('.') + arch; }
};

// Capabilities of a package, by name: package names, sonames such as
// "libfoo.so.1()(64bit)", files. Without versions and rpmlib(...).
struct RpmRelations
{
    QStringList provides;     // its own name included
    QStringList requirements;
    QStringList conflicts;    // only those without a version condition
};

// Whether a string is a plausible RPM package name (letters, digits and
// "._+-", not starting with "-" or "."). Anything else must never reach rpm's
// command line: rpm expands macros such as %(cmd) in option arguments.
bool isValidRpmName(const QString &name);

// Reads RPM headers with the rpm command line tool. Works unprivileged and
// inside the sandbox. PackageKit's GetDetailsLocal is not supported by the
// SailfishOS zypp backend, which is why Storeman does the same.
class RpmInspector
{
public:
    explicit RpmInspector(ProcessRunner &runner) : m_runner(runner) {}

    // rpm -qp on a package file.
    Result<RpmInfo> inspectFile(const QString &path) const;
    // rpm -qpl on a package file: the paths it installs.
    Result<QStringList> filesOf(const QString &path) const;
    // What a package file provides, requires and conflicts with.
    Result<RpmRelations> relationsOf(const QString &path) const;

    // rpm -q on the installed database. Returns an empty list when the package
    // is not installed; several entries when multiple versions are installed.
    Result<QList<RpmInfo>> queryInstalled(const QString &name) const;

    // Highest installed EVR of a package, or a null name when not installed.
    Result<RpmInfo> installedPackage(const QString &name) const;
    // installedPackage() for many names with one rpm call; names that are not
    // installed (or not valid names) are absent from the result.
    Result<QHash<QString, RpmInfo>> installedPackages(const QStringList &names) const;
    // rpm -q --provides, then --whatrequires: the installed packages that
    // require the installed package name, by its name or by anything it
    // provides (such as "libfoo.so.1()(64bit)"). Includes name itself when it
    // requires its own capabilities.
    Result<QStringList> requiredBy(const QString &name) const;
    // installedPackages() without blocking; see ProcessRunner::runAsync().
    void installedPackagesAsync(QObject *context, const QStringList &names,
                                std::function<void(const Result<QHash<QString, RpmInfo>> &)> done) const;

    // Parses lines produced with queryFormat().
    static QList<RpmInfo> parse(const QByteArray &output);
    static QString queryFormat();

private:
    ProcessRunner &m_runner;
};

} // namespace Harpoon
