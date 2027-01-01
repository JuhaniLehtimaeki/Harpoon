#include "harpooncontroller.h"

#include "app/addlink.h"
#include "app/appinstaller.h"
#include "app/backup.h"
#include "app/installedmatch.h"
#include "app/packagebuilds.h"
#include "app/appidentity.h"
#include "app/appservice.h"
#include "releasenotes.h"
#include "net/networktransport.h"
#include "pkg/installhandlerbackend.h"
#include "pkg/packagekitbackend.h"

#include <QDir>
#include <QSet>
#include <QFile>
#include <QJsonObject>
#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>
#include <QStandardPaths>
#include <QVariantList>

namespace Harpoon {

namespace {

const QString kHarpoonRepository = QStringLiteral("https://github.com/JuhaniLehtimaeki/Harpoon");

QVariantMap assetToVariant(const Asset &a)
{
    return {{QStringLiteral("name"), a.name},
            {QStringLiteral("url"), a.url},
            {QStringLiteral("size"), a.size},
            {QStringLiteral("sha256"), a.sha256}};
}

} // namespace

HarpoonController::HarpoonController(ControllerEnvironment env, QObject *parent)
    : QObject(parent)
    , m_cacheDir(env.cacheDir.isEmpty() ? defaultDownloadDirectory() : env.cacheDir)
    , m_applicationsDir(env.applicationsDir.isEmpty() ? QStringLiteral("/usr/share/applications") : env.applicationsDir)
    , m_iconsDir(env.iconsDir.isEmpty() ? QStringLiteral("/usr/share/icons/hicolor") : env.iconsDir)
    , m_device(env.device.arch.isEmpty() ? DeviceInfo::detect() : env.device)
    , m_store(env.dataDir.isEmpty() ? AppStore::defaultDirectory() : env.dataDir)
    , m_transport(env.transport)
    , m_runner(env.runner)
    , m_forcedBackend(env.backend)
    , m_settings(env.settings)
    , m_scheduler(env.scheduler)
    , m_backupDir(env.backupDir.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation)
                                          : env.backupDir)
{
    if (!m_transport) {
        m_ownTransport.reset(new NetworkTransport());
        m_transport = m_ownTransport.get();
    }
    if (!m_runner) {
        m_ownRunner.reset(new SystemProcessRunner());
        m_runner = m_ownRunner.get();
    }
    if (!m_settings)
        m_settings = new HarpoonSettings(QString(), this);
    if (!m_scheduler)
        m_scheduler = new BackgroundScheduler(QDBusConnection::sessionBus(), QString(), this);
    m_inspector.reset(new RpmInspector(*m_runner));
    // Update tokens in place: destroying the checker would orphan running checks.
    connect(m_settings, &HarpoonSettings::tokensChanged, this, [this]() {
        if (m_checker)
            m_checker->setSourceConfigs(tokenConfigs());
    });

    // Self-hosted servers come and go with the apps that use them.
    connect(&m_model, &QAbstractItemModel::rowsInserted, this, &HarpoonController::tokenTargetsChanged);
    connect(&m_model, &QAbstractItemModel::rowsRemoved, this, &HarpoonController::tokenTargetsChanged);
    connect(&m_model, &QAbstractItemModel::modelReset, this, &HarpoonController::tokenTargetsChanged);

    auto order = [this]() { m_model.setOrder(AppListModel::orderFromName(m_settings->appOrder())); };
    order();
    connect(m_settings, &HarpoonSettings::changed, this, order);

    // Re-apply the schedule only when its inputs change.
    auto schedule = std::make_shared<QPair<bool, int>>(m_settings->backgroundChecks(), m_settings->checkIntervalHours());
    connect(m_settings, &HarpoonSettings::changed, this, [this, schedule]() {
        const QPair<bool, int> now(m_settings->backgroundChecks(), m_settings->checkIntervalHours());
        if (now != *schedule) {
            *schedule = now;
            syncBackgroundSchedule();
        }
    });
}

HarpoonController::~HarpoonController() = default;

QVariantList HarpoonController::sources() const
{
    QVariantList out;
    for (const QString &id : m_registry.ids()) {
        const auto source = m_registry.create(id);
        out << QVariantMap{{QStringLiteral("id"), id}, {QStringLiteral("name"), source->displayName()}};
    }
    return out;
}

QVariantList HarpoonController::tokenTargets() const
{
    QVariantList out;
    QStringList seen;
    for (const QString &id : m_registry.ids()) {
        const auto source = m_registry.create(id);
        if (!source->usesToken())
            continue;
        seen << id;
        out << QVariantMap{{QStringLiteral("key"), id}, {QStringLiteral("name"), source->displayName()}};
    }
    for (const AppListModel::Entry &e : m_model.entries()) {
        const auto match = m_registry.match(e.app.url, e.app.sourceId);
        if (!match.ok() || !match.value.source->usesToken())
            continue;
        const QString key = match.value.source->tokenKey();
        if (seen.contains(key))
            continue;
        seen << key;
        out << QVariantMap{{QStringLiteral("key"), key},
                           {QStringLiteral("name"), QStringLiteral("%1 (%2)").arg(match.value.source->displayName(),
                                                                                  match.value.source->customHost())}};
    }
    return out;
}

AppChecker &HarpoonController::checker()
{
    if (!m_checker) {
        m_checker.reset(new AppChecker(m_registry, *m_transport, m_device));
        m_checker->setSourceConfigs(tokenConfigs());
    }
    return *m_checker;
}

