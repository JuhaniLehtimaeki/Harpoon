#include "faketransport.h"
#include "fakerpmdb.h"
#include "minihttpserver.h"
#include "rpmfactory.h"

#include "harpooncontroller.h"
#include "harpoondbus.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

using namespace Harpoon;

namespace {

class RecordingBackend : public PackageBackend
{
public:
    explicit RecordingBackend(FakeRpmDb &db) : m_db(db), m_inspector(db) {}
    QString name() const override { return QStringLiteral("recording"); }
    bool isSilent() const override { return true; }
    void installFiles(const QStringList &paths, const InstallOptions &, Done done) override
    {
        installs << paths;
        if (!failNext.ok()) {
            const Error e = failNext;
            failNext = Error();
            done(e);
            return;
        }
        for (const QString &p : paths) {
            const auto info = m_inspector.inspectFile(p);
            if (info.ok())
                m_db.installed.insert(info.value.name, info.value);
        }
        done(Error());
    }
    void removePackages(const QStringList &names, Done done) override
    {
        removals << names;
        for (const QString &name : names)
            m_db.installed.remove(name);
        done(Error());
    }
    QList<QStringList> installs;
    QStringList removals;
    Error failNext; // the next install fails with this

private:
    FakeRpmDb &m_db;
    RpmInspector m_inspector;
};

// Answers like FakeTransport, but later from the event loop, as the real
// network does; lets tests act while a check is in flight.
class DelayedTransport : public HttpTransport
{
public:
    explicit DelayedTransport(HttpTransport &inner) : m_inner(inner) {}
    void get(const HttpRequest &request, Callback done) override
    {
        ++pending;
        m_inner.get(request, [this, done](const HttpResponse &r) {
            QTimer::singleShot(50, [this, done, r]() {
                --pending;
                done(r);
            });
        });
    }
    int pending = 0;

private:
    HttpTransport &m_inner;
};

QByteArray readFile(const QString &path)
{
    QFile f(path);
    f.open(QIODevice::ReadOnly);
    return f.readAll();
}

} // namespace

class TestController : public QObject
{
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> m_dir;
    std::unique_ptr<FakeTransport> m_transport;
    std::unique_ptr<FakeRpmDb> m_db;
    std::unique_ptr<RecordingBackend> m_backend;
    std::unique_ptr<HarpoonSettings> m_settings;
    std::unique_ptr<BackgroundScheduler> m_scheduler;
    std::unique_ptr<HarpoonController> m_controller;

    void makeController()
    {
        ControllerEnvironment env;
        env.dataDir = m_dir->filePath(QStringLiteral("data/apps"));
        env.cacheDir = m_dir->filePath(QStringLiteral("cache"));
        env.device.arch = QStringLiteral("aarch64");
        env.device.osVersion = QStringLiteral("5.0.0.62");
        env.transport = m_transport.get();
        env.runner = m_db.get();
        env.backend = m_backend.get();
        env.settings = m_settings.get();
        env.scheduler = m_scheduler.get();
        env.backupDir = m_dir->filePath(QStringLiteral("documents"));
        env.applicationsDir = m_dir->filePath(QStringLiteral("applications"));
        env.iconsDir = m_dir->filePath(QStringLiteral("icons"));
        m_controller.reset(new HarpoonController(env));
        m_controller->reload();
    }

    bool addApp(const QString &url, const QVariantMap &settings = QVariantMap(), QString *idOrError = nullptr)
    {
        QSignalSpy spy(m_controller.get(), &HarpoonController::addFinished);
        m_controller->addApp(url, QString(), settings);
        if (spy.isEmpty() && !spy.wait(5000))
            return false;
        if (idOrError)
            *idOrError = spy.first().at(1).toString();
        return spy.first().at(0).toBool();
    }

private slots:
    void init()
    {
        m_dir.reset(new QTemporaryDir);
        m_transport.reset(new FakeTransport);
        m_db.reset(new FakeRpmDb);
        m_backend.reset(new RecordingBackend(*m_db));
        m_settings.reset(new HarpoonSettings(m_dir->filePath(QStringLiteral("config/harpoon.conf"))));
        // No bus: systemd calls fail fast and nothing touches ~/.config.
        m_scheduler.reset(new BackgroundScheduler(QDBusConnection(QStringLiteral("none")),
                                                  m_dir->filePath(QStringLiteral("xdg-config"))));
        m_transport->respondFixture(
            QStringLiteral("https://api.github.com/repos/sailfishos-chum/sailfishos-chum-gui/releases?per_page=100"),
            QStringLiteral("github/chum-gui-releases.json"));
        makeController();
    }

    void settingsDefaultsAndPrivacy()
    {
        QCOMPARE(m_settings->installBackend(), QStringLiteral("packagekit"));
        QVERIFY(m_settings->backgroundChecks());
        QCOMPARE(m_settings->checkIntervalHours(), 6);
        m_settings->setInstallBackend(QStringLiteral("bogus"));
        QCOMPARE(m_settings->installBackend(), QStringLiteral("packagekit"));
        m_settings->setInstallBackend(QStringLiteral("handler"));
        m_settings->setCheckIntervalHours(1000);
        QCOMPARE(m_settings->checkIntervalHours(), 168);
        m_settings->setToken(QStringLiteral("GitHub"), QStringLiteral(" abc "));
        QCOMPARE(m_settings->token(QStringLiteral("GitHub")), QStringLiteral("abc"));

        HarpoonSettings reread(m_settings->filePath());
        QCOMPARE(reread.installBackend(), QStringLiteral("handler"));
        QCOMPARE(reread.token(QStringLiteral("GitHub")), QStringLiteral("abc"));
        const auto perms = QFileInfo(m_settings->filePath()).permissions();
        QVERIFY(!(perms & QFileDevice::ReadOther));
        QVERIFY(!(perms & QFileDevice::ReadGroup));
    }

    void addCheckAndList()
    {
        QString id;
        QVERIFY(addApp(QStringLiteral("https://github.com/sailfishos-chum/sailfishos-chum-gui"), {}, &id));
        AppListModel *model = m_controller->apps();
        QCOMPARE(model->count(), 1);
        const QModelIndex idx = model->index(0);
        QCOMPARE(model->data(idx, AppListModel::IdRole).toString(), id);
        // Not installed: a name tidied from the repository's.
        QCOMPARE(model->data(idx, AppListModel::NameRole).toString(), QStringLiteral("Sailfishos Chum Gui"));
        QCOMPARE(model->data(idx, AppListModel::LatestVersionRole).toString(), QStringLiteral("0.6.12-1"));
        QCOMPARE(model->data(idx, AppListModel::StateRole).toInt(), int(AppListModel::NotInstalled));

        // Persisted, and reloads identically.
        makeController();
        QCOMPARE(m_controller->apps()->count(), 1);

        // Duplicates are refused before any network call.
        const QVariantMap dup = m_controller->inspectUrl(QStringLiteral("github.com/sailfishos-chum/sailfishos-chum-gui"));
        QVERIFY(!dup.value(QStringLiteral("ok")).toBool());
        QCOMPARE(dup.value(QStringLiteral("existingId")).toString(), id);
    }

    void addFailures()
    {
        QString error;
        QVERIFY(!addApp(QStringLiteral("https://example.com/x/y"), {}, &error));
        QVERIFY(error.contains(QLatin1String("example.com")));
        QVERIFY(!addApp(QStringLiteral("https://github.com/nobody/nothing"), {}, &error));
        QVERIFY2(error.startsWith(QLatin1String("Repository not found. If it is private, add a GitHub access token")),
                 qPrintable(error));
        QCOMPARE(m_controller->apps()->count(), 0);
    }

    void installedStateAndUpdates()
    {
        RpmInfo installed;
        installed.name = QStringLiteral("sailfishos-chum-gui");
        installed.evr = parseEvr(QStringLiteral("0.6.11-1"));
        installed.arch = QStringLiteral("aarch64");
        m_db->installed.insert(installed.name, installed);

        QString id;
        QVERIFY(addApp(QStringLiteral("https://github.com/sailfishos-chum/sailfishos-chum-gui"), {}, &id));
        // Already installed (from Chum, by hand...): the app takes the package's
        // name at once instead of waiting for Harpoon to install it.
        QCOMPARE(id, installed.name);
        QCOMPARE(m_controller->apps()->updatesCount(), 1);
        m_controller->reload();
        QCOMPARE(m_controller->apps()->updatesCount(), 1);
        const QVariantMap details = m_controller->appDetails(installed.name);
        QCOMPARE(details.value(QStringLiteral("installedVersion")).toString(), QStringLiteral("0.6.11-1"));
        QCOMPARE(details.value(QStringLiteral("state")).toInt(), int(AppListModel::UpdateAvailable));
        QVERIFY(details.value(QStringLiteral("changelog")).toString().contains(QLatin1String("Fix crash")));
        QCOMPARE(details.value(QStringLiteral("sourceName")).toString(), QStringLiteral("GitHub"));
    }

