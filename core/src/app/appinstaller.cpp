#include "app/appinstaller.h"

#include "app/installedmatch.h"
#include "app/packagebuilds.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QSet>
#include <QUrl>

#include <memory>

namespace Harpoon {

struct InstallJob
{
    App app;
    InstallOptions options;
    AppInstaller::Progress progress;
    AppInstaller::Done done;
    int next = 0;          // next asset to download
    QStringList files;     // downloaded paths...
    QStringList assetNames; // ...and the names of their assets, in the same order
    Error refused;         // why the access token did not get the next asset
};

namespace {

// Which of the packages replace each other, as pairs of names: one conflicts
// with something the other provides, or they are the Jolla Store and the
// regular package of one app (harbour-foo and foo).
QList<QStringList> exclusivePairs(const QList<RpmInfo> &packages, const QList<RpmRelations> &relations)
{
    // Whether a needs b, for something that a does not bring itself.
    auto needs = [&relations](int a, int b) {
        for (const QString &r : relations.at(a).requirements)
            if (relations.at(b).provides.contains(r) && !relations.at(a).provides.contains(r))
                return true;
        return false;
    };
    const QString prefix = QStringLiteral("harbour-");
    // Packages in both forms. When one form needs the other, they are an app
    // and its part.
    QList<int> store, regular;
    for (int i = 0; i < packages.size(); ++i)
        for (int j = 0; j < packages.size(); ++j)
            if (packages.at(i).name == prefix + packages.at(j).name && !needs(i, j) && !needs(j, i)) {
                store << i;
                regular << j;
            }
    QList<QStringList> pairs;
    auto add = [&pairs, &packages](int a, int b) {
        QStringList pair{packages.at(a).name, packages.at(b).name};
        pair.sort();
        if (!pairs.contains(pair))
            pairs << pair;
    };
    // All of one form against all of the other: harbour-foo and
    // harbour-foo-data, or foo and foo-data.
    for (int i : store)
        for (int j : regular)
            add(i, j);
    for (int i = 0; i < packages.size(); ++i)
        for (int j = 0; j < packages.size(); ++j)
            for (const QString &c : relations.at(i).conflicts)
                if (i != j && relations.at(j).provides.contains(c))
                    add(i, j);
    return pairs;
}

Result<InstallResult> fail(Error::Kind kind, const QString &message)
{
    return Result<InstallResult>::failure(Error::make(kind, message));
}

void cleanUp(const QStringList &files)
{
    for (const QString &f : files)
        QFile::remove(f);
}

} // namespace

AppInstaller::AppInstaller(Downloader &downloader, RpmInspector &inspector, PackageBackend &backend,
                           const QString &downloadDir, const DeviceInfo &device, QObject *parent)
    : QObject(parent)
    , m_downloader(downloader)
    , m_inspector(inspector)
    , m_backend(backend)
    , m_downloadDir(downloadDir)
    , m_device(device)
{
}

int AppInstaller::mainPackageIndex(const QList<RpmInfo> &packages, const QString &appId, const QString &repoName,
                                   const QList<bool> &hasLauncher)
{
    if (packages.isEmpty())
        return -1;
    if (!appId.isEmpty()) {
        for (int i = 0; i < packages.size(); ++i)
            if (packages.at(i).name == appId)
                return i;
        return -1;
    }
    for (int i = 0; i < packages.size(); ++i) {
        bool prefixOfAll = true;
        for (const RpmInfo &other : packages)
            if (!other.name.startsWith(packages.at(i).name) && !isNamedAsPartOf(other.name, packages.at(i).name))
                prefixOfAll = false;
        if (prefixOfAll)
            return i;
    }
    // harbour-foo before foo: when a release has both to install, foo is a
    // part that harbour-foo needs (see exclusivePairs()).
    for (const QString &name : {QStringLiteral("harbour-") + repoName, repoName})
        for (int i = 0; i < packages.size(); ++i)
            if (packages.at(i).name.compare(name, Qt::CaseInsensitive) == 0)
                return i;
    int launcher = -1;
    for (int i = 0; i < hasLauncher.size() && i < packages.size(); ++i) {
        if (!hasLauncher.at(i))
            continue;
        if (launcher >= 0)
            return 0; // several: no telling
        launcher = i;
    }
    return launcher >= 0 ? launcher : 0;
}

void AppInstaller::install(const App &app, const InstallOptions &options, Progress progress, Done done)
{
    if (app.settings.getBool(Keys::trackOnly)) {
        done(fail(Error::InvalidSetting, QStringLiteral("%1 is track-only; there is nothing to install").arg(app.name)));
        return;
    }
    if (app.latestAssets.isEmpty()) {
        done(fail(Error::NoAsset, QStringLiteral("No installable package known for %1; check for updates first").arg(app.name)));
        return;
    }
    // Known from the file names: no need to download them all to find out.
    if (!packageChoices(app.latestAssets, app.exclusivePackages).isEmpty()) {
        Result<InstallResult> result = fail(Error::NeedsChoice, QStringLiteral("The release of %1 has packages that replace each "
                                                                               "other; choose one on the app's page").arg(app.name));
        result.value.app = app;
        done(result);
        return;
    }
    QString builtTwice;
    if (!buildChoices(app.latestAssets, &builtTwice).isEmpty()) {
        done(fail(Error::InvalidSetting,
                  QStringLiteral("The release has several builds of %1; choose one on the app's page, or set a "
                                 "package filter in its settings")
                      .arg(builtTwice)));
        return;
    }
    QDir().mkpath(m_downloadDir);
    // Held for the whole install: the app and the background job must not
    // install the same app at once (they share the download files).
    // Keyed by URL: the id may change from a temporary one during the install.
    auto lock = std::make_shared<QLockFile>(m_downloadDir + QLatin1Char('/') + App::temporaryIdFor(app.url)
                                            + QStringLiteral(".lock"));
    lock->setStaleLockTime(0); // installs take long; a dead owner is still detected
    if (!lock->tryLock(0)) {
        done(fail(Error::Busy, QStringLiteral("%1 is already being installed").arg(app.name)));
        return;
    }
    auto job = std::make_shared<InstallJob>();
    job->app = app;
    job->options = options;
    job->progress = std::move(progress);
    // Unlock as soon as there is a result, not when the last copy of the job
    // goes away (callbacks may keep it alive a little longer).
    job->done = [lock, done](const Result<InstallResult> &result) {
        lock->unlock();
        done(result);
    };
    downloadNext(job);
}

void AppInstaller::downloadNext(std::shared_ptr<InstallJob> job, bool withToken)
{
    if (job->next >= job->app.latestAssets.size()) {
        verifyAndInstall(job);
        return;
    }
    const Asset &asset = job->app.latestAssets.at(job->next);
    // Unique per download URL so different releases never share a file.
    const QString key = QString::fromLatin1(
        QCryptographicHash::hash(asset.url.toUtf8(), QCryptographicHash::Sha256).toHex().left(12));
    const QString safeName = QFileInfo(asset.name).fileName();

    DownloadRequest request;
    request.url = asset.url;
    request.targetPath = m_downloadDir + QLatin1Char('/') + key + QLatin1Char('-') + safeName;
    request.expectedSize = asset.size;
    request.expectedSha256 = asset.sha256;
    const DownloadRequest plain = request;
    if (m_prepareDownload && withToken)
        m_prepareDownload(asset, request);
    // Whether the access token (or anything else) was added to the request.
    const bool prepared = request.url != plain.url || request.headers != plain.headers;

    const QString stage = QStringLiteral("Downloading %1").arg(asset.name);
    m_downloader.download(
        request,
        [job, stage](qint64 received, qint64 total) {
            if (job->progress)
                job->progress(stage, received, total);
        },
        [this, job, prepared](const Result<QString> &path) {
            // A token that the owner's organization does not accept (or that
            // has expired) must not block a public download: try once
            // without it.
            if (!path.ok() && prepared && (path.error.httpStatus == 401 || path.error.httpStatus == 403)) {
                job->refused = path.error;
                downloadNext(job, false);
                return;
            }
            if (!path.ok()) {
                Error error = path.error;
                // Without the token a private file is "not found", which would
                // hide the real reason.
                if (!job->refused.ok() && error.httpStatus >= 400 && error.httpStatus < 500) {
                    error = job->refused;
                    error.message += QStringLiteral(". The server refused the access token from Harpoon's settings, "
                                                    "and the file is not public");
                }
                cleanUp(job->files);
                job->done(Result<InstallResult>::failure(error));
                return;
            }
            job->refused = Error();
            job->files << path.value;
            job->assetNames << job->app.latestAssets.at(job->next).name;
            ++job->next;
            downloadNext(job);
        });
}

void AppInstaller::verifyAndInstall(std::shared_ptr<InstallJob> job)
{
    auto abort = [job](const Result<InstallResult> &r) {
        cleanUp(job->files);
        job->done(r);
    };
    if (job->progress)
        job->progress(QStringLiteral("Checking packages"), 0, -1);

    QList<RpmInfo> packages;
    QSet<QString> names;
    for (const QString &file : job->files) {
        const auto info = m_inspector.inspectFile(file);
        if (!info.ok()) {
            abort(Result<InstallResult>::failure(info.error));
            return;
        }
        if (info.value.arch != QLatin1String("noarch") && !m_device.arch.isEmpty() && info.value.arch != m_device.arch) {
            abort(fail(Error::WrongArch, QStringLiteral("%1 is built for %2, this device is %3")
                                             .arg(QFileInfo(file).fileName(), info.value.arch, m_device.arch)));
            return;
        }
        if (names.contains(info.value.name)) {
            abort(fail(Error::InvalidSetting,
                       QStringLiteral("The release has several builds of %1; choose one on the app's page, or set a "
                                      "package filter in its settings")
                           .arg(info.value.name)));
            return;
        }
        names.insert(info.value.name);
        packages << info.value;
    }

    // Packages that replace each other: only one of them can be meant.
    QList<RpmRelations> relations;
    if (packages.size() > 1) {
        for (int i = 0; i < job->files.size(); ++i) {
            // When rpm cannot tell, the name rules below decide.
            RpmRelations r = m_inspector.relationsOf(job->files.at(i)).value;
            r.provides << packages.at(i).name;
            relations << r;
        }
        const QList<QStringList> pairs = exclusivePairs(packages, relations);
        if (!pairs.isEmpty()) {
            Result<InstallResult> result;
            result.value.app = job->app;
            result.value.app.exclusivePackages = pairs;
            QStringList names;
            for (const QStringList &pair : pairs)
                for (const QString &name : pair)
                    if (!names.contains(name))
                        names << name;
            names.sort();
            // The files may be named so that a filter cannot tell them apart.
            const bool canChoose = !buildChoices(result.value.app).isEmpty();
            result.error = Error::make(
                canChoose ? Error::NeedsChoice : Error::InvalidSetting,
                (canChoose ? QStringLiteral("The release has packages that replace each other: %1. Choose one on the app's page")
                           : QStringLiteral("The release has packages that replace each other: %1. Set a package filter in the "
                                            "app's settings that keeps one of them"))
                    .arg(names.join(QStringLiteral(", "))));
            abort(result);
            return;
        }
    }

    const App &app = job->app;
    const QString repoName = QUrl(app.url).path().section(QLatin1Char('/'), -1);
    // Which package is the app, when a release has several: the one with the
    // launcher, unless their names tell.
    QList<bool> hasLauncher;
    if (packages.size() > 1)
        for (const QString &file : job->files) {
            bool launcher = false;
            for (const QString &path : m_inspector.filesOf(file).value)
                if (path.startsWith(QLatin1String("/usr/share/applications/")) && path.endsWith(QLatin1String(".desktop")))
                    launcher = true;
            hasLauncher << launcher;
        }
    int mainIndex = mainPackageIndex(packages, app.temporaryId ? QString() : app.id, repoName, hasLauncher);
    if (mainIndex < 0) {
        if (!app.settings.getBool(Keys::allowIdChange)) {
            QStringList found;
            for (const RpmInfo &p : packages)
                found << p.name;
            abort(fail(Error::IdChanged,
                       QStringLiteral("The release contains %1 instead of %2. If the app's package was renamed, turn "
                                      "on \"Allow a different package name\" in the app's advanced settings "
                                      "(harpoon-cli: allowIdChange).")
                           .arg(found.join(QStringLiteral(", ")), app.id)));
            return;
        }
        mainIndex = mainPackageIndex(packages, QString(), repoName, hasLauncher);
    }
    const RpmInfo main = packages.at(mainIndex);

    // One rpm run for all the packages: each start costs on a phone.
    QStringList packageNamesInRelease;
    for (const RpmInfo &p : packages)
        packageNamesInRelease << p.name;
    const auto installedNow = m_inspector.installedPackages(packageNamesInRelease);
    if (!installedNow.ok()) {
        abort(Result<InstallResult>::failure(installedNow.error));
        return;
    }
    // Every other package must belong to the app: named after it
    // (harbour-foo-data for harbour-foo) or after its repository
    // (rawfish-ir-cli in RAWfish), or required by it (harbour-steps requires
    // sensorlogd), itself or through another package of the release. A release
    // must not be able to replace an unrelated package, such as a system one,
    // alongside the app: a package that is accepted for anything but carrying
    // the app's or repository's full name must be new, or an update of one
    // from the same vendor.
    auto sameOrigin = [&installedNow](const RpmInfo &p) {
        const auto found = installedNow.value.constFind(p.name);
        return found == installedNow.value.constEnd() || found.value().vendor == p.vendor;
    };
    QSet<int> accepted{mainIndex};
    QSet<QString> needed;
    if (!relations.isEmpty())
        needed = relations.at(mainIndex).requirements.toSet();
    // Repeated: a package accepted now can require one looked at before.
    for (bool changed = true; changed;) {
        changed = false;
        for (int i = 0; i < packages.size(); ++i) {
            if (accepted.contains(i))
                continue;
            const RpmInfo &p = packages.at(i);
            bool belongs = p.name.startsWith(main.name + QLatin1Char('-'))
                           || (!repoName.isEmpty()
                               && p.name.startsWith(repoName + QLatin1Char('-'), Qt::CaseInsensitive));
            if (!belongs && sameOrigin(p)) {
                belongs = isNamedAsPartOf(p.name, main.name);
                for (const QString &capability : relations.at(i).provides)
                    belongs = belongs || needed.contains(capability);
            }
            if (!belongs)
                continue;
            accepted.insert(i);
            needed.unite(relations.at(i).requirements.toSet());
            changed = true;
        }
    }
    QStringList warnings;
    QStringList packageNames{main.name};
    QStringList skipped;
    for (int i = packages.size() - 1; i >= 0; --i) {
        if (accepted.contains(i))
            continue;
        const RpmInfo p = packages.at(i);
        bool isNeeded = false;
        for (const QString &capability : relations.at(i).provides)
            isNeeded = isNeeded || needed.contains(capability);
        // A noarch package next to a native app is there because it fits
        // every device, not because it was chosen: go on without it.
        if (isNeeded || p.arch != QLatin1String("noarch") || main.arch == QLatin1String("noarch")) {
            abort(fail(Error::InvalidSetting,
                       QStringLiteral("The release also contains %1, which is not part of %2; set a package filter")
                           .arg(p.name, main.name)));
            return;
        }
        skipped.prepend(p.name);
        warnings.prepend(QStringLiteral("%1 is in the release but not part of %2; it was not installed").arg(p.name, main.name));
        QFile::remove(job->files.at(i));
        job->files.removeAt(i);
        job->assetNames.removeAt(i);
        packages.removeAt(i);
    }
    for (const RpmInfo &p : packages)
        if (p.name != main.name)
            packageNames << p.name;

    for (const RpmInfo &p : packages) {
        const auto found = installedNow.value.constFind(p.name);
        if (found == installedNow.value.constEnd())
            continue;
        const RpmInfo &installed = found.value();
        const int c = compareEvr(p.evr, installed.evr);
        if (c < 0 && !job->options.allowDowngrade) {
            abort(fail(Error::Downgrade, QStringLiteral("%1 %2 is older than the installed %3")
                                             .arg(p.name, p.evr.toString(), installed.evr.toString())));
            return;
        }
        if (c == 0 && p.name == main.name && !job->options.allowReinstall) {
            abort(fail(Error::AlreadyInstalled,
                       QStringLiteral("%1 %2 is already installed, and release %3 contains that same version. "
                                      "Reinstall to install it again.")
                           .arg(p.name, p.evr.toString(), app.latestTag.isEmpty() ? app.latestVersion : app.latestTag)));
            return;
        }
        if (!installed.vendor.isEmpty() && installed.vendor != p.vendor)
            warnings << QStringLiteral("Vendor of %1 changes from \"%2\" to \"%3\"; the package manager may refuse the update")
                            .arg(p.name, installed.vendor, p.vendor);
    }

    QStringList sha256s;
    for (const QString &file : job->files)
        sha256s << Downloader::sha256OfFile(file);

    auto install = [this, job, main, packageNames, skipped, abort, sha256s](QStringList warnings, const QString &verification) {
        if (job->progress)
            job->progress(QStringLiteral("Installing %1").arg(main.nevra()), 0, -1);

        m_backend.installFiles(job->files, job->options,
                               [this, job, main, packageNames, skipped, warnings, abort, sha256s, verification](const Error &error) {
            if (!error.ok()) {
                abort(Result<InstallResult>::failure(error));
                return;
            }
            const auto now = m_inspector.installedPackage(main.name);
            if (!now.ok() || now.value.name.isEmpty() || compareEvr(now.value.evr, main.evr) != 0) {
                abort(fail(Error::Install, QStringLiteral("The package manager reported success, but %1 %2 is not installed")
                                               .arg(main.name, main.evr.toString())));
                return;
            }

            InstallResult result;
            result.installed = now.value;
            result.warnings = warnings;
            result.app = job->app;
            result.app.id = main.name;
            result.app.temporaryId = false;
            result.app.receipt.version = job->app.latestVersion;
            result.app.receipt.tag = job->app.latestTag;
            result.app.receipt.evr = now.value.evr.toString();
            result.app.receipt.verification = verification;
            result.app.receipt.assetNames = job->assetNames;
            result.app.receipt.skippedPackages = skipped;
            result.app.receipt.sha256s = sha256s;
            result.app.receipt.packageNames = packageNames;
            result.app.receipt.installedAt = QDateTime::currentDateTimeUtc();
            cleanUp(job->files);
            job->done(Result<InstallResult>::success(result));
        });
    };

    if (!m_verify) {
        install(warnings, QString());
        return;
    }
    if (job->progress)
        job->progress(QStringLiteral("Verifying %1").arg(main.nevra()), 0, -1);
    m_verify(job->app, job->files, sha256s, [install, warnings, abort](const Verification &v) {
        if (!v.error.ok()) {
            abort(Result<InstallResult>::failure(v.error));
            return;
        }
        install(warnings + v.warnings, v.status);
    });
}

void AppInstaller::uninstall(const App &app, std::function<void(const Error &)> done)
{
    if (app.temporaryId) {
        done(Error::make(Error::Package, QStringLiteral("%1 has never been installed by Harpoon").arg(app.name)));
        return;
    }
    // Everything that was installed with the app, in one transaction, except
    // what another installed package still requires (a shared library that
    // came with the app): PackageKit removes without dependencies, so it would
    // refuse the whole transaction. Leaving one package out can make another
    // needed, so repeat until nothing changes.
    QStringList names{app.id};
    QHash<QString, QStringList> requiredBy;
    for (const QString &name : app.receipt.packageNames) {
        if (names.contains(name))
            continue;
        // When rpm cannot tell, keep the package: removing it could fail.
        const auto requirers = m_inspector.requiredBy(name);
        if (!requirers.ok())
            continue;
        names << name;
        requiredBy.insert(name, requirers.value);
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto it = requiredBy.constBegin(); it != requiredBy.constEnd(); ++it) {
            if (!names.contains(it.key()))
                continue;
            for (const QString &requirer : it.value()) {
                if (!names.contains(requirer)) {
                    names.removeOne(it.key());
                    changed = true;
                    break;
                }
            }
        }
    }
    m_backend.removePackages(names, done);
}

} // namespace Harpoon