QHash<QString, QVariantMap> HarpoonController::tokenConfigs() const
{
    return sourceConfigs(*m_settings, m_registry.ids(), false);
}

PackageBackend &HarpoonController::backend()
{
    if (m_forcedBackend)
        return *m_forcedBackend;
    if (m_settings->installBackend() == QLatin1String("handler")) {
        if (!m_handler)
            m_handler.reset(new InstallHandlerBackend());
        return *m_handler;
    }
    if (!m_packageKit)
        m_packageKit.reset(new PackageKitBackend());
    return *m_packageKit;
}

AppListModel::Entry HarpoonController::makeEntry(const App &app, const RpmInfo &installed) const
{
    AppListModel::Entry e;
    e.app = app;
    if (!app.temporaryId)
        e.installed = installed;
    e.status = updateStatusFor(app, e.installed);
    // A name the user chose wins; otherwise the installed app's own name,
    // else a tidied repository name.
    const bool renamed = app.name != App::fromUrl(app.url).name;
    const DesktopEntry desktop = e.installed.name.isEmpty()
                                     ? DesktopEntry()
                                     : findDesktopEntry(app.id, m_applicationsDir, m_iconsDir);
    e.displayName = renamed ? app.name : desktop.isValid() ? desktop.name : prettyAppName(app.name);
    e.iconPath = desktop.iconPath;
    // The background job could not update it: the same page and report as a
    // failed install here (AppListModel keeps one from this session first).
    const BackgroundFailure &failure = app.backgroundFailure;
    if (failure.isValid() && failure.version == app.latestVersion) {
        InstallProblem problem;
        problem.app = app;
        problem.installedEvr = e.installed.name.isEmpty() ? QString() : e.installed.evr.toString();
        problem.device = m_device;
        problem.backend = QStringLiteral("PackageKit");
        problem.error = Error::make(errorKindFromName(failure.kind), failure.message);
        problem.when = failure.when;
        e.installProblem = problemToVariant(problem);
        e.installProblem.insert(QStringLiteral("background"), true);
    }
    return e;
}

void HarpoonController::reload()
{
    reloadThen(nullptr);
}

void HarpoonController::reloadThen(std::function<void()> then)
{
    const QList<App> apps = m_store.loadAll();
    QStringList ids;
    for (const App &app : apps)
        if (!app.temporaryId)
            ids << app.id;
    // One rpm call for all apps; launching one per app is slow on a phone.
    // Without blocking: the window is up and should draw meanwhile.
    const int generation = ++m_reloads;
    m_inspector->installedPackagesAsync(this, ids, [this, apps, then, generation](
                                                        const Result<QHash<QString, RpmInfo>> &installed) {
        if (generation != m_reloads)
            return; // a newer reload is on its way
        QList<AppListModel::Entry> entries;
        for (const App &app : apps)
            entries << makeEntry(app, installed.value.value(app.id)); // empty when not installed (or rpm failed)
        m_model.setEntries(entries);
        if (!m_loaded) {
            m_loaded = true;
            emit loadedChanged();
        }
        if (then)
            then();
    });
}

void HarpoonController::refresh()
{
    // Every record the background job touched changed (its lastCheck at
    // least): ask rpm once for all of them, not once each.
    m_collectQueries = true;
    m_collectedQueries.clear();
    QSet<QString> onDisk;
    for (const App &app : m_store.loadAll()) {
        onDisk.insert(app.id);
        const AppListModel::Entry *e = m_model.entry(app.id);
        if (e && e->busy)
            continue; // its own operation writes it when it ends
        if (e) {
            if (e->app.toJson() != app.toJson())
                show(app);
            continue;
        }
        // New, or renamed from a temporary id by the background job.
        QString oldId;
        for (const AppListModel::Entry &other : m_model.entries())
            if (other.app.temporaryId && !other.busy && other.app.url.compare(app.url, Qt::CaseInsensitive) == 0)
                oldId = other.app.id;
        show(app, oldId);
        if (!oldId.isEmpty()) {
            onDisk.insert(oldId); // now this entry; nothing to remove
            emit appIdChanged(oldId, app.id);
        }
    }
    QStringList gone;
    for (const AppListModel::Entry &e : m_model.entries())
        if (!onDisk.contains(e.app.id) && !e.busy)
            gone << e.app.id;
    for (const QString &id : gone)
        m_model.remove(id);
    m_collectQueries = false;
    queryInstalled(m_collectedQueries);
    m_collectedQueries.clear();
}

void HarpoonController::show(const App &app, const QString &oldId, const RpmInfo *installed)
{
    if (installed) {
        m_model.upsert(makeEntry(app, *installed), oldId);
        return;
    }
    // Shown at once with what was known about its package, corrected when
    // rpm answers: rpm takes long enough on a phone to stall the UI.
    const AppListModel::Entry *before = m_model.entry(oldId.isEmpty() ? app.id : oldId);
    m_model.upsert(makeEntry(app, before && before->app.id == app.id ? before->installed : RpmInfo()), oldId);
    queryInstalled(app.id);
}

void HarpoonController::queryInstalled(const QString &id)
{
    if (m_collectQueries) {
        if (!m_collectedQueries.contains(id))
            m_collectedQueries << id;
        return;
    }
    queryInstalled(QStringList{id});
}