    void checkRecordsErrors()
    {
        QVERIFY(addApp(QStringLiteral("https://github.com/sailfishos-chum/sailfishos-chum-gui")));
        const QString id = m_controller->apps()->data(m_controller->apps()->index(0), AppListModel::IdRole).toString();
        HttpResponse limited;
        limited.status = 429;
        limited.headers.insert("retry-after", "60");
        m_transport->respond(
            QStringLiteral("https://api.github.com/repos/sailfishos-chum/sailfishos-chum-gui/releases?per_page=100"), limited);
        QSignalSpy spy(m_controller.get(), &HarpoonController::operationFinished);
        m_controller->check(id);
        QTRY_COMPARE(spy.count(), 1);
        QVERIFY(!spy.first().at(1).toBool());
        QVERIFY(spy.first().at(2).toString().isEmpty()); // shown in place, not as a banner
        QCOMPARE(m_controller->apps()->failedCount(), 1);
        const QModelIndex idx = m_controller->apps()->index(0);
        QVERIFY(m_controller->apps()->data(idx, AppListModel::LastErrorRole).toString().contains(QLatin1String("Rate limited")));
        // The previous result is kept.
        QCOMPARE(m_controller->apps()->data(idx, AppListModel::LatestVersionRole).toString(), QStringLiteral("0.6.12-1"));
        QVERIFY(!m_controller->checking());
    }

    void tokensReachTheSource()
    {
        m_settings->setToken(QStringLiteral("GitHub"), QStringLiteral("secret"));
        QVERIFY(addApp(QStringLiteral("https://github.com/sailfishos-chum/sailfishos-chum-gui")));
        QCOMPARE(m_transport->requests.last().header("Authorization"), QByteArray("Bearer secret"));
    }

    void settingsPerApp()
    {
        QVERIFY(addApp(QStringLiteral("https://github.com/sailfishos-chum/sailfishos-chum-gui"),
                       {{QStringLiteral("includePrereleases"), true}, {QStringLiteral("assetFilterRegEx"), QString()}}));
        const QString id = m_controller->apps()->data(m_controller->apps()->index(0), AppListModel::IdRole).toString();
        QCOMPARE(m_controller->apps()->data(m_controller->apps()->index(0), AppListModel::LatestVersionRole).toString(),
                 QStringLiteral("0.7.0-0.rc1"));
        QVariantMap s = m_controller->appDetails(id).value(QStringLiteral("settings")).toMap();
        QVERIFY(s.value(QStringLiteral("includePrereleases")).toBool());
        QVERIFY(!s.contains(QStringLiteral("assetFilterRegEx"))); // empty values are not stored

        m_controller->setAppSetting(id, QStringLiteral("includePrereleases"), QVariant());
        m_controller->setAppSetting(id, QStringLiteral("trackOnly"), true);
        s = m_controller->appDetails(id).value(QStringLiteral("settings")).toMap();
        QVERIFY(!s.contains(QStringLiteral("includePrereleases")));
        QCOMPARE(m_controller->apps()->updatesCount(), 1); // track-only, not acknowledged
        m_controller->acknowledge(id);
        QCOMPARE(m_controller->apps()->updatesCount(), 0);

        m_controller->setAppName(id, QStringLiteral("  Chum  "));
        QCOMPARE(m_controller->appDetails(id).value(QStringLiteral("name")).toString(), QStringLiteral("Chum"));
    }

    void choosingOneOfSeveralBuilds()
    {
        // Issue #5: every release has an "openrepos" and a "store" build.
        QJsonArray assets;
        for (const char *variant : {"openrepos", "store"}) {
            const QString name = QStringLiteral("harbour-bitsailor-1.8.1-1.aarch64-%1.rpm").arg(QLatin1String(variant));
            assets << QJsonObject{{QStringLiteral("name"), name},
                                  {QStringLiteral("browser_download_url"),
                                   QStringLiteral("https://github.com/RikudouSage/harbour-bitsailor/releases/download/v1.8.1/") + name},
                                  {QStringLiteral("size"), 1000}};
        }
        QJsonObject release{{QStringLiteral("tag_name"), QStringLiteral("v1.8.1")},
                            {QStringLiteral("published_at"), QStringLiteral("2026-10-01T00:00:00Z")},
                            {QStringLiteral("assets"), assets}};
        m_transport->respondJson(QStringLiteral("https://api.github.com/repos/RikudouSage/harbour-bitsailor/releases?per_page=100"),
                                 QJsonDocument(QJsonArray{release}).toJson());
        QString id;
        QVERIFY(addApp(QStringLiteral("https://github.com/RikudouSage/harbour-bitsailor"), {}, &id));
        AppListModel *model = m_controller->apps();
        QVariantMap details = m_controller->appDetails(id);
        QCOMPARE(details.value(QStringLiteral("buildPackage")).toString(), QStringLiteral("harbour-bitsailor"));
        const QVariantList choices = details.value(QStringLiteral("buildChoices")).toList();
        QCOMPARE(choices.size(), 2);
        QCOMPARE(choices.first().toMap().value(QStringLiteral("label")).toString(), QStringLiteral("openrepos"));
        QVERIFY(model->data(model->index(model->indexOf(id)), AppListModel::NeedsBuildChoiceRole).toBool());

        // Installing anyway stops before downloading anything, saying why.
        QSignalSpy failed(m_controller.get(), &HarpoonController::installFailed);
        m_controller->install(id);
        QTRY_COMPARE(failed.count(), 1);
        QVERIFY(m_controller->installProblem(id).value(QStringLiteral("message")).toString()
                    .contains(QLatin1String("several builds of harbour-bitsailor")));
        QVERIFY(m_backend->installs.isEmpty());
        // Update all leaves it for the user.
        m_controller->updateAll();
        QVERIFY(!model->entry(id)->busy);

        // The choice becomes a filter, and the next check finds one build.
        m_controller->chooseBuild(id, choices.first().toMap().value(QStringLiteral("key")).toString());
        QTRY_VERIFY(!m_controller->checking());
        const App &app = model->entry(id)->app;
        QVERIFY(app.settings.getBool(Keys::invertAssetFilter));
        QCOMPARE(app.latestAssets.size(), 1);
        QCOMPARE(app.latestAssets.first().name, QStringLiteral("harbour-bitsailor-1.8.1-1.aarch64-openrepos.rpm"));
        QVERIFY(m_controller->appDetails(id).value(QStringLiteral("buildChoices")).toList().isEmpty());
        QVERIFY(!model->data(model->index(model->indexOf(id)), AppListModel::NeedsBuildChoiceRole).toBool());
    }

    void repositoryPackagesAreSeparateApps()
    {
        // One RPM repository, several apps: the package name tells them apart.
        const QString base = QStringLiteral("https://repo.example.org/obs");
        m_transport->respondFixture(base + QStringLiteral("/repodata/repomd.xml"), QStringLiteral("rpmmd/repomd.xml"));
        m_transport->respondFixture(base + QStringLiteral("/repodata/primary.xml.gz"), QStringLiteral("rpmmd/primary.xml.gz"));
        const QString source = QStringLiteral("RpmMdRepo");
        const QString first = QStringLiteral("harbour-first");
        const QString second = QStringLiteral("harbour-second");
        auto add = [&](const QString &package) {
            QSignalSpy spy(m_controller.get(), &HarpoonController::addFinished);
            // "Add anyway": what the repository holds does not matter here.
            m_controller->addApp(base, source, {{QString::fromLatin1(Keys::packageName), package}}, true);
            if (spy.isEmpty())
                spy.wait(5000);
            return spy.value(0).value(0).toBool();
        };
        QVERIFY(add(first));
        const QString id = m_controller->inspectUrl(base, source, first).value(QStringLiteral("existingId")).toString();
        QVERIFY(!id.isEmpty());
        // Another package is not that app, and can be added.
        QVariantMap other = m_controller->inspectUrl(base, source, second);
        QVERIFY(other.value(QStringLiteral("ok")).toBool());
        QVERIFY(!other.contains(QStringLiteral("existingId")));
        QVERIFY(add(second));
        QCOMPARE(m_controller->apps()->count(), 2);
        QVERIFY(m_controller->inspectUrl(base, source, second).value(QStringLiteral("existingId")).toString() != id);
        QVERIFY(!add(first)); // still no duplicates

        // An app added by an earlier version: the name only in its settings.
        App old = App::fromUrl(base, source);
        old.settings.set(Keys::packageName, QStringLiteral("harbour-old"));
        AppStore store(m_dir->filePath(QStringLiteral("data/apps")));
        QVERIFY(store.save(old).ok());
        makeController();
        QCOMPARE(m_controller->inspectUrl(base, source, QStringLiteral("harbour-old")).value(QStringLiteral("existingId")).toString(),
                 old.id);
        // Its shared link leads back to it.
        const QVariantMap link = m_controller->parseAddLink(m_controller->shareLink(old.id));
        QCOMPARE(m_controller->inspectUrl(link.value(QStringLiteral("url")).toString(), link.value(QStringLiteral("sourceId")).toString(),
                                          link.value(QStringLiteral("packageName")).toString())
                     .value(QStringLiteral("existingId")).toString(), old.id);
    }