void HarpoonController::queryInstalled(const QStringList &ids)
{
    QHash<QString, int> generations;
    for (const QString &id : ids) {
        const AppListModel::Entry *e = m_model.entry(id);
        if (!e || e->app.temporaryId)
            continue;
        // Only the latest query for an app counts; answers can arrive out of order.
        generations.insert(id, ++m_installedQueries[id]);
    }
    if (generations.isEmpty())
        return;
    m_inspector->installedPackagesAsync(this, generations.keys(), [this, generations](
                                                                      const Result<QHash<QString, RpmInfo>> &r) {
        if (!r.ok())
            return;
        for (auto it = generations.constBegin(); it != generations.constEnd(); ++it) {
            const QString &id = it.key();
            if (m_installedQueries.value(id) != it.value())
                continue;
            m_installedQueries.remove(id);
            const AppListModel::Entry *current = m_model.entry(id);
            if (!current || current->app.temporaryId)
                continue;
            const RpmInfo info = r.value.value(id);
            if (info.nevra() == current->installed.nevra() && info.vendor == current->installed.vendor)
                continue;
            m_model.upsert(makeEntry(current->app, info));
        }
    });
}

bool HarpoonController::storeAndShow(const App &app, const QString &oldId, const RpmInfo *installed)
{
    const QString diskId = oldId.isEmpty() ? app.id : oldId;
    if (m_model.entry(diskId) && !m_store.contains(diskId)) {
        // Renamed or removed by the background job since we loaded it:
        // writing our copy back would recreate a stale record.
        refresh();
        emit operationFinished(app.id, false, tr("The app was changed in the background; try again."));
        return false;
    }
    const Error saved = oldId.isEmpty() || oldId == app.id ? m_store.save(app) : m_store.replace(oldId, app);
    if (!saved.ok()) {
        // Do not show what was not stored.
        emit operationFinished(app.id, false, saved.message);
        return false;
    }
    show(app, oldId, installed);
    if (!oldId.isEmpty() && oldId != app.id)
        emit appIdChanged(oldId, app.id);
    return true;
}

QVariantMap HarpoonController::parseAddLink(const QString &text) const
{
    const auto link = Harpoon::parseAddLink(text);
    if (!link.ok())
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), link.error.message}};
    // A source the registry does not know would only fail later.
    if (!link.value.sourceId.isEmpty() && !m_registry.ids().contains(link.value.sourceId))
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), tr("Unknown source type: %1").arg(link.value.sourceId)}};
    return {{QStringLiteral("ok"), true},
            {QStringLiteral("url"), link.value.url},
            {QStringLiteral("sourceId"), link.value.sourceId},
            {QStringLiteral("packageName"), link.value.packageName}};
}

QString HarpoonController::shareLink(const QString &id) const
{
    const AppListModel::Entry *e = m_model.entry(id);
    if (!e)
        return QString();
    const App &a = e->app;
    const auto match = m_registry.match(a.url, a.sourceId);
    if (!match.ok())
        return QString();
    AddLink link;
    link.url = match.value.standardUrl;
    const QString sourceId = match.value.source->id();
    if (sourceId == QLatin1String("RpmMdRepo"))
        link.packageName = a.settings.getString(Keys::packageName);
    // Name the source unless the URL alone leads to the same one. A web page
    // or a file always gets a harpoon:// link: as a plain address the phone
    // would open it in the browser (see isAppLink()), not in Harpoon.
    const auto detected = m_registry.match(link.url, QString());
    const bool webAddress = sourceId == QLatin1String("HTML") || sourceId == QLatin1String("DirectLink");
    if (webAddress || !detected.ok() || detected.value.source->id() != sourceId || !link.packageName.isEmpty())
        link.sourceId = sourceId;
    return link.sourceId.isEmpty() ? link.url : link.toString();
}

bool HarpoonController::isAppLink(const QString &text) const
{
    const auto link = Harpoon::parseAddLink(text);
    if (!link.ok())
        return false;
    const auto match = m_registry.match(link.value.url, link.value.sourceId);
    // The web page source takes any address; only a harpoon:// link that
    // names it makes a web page an app.
    if (!match.ok() || (match.value.source->id() == QLatin1String("HTML") && link.value.sourceId.isEmpty()))
        return false;
    // harpoon:// links are always for Harpoon. A web link is when it points
    // at the repository or its releases; an issue, a pull request or a file
    // in it is for the browser, though a source recognises the repository in
    // its address.
    if (text.trimmed().startsWith(QLatin1String("harpoon:"), Qt::CaseInsensitive))
        return true;
    QString path = QUrl(link.value.url).path();
    const QString repo = QUrl(match.value.standardUrl).path();
    while (path.endsWith(QLatin1Char('/')))
        path.chop(1);
    if (path.endsWith(QLatin1String(".git")))
        path.chop(4);
    if (path.compare(repo, Qt::CaseInsensitive) == 0 || repo.isEmpty())
        return true;
    if (!path.startsWith(repo + QLatin1Char('/'), Qt::CaseInsensitive))
        return true; // a source with addresses of its own shape (a direct link, Jenkins)
    static const QRegularExpression releases(QStringLiteral("^/(-/)?(releases|tags)(/.*)?$"));
    return releases.match(path.mid(repo.size())).hasMatch();
}

namespace {

// An RPM repository holds many apps: there the package name is part of the
// address. Other addresses are returned as they are.
QString addressWithPackage(const QString &standardUrl, const QString &packageName)
{
    QUrl url(standardUrl);
    QUrlQuery query(url);
    if (packageName.isEmpty())
        return standardUrl;
    query.removeAllQueryItems(QStringLiteral("package"));
    query.addQueryItem(QStringLiteral("package"), packageName);
    url.setQuery(query);
    return url.toString();
}

} // namespace