    void appLinksAndOtherLinks()
    {
        QVERIFY(m_controller->isAppLink(QStringLiteral("https://github.com/someone/harbour-thing")));
        QVERIFY(m_controller->isAppLink(QStringLiteral("https://codeberg.org/someone/thing/releases")));
        QVERIFY(m_controller->isAppLink(QStringLiteral("harpoon://add?url=https%3A%2F%2Fgithub.com%2Fa%2Fb")));
        QVERIFY(!m_controller->isAppLink(QStringLiteral("https://forum.sailfishos.org/t/harpoon/12345")));
        QVERIFY(!m_controller->isAppLink(QStringLiteral("https://example.org/")));
        // A repository's issues, pull requests and files are pages to read.
        QVERIFY(m_controller->isAppLink(QStringLiteral("https://github.com/someone/harbour-thing/")));
        QVERIFY(m_controller->isAppLink(QStringLiteral("https://github.com/someone/harbour-thing.git")));
        QVERIFY(m_controller->isAppLink(QStringLiteral("https://github.com/someone/harbour-thing/releases/tag/v1.2")));
        QVERIFY(m_controller->isAppLink(QStringLiteral("https://github.com/someone/harbour-thing/releases/latest")));
        QVERIFY(m_controller->isAppLink(QStringLiteral("https://gitlab.com/someone/thing/-/releases")));
        QVERIFY(!m_controller->isAppLink(QStringLiteral("https://github.com/someone/harbour-thing/issues/12")));
        QVERIFY(!m_controller->isAppLink(QStringLiteral("https://github.com/someone/harbour-thing/pull/3")));
        QVERIFY(!m_controller->isAppLink(QStringLiteral("https://github.com/someone/harbour-thing/blob/main/README.md")));
        QVERIFY(!m_controller->isAppLink(QStringLiteral("https://codeberg.org/someone/thing/issues")));
        // A direct link to a package is an app.
        QVERIFY(m_controller->isAppLink(QStringLiteral("https://example.org/files/harbour-x-1.0-1.noarch.rpm")));

        // Issue #3: other web links go on to the browser, without Harpoon.
        HarpoonDBus dbus;
        QStringList browsed;
        dbus.setAppLinkTest([this](const QString &link) { return m_controller->isAppLink(link); });
        dbus.setBrowser([&browsed](const QString &url) { browsed << url; });
        QSignalSpy activated(&dbus, &HarpoonDBus::activateRequested);
        QSignalSpy links(&dbus, &HarpoonDBus::addLinkRequested);
        dbus.openUrl({QStringLiteral("https://forum.sailfishos.org/t/harpoon/12345")});
        QCOMPARE(browsed, QStringList{"https://forum.sailfishos.org/t/harpoon/12345"});
        QCOMPARE(activated.count(), 0);
        QCOMPARE(links.count(), 0);
        dbus.openUrl({QStringLiteral("https://github.com/someone/harbour-thing")});
        QCOMPARE(browsed.size(), 1);
        QCOMPARE(activated.count(), 1);
        QCOMPARE(links.first().at(0).toString(), QStringLiteral("https://github.com/someone/harbour-thing"));
    }

    void failedInstallKeepsAReport()
    {
        if (!RpmFactory::available())
            QSKIP("rpmbuild not installed");
        RpmFactory factory;
        const QString rpm = factory.build(QStringLiteral("harbour-tool"), QStringLiteral("1.1"), QStringLiteral("1"),
                                          QStringLiteral("aarch64"));
        QVERIFY(!rpm.isEmpty());
        MiniHttpServer server;
        const QByteArray bytes = readFile(rpm);
        server.routeBody(QStringLiteral("/dl/harbour-tool-1.1-1.aarch64.rpm"), bytes);
        QJsonObject asset{{QStringLiteral("name"), QStringLiteral("harbour-tool-1.1-1.aarch64.rpm")},
                          {QStringLiteral("browser_download_url"), server.url(QStringLiteral("/dl/harbour-tool-1.1-1.aarch64.rpm"))},
                          {QStringLiteral("size"), bytes.size()}};
        QJsonObject release{{QStringLiteral("tag_name"), QStringLiteral("v1.1")},
                            {QStringLiteral("published_at"), QStringLiteral("2026-09-01T00:00:00Z")},
                            {QStringLiteral("assets"), QJsonArray{asset}}};
        m_transport->respondJson(QStringLiteral("https://api.github.com/repos/me/harbour-tool/releases?per_page=100"),
                                 QJsonDocument(QJsonArray{release}).toJson());
        QString id;
        QVERIFY(addApp(QStringLiteral("https://github.com/me/harbour-tool"), {}, &id));
        AppListModel *model = m_controller->apps();
        QSignalSpy finished(m_controller.get(), &HarpoonController::operationFinished);
        QSignalSpy failed(m_controller.get(), &HarpoonController::installFailed);

        // Declined in the system dialog: a banner, no report.
        m_backend->failNext = Error::make(Error::Cancelled, QStringLiteral("Installation declined"));
        m_controller->install(id);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 10000);
        QCOMPARE(finished.last().at(2).toString(), QStringLiteral("Installation declined"));
        QCOMPARE(failed.count(), 0);
        QVERIFY(m_controller->installProblem(id).isEmpty());