QVariantMap HarpoonController::inspectUrl(const QString &url, const QString &sourceId, const QString &packageName) const
{
    QVariantMap out;
    auto match = m_registry.match(url, sourceId);
    const bool repository = match.ok() && match.value.source->id() == QLatin1String("RpmMdRepo");
    if (repository)
        match.value.standardUrl = addressWithPackage(match.value.standardUrl, packageName.trimmed());
    out.insert(QStringLiteral("ok"), match.ok());
    if (!match.ok()) {
        out.insert(QStringLiteral("error"), match.error.message);
        return out;
    }
    out.insert(QStringLiteral("standardUrl"), match.value.standardUrl);
    out.insert(QStringLiteral("sourceId"), match.value.source->id());
    out.insert(QStringLiteral("sourceName"), match.value.source->displayName());
    for (const AppListModel::Entry &e : m_model.entries())
        if ((repository ? addressWithPackage(e.app.url, e.app.settings.getString(Keys::packageName)) : e.app.url)
                .compare(match.value.standardUrl, Qt::CaseInsensitive) == 0) {
            out.insert(QStringLiteral("ok"), false);
            out.insert(QStringLiteral("error"), tr("Already tracked as %1").arg(e.app.name));
            out.insert(QStringLiteral("existingId"), e.app.id);
        }
    return out;
}

void HarpoonController::beginCheck()
{
    if (m_checksRunning++ == 0)
        emit checkingChanged();
}

void HarpoonController::endCheck()
{
    if (--m_checksRunning == 0)
        emit checkingChanged();
}

void HarpoonController::addApp(const QString &url, const QString &sourceId, const QVariantMap &settings, bool force)
{
    addAppThen(url, sourceId, settings, force, [this](bool ok, const QString &idOrError, bool waiting,
                                                      const QString &name) {
        emit addFinished(ok, idOrError);
        if (ok && waiting)
            emit operationFinished(idOrError, true,
                                   tr("Added %1. No builds yet: Harpoon will offer it as soon as they are "
                                      "published.").arg(name));
    });
}

void HarpoonController::addAppThen(const QString &url, const QString &sourceId, const QVariantMap &settings, bool force,
                                   std::function<void(bool, const QString &, bool, const QString &)> done)
{
    const QVariantMap inspected = inspectUrl(url, sourceId, settings.value(QString::fromLatin1(Keys::packageName)).toString());
    if (!inspected.value(QStringLiteral("ok")).toBool()) {
        done(false, inspected.value(QStringLiteral("error")).toString(), false, QString());
        return;
    }
    App app = App::fromUrl(inspected.value(QStringLiteral("standardUrl")).toString(), sourceId);
    QVariantMap values;
    for (auto it = settings.constBegin(); it != settings.constEnd(); ++it)
        if (it.value().isValid() && !(it.value().type() == QVariant::String && it.value().toString().isEmpty()))
            values.insert(it.key(), it.value());
    app.settings = AppSettings(values);

    beginCheck();
    checker().check(app, [this, force, done](const App &checked, const Error &error) {
        endCheck();
        // A repository that is there but has no builds yet is tracked: it
        // becomes installable as soon as its developer publishes some.
        if (!error.ok() && !force && !isWaitingForBuilds(error)) {
            done(false, error.message, false, QString());
            return;
        }
        installedCandidates(checked, [this, checked, done](const QSet<QString> &installed) {
            App added = checked;
            adoptInstalled(added, installed);
            storeAndShow(added);
            done(true, added.id, added.waitingForBuilds, added.name);
        });
    });
}

void HarpoonController::installedCandidates(const App &app, std::function<void(const QSet<QString> &)> done)
{
    QStringList names;
    if (app.temporaryId)
        for (const Asset &asset : app.latestAssets) {
            const QString name = rpmNameFromFileName(asset.name);
            if (!name.isEmpty())
                names << name;
        }
    if (names.isEmpty()) {
        done(QSet<QString>());
        return;
    }
    m_inspector->installedPackagesAsync(this, names, [done](const Result<QHash<QString, RpmInfo>> &r) {
        QSet<QString> installed;
        for (auto it = r.value.constBegin(); it != r.value.constEnd(); ++it)
            installed.insert(it.key());
        done(installed);
    });
}

bool HarpoonController::adoptInstalled(App &app, const QSet<QString> &installed) const
{
    QStringList taken;
    for (const AppListModel::Entry &e : m_model.entries())
        if (e.app.id != app.id)
            taken << e.app.id;
    return adoptInstalledPackage(
        app, [&installed](const QString &name) { return installed.contains(name); }, taken);
}

void HarpoonController::check(const QString &id)
{
    const AppListModel::Entry *e = m_model.entry(id);
    if (!e || e->busy)
        return;
    m_model.setBusy(id, true, tr("Checking"));
    beginCheck();
    checker().check(e->app, [this, id](const App &checked, const Error &error) {
        endCheck();
        // Installed some other way since it was added: follow that package.
        installedCandidates(checked, [this, id, checked, error](const QSet<QString> &installed) {
            // The app may have been removed while the check ran.
            const AppListModel::Entry *current = m_model.entry(id);
            if (!current)
                return;
            // Take only what the check owns; settings or the name may have
            // been edited meanwhile.
            App merged = applyCheckResult(current->app, checked);
            adoptInstalled(merged, installed);
            // Not busy first: should the record have been renamed in the
            // background meanwhile, storeAndShow's refresh() must be able to
            // pair it with this row (it leaves busy rows alone), or the row
            // would spin for ever beside a second one.
            m_model.setBusy(id, false);
            storeAndShow(merged, id);
            // No banner: the list, the app page and the cover show a failed check.
            emit operationFinished(merged.id, error.ok(), QString());
        });
    });
}

void HarpoonController::checkAll()
{
    for (const AppListModel::Entry &e : m_model.entries())
        if (!e.busy)
            check(e.app.id);
    m_lastCheckAll = QDateTime::currentDateTimeUtc();
    emit checkingChanged();
}

void HarpoonController::checkStale(int maxAgeMinutes)
{
    const QDateTime limit = QDateTime::currentDateTimeUtc().addSecs(-qint64(maxAgeMinutes) * 60);
    for (const AppListModel::Entry &e : m_model.entries())
        if (!e.busy && (!e.app.lastCheck.isValid() || e.app.lastCheck < limit))
            check(e.app.id);
}

void HarpoonController::install(const QString &id, bool reinstall, bool downgrade)
{
    const AppListModel::Entry *e = m_model.entry(id);
    if (!e)
        return;
    if (e->busy) {
        emit operationFinished(id, false, tr("%1 is busy: %2").arg(e->app.name, e->stage));
        return;
    }
    const App app = e->app;
    const QString shownName = e->displayName.isEmpty() ? app.name : e->displayName;
    m_model.setBusy(id, true, tr("Preparing"));
    // What a report of a failure needs; the stage follows the installer.
    auto problem = std::make_shared<InstallProblem>();
    problem->app = app;
    if (!e->installed.name.isEmpty())
        problem->installedEvr = e->installed.evr.toString();
    problem->device = m_device;
    problem->backend = backend().name();

    auto *installer = new AppInstaller(m_downloader, *m_inspector, backend(), m_cacheDir, m_device, this);
    installer->setDownloadPreparer(checker().downloadPreparer(app));
    installer->setVerifier(checker().verifier(app));
    InstallOptions options;
    options.allowReinstall = reinstall;
    options.allowDowngrade = downgrade;
    installer->install(
        app, options,
        [this, id, problem](const QString &stage, qint64 done, qint64 total) {
            problem->stage = stage;
            m_model.setBusy(id, true, localizedStage(stage), total > 0 ? qreal(done) / qreal(total) : -1);
        },
        [this, id, installer, problem, shownName](const Result<InstallResult> &result) {
            installer->deleteLater();
            m_model.setBusy(id, false);
            if (!result.ok()) {
                // Declined by the user: nothing to report.
                if (result.error.kind == Error::Cancelled) {
                    emit operationFinished(id, false, result.error.message);
                    return;
                }
                // Not a failure: a question, asked on the app's page from now on.
                if (result.error.kind == Error::NeedsChoice) {
                    if (const AppListModel::Entry *asked = m_model.entry(id)) {
                        App app = recordToEdit(*asked);
                        app.exclusivePackages = result.value.app.exclusivePackages;
                        app.backgroundFailure = BackgroundFailure();
                        m_model.setInstallProblem(id, QVariantMap()); // of an earlier attempt
                        storeAndShow(app);
                    }
                    emit operationFinished(id, false, tr("%1: choose which package to install on the app's page").arg(shownName));
                    return;
                }
                problem->error = result.error;
                problem->when = QDateTime::currentDateTimeUtc();
                m_model.setInstallProblem(id, problemToVariant(*problem));
                // The error page tells the whole story; no banner as well.
                emit operationFinished(id, false, QString());
                emit installFailed(id);
                return;
            }
            const AppListModel::Entry *current = m_model.entry(id);
            if (!current) {
                // Stopped tracking while installing: the install itself stands.
                emit operationFinished(result.value.app.id, true,
                                       tr("Installed %1 %2").arg(shownName, result.value.installed.evr.toString()));
                return;
            }
            QString message = tr("Installed %1 %2").arg(shownName, result.value.installed.evr.toString());
            for (const QString &w : result.value.warnings)
                message += QLatin1Char('\n') + w;

            const QString newId = result.value.app.id;
            const AppListModel::Entry *other = newId != id ? m_model.entry(newId) : nullptr;
            const bool idTaken = other || (newId != id && m_store.contains(newId));
            const App merged = recordAfterInstall(current->app, result.value, idTaken);
            if (idTaken) {
                message += QLatin1Char('\n')
                           + tr("This package is also tracked as \"%1\"; remove one of the two.")
                                 .arg(other ? other->app.name : newId);
                storeAndShow(merged);
                m_model.setInstallProblem(id, QVariantMap()); // it did install
                emit operationFinished(id, true, message);
                return;
            }
            storeAndShow(merged, id, merged.id == result.value.installed.name ? &result.value.installed : nullptr);
            m_model.setInstallProblem(newId, QVariantMap());
            emit operationFinished(newId, true, message);
        });
}

QString HarpoonController::styledNotes(const QString &id, const QString &changelog) const
{
    // appDetails() is read again for every change of the app; the notes only
    // change with a new release.
    auto it = m_styledNotes.constFind(id);
    if (it != m_styledNotes.constEnd() && it->first == changelog)
        return it->second;
    const QString styled = releaseNotesToStyledText(changelog);
    m_styledNotes.insert(id, qMakePair(changelog, styled));
    return styled;
}

QVariantMap HarpoonController::appProgress(const QString &id) const
{
    const AppListModel::Entry *e = m_model.entry(id);
    if (!e)
        return QVariantMap();
    return {{QStringLiteral("busy"), e->busy}, {QStringLiteral("stage"), e->stage}, {QStringLiteral("progress"), e->progress}};
}