        // Refused by the package manager: a report, and no banner as well.
        m_backend->failNext = Error::make(Error::Install, QStringLiteral("PackageKit error 12: file conflicts"));
        m_controller->install(id);
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, 10000);
        QCOMPARE(failed.first().at(0).toString(), id);
        QVERIFY(finished.last().at(2).toString().isEmpty());
        const QVariantMap problem = m_controller->installProblem(id);
        QCOMPARE(problem.value(QStringLiteral("message")).toString(), QStringLiteral("PackageKit error 12: file conflicts"));
        QCOMPARE(problem.value(QStringLiteral("kind")).toString(), QStringLiteral("Install"));
        QVERIFY(!problem.value(QStringLiteral("updating")).toBool());
        QVERIFY(!problem.value(QStringLiteral("appProblem")).toBool());
        QVERIFY(!problem.value(QStringLiteral("advice")).toString().isEmpty());
        const QString report = problem.value(QStringLiteral("report")).toString();
        QVERIFY2(report.contains(QLatin1String("PackageKit error 12: file conflicts")), qPrintable(report));
        QVERIFY2(report.contains(QLatin1String("Install of harbour-tool v1.1 failed at \"Installing harbour-tool-1.1-1.aarch64\"")), qPrintable(report));
        QVERIFY(report.contains(QLatin1String("- Harpoon: " HARPOON_VERSION)));
        QVERIFY(report.contains(QLatin1String("- SailfishOS: 5.0.0.62 (aarch64)")));
        QVERIFY(report.contains(QLatin1String("- Source: https://github.com/me/harbour-tool")));
        QVERIFY(report.contains(QLatin1String("- Packages: harbour-tool-1.1-1.aarch64.rpm")));
        QVERIFY(problem.value(QStringLiteral("issueUrl")).toString().startsWith(
            QLatin1String("https://github.com/JuhaniLehtimaeki/Harpoon/issues/new?title=")));
        QVERIFY(model->data(model->index(model->indexOf(id)), AppListModel::InstallFailedRole).toBool());
        QVERIFY(m_controller->appDetails(id).value(QStringLiteral("installProblem")).toMap().contains(QStringLiteral("report")));

        // A dependency no repository has (#26): named, and one for the app's
        // developer.
        m_backend->failNext = Error::make(Error::Install, QStringLiteral("PackageKit error 13: nothing provides 'flatpak >= 1.2' "
                                                                         "needed by the to be installed harbour-tool-1.1-1.aarch64"));
        m_controller->install(id);
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 2, 10000);
        const QVariantMap missing = m_controller->installProblem(id);
        QVERIFY(missing.value(QStringLiteral("advice")).toString().startsWith(QLatin1String("The app needs flatpak >= 1.2,")));
        QVERIFY(missing.value(QStringLiteral("appProblem")).toBool());

        // Installed after all: the report goes away.
        QSignalSpy idChanged(m_controller.get(), &HarpoonController::appIdChanged);
        m_controller->install(id);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 4, 10000);
        QVERIFY2(finished.last().at(1).toBool(), qPrintable(finished.last().at(2).toString()));
        QVERIFY(m_controller->installProblem(QStringLiteral("harbour-tool")).isEmpty());
        QVERIFY(!model->data(model->index(model->indexOf(QStringLiteral("harbour-tool"))),
                             AppListModel::InstallFailedRole).toBool());
    }

    void choosingBetweenPackages()
    {
        // Issues #21 and #25, as the user sees them.
        if (!RpmFactory::available())
            QSKIP("rpmbuild not installed");
        RpmFactory factory;
        MiniHttpServer server;
        QJsonArray assets;
        for (const char *name : {"harbour-tool", "tool"}) {
            const QString rpm = factory.build(QString::fromLatin1(name), QStringLiteral("1.1"), QStringLiteral("1"), QStringLiteral("aarch64"));
            QVERIFY(!rpm.isEmpty());
            const QString file = QFileInfo(rpm).fileName();
            const QByteArray bytes = readFile(rpm);
            server.routeBody(QStringLiteral("/dl/") + file, bytes);
            assets.append(QJsonObject{{QStringLiteral("name"), file},
                                      {QStringLiteral("browser_download_url"), server.url(QStringLiteral("/dl/") + file)},
                                      {QStringLiteral("size"), bytes.size()}});
        }
        const QJsonObject release{{QStringLiteral("tag_name"), QStringLiteral("v1.1")},
                                  {QStringLiteral("published_at"), QStringLiteral("2026-09-01T00:00:00Z")},
                                  {QStringLiteral("assets"), assets}};
        m_transport->respondJson(QStringLiteral("https://api.github.com/repos/me/project/releases?per_page=100"),
                                 QJsonDocument(QJsonArray{release}).toJson());
        QString id;
        QVERIFY(addApp(QStringLiteral("https://github.com/me/project"), {}, &id));
        AppListModel *model = m_controller->apps();
        QSignalSpy finished(m_controller.get(), &HarpoonController::operationFinished);
        QSignalSpy failed(m_controller.get(), &HarpoonController::installFailed);
        m_controller->install(id);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 10000);
        // A question, not a failure: no error page and no report.
        QCOMPARE(failed.count(), 0);
        QVERIFY(m_controller->installProblem(id).isEmpty());
        QVERIFY(finished.last().at(2).toString().contains(QLatin1String("choose")));
        QVERIFY(!model->entry(id)->busy);
        QVERIFY(model->data(model->index(model->indexOf(id)), AppListModel::NeedsBuildChoiceRole).toBool());
        QVERIFY(m_backend->installs.isEmpty());

        // Still asked after a restart.
        makeController();
        model = m_controller->apps();
        const QVariantMap details = m_controller->appDetails(id);
        QVERIFY(details.value(QStringLiteral("choosePackage")).toBool());
        const QVariantList choices = details.value(QStringLiteral("buildChoices")).toList();
        QCOMPARE(choices.size(), 2);
        QCOMPARE(choices.at(1).toMap().value(QStringLiteral("label")).toString(), QStringLiteral("tool"));
        QVERIFY(!choices.at(1).toMap().value(QStringLiteral("installed")).toBool());

        m_controller->chooseBuild(id, choices.at(1).toMap().value(QStringLiteral("key")).toString());
        QTRY_VERIFY(!m_controller->checking());
        QVERIFY(!m_controller->appDetails(id).value(QStringLiteral("choosePackage")).toBool());
        QSignalSpy done(m_controller.get(), &HarpoonController::operationFinished);
        m_controller->install(id);
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 10000);
        QVERIFY2(done.last().at(1).toBool(), qPrintable(done.last().at(2).toString()));
        QCOMPARE(m_backend->installs.last().size(), 1);
        QVERIFY(m_db->installed.contains(QStringLiteral("tool")));
        QVERIFY(!m_db->installed.contains(QStringLiteral("harbour-tool")));
        QVERIFY(model->entry(QStringLiteral("tool")));

        // Without the filter it is asked again, and says what is installed.
        m_controller->setAppSetting(QStringLiteral("tool"), QString::fromLatin1(Keys::assetFilterRegEx), QVariant());
        m_controller->setAppSetting(QStringLiteral("tool"), QString::fromLatin1(Keys::invertAssetFilter), QVariant());
        m_controller->check(QStringLiteral("tool"));
        QTRY_VERIFY(!m_controller->checking());
        const QVariantList again = m_controller->appDetails(QStringLiteral("tool")).value(QStringLiteral("buildChoices")).toList();
        QCOMPARE(again.size(), 2);
        QVERIFY(!again.at(0).toMap().value(QStringLiteral("installed")).toBool());
        QVERIFY(again.at(1).toMap().value(QStringLiteral("installed")).toBool());
    }

    void listOrder()
    {
        AppListModel model;
        auto entry = [](const char *name, const char *author, const char *date, bool update = false) {
            AppListModel::Entry e;
            e.app.id = QString::fromLatin1(name);
            e.app.name = e.app.id;
            e.app.author = QString::fromLatin1(author);
            e.app.latestDate = QDateTime::fromString(QString::fromLatin1(date), Qt::ISODate);
            e.status.state = update ? UpdateState::UpdateAvailable : UpdateState::UpToDate;
            return e;
        };
        auto column = [&model](int role) {
            QStringList out;
            for (int i = 0; i < model.rowCount(); ++i)
                out << model.data(model.index(i), role).toString();
            return out;
        };
        model.setEntries({entry("alpha", "zoe", "2026-01-01T00:00:00"), entry("beta", "", ""),
                          entry("gamma", "Anna", "2026-03-01T00:00:00"), entry("delta", "anna", "2026-02-01T00:00:00"),
                          entry("omega", "zoe", "2025-01-01T00:00:00", true)});
        QCOMPARE(column(AppListModel::IdRole), (QStringList{"omega", "alpha", "beta", "delta", "gamma"}));
        QCOMPARE(column(AppListModel::SectionRole), (QStringList{"updates", "apps", "apps", "apps", "apps"}));

        model.setOrder(AppListModel::Order::Author);
        QCOMPARE(column(AppListModel::IdRole), (QStringList{"omega", "delta", "gamma", "alpha", "beta"}));
        // One heading for both spellings; no developer comes last.
        QCOMPARE(column(AppListModel::SectionRole), (QStringList{"updates", "by:Anna", "by:Anna", "by:zoe", "by:"}));
        // New and changed apps go to their place.
        model.upsert(entry("eta", "Bob", ""));
        QCOMPARE(column(AppListModel::IdRole), (QStringList{"omega", "delta", "gamma", "eta", "alpha", "beta"}));
        model.upsert(entry("omega", "zoe", "2025-01-01T00:00:00"));
        QCOMPARE(column(AppListModel::IdRole), (QStringList{"delta", "gamma", "eta", "alpha", "omega", "beta"}));

        model.setOrder(AppListModel::Order::Date);
        QCOMPARE(column(AppListModel::IdRole), (QStringList{"gamma", "delta", "alpha", "omega", "beta", "eta"}));
        QCOMPARE(column(AppListModel::SectionRole).toSet(), QSet<QString>{"apps"});

        // From the setting, which a backup carries and nonsense does not break.
        m_settings->setAppOrder(QStringLiteral("author"));
        QCOMPARE(m_settings->exportable(false).value(QStringLiteral("appOrder")).toString(), QStringLiteral("author"));
        m_settings->setAppOrder(QStringLiteral("sideways"));
        QCOMPARE(m_settings->appOrder(), QStringLiteral("name"));
        m_settings->restore({{QStringLiteral("appOrder"), QStringLiteral("date")}});
        QCOMPARE(m_settings->appOrder(), QStringLiteral("date"));
    }

    void installUninstallRemove()
    {
        if (!RpmFactory::available())
            QSKIP("rpmbuild not installed");
        RpmFactory factory;
        const QString rpm = factory.build(QStringLiteral("harbour-tool"), QStringLiteral("1.1"), QStringLiteral("1"),
                                          QStringLiteral("aarch64"));
        QVERIFY(!rpm.isEmpty());
        MiniHttpServer server;
        const QByteArray bytes = readFile(rpm);
        server.routeBody(QStringLiteral("/dl/harbour-tool-1.1-1.aarch64.rpm"), bytes);
        QJsonObject asset{{QStringLiteral("name"), QStringLiteral("harbour-tool-1.1-1.aarch64.rpm")},
                          {QStringLiteral("browser_download_url"), server.url(QStringLiteral("/dl/harbour-tool-1.1-1.aarch64.rpm"))},
                          {QStringLiteral("size"), bytes.size()}};
        QJsonObject release{{QStringLiteral("tag_name"), QStringLiteral("v1.1")},
                            {QStringLiteral("published_at"), QStringLiteral("2026-09-01T00:00:00Z")},
                            {QStringLiteral("assets"), QJsonArray{asset}}};
        m_transport->respondJson(QStringLiteral("https://api.github.com/repos/me/harbour-tool/releases?per_page=100"),
                                 QJsonDocument(QJsonArray{release}).toJson());

        QString tmpId;
        QVERIFY(addApp(QStringLiteral("https://github.com/me/harbour-tool"), {}, &tmpId));
        QSignalSpy finished(m_controller.get(), &HarpoonController::operationFinished);
        QSignalSpy idChanged(m_controller.get(), &HarpoonController::appIdChanged);
        m_controller->install(tmpId);
        QVERIFY(m_controller->apps()->data(m_controller->apps()->index(0), AppListModel::BusyRole).toBool());
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 10000);
        QVERIFY2(finished.first().at(1).toBool(), qPrintable(finished.first().at(2).toString()));
        QCOMPARE(idChanged.count(), 1);
        QCOMPARE(idChanged.first().at(1).toString(), QStringLiteral("harbour-tool"));
        QCOMPARE(m_controller->apps()->count(), 1);
        const QModelIndex idx = m_controller->apps()->index(0);
        QCOMPARE(m_controller->apps()->data(idx, AppListModel::IdRole).toString(), QStringLiteral("harbour-tool"));
        QCOMPARE(m_controller->apps()->data(idx, AppListModel::StateRole).toInt(), int(AppListModel::UpToDate));
        QVERIFY(!m_controller->apps()->data(idx, AppListModel::BusyRole).toBool());

        m_controller->uninstall(QStringLiteral("harbour-tool"));
        QTRY_COMPARE(finished.count(), 2);
        QCOMPARE(m_backend->removals, QStringList{"harbour-tool"});
        QCOMPARE(m_controller->apps()->data(m_controller->apps()->index(0), AppListModel::StateRole).toInt(),
                 int(AppListModel::NotInstalled));

        m_controller->removeApp(QStringLiteral("harbour-tool"));
        QCOMPARE(m_controller->apps()->count(), 0);
        makeController();
        QCOMPARE(m_controller->apps()->count(), 0);
    }

    void backupExportImport()
    {
        m_settings->setToken(QStringLiteral("GitHub"), QStringLiteral("secret"));
        QVERIFY(addApp(QStringLiteral("https://github.com/sailfishos-chum/sailfishos-chum-gui"),
                       {{QStringLiteral("includePrereleases"), true}}));
        const QVariantMap exported = m_controller->exportBackup(false);
        QVERIFY2(exported.value(QStringLiteral("ok")).toBool(), qPrintable(exported.value(QStringLiteral("error")).toString()));
        const QString path = exported.value(QStringLiteral("path")).toString();
        QVERIFY(path.startsWith(m_dir->filePath(QStringLiteral("documents"))));
        QVERIFY(!readFile(path).contains("secret")); // tokens only on request

        // Import into an empty installation.
        QTemporaryDir other;
        HarpoonSettings otherSettings(other.filePath(QStringLiteral("harpoon.conf")));
        ControllerEnvironment env;
        env.dataDir = other.filePath(QStringLiteral("apps"));
        env.cacheDir = other.filePath(QStringLiteral("cache"));
        env.device.arch = QStringLiteral("aarch64");
        env.transport = m_transport.get();
        env.runner = m_db.get();
        env.backend = m_backend.get();
        env.settings = &otherSettings;
        env.scheduler = m_scheduler.get();
        HarpoonController fresh(env);
        fresh.reload();
        QVariantMap imported = fresh.importBackup(QUrl::fromLocalFile(path).toString(), true);
        QVERIFY2(imported.value(QStringLiteral("ok")).toBool(), qPrintable(imported.value(QStringLiteral("error")).toString()));
        QCOMPARE(imported.value(QStringLiteral("added")).toInt(), 1);
        QCOMPARE(fresh.apps()->count(), 1);
        const QString id = fresh.apps()->data(fresh.apps()->index(0), AppListModel::IdRole).toString();
        QVERIFY(fresh.appDetails(id).value(QStringLiteral("settings")).toMap().value(QStringLiteral("includePrereleases")).toBool());
        QVERIFY(otherSettings.token(QStringLiteral("GitHub")).isEmpty());

        // A second import adds nothing.
        imported = fresh.importBackup(path, false);
        QCOMPARE(imported.value(QStringLiteral("added")).toInt(), 0);
        QCOMPARE(imported.value(QStringLiteral("skipped")).toStringList().size(), 1);

        // With tokens, and a broken file.
        const QVariantMap withTokens = m_controller->exportBackup(true);
        QVERIFY(readFile(withTokens.value(QStringLiteral("path")).toString()).contains("secret"));
        QVERIFY(!fresh.importBackup(m_dir->filePath(QStringLiteral("nothing.json")), false).value(QStringLiteral("ok")).toBool());
    }

    void tokenChangeDuringCheck()
    {
        // Every repository answers with the same releases.
        const QByteArray releases = readFile(QStringLiteral(HARPOON_FIXTURE_DIR "/github/chum-gui-releases.json"));
        m_transport->handler = [releases](const HttpRequest &req, HttpResponse *resp) {
            if (!req.url.endsWith(QLatin1String("/releases?per_page=100")))
                return false;
            resp->status = 200;
            resp->body = releases;
            return true;
        };
        AppStore store(m_dir->filePath(QStringLiteral("data/apps")));
        for (int i = 0; i < 6; ++i)
            QVERIFY(store.save(App::fromUrl(QStringLiteral("https://github.com/owner/app%1").arg(i))).ok());

        DelayedTransport delayed(*m_transport);
        ControllerEnvironment env;
        env.dataDir = store.directory();
        env.cacheDir = m_dir->filePath(QStringLiteral("cache"));
        env.device.arch = QStringLiteral("aarch64");
        env.transport = &delayed;
        env.runner = m_db.get();
        env.backend = m_backend.get();
        env.settings = m_settings.get();
        env.scheduler = m_scheduler.get();
        HarpoonController controller(env);
        controller.reload();
        // More checks than run at once, so some are still queued...
        controller.checkAll();
        QVERIFY(controller.checking());
        // ...when a token changes. Neither running nor queued checks may be lost.
        m_settings->setToken(QStringLiteral("GitHub"), QStringLiteral("new-token"));
        QTRY_VERIFY_WITH_TIMEOUT(!controller.checking(), 5000);
        for (int row = 0; row < controller.apps()->count(); ++row) {
            QVERIFY(!controller.apps()->data(controller.apps()->index(row), AppListModel::BusyRole).toBool());
            QCOMPARE(controller.apps()->data(controller.apps()->index(row), AppListModel::LatestVersionRole).toString(),
                     QStringLiteral("0.6.12-1"));
        }
        QCOMPARE(m_transport->requests.last().header("Authorization"), QByteArray("Bearer new-token"));
    }

    void editsDuringACheckAreKept()
    {
        QVERIFY(addApp(QStringLiteral("https://github.com/sailfishos-chum/sailfishos-chum-gui")));
        const QString id = m_controller->apps()->data(m_controller->apps()->index(0), AppListModel::IdRole).toString();
        DelayedTransport delayed(*m_transport);
        ControllerEnvironment env;
        env.dataDir = m_dir->filePath(QStringLiteral("data/apps"));
        env.cacheDir = m_dir->filePath(QStringLiteral("cache"));
        env.device.arch = QStringLiteral("aarch64");
        env.transport = &delayed;
        env.runner = m_db.get();
        env.backend = m_backend.get();
        env.settings = m_settings.get();
        env.scheduler = m_scheduler.get();
        HarpoonController controller(env);
        controller.reload();
        controller.check(id);
        controller.setAppSetting(id, QStringLiteral("assetFilterRegEx"), QStringLiteral("chum"));
        controller.setAppName(id, QStringLiteral("Renamed"));
        // An edit must not clear the busy state of a running operation.
        QVERIFY(controller.apps()->data(controller.apps()->index(0), AppListModel::BusyRole).toBool());
        QTRY_VERIFY(!controller.checking());
        const QVariantMap details = controller.appDetails(id);
        QCOMPARE(details.value(QStringLiteral("name")).toString(), QStringLiteral("Renamed"));
        QCOMPARE(details.value(QStringLiteral("settings")).toMap().value(QStringLiteral("assetFilterRegEx")).toString(),
                 QStringLiteral("chum"));
        QCOMPARE(details.value(QStringLiteral("latestVersion")).toString(), QStringLiteral("0.6.12-1"));
    }

    void importedAppsAreCheckedBeforeInstall()
    {
        QVERIFY(addApp(QStringLiteral("https://github.com/sailfishos-chum/sailfishos-chum-gui")));
        const QString path = m_controller->exportBackup(false).value(QStringLiteral("path")).toString();
        // Tamper with the backup: point the asset somewhere else.
        QByteArray json = readFile(path);
        json.replace("https://github.com/sailfishos-chum/sailfishos-chum-gui/releases/download/",
                     "https://evil.example/");
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(json);
        f.close();

        QTemporaryDir other;
        HarpoonSettings otherSettings(other.filePath(QStringLiteral("harpoon.conf")));
        DelayedTransport delayed(*m_transport);
        ControllerEnvironment env;
        env.dataDir = other.filePath(QStringLiteral("apps"));
        env.cacheDir = other.filePath(QStringLiteral("cache"));
        env.device.arch = QStringLiteral("aarch64");
        env.transport = &delayed;
        env.runner = m_db.get();
        env.backend = m_backend.get();
        env.settings = &otherSettings;
        env.scheduler = m_scheduler.get();
        HarpoonController fresh(env);
        fresh.reload();
        QVERIFY(fresh.importBackup(path, false).value(QStringLiteral("ok")).toBool());
        const QString id = fresh.apps()->data(fresh.apps()->index(0), AppListModel::IdRole).toString();
        // Nothing from the file is installable...
        QVERIFY(fresh.appDetails(id).value(QStringLiteral("assets")).toList().isEmpty());
        // ...until the automatic check has fetched the real release.
        QTRY_VERIFY(!fresh.checking());
        const QVariantList assets = fresh.appDetails(id).value(QStringLiteral("assets")).toList();
        QCOMPARE(assets.size(), 1);
        QVERIFY(assets.first().toMap().value(QStringLiteral("url")).toString().startsWith(QLatin1String("https://github.com/")));
    }

    void installNeverOverwritesAnotherApp()
    {
        if (!RpmFactory::available())
            QSKIP("rpmbuild not installed");
        RpmFactory factory;
        const QString rpm = factory.build(QStringLiteral("harbour-tool"), QStringLiteral("1.1"), QStringLiteral("1"),
                                          QStringLiteral("aarch64"));
        MiniHttpServer server;
        const QByteArray bytes = readFile(rpm);
        server.routeBody(QStringLiteral("/dl/harbour-tool-1.1-1.aarch64.rpm"), bytes);
        QJsonObject asset{{QStringLiteral("name"), QStringLiteral("harbour-tool-1.1-1.aarch64.rpm")},
                          {QStringLiteral("browser_download_url"), server.url(QStringLiteral("/dl/harbour-tool-1.1-1.aarch64.rpm"))},
                          {QStringLiteral("size"), bytes.size()}};
        QJsonObject release{{QStringLiteral("tag_name"), QStringLiteral("v1.1")},
                            {QStringLiteral("published_at"), QStringLiteral("2026-09-01T00:00:00Z")},
                            {QStringLiteral("assets"), QJsonArray{asset}}};
        const QByteArray releases = QJsonDocument(QJsonArray{release}).toJson();
        m_transport->respondJson(QStringLiteral("https://api.github.com/repos/me/harbour-tool/releases?per_page=100"), releases);
        m_transport->respondJson(QStringLiteral("https://api.github.com/repos/fork/harbour-tool/releases?per_page=100"), releases);

        // The same package, tracked once under its name and once from a fork.
        AppStore store(m_dir->filePath(QStringLiteral("data/apps")));
        App original = App::fromUrl(QStringLiteral("https://github.com/me/harbour-tool"));
        original.id = QStringLiteral("harbour-tool");
        original.temporaryId = false;
        original.name = QStringLiteral("Original");
        QVERIFY(store.save(original).ok());
        m_controller->reload();
        QString forkId;
        QVERIFY(addApp(QStringLiteral("https://github.com/fork/harbour-tool"), {}, &forkId));

        QSignalSpy finished(m_controller.get(), &HarpoonController::operationFinished);
        m_controller->install(forkId);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 10000);
        QVERIFY(finished.first().at(1).toBool());
        QVERIFY(finished.first().at(2).toString().contains(QLatin1String("also tracked")));
        QCOMPARE(m_controller->apps()->count(), 2);
        QCOMPARE(m_controller->appDetails(QStringLiteral("harbour-tool")).value(QStringLiteral("name")).toString(),
                 QStringLiteral("Original"));
        QVERIFY(m_controller->apps()->indexOf(forkId) >= 0);
    }

    void tokenTargetsFollowSelfHostedApps()
    {
        auto keys = [this]() {
            QStringList out;
            for (const QVariant &t : m_controller->tokenTargets())
                out << t.toMap().value(QStringLiteral("key")).toString();
            return out;
        };
        QCOMPARE(keys(), (QStringList{QStringLiteral("Forgejo"), QStringLiteral("GitHub"), QStringLiteral("GitLab")}));

        AppStore store(m_dir->filePath(QStringLiteral("data/apps")));
        App selfHosted = App::fromUrl(QStringLiteral("https://git.example.org/me/tool"), QStringLiteral("Forgejo"));
        QVERIFY(store.save(selfHosted).ok());
        QSignalSpy changed(m_controller.get(), &HarpoonController::tokenTargetsChanged);
        m_controller->reload();
        QVERIFY(changed.count() >= 1);
        QVERIFY(keys().contains(QStringLiteral("Forgejo@git.example.org")));
        QVERIFY(m_controller->tokenTargets().last().toMap().value(QStringLiteral("name")).toString()
                    .endsWith(QLatin1String("(git.example.org)")));

        // The field goes away with the last app on that server.
        m_controller->removeApp(selfHosted.id);
        QCOMPARE(keys().size(), 3);
    }

    void installedAppsUseTheirOwnNameAndIcon()
    {
        RpmInfo installed;
        installed.name = QStringLiteral("sailfishos-chum-gui");
        installed.evr = parseEvr(QStringLiteral("0.6.13-1"));
        installed.arch = QStringLiteral("aarch64");
        m_db->installed.insert(installed.name, installed);
        QDir().mkpath(m_dir->filePath(QStringLiteral("applications")));
        QFile desktop(m_dir->filePath(QStringLiteral("applications/sailfishos-chum-gui.desktop")));
        QVERIFY(desktop.open(QIODevice::WriteOnly));
        desktop.write("[Desktop Entry]\nName=Chum\nIcon=sailfishos-chum-gui\n");
        desktop.close();
        const QString icon = m_dir->filePath(QStringLiteral("icons/172x172/apps/sailfishos-chum-gui.png"));
        QDir().mkpath(QFileInfo(icon).absolutePath());
        QFile iconFile(icon);
        QVERIFY(iconFile.open(QIODevice::WriteOnly));
        iconFile.close();

        QString id;
        QVERIFY(addApp(QStringLiteral("https://github.com/sailfishos-chum/sailfishos-chum-gui"), {}, &id));
        AppListModel *model = m_controller->apps();
        const QModelIndex idx = model->index(model->indexOf(id));
        QCOMPARE(model->data(idx, AppListModel::NameRole).toString(), QStringLiteral("Chum"));
        QCOMPARE(model->data(idx, AppListModel::IconRole).toString(), icon);
        QCOMPARE(m_controller->appDetails(id).value(QStringLiteral("customName")).toString(), QString());

        // A name the user picks wins; clearing it goes back to the automatic one.
        m_controller->setAppName(id, QStringLiteral("  Chum client "));
        QCOMPARE(model->data(model->index(model->indexOf(id)), AppListModel::NameRole).toString(),
                 QStringLiteral("Chum client"));
        QCOMPARE(m_controller->appDetails(id).value(QStringLiteral("customName")).toString(), QStringLiteral("Chum client"));
        m_controller->setAppName(id, QString());
        QCOMPARE(model->data(model->index(model->indexOf(id)), AppListModel::NameRole).toString(), QStringLiteral("Chum"));
    }

    void backgroundChangesAreTakenIn()
    {
        QString tmpId;
        QVERIFY(addApp(QStringLiteral("https://github.com/sailfishos-chum/sailfishos-chum-gui"), {}, &tmpId));
        // The background job installs it and renames the record on disk.
        AppStore store(m_dir->filePath(QStringLiteral("data/apps")));
        App renamed = store.load(tmpId).value;
        renamed.id = QStringLiteral("sailfishos-chum-gui");
        renamed.temporaryId = false;
        renamed.receipt.evr = QStringLiteral("0.6.13-1");
        QVERIFY(store.replace(tmpId, renamed).ok());

        // Editing the stale copy must not recreate the old record...
        QSignalSpy finished(m_controller.get(), &HarpoonController::operationFinished);
        QSignalSpy idChanged(m_controller.get(), &HarpoonController::appIdChanged);
        m_controller->setAppSetting(tmpId, QStringLiteral("includePrereleases"), true);
        QVERIFY(!store.contains(tmpId));
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.first().at(1).toBool());
        // ...and the app follows the record on disk.
        QCOMPARE(idChanged.count(), 1);
        QCOMPARE(idChanged.first().at(1).toString(), QStringLiteral("sailfishos-chum-gui"));
        QVERIFY(m_controller->apps()->indexOf(QStringLiteral("sailfishos-chum-gui")) >= 0);
        QCOMPARE(m_controller->apps()->count(), 1);

        // Removed in the background: gone after a refresh.
        QVERIFY(store.remove(QStringLiteral("sailfishos-chum-gui")).ok());
        m_controller->refresh();
        QCOMPARE(m_controller->apps()->count(), 0);
    }

    void reloadAsksRpmOnce()
    {
        AppStore store(m_dir->filePath(QStringLiteral("data/apps")));
        for (int i = 0; i < 5; ++i) {
            App app = App::fromUrl(QStringLiteral("https://github.com/me/app%1").arg(i));
            app.id = QStringLiteral("harbour-app%1").arg(i);
            app.temporaryId = false;
            QVERIFY(store.save(app).ok());
        }
        m_db->calls = 0;
        m_controller->reload();
        QCOMPARE(m_controller->apps()->count(), 5);
        QCOMPARE(m_db->calls, 1);
        QVERIFY(m_controller->loaded());
    }

    // A repository with nothing to install yet is tracked, not refused.
    void addingARepositoryWithoutBuilds()
    {
        m_transport->respondJson(QStringLiteral("https://api.github.com/repos/someone/harbour-soon/releases?per_page=100"),
                                 "[]");
        QSignalSpy finished(m_controller.get(), &HarpoonController::operationFinished);
        QString id;
        QVERIFY(addApp(QStringLiteral("https://github.com/someone/harbour-soon"), {}, &id));
        AppListModel *model = m_controller->apps();
        QCOMPARE(model->count(), 1);
        const AppListModel::Entry *e = model->entry(id);
        QVERIFY(e && e->app.waitingForBuilds);
        QVERIFY(e->app.lastError.contains(QLatin1String("no releases yet")));
        QCOMPARE(model->failedCount(), 0); // waiting is not a failure
        QVERIFY(m_controller->appDetails(id).value(QStringLiteral("waitingForBuilds")).toBool());
        QVERIFY(!finished.isEmpty());
        QVERIFY(finished.last().at(2).toString().contains(QLatin1String("No builds yet")));

        // Builds appear: the next check makes it a normal, installable app.
        m_transport->respondFixture(QStringLiteral("https://api.github.com/repos/someone/harbour-soon/releases?per_page=100"),
                                    QStringLiteral("github/chum-gui-releases.json"));
        m_controller->check(id);
        QTRY_VERIFY(!m_controller->checking());
        e = model->entry(id);
        QVERIFY(e && !e->app.waitingForBuilds);
        QVERIFY(e->app.lastError.isEmpty());
        QVERIFY(!e->app.latestVersion.isEmpty());
    }

    void harpoonTracksItselfOnce()
    {
        const QString self = QStringLiteral("https://github.com/JuhaniLehtimaeki/Harpoon");
        const QString releases = QStringLiteral("https://api.github.com/repos/JuhaniLehtimaeki/Harpoon/releases?per_page=100");
        AppListModel *model = m_controller->apps();
        QSignalSpy added(m_controller.get(), &HarpoonController::addFinished);

        // Offline (the fake answers 404): nothing yet, no banner, tried again later.
        m_controller->trackSelfOnce();
        QTRY_VERIFY(!m_controller->checking());
        QCOMPARE(model->count(), 0);
        QCOMPARE(added.count(), 0);
        QVERIFY(!m_settings->selfAdded());

        // Online: added quietly, with its provenance checked.
        m_transport->respondJson(releases, "[]");
        m_controller->trackSelfOnce();
        QTRY_COMPARE(model->count(), 1);
        QCOMPARE(added.count(), 0);
        QVERIFY(m_settings->selfAdded());
        const App app = model->entries().first().app;
        QCOMPARE(app.url, self);
        QCOMPARE(app.settings.getString(Keys::githubBuildVerificationMode), QStringLiteral("audit"));
        QCOMPARE(app.settings.getString(Keys::attestationWorkflow), QStringLiteral("release.yml"));

        // Stopped tracking: not added again.
        m_controller->removeApp(app.id);
        m_controller->trackSelfOnce();
        QTest::qWait(50);
        QCOMPARE(model->count(), 0);

        // Added by hand before: not added twice.
        m_settings->setSelfAdded(false);
        m_controller->addApp(self, QString(), QVariantMap(), true);
        QTRY_COMPARE(model->count(), 1);
        m_controller->trackSelfOnce();
        QTest::qWait(50);
        QCOMPARE(model->count(), 1);
        QVERIFY(m_settings->selfAdded());
    }

    void changingAnAppsAddress()
    {
        QString id;
        QVERIFY(addApp(QStringLiteral("https://github.com/sailfishos-chum/sailfishos-chum-gui"),
                       {{QStringLiteral("includePrereleases"), true}}, &id));
        AppListModel *model = m_controller->apps();
        QVERIFY(!model->entry(id)->app.latestVersion.isEmpty());
        QSignalSpy finished(m_controller.get(), &HarpoonController::addressChangeFinished);

        // A wrong address (404) changes nothing.
        m_controller->setAppAddress(id, QStringLiteral("https://github.com/someone/typo"), QString());
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(!finished.first().at(1).toBool());
        QVERIFY(!finished.first().at(2).toString().isEmpty());
        QCOMPARE(model->entry(id)->app.url, QStringLiteral("https://github.com/sailfishos-chum/sailfishos-chum-gui"));
        QVERIFY(!model->entry(id)->busy);

        // Moved to Codeberg, where nothing is published yet.
        m_transport->respondJson(QStringLiteral("https://codeberg.org/api/v1/repos/someone/chum-gui/releases?per_page=100"),
                                 "[]");
        m_controller->setAppAddress(id, QStringLiteral("https://codeberg.org/someone/chum-gui"), QString());
        QTRY_COMPARE(finished.count(), 2);
        QVERIFY2(finished.at(1).at(1).toBool(), qPrintable(finished.at(1).at(2).toString()));
        const QString newId = finished.at(1).at(0).toString();
        QCOMPARE(model->count(), 1);
        const App &moved = model->entry(newId)->app;
        QCOMPARE(moved.url, QStringLiteral("https://codeberg.org/someone/chum-gui"));
        QVERIFY(moved.settings.getBool("includePrereleases"));
        QVERIFY(moved.waitingForBuilds);
        QVERIFY(moved.latestVersion.isEmpty()); // nothing from the old address
        QVERIFY(!model->entry(newId)->busy);
    }

    void reorderingMovesRowsOnly()
    {
        AppListModel model;
        auto entry = [](const char *id, bool update) {
            AppListModel::Entry e;
            e.app = App::fromUrl(QStringLiteral("https://github.com/me/%1").arg(QLatin1String(id)));
            e.app.id = QString::fromLatin1(id);
            e.app.temporaryId = false;
            e.status.state = update ? UpdateState::UpdateAvailable : UpdateState::UpToDate;
            return e;
        };
        model.setEntries({entry("alpha", false), entry("beta", false), entry("gamma", false), entry("delta", false)});
        QSignalSpy layout(&model, &QAbstractItemModel::layoutChanged);
        QSignalSpy reset(&model, &QAbstractItemModel::modelReset);
        QSignalSpy moved(&model, &QAbstractItemModel::rowsMoved);
        // gamma gets an update: it moves to the top, the others stay put.
        model.upsert(entry("gamma", true));
        QStringList order;
        for (const AppListModel::Entry &e : model.entries())
            order << e.app.id;
        QCOMPARE(order, (QStringList{"gamma", "alpha", "beta", "delta"}));
        QCOMPARE(moved.count(), 1);
        QCOMPARE(layout.count(), 0); // QML would rebuild every delegate
        QCOMPARE(reset.count(), 0);
        // And back down.
        model.upsert(entry("gamma", false));
        order.clear();
        for (const AppListModel::Entry &e : model.entries())
            order << e.app.id;
        QCOMPARE(order, (QStringList{"alpha", "beta", "delta", "gamma"}));
        QCOMPARE(layout.count(), 0);
    }

    void renamedInTheBackgroundDuringACheck()
    {
        // A temporary-id app whose package the background job adopts (and so
        // renames on disk) while the app's own check is still running.
        QString id;
        QVERIFY(addApp(QStringLiteral("https://github.com/sailfishos-chum/sailfishos-chum-gui"), {}, &id));
        AppListModel *model = m_controller->apps();
        QVERIFY(model->entry(id)->app.temporaryId);
        m_db->deferAsync = true; // hold rpm's answer back
        m_controller->check(id);
        QTRY_VERIFY(!m_db->pending.isEmpty());
        AppStore store(m_dir->filePath(QStringLiteral("data/apps")));
        App renamed = store.load(id).value;
        renamed.id = QStringLiteral("sailfishos-chum-gui");
        renamed.temporaryId = false;
        QVERIFY(store.replace(id, renamed).ok());
        while (!m_db->pending.isEmpty())
            m_db->deliver();
        m_db->deferAsync = false;
        QTRY_VERIFY(!m_controller->checking());
        // One row, under its new name, and not stuck busy.
        QCOMPARE(model->count(), 1);
        QVERIFY(model->entry(QStringLiteral("sailfishos-chum-gui")));
        QVERIFY(!model->entry(QStringLiteral("sailfishos-chum-gui"))->busy);
    }

    void editsKeepWhatTheBackgroundJobStored()
    {
        AppStore store(m_dir->filePath(QStringLiteral("data/apps")));
        App app = App::fromUrl(QStringLiteral("https://github.com/me/harbour-tool"));
        app.id = QStringLiteral("harbour-tool");
        app.temporaryId = false;
        app.latestVersion = QStringLiteral("1.0");
        QVERIFY(store.save(app).ok());
        m_controller->reload();
        // Meanwhile the background job checked and updated it.
        App updated = store.load(app.id).value;
        updated.latestVersion = QStringLiteral("1.1");
        updated.receipt.evr = QStringLiteral("1.1-1");
        updated.receipt.version = QStringLiteral("1.1");
        updated.notifiedVersion = QStringLiteral("1.1");
        QVERIFY(store.save(updated).ok());
        // The user changes a setting before the app noticed.
        m_controller->setAppSetting(app.id, QStringLiteral("includePrereleases"), true);
        const App stored = store.load(app.id).value;
        QVERIFY(stored.settings.getBool("includePrereleases"));
        QCOMPARE(stored.latestVersion, QStringLiteral("1.1"));
        QCOMPARE(stored.receipt.evr, QStringLiteral("1.1-1"));
        QCOMPARE(stored.notifiedVersion, QStringLiteral("1.1"));
    }

    void failedCheckKeepsNewerReleaseData()
    {
        App current = App::fromUrl(QStringLiteral("https://github.com/me/harbour-tool"));
        current.latestVersion = QStringLiteral("1.1"); // stored by another check meanwhile
        App failed = current;
        failed.latestVersion = QStringLiteral("1.0");   // the queued snapshot
        failed.lastError = QStringLiteral("Rate limited; try again in 30 minute(s)");
        failed.lastCheck = QDateTime::currentDateTimeUtc();
        const App merged = applyCheckResult(current, failed);
        QCOMPARE(merged.latestVersion, QStringLiteral("1.1"));
        QCOMPARE(merged.lastError, failed.lastError);
        QCOMPARE(merged.lastCheck, failed.lastCheck);
        // A successful one takes its release data.
        App ok = failed;
        ok.lastError.clear();
        ok.latestVersion = QStringLiteral("1.2");
        QCOMPARE(applyCheckResult(current, ok).latestVersion, QStringLiteral("1.2"));
    }

    void backgroundFailureShowsOnTheAppsPage()
    {
        AppStore store(m_dir->filePath(QStringLiteral("data/apps")));
        App app = App::fromUrl(QStringLiteral("https://github.com/me/harbour-tool"));
        app.id = QStringLiteral("harbour-tool");
        app.temporaryId = false;
        app.latestVersion = QStringLiteral("1.1");
        app.backgroundFailure.version = QStringLiteral("1.1");
        app.backgroundFailure.kind = QStringLiteral("Install");
        app.backgroundFailure.message = QStringLiteral("PackageKit error 12: conflicts");
        app.backgroundFailure.when = QDateTime::currentDateTimeUtc();
        QVERIFY(store.save(app).ok());
        makeController();
        const QVariantMap problem = m_controller->installProblem(app.id);
        QVERIFY(problem.value(QStringLiteral("background")).toBool());
        QCOMPARE(problem.value(QStringLiteral("message")).toString(), QStringLiteral("PackageKit error 12: conflicts"));
        QCOMPARE(problem.value(QStringLiteral("kind")).toString(), QStringLiteral("Install"));
        QVERIFY(problem.value(QStringLiteral("report")).toString().contains(QLatin1String("harbour-tool")));
        AppListModel *model = m_controller->apps();
        QVERIFY(model->data(model->index(model->indexOf(app.id)), AppListModel::InstallFailedRole).toBool());

        // A newer release: that failure is history.
        app.latestVersion = QStringLiteral("1.2");
        QVERIFY(store.save(app).ok());
        m_controller->refresh();
        QVERIFY(m_controller->installProblem(app.id).isEmpty());
    }

    void listSummary()
    {
        AppStore store(m_dir->filePath(QStringLiteral("data/apps")));
        const QDateTime older = QDateTime::currentDateTimeUtc().addSecs(-3600);
        const QDateTime newer = QDateTime::currentDateTimeUtc().addSecs(-60);
        for (int i = 0; i < 3; ++i) {
            App app = App::fromUrl(QStringLiteral("https://github.com/me/app%1").arg(i));
            app.id = QStringLiteral("harbour-app%1").arg(i);
            app.temporaryId = false;
            if (i == 1)
                app.lastCheck = older;
            if (i == 2)
                app.lastCheck = newer;
            QVERIFY(store.save(app).ok());
        }
        RpmInfo installed;
        installed.name = QStringLiteral("harbour-app0");
        installed.evr = parseEvr(QStringLiteral("1.0-1"));
        installed.arch = QStringLiteral("noarch");
        m_db->installed.insert(installed.name, installed);
        AppListModel *model = m_controller->apps();
        QSignalSpy summary(model, &AppListModel::summaryChanged);
        m_controller->reload();
        QVERIFY(summary.count() >= 1);
        QCOMPARE(model->property("installedCount").toInt(), 1);
        QCOMPARE(model->property("lastChecked").toDateTime().toSecsSinceEpoch(), newer.toSecsSinceEpoch());
    }

    void refreshAsksRpmOnce()
    {
        AppStore store(m_dir->filePath(QStringLiteral("data/apps")));
        for (int i = 0; i < 5; ++i) {
            App app = App::fromUrl(QStringLiteral("https://github.com/me/app%1").arg(i));
            app.id = QStringLiteral("harbour-app%1").arg(i);
            app.temporaryId = false;
            QVERIFY(store.save(app).ok());
        }
        m_controller->reload();
        QCOMPARE(m_controller->apps()->count(), 5);
        // The background job checked every app: every record changed.
        for (App app : store.loadAll()) {
            app.lastCheck = QDateTime::currentDateTimeUtc();
            QVERIFY(store.save(app).ok());
        }
        const int before = m_db->calls;
        m_controller->refresh();
        QCOMPARE(m_db->calls - before, 1);
        QCOMPARE(m_db->queries >= 5, true);
    }

    void installedStateIsAskedWithoutBlocking()
    {
        AppStore store(m_dir->filePath(QStringLiteral("data/apps")));
        App app = App::fromUrl(QStringLiteral("https://github.com/me/tool"));
        app.id = QStringLiteral("harbour-tool");
        app.temporaryId = false;
        QVERIFY(store.save(app).ok());
        RpmInfo v1;
        v1.name = app.id;
        v1.evr = parseEvr(QStringLiteral("1.0-1"));
        v1.arch = QStringLiteral("noarch");
        m_db->installed.insert(app.id, v1);
        m_controller->reload();
        AppListModel *model = m_controller->apps();
        QCOMPARE(model->entry(app.id)->installed.evr.version, QStringLiteral("1.0"));

        // A record change shows at once with what was known; rpm answers later.
        m_db->deferAsync = true;
        RpmInfo v2 = v1;
        v2.evr = parseEvr(QStringLiteral("2.0-1"));
        m_db->installed.insert(app.id, v2);
        m_controller->setAppSetting(app.id, QStringLiteral("includePrereleases"), true);
        QCOMPARE(m_db->pending.size(), 1);
        QVERIFY(model->entry(app.id)->app.settings.getBool("includePrereleases"));
        QCOMPARE(model->entry(app.id)->installed.evr.version, QStringLiteral("1.0"));
        m_db->deliver();
        QCOMPARE(model->entry(app.id)->installed.evr.version, QStringLiteral("2.0"));

        // Answers arriving out of order: only the latest query counts.
        m_controller->setAppSetting(app.id, QStringLiteral("includePrereleases"), false); // asks: 2.0
        m_db->installed.remove(app.id);
        m_controller->setAppSetting(app.id, QStringLiteral("trackOnly"), true); // asks: not installed
        QCOMPARE(m_db->pending.size(), 2);
        m_db->deliver(1);
        QVERIFY(model->entry(app.id)->installed.name.isEmpty());
        m_db->deliver(0);
        QVERIFY(model->entry(app.id)->installed.name.isEmpty());
        m_db->deferAsync = false;
    }

    void progressIsThrottledAndBusyIsReported()
    {
        QString id;
        QVERIFY(addApp(QStringLiteral("https://github.com/sailfishos-chum/sailfishos-chum-gui"), {}, &id));
        AppListModel *model = m_controller->apps();
        QSignalSpy changed(model, &AppListModel::appChanged);
        QSignalSpy data(model, &AppListModel::dataChanged);
        model->setBusy(id, true, QStringLiteral("Downloading"), 0.100);
        model->setBusy(id, true, QStringLiteral("Downloading"), 0.104); // < 1%: no repaint
        model->setBusy(id, true, QStringLiteral("Downloading"), 0.120);
        QCOMPARE(data.count(), 2);
        QCOMPARE(changed.count(), 2);
        QCOMPARE(changed.first().at(0).toString(), id);
        QVERIFY(changed.first().at(1).toBool()); // busy state only

        // Asking a busy app to install says so instead of doing nothing.
        QSignalSpy finished(m_controller.get(), &HarpoonController::operationFinished);
        m_controller->install(id);
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.first().at(1).toBool());
        QVERIFY(finished.first().at(2).toString().contains(QLatin1String("busy")));
        model->setBusy(id, false);
    }

    void sourcesListed()
    {
        const QVariantList sources = m_controller->sources();
        QVERIFY(sources.size() >= 2);
        QStringList ids;
        for (const QVariant &s : sources)
            ids << s.toMap().value(QStringLiteral("id")).toString();
        QVERIFY(ids.contains(QStringLiteral("GitHub")));
        QVERIFY(ids.contains(QStringLiteral("Forgejo")));
    }
};

QTEST_GUILESS_MAIN(TestController)
#include "tst_controller.moc"