QVariantMap HarpoonController::installProblem(const QString &id) const
{
    const AppListModel::Entry *e = m_model.entry(id);
    return e ? e->installProblem : QVariantMap();
}

QString HarpoonController::problemAdvice(const Error &error) const
{
    const QString missing = missingDependency(error);
    if (!missing.isEmpty())
        return tr("The app needs %1, which is not installed and which none of this phone's software repositories "
                  "offer. The app's instructions may say where to get it; if not, ask the app's developer. It may "
                  "also need a newer SailfishOS.").arg(missing);
    switch (error.kind) {
    case Error::Network:
    case Error::Http:
    case Error::Download:
    case Error::RateLimited:
        return tr("The package could not be downloaded. Check the connection and try again.");
    case Error::Checksum:
        return tr("The downloaded package does not match the checksum its developer published. Try again; if it "
                  "happens again, tell the app's developer.");
    case Error::Verification:
        return tr("Harpoon could not confirm who built this package, and the app's settings refuse packages that are "
                  "not verified. Tell the app's developer, or change Check build provenance in the app's settings.");
    case Error::IdChanged:
        return tr("The release's package has a different name from the installed one. If the app was renamed, turn on "
                  "Allow a different package name in the app's advanced settings and try again; otherwise tell the "
                  "app's developer.");
    case Error::WrongArch:
    case Error::Package:
    case Error::NoAsset:
        return tr("The release's package does not fit this phone or could not be read. This is most likely for the "
                  "app's developer to fix: send them the report below.");
    case Error::NotAuthorized:
        return tr("The system did not let Harpoon install the package. Check that Settings > Untrusted software "
                  "allows installing it, then try again.");
    case Error::Busy:
        return tr("Another installation was running. Wait for it to finish and try again.");
    case Error::Downgrade:
    case Error::AlreadyInstalled:
        return tr("The package's version does not fit the installed one. Try Reinstall on the app's page.");
    default:
        return tr("The package manager did not install the package. The report below says why; if it does not "
                  "help, send it to Harpoon's maintainer.");
    }
}

QVariantMap HarpoonController::problemToVariant(const InstallProblem &problem) const
{
    const QString report = installProblemReport(problem);
    const QString title = installProblemTitle(problem);
    return {
        {QStringLiteral("updating"), !problem.installedEvr.isEmpty()},
        {QStringLiteral("appName"), problem.app.name},
        {QStringLiteral("version"), problem.app.latestVersion},
        {QStringLiteral("message"), problem.error.message},
        {QStringLiteral("kind"), errorKindName(problem.error.kind)},
        {QStringLiteral("advice"), problemAdvice(problem.error)},
        {QStringLiteral("appProblem"), isAppPackageProblem(problem.error)},
        {QStringLiteral("title"), title},
        {QStringLiteral("report"), report},
        {QStringLiteral("issueUrl"), newIssueUrl(kHarpoonRepository, title, report).toString(QUrl::FullyEncoded)},
        {QStringLiteral("appUrl"), problem.app.url},
        {QStringLiteral("when"), problem.when},
    };
}

QString HarpoonController::localizedStage(const QString &stage) const
{
    // AppInstaller reports its stages in English (it is also used by the CLI).
    const auto rest = [&stage](const char *prefix) { return stage.mid(int(qstrlen(prefix))); };
    if (stage.startsWith(QLatin1String("Downloading ")))
        return tr("Downloading %1").arg(rest("Downloading "));
    if (stage.startsWith(QLatin1String("Verifying ")))
        return tr("Verifying %1").arg(rest("Verifying "));
    if (stage.startsWith(QLatin1String("Installing ")))
        return tr("Installing %1").arg(rest("Installing "));
    if (stage == QLatin1String("Checking packages"))
        return tr("Checking packages");
    return stage;
}

void HarpoonController::updateAll()
{
    for (const AppListModel::Entry &e : m_model.entries())
        if (e.status.state == UpdateState::UpdateAvailable && !e.app.settings.getBool(Keys::trackOnly) && !e.busy
            && !e.needsBuildChoice) // waits for the user's choice
            install(e.app.id);
}

void HarpoonController::uninstall(const QString &id)
{
    const AppListModel::Entry *e = m_model.entry(id);
    if (!e)
        return;
    if (e->busy) {
        emit operationFinished(id, false, tr("%1 is busy: %2").arg(e->app.name, e->stage));
        return;
    }
    const App app = e->app;
    const QString shownName = e->displayName.isEmpty() ? app.name : e->displayName;
    m_model.setBusy(id, true, tr("Uninstalling"));
    auto *installer = new AppInstaller(m_downloader, *m_inspector, backend(), m_cacheDir, m_device, this);
    installer->uninstall(app, [this, id, installer, shownName](const Error &error) {
        installer->deleteLater();
        m_model.setBusy(id, false);
        if (const AppListModel::Entry *current = m_model.entry(id)) {
            // Gone when every package was removed; otherwise ask rpm.
            const RpmInfo none;
            show(current->app, QString(), error.ok() ? &none : nullptr);
        }
        emit operationFinished(id, error.ok(), error.ok() ? tr("Uninstalled %1").arg(shownName) : error.message);
    });
}

void HarpoonController::removeApp(const QString &id)
{
    const Error removed = m_store.remove(id);
    if (!removed.ok()) {
        emit operationFinished(id, false, removed.message);
        return;
    }
    m_model.remove(id);
}

App HarpoonController::recordToEdit(const AppListModel::Entry &e) const
{
    // The record on disk: the background job may have checked or updated the
    // app since the list read it (new release data, receipt, announcement).
    // Editing the list's copy would write those back to what they were.
    const auto stored = m_store.load(e.app.id);
    return stored.ok() && stored.value.url == e.app.url ? stored.value : e.app;
}

void HarpoonController::acknowledge(const QString &id)
{
    const AppListModel::Entry *e = m_model.entry(id);
    if (!e)
        return;
    App app = recordToEdit(*e);
    app.acknowledgedVersion = app.latestVersion;
    storeAndShow(app);
}

void HarpoonController::setAppSetting(const QString &id, const QString &key, const QVariant &value)
{
    const AppListModel::Entry *e = m_model.entry(id);
    if (!e || key.isEmpty())
        return;
    App app = recordToEdit(*e);
    QVariantMap values = app.settings.values();
    if (!value.isValid() || value.isNull() || (value.type() == QVariant::String && value.toString().isEmpty()))
        values.remove(key);
    else
        values.insert(key, value);
    app.settings = AppSettings(values);
    storeAndShow(app);
}

void HarpoonController::chooseBuild(const QString &id, const QString &key)
{
    const AppListModel::Entry *e = m_model.entry(id);
    if (!e || e->busy)
        return;
    for (const BuildChoice &choice : buildChoices(e->app)) {
        if (choice.key != key)
            continue;
        App app = recordToEdit(*e);
        app.settings = withBuildChoice(app.settings, choice);
        storeAndShow(app);
        // The release's packages through the new filter.
        check(id);
        return;
    }
}

void HarpoonController::setAppName(const QString &id, const QString &name)
{
    const AppListModel::Entry *e = m_model.entry(id);
    if (!e)
        return;
    App app = recordToEdit(*e);
    // Empty: back to the automatic name.
    app.name = name.trimmed().isEmpty() ? App::fromUrl(app.url).name : name.trimmed();
    storeAndShow(app);
}

void HarpoonController::setAppAddress(const QString &id, const QString &url, const QString &sourceId)
{
    const AppListModel::Entry *e = m_model.entry(id);
    if (!e || e->busy) {
        emit addressChangeFinished(id, false, tr("The app is busy; try again."));
        return;
    }
    const QVariantMap inspected = inspectUrl(url, sourceId);
    const QString existing = inspected.value(QStringLiteral("existingId")).toString();
    if (!inspected.value(QStringLiteral("ok")).toBool() && (existing.isEmpty() || existing != id)) {
        emit addressChangeFinished(id, false, inspected.value(QStringLiteral("error")).toString());
        return;
    }
    const QString standardUrl = inspected.value(QStringLiteral("standardUrl")).toString();
    m_model.setBusy(id, true, tr("Checking"));
    beginCheck();
    checker().check(e->app.movedTo(standardUrl, sourceId), [this, id, standardUrl, sourceId](const App &checked,
                                                                                             const Error &error) {
        endCheck();
        if (!error.ok() && !isWaitingForBuilds(error)) {
            m_model.setBusy(id, false);
            emit addressChangeFinished(id, false, error.message);
            return;
        }
        installedCandidates(checked, [this, id, standardUrl, sourceId, checked](const QSet<QString> &installed) {
            const AppListModel::Entry *current = m_model.entry(id);
            if (!current)
                return; // removed while the check ran
            // Settings or the name may have been edited meanwhile.
            App moved = applyCheckResult(current->app.movedTo(standardUrl, sourceId), checked);
            adoptInstalled(moved, installed);
            m_model.setBusy(id, false); // see check()
            if (!storeAndShow(moved, id)) {
                emit addressChangeFinished(id, false, tr("The app was changed in the background; try again."));
                return;
            }
            emit addressChangeFinished(moved.id, true, QString());
            emit tokenTargetsChanged(); // perhaps another server now
        });
    });
}

void HarpoonController::trackSelfOnce()
{
    if (m_settings->selfAdded())
        return;
    const QString self = kHarpoonRepository;
    if (!inspectUrl(self).value(QStringLiteral("existingId")).toString().isEmpty()) {
        m_settings->setSelfAdded(true); // added by hand already
        return;
    }
    // Its updates come from this repository's release workflow, from a tag:
    // a build from anywhere else is reported. ("Refuse" would also stop
    // self-updates should Sigstore's trusted root, built in, be replaced.)
    const QVariantMap provenance{
        {QString::fromLatin1(Keys::githubBuildVerificationMode), QStringLiteral("audit")},
        {QString::fromLatin1(Keys::attestationWorkflow), QStringLiteral("release.yml")},
        {QString::fromLatin1(Keys::attestationRefRegEx), QStringLiteral("refs/tags/.*")},
    };
    // Quietly, and only counted once it worked: offline, the first start
    // would otherwise begin with a failed check, and the next start tries
    // again instead.
    addAppThen(self, QString(), provenance, false, [this](bool ok, const QString &, bool, const QString &) {
        if (ok)
            m_settings->setSelfAdded(true);
    });
}

QVariantMap HarpoonController::appDetails(const QString &id) const
{
    const AppListModel::Entry *e = m_model.entry(id);
    if (!e)
        return QVariantMap();
    const App &a = e->app;
    QVariantList assets;
    for (const Asset &asset : a.latestAssets)
        assets << assetToVariant(asset);
    QString buildPackage;
    QVariantList builds;
    // Different packages, or several builds of one.
    const bool choosePackage = !packageChoices(a.latestAssets, a.exclusivePackages).isEmpty();
    if (!choosePackage)
        buildChoices(a.latestAssets, &buildPackage);
    for (const BuildChoice &choice : buildChoices(a))
        builds << QVariantMap{{QStringLiteral("assetName"), choice.assetName},
                              {QStringLiteral("key"), choice.key},
                              {QStringLiteral("label"), choice.label},
                              {QStringLiteral("installed"), choosePackage && !e->installed.name.isEmpty()
                                                                && choice.label.split(QStringLiteral(" + ")).contains(e->installed.name)}};
    QString sourceName = a.sourceId;
    QString effectiveSourceId = a.sourceId;
    const auto match = m_registry.match(a.url, a.sourceId);
    if (match.ok()) {
        sourceName = match.value.source->displayName();
        effectiveSourceId = match.value.source->id();
    }
    return {
        {QStringLiteral("appId"), a.id},
        {QStringLiteral("temporaryId"), a.temporaryId},
        {QStringLiteral("name"), e->displayName.isEmpty() ? a.name : e->displayName},
        // The stored name: the automatic one unless the user renamed the app.
        {QStringLiteral("customName"), a.name != App::fromUrl(a.url).name ? a.name : QString()},
        {QStringLiteral("icon"), e->iconPath},
        {QStringLiteral("changelogText"), styledNotes(a.id, a.changelog)},
        {QStringLiteral("author"), a.author},
        {QStringLiteral("url"), a.url},
        {QStringLiteral("sourceId"), a.sourceId},
        {QStringLiteral("sourceName"), sourceName},
        {QStringLiteral("effectiveSourceId"), effectiveSourceId},
        {QStringLiteral("state"), int(AppListModel::toState(e->status.state))},
        {QStringLiteral("installedVersion"), e->status.installedVersion},
        {QStringLiteral("installedVendor"), e->installed.vendor},
        {QStringLiteral("latestVersion"), a.latestVersion},
        {QStringLiteral("latestTag"), a.latestTag},
        {QStringLiteral("latestTitle"), a.latestTitle},
        {QStringLiteral("latestDate"), a.latestDate},
        {QStringLiteral("prerelease"), a.latestPrerelease},
        {QStringLiteral("changelog"), a.changelog},
        {QStringLiteral("releasePageUrl"), a.releasePageUrl},
        {QStringLiteral("assets"), assets},
        {QStringLiteral("lastCheck"), a.lastCheck},
        {QStringLiteral("lastError"), a.lastError},
        {QStringLiteral("waitingForBuilds"), a.waitingForBuilds},
        {QStringLiteral("installProblem"), e->installProblem},
        {QStringLiteral("buildPackage"), buildPackage},
        {QStringLiteral("buildChoices"), builds},
        {QStringLiteral("choosePackage"), choosePackage},
        {QStringLiteral("stateReason"), e->status.reason},
        {QStringLiteral("offeredPackageVersion"), e->status.offeredPackageVersion},
        {QStringLiteral("trackOnly"), a.settings.getBool(Keys::trackOnly)},
        {QStringLiteral("acknowledgedVersion"), a.acknowledgedVersion},
        {QStringLiteral("receiptEvr"), a.receipt.evr},
        {QStringLiteral("receiptInstalledAt"), a.receipt.installedAt},
        {QStringLiteral("receiptVerification"), a.receipt.verification},
        {QStringLiteral("settings"), a.settings.values()},
        {QStringLiteral("busy"), e->busy},
        {QStringLiteral("stage"), e->stage},
        {QStringLiteral("progress"), e->progress},
    };
}

} // namespace Harpoon

namespace Harpoon {

void HarpoonController::syncBackgroundSchedule()
{
    m_scheduler->apply(m_settings->backgroundChecks(), m_settings->checkIntervalHours(), [this](const Error &e) {
        if (!e.ok())
            emit backgroundError(e.message);
    });
}

QVariantMap HarpoonController::exportBackup(bool includeTokens)
{
    QList<App> apps;
    for (const AppListModel::Entry &e : m_model.entries())
        apps << e.app;
    const Backup backup = Backup::create(apps, m_settings->exportable(includeTokens), includeTokens);

    QDir().mkpath(m_backupDir);
    const QString path = m_backupDir + QStringLiteral("/harpoon-backup-")
                         + QDate::currentDate().toString(Qt::ISODate) + QStringLiteral(".json");
    const Error written = backup.writeTo(path, includeTokens);
    if (!written.ok())
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), written.message}};
    return {{QStringLiteral("ok"), true}, {QStringLiteral("path"), path}, {QStringLiteral("count"), backup.apps.size()}};
}

QVariantMap HarpoonController::importBackup(const QString &pathOrUrl, bool withSettings)
{
    const QString path = pathOrUrl.startsWith(QLatin1String("file:")) ? QUrl(pathOrUrl).toLocalFile() : pathOrUrl;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), tr("Cannot read %1: %2").arg(path, file.errorString())}};
    const auto backup = Backup::fromJson(file.readAll());
    if (!backup.ok())
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), backup.error.message}};

    QList<App> existing;
    for (const AppListModel::Entry &e : m_model.entries())
        existing << e.app;
    const ImportResult merged = mergeBackupApps(existing, backup.value.apps);
    for (const App &app : merged.added)
        storeAndShow(app);
    if (withSettings)
        m_settings->restore(backup.value.settings);
    // Imported apps carry no release data; fetch it.
    for (const App &app : merged.added)
        check(app.id);
    return {{QStringLiteral("ok"), true},
            {QStringLiteral("added"), merged.added.size()},
            {QStringLiteral("skipped"), merged.skipped}};
}

} // namespace Harpoon
