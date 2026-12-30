// End to end: a local HTTP "forge" serves a GitHub-style API and real RPM
// files; Harpoon checks for updates, downloads, inspects the RPMs with rpm and
// installs them through a fake package backend that records the result in a
// fake rpm database.

#include "fakerpmdb.h"
#include "minihttpserver.h"
#include "rpmfactory.h"

#include "app/appchecker.h"
#include "app/appinstaller.h"
#include "app/autoupdate.h"
#include "app/packagebuilds.h"
#include "app/updatestatus.h"
#include "net/networktransport.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QLockFile>
#include <QtTest>

using namespace Harpoon;

namespace {

QByteArray fileBytes(const QString &path)
{
    QFile f(path);
    f.open(QIODevice::ReadOnly);
    return f.readAll();
}

// "Installs" by reading each package with rpm and recording it as installed.
class FakeBackend : public PackageBackend
{
public:
    explicit FakeBackend(FakeRpmDb &db) : m_db(db), m_inspector(db) {}

    QString name() const override { return QStringLiteral("fake"); }
    bool isSilent() const override { return true; }

    void installFiles(const QStringList &paths, const InstallOptions &options, Done done) override
    {
        installs << paths;
        lastOptions = options;
        if (!failWith.ok()) {
            done(failWith);
            return;
        }
        for (const QString &p : paths) {
            QVERIFY(QFileInfo(p).isAbsolute());
            QVERIFY(QFile::exists(p));
            const auto info = m_inspector.inspectFile(p);
            QVERIFY(info.ok());
            if (!pretendSuccessOnly)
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
    InstallOptions lastOptions;
    Error failWith;
    bool pretendSuccessOnly = false;

private:
    FakeRpmDb &m_db;
    RpmInspector m_inspector;
};

} // namespace

class TestAppInstaller : public QObject
{
    Q_OBJECT

    RpmFactory m_factory;
    QHash<QString, QString> m_rpms; // key -> path

    std::unique_ptr<MiniHttpServer> m_server;
    std::unique_ptr<QTemporaryDir> m_downloads;
    FakeRpmDb m_db;
    std::unique_ptr<FakeBackend> m_backend;
    DeviceInfo m_device;

    // Serves one release whose assets are the given RPM keys.
    void serveRelease(const QString &tag, const QStringList &keys, bool corruptDigest = false)
    {
        QJsonArray assets;
        for (const QString &key : keys) {
            const QString path = m_rpms.value(key);
            const QByteArray bytes = fileBytes(path);
            const QString name = QFileInfo(path).fileName();
            m_server->routeBody(QStringLiteral("/dl/") + name, bytes);
            QJsonObject a;
            a.insert(QStringLiteral("name"), name);
            a.insert(QStringLiteral("browser_download_url"), m_server->url(QStringLiteral("/dl/") + name));
            a.insert(QStringLiteral("size"), bytes.size());
            const QByteArray digest = corruptDigest ? QByteArray(64, '0')
                                                    : QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
            a.insert(QStringLiteral("digest"), QStringLiteral("sha256:") + QString::fromLatin1(digest));
            assets.append(a);
        }
        QJsonObject release;
        release.insert(QStringLiteral("tag_name"), tag);
        release.insert(QStringLiteral("name"), tag);
        release.insert(QStringLiteral("body"), QStringLiteral("Changes in ") + tag);
        release.insert(QStringLiteral("published_at"), QStringLiteral("2026-09-01T10:00:00Z"));
        release.insert(QStringLiteral("assets"), assets);
        m_server->routeBody(QStringLiteral("/api/v3/repos/me/tool/releases?per_page=100"),
                            QJsonDocument(QJsonArray{release}).toJson(), "application/json");
    }

    App checkedApp(const App &base = App())
    {
        SourceRegistry registry;
        App app = base.url.isEmpty() ? App() : base;
        if (app.url.isEmpty()) {
            const auto match = registry.match(m_server->url(QStringLiteral("/me/tool")), QStringLiteral("GitHub"));
            if (!match.ok())
                qFatal("%s", qPrintable(match.error.message));
            app = App::fromUrl(match.value.standardUrl, QStringLiteral("GitHub"));
        }
        NetworkTransport transport;
        AppChecker checker(registry, transport, m_device);
        App result;
        Error error;
        bool done = false;
        checker.check(app, [&](const App &a, const Error &e) {
            result = a;
            error = e;
            done = true;
        });
        if (!QTest::qWaitFor([&]() { return done; }, 10000))
            qWarning("check timed out");
        if (!error.ok())
            qWarning() << "check failed:" << error.message;
        return result;
    }

    Result<InstallResult> install(const App &app, const InstallOptions &options = InstallOptions(),
                                  AppInstaller::Verifier verifier = nullptr)
    {
        Downloader downloader;
        RpmInspector inspector(m_db);
        AppInstaller installer(downloader, inspector, *m_backend, m_downloads->path(), m_device);
        installer.setVerifier(verifier);
        Result<InstallResult> result;
        bool done = false;
        installer.install(app, options, nullptr, [&](const Result<InstallResult> &r) {
            result = r;
            done = true;
        });
        if (!QTest::qWaitFor([&]() { return done; }, 10000))
            result = Result<InstallResult>::failure(Error::make(Error::Install, QStringLiteral("test timeout")));
        return result;
    }

    static RpmInfo installedInfo(const QString &name, const QString &evr, const QString &vendor = QStringLiteral("chum"))
    {
        RpmInfo i;
        i.name = name;
        i.evr = parseEvr(evr);
        i.arch = QStringLiteral("aarch64");
        i.vendor = vendor;
        return i;
    }

    // An app installed with packages it requires from its release.
    App appWith(const QStringList &extras)
    {
        App app = App::fromUrl(QStringLiteral("https://github.com/me/tool"));
        app.id = QStringLiteral("tool");
        app.temporaryId = false;
        app.receipt.packageNames = QStringList{QStringLiteral("tool")} + extras;
        for (const QString &name : app.receipt.packageNames)
            m_db.installed.insert(name, installedInfo(name, QStringLiteral("1.0-1")));
        return app;
    }

    QStringList uninstalled(const App &app)
    {
        Downloader downloader;
        RpmInspector inspector(m_db);
        AppInstaller installer(downloader, inspector, *m_backend, m_downloads->path(), m_device);
        Error e;
        installer.uninstall(app, [&](const Error &err) { e = err; });
        if (!e.ok())
            qWarning() << e.message;
        return m_backend->removals;
    }

private slots:
    void initTestCase()
    {
        if (!RpmFactory::available())
            QSKIP("rpmbuild not installed");
        m_rpms.insert(QStringLiteral("tool-2.0-aarch64"),
                      m_factory.build(QStringLiteral("tool"), QStringLiteral("2.0"), QStringLiteral("1"), QStringLiteral("aarch64")));
        m_rpms.insert(QStringLiteral("tool-2.0-armv7hl"),
                      m_factory.build(QStringLiteral("tool"), QStringLiteral("2.0"), QStringLiteral("1"), QStringLiteral("armv7hl")));
        m_rpms.insert(QStringLiteral("tool-data-2.0-noarch"),
                      m_factory.build(QStringLiteral("tool-data"), QStringLiteral("2.0"), QStringLiteral("1"), QStringLiteral("noarch")));
        m_rpms.insert(QStringLiteral("browser-99-noarch"),
                      m_factory.build(QStringLiteral("sailfish-browser"), QStringLiteral("99"), QStringLiteral("1"),
                                      QStringLiteral("noarch")));
        m_rpms.insert(QStringLiteral("tool-2.0-meego"),
                      m_factory.build(QStringLiteral("tool"), QStringLiteral("2.0"), QStringLiteral("1"), QStringLiteral("aarch64"),
                                      QStringLiteral("meego")));
        // Issue #2: a command line tool and the app, named after the repository.
        m_rpms.insert(QStringLiteral("tool-ir-cli-2.0-aarch64"),
                      m_factory.build(QStringLiteral("tool-ir-cli"), QStringLiteral("2.0"), QStringLiteral("1"),
                                      QStringLiteral("aarch64"), QStringLiteral("chum"), 0, {"/usr/bin/tool-ir-cli"}));
        m_rpms.insert(QStringLiteral("tool-ir-gui-2.0-aarch64"),
                      m_factory.build(QStringLiteral("tool-ir-gui"), QStringLiteral("2.0"), QStringLiteral("1"),
                                      QStringLiteral("aarch64"), QStringLiteral("chum"), 0,
                                      {"/usr/bin/tool-ir-gui", "/usr/share/applications/tool-ir-gui.desktop"}));
        // Issue #8: an app that requires a daemon the release ships, which is
        // named after neither the app nor the repository.
        m_rpms.insert(QStringLiteral("tool-needs-daemon-2.0-aarch64"),
                      m_factory.build(QStringLiteral("tool"), QStringLiteral("2.0"), QStringLiteral("1"),
                                      QStringLiteral("aarch64"), QStringLiteral("chum"), 0, {}, {"sensorlogd"}));
        m_rpms.insert(QStringLiteral("sensorlogd-1.0-aarch64"),
                      m_factory.build(QStringLiteral("sensorlogd"), QStringLiteral("1.0"), QStringLiteral("3"),
                                      QStringLiteral("aarch64"), QStringLiteral("chum")));
        m_rpms.insert(QStringLiteral("tool-needs-browser-2.0-aarch64"),
                      m_factory.build(QStringLiteral("tool"), QStringLiteral("2.0"), QStringLiteral("1"),
                                      QStringLiteral("aarch64"), QStringLiteral("chum"), 0, {}, {"sailfish-browser"}));
        // Issue #21: two builds of one app that exclude each other.
        m_rpms.insert(QStringLiteral("tool-all-in-one-2.0-aarch64"),
                      m_factory.build(QStringLiteral("tool-all-in-one"), QStringLiteral("2.0"), QStringLiteral("1"),
                                      QStringLiteral("aarch64"), QStringLiteral("chum"), 0, {}, {},
                                      {"Provides: tool"}));
        m_rpms.insert(QStringLiteral("tool-cli-only-2.0-aarch64"),
                      m_factory.build(QStringLiteral("tool-cli-only"), QStringLiteral("2.0"), QStringLiteral("1"),
                                      QStringLiteral("aarch64"), QStringLiteral("chum"), 0, {}, {},
                                      {"Conflicts: tool"}));
        m_rpms.insert(QStringLiteral("harbour-tool-needs-tool-2.0-aarch64"),
                      m_factory.build(QStringLiteral("harbour-tool"), QStringLiteral("2.0"), QStringLiteral("1"),
                                      QStringLiteral("aarch64"), QStringLiteral("chum"), 0,
                                      {"/usr/share/applications/harbour-tool.desktop"}, {"tool"}));
        m_rpms.insert(QStringLiteral("harbour-tool-data-2.0-noarch"),
                      m_factory.build(QStringLiteral("harbour-tool-data"), QStringLiteral("2.0"), QStringLiteral("1"),
                                      QStringLiteral("noarch")));
        m_rpms.insert(QStringLiteral("tool-addon-2.0-aarch64"),
                      m_factory.build(QStringLiteral("tool-addon"), QStringLiteral("2.0"), QStringLiteral("1"),
                                      QStringLiteral("aarch64"), QStringLiteral("chum"), 0, {}, {},
                                      {"Conflicts: tool < 2.0"}));
        m_rpms.insert(QStringLiteral("harbour-sailfish-2.0-aarch64"),
                      m_factory.build(QStringLiteral("harbour-sailfish"), QStringLiteral("2.0"), QStringLiteral("1"),
                                      QStringLiteral("aarch64")));
        m_rpms.insert(QStringLiteral("tool-needs-lib-2.0-aarch64"),
                      m_factory.build(QStringLiteral("tool"), QStringLiteral("2.0"), QStringLiteral("1"),
                                      QStringLiteral("aarch64"), QStringLiteral("chum"), 0, {}, {"libkeel-ui.so.1()(64bit)"}));
        m_rpms.insert(QStringLiteral("keel-ui-1.0-aarch64"),
                      m_factory.build(QStringLiteral("keel-ui"), QStringLiteral("1.0"), QStringLiteral("1"),
                                      QStringLiteral("aarch64"), QStringLiteral("chum"), 0, {}, {"keel-core"},
                                      {"Provides: libkeel-ui.so.1()(64bit)"}));
        m_rpms.insert(QStringLiteral("keel-core-1.0-aarch64"),
                      m_factory.build(QStringLiteral("keel-core"), QStringLiteral("1.0"), QStringLiteral("1"),
                                      QStringLiteral("aarch64")));
        // Forum: a settings package named without the app's "harbour-" prefix.
        m_rpms.insert(QStringLiteral("harbour-tool-2.0-aarch64"),
                      m_factory.build(QStringLiteral("harbour-tool"), QStringLiteral("2.0"), QStringLiteral("1"),
                                      QStringLiteral("aarch64")));
        for (const QString &p : m_rpms)
            QVERIFY(!p.isEmpty());
        m_device.arch = QStringLiteral("aarch64");
        m_device.osVersion = QStringLiteral("5.0.0.62");
    }

    void init()
    {
        m_server.reset(new MiniHttpServer);
        m_downloads.reset(new QTemporaryDir);
        m_db.installed.clear();
        m_db.provides.clear();
        m_db.requirements.clear();
        m_backend.reset(new FakeBackend(m_db));
    }

    void freshInstallAdoptsRpmName()
    {
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-aarch64"), QStringLiteral("tool-2.0-armv7hl")});
        const App app = checkedApp();
        QVERIFY(app.lastError.isEmpty());
        QCOMPARE(app.latestVersion, QStringLiteral("v2.0"));
        QCOMPARE(app.latestAssets.size(), 1); // armv7hl filtered out
        QVERIFY(app.temporaryId);
        QCOMPARE(updateStatusFor(app, RpmInfo()).state, UpdateState::NotInstalled);

        const auto r = install(app);
        QVERIFY2(r.ok(), qPrintable(r.error.message));
        QCOMPARE(r.value.app.id, QStringLiteral("tool"));
        QVERIFY(!r.value.app.temporaryId);
        QCOMPARE(r.value.app.receipt.evr, QStringLiteral("2.0-1"));
        QCOMPARE(r.value.app.receipt.version, QStringLiteral("v2.0"));
        QCOMPARE(r.value.installed.nevra(), QStringLiteral("tool-2.0-1.aarch64"));
        QCOMPARE(m_backend->installs.size(), 1);
        QCOMPARE(m_backend->installs.first().size(), 1);
        // Downloads are removed after a successful install.
        QCOMPARE(QDir(m_downloads->path()).entryList(QDir::Files).size(), 0);
        QCOMPARE(updateStatusFor(r.value.app, m_db.installed.value(QStringLiteral("tool"))).state, UpdateState::UpToDate);
    }

    void updateAvailableThenInstall()
    {
        m_db.installed.insert(QStringLiteral("tool"), installedInfo(QStringLiteral("tool"), QStringLiteral("1.5-1")));
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-aarch64")});
        App app = checkedApp();
        app.id = QStringLiteral("tool");
        app.temporaryId = false;
        QCOMPARE(updateStatusFor(app, m_db.installed.value(QStringLiteral("tool"))).state, UpdateState::UpdateAvailable);
        const auto r = install(app);
        QVERIFY2(r.ok(), qPrintable(r.error.message));
        QCOMPARE(m_db.installed.value(QStringLiteral("tool")).evr.toString(), QStringLiteral("2.0-1"));
        QVERIFY(r.value.warnings.isEmpty());
    }

    void alreadyInstalledNeedsReinstall()
    {
        m_db.installed.insert(QStringLiteral("tool"), installedInfo(QStringLiteral("tool"), QStringLiteral("2.0-1")));
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-aarch64")});
        const App app = checkedApp();
        QCOMPARE(int(install(app).error.kind), int(Error::AlreadyInstalled));
        QVERIFY(m_backend->installs.isEmpty());
        InstallOptions o;
        o.allowReinstall = true;
        QVERIFY(install(app, o).ok());
        QVERIFY(m_backend->lastOptions.allowReinstall);
    }

    void downgradeRefused()
    {
        m_db.installed.insert(QStringLiteral("tool"), installedInfo(QStringLiteral("tool"), QStringLiteral("3.0-1")));
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-aarch64")});
        const App app = checkedApp();
        const auto r = install(app);
        QCOMPARE(int(r.error.kind), int(Error::Downgrade));
        QVERIFY(r.error.message.contains(QLatin1String("3.0-1")));
        QVERIFY(m_backend->installs.isEmpty());
        QCOMPARE(QDir(m_downloads->path()).entryList(QDir::Files).size(), 0); // cleaned up
        InstallOptions o;
        o.allowDowngrade = true;
        QVERIFY(install(app, o).ok());
    }

    void checksumMismatchStopsBeforeInstall()
    {
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-aarch64")}, true);
        const auto r = install(checkedApp());
        QCOMPARE(int(r.error.kind), int(Error::Checksum));
        QVERIFY(m_backend->installs.isEmpty());
    }

    void differentPackageNameNeedsAllowIdChange()
    {
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-aarch64")});
        App app = checkedApp();
        app.id = QStringLiteral("harbour-tool");
        app.temporaryId = false;
        const auto r = install(app);
        QCOMPARE(int(r.error.kind), int(Error::IdChanged));
        QVERIFY(r.error.message.contains(QLatin1String("tool")));
        app.settings.set(Keys::allowIdChange, true);
        const auto ok = install(app);
        QVERIFY2(ok.ok(), qPrintable(ok.error.message));
        QCOMPARE(ok.value.app.id, QStringLiteral("tool"));
    }

    void downloadIsRetriedWithoutTheTokenWhenItIsRefused()
    {
        // Issue #14: an organization that does not accept the user's token
        // answers 403 even for a public file; the plain download works.
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-aarch64")});
        const App app = checkedApp();
        QCOMPARE(app.latestAssets.size(), 1);
        const QString name = app.latestAssets.first().name;
        MiniHttpServer::Route denied;
        denied.status = 403;
        denied.body = "forbidden";
        m_server->route(QStringLiteral("/denied/") + name, denied);

        Downloader downloader;
        RpmInspector inspector(m_db);
        AppInstaller installer(downloader, inspector, *m_backend, m_downloads->path(), m_device);
        const QString deniedUrl = m_server->url(QStringLiteral("/denied/") + name);
        installer.setDownloadPreparer([deniedUrl](const Asset &, DownloadRequest &request) {
            request.url = deniedUrl;
            request.headers.append(qMakePair(QByteArray("Authorization"), QByteArray("Bearer token")));
        });
        Result<InstallResult> result;
        bool done = false;
        installer.install(app, InstallOptions(), nullptr, [&](const Result<InstallResult> &r) {
            result = r;
            done = true;
        });
        QVERIFY(QTest::qWaitFor([&]() { return done; }, 10000));
        QVERIFY2(result.ok(), qPrintable(result.error.message));
        QCOMPARE(m_server->hits(QStringLiteral("/denied/") + name), 1);
        QCOMPARE(m_server->hits(QStringLiteral("/dl/") + name), 1);
    }

    void packagesThatReplaceEachOtherAreAQuestion_data()
    {
        QTest::addColumn<QStringList>("release");
        QTest::addColumn<QStringList>("labels");
        // Issue #21: one conflicts with what the other provides.
        QTest::newRow("conflict") << QStringList{"tool-all-in-one-2.0-aarch64", "tool-cli-only-2.0-aarch64"}
                                  << QStringList{"tool-all-in-one", "tool-cli-only"};
        // Issue #25: the Jolla Store and the regular package, with their parts.
        QTest::newRow("store and regular") << QStringList{"harbour-tool-2.0-aarch64", "tool-2.0-aarch64"}
                                           << QStringList{"harbour-tool", "tool"};
        QTest::newRow("with parts")
            << QStringList{"harbour-tool-2.0-aarch64", "tool-2.0-aarch64", "harbour-tool-data-2.0-noarch", "tool-data-2.0-noarch"}
            << QStringList{"harbour-tool + harbour-tool-data", "tool + tool-data"};
    }

    void packagesThatReplaceEachOtherAreAQuestion()
    {
        QFETCH(QStringList, release);
        QFETCH(QStringList, labels);
        serveRelease(QStringLiteral("v2.0"), release);
        App app = checkedApp();
        QCOMPARE(app.latestAssets.size(), release.size());
        QVERIFY(buildChoices(app).isEmpty()); // the file names do not tell
        const auto asked = install(app);
        QCOMPARE(int(asked.error.kind), int(Error::NeedsChoice));
        QVERIFY(m_backend->installs.isEmpty());
        QVERIFY(QDir(m_downloads->path()).entryList({QStringLiteral("*.rpm")}).isEmpty());

        // Remembered with the app, also over a restart.
        app.exclusivePackages = asked.value.app.exclusivePackages;
        app = App::fromJson(app.toJson()).value;
        const QList<BuildChoice> choices = buildChoices(app);
        QStringList found;
        for (const BuildChoice &c : choices)
            found << c.label;
        QCOMPARE(found, labels);
        // Asked again without downloading.
        const QString file = QStringLiteral("/dl/") + app.latestAssets.first().name;
        const int hits = m_server->hits(file);
        QCOMPARE(int(install(app).error.kind), int(Error::NeedsChoice));
        QCOMPARE(m_server->hits(file), hits);

        // Each answer installs exactly its packages.
        for (const BuildChoice &c : choices) {
            m_backend->installs.clear();
            m_db.installed.clear();
            App chosen = app;
            chosen.settings = withBuildChoice(app.settings, c);
            chosen = checkedApp(chosen);
            QVERIFY(buildChoices(chosen).isEmpty());
            const auto r = install(chosen);
            QVERIFY2(r.ok(), qPrintable(r.error.message));
            QStringList names = r.value.app.receipt.packageNames;
            names.sort();
            QCOMPARE(names.join(QStringLiteral(" + ")), c.label);
        }
    }

    void anAppThatNeedsItsUnprefixedPartIsNoQuestion()
    {
        // harbour-tool requires tool, say its daemon: both are installed.
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("harbour-tool-needs-tool-2.0-aarch64"), QStringLiteral("tool-2.0-aarch64")});
        const auto r = install(checkedApp());
        QVERIFY2(r.ok(), qPrintable(r.error.message));
        QCOMPARE(m_backend->installs.first().size(), 2);
        QCOMPARE(r.value.app.id, QStringLiteral("harbour-tool"));
    }

    void partsNamedWithoutTheHarbourPrefixBelongToTheApp()
    {
        serveRelease(QStringLiteral("v2.0"),
                     {QStringLiteral("harbour-tool-2.0-aarch64"), QStringLiteral("tool-data-2.0-noarch")});
        const App app = checkedApp();
        QCOMPARE(app.latestAssets.size(), 2);
        const auto r = install(app);
        QVERIFY2(r.ok(), qPrintable(r.error.message));
        QCOMPARE(r.value.app.receipt.packageNames, (QStringList{"harbour-tool", "tool-data"}));
    }

    void requiredCompanionInstallsWithTheApp()
    {
        serveRelease(QStringLiteral("v2.0"),
                     {QStringLiteral("tool-needs-daemon-2.0-aarch64"), QStringLiteral("sensorlogd-1.0-aarch64")});
        const App app = checkedApp();
        QCOMPARE(app.latestAssets.size(), 2);
        const auto r = install(app);
        QVERIFY2(r.ok(), qPrintable(r.error.message));
        QCOMPARE(r.value.app.id, QStringLiteral("tool"));
        QCOMPARE(r.value.app.receipt.packageNames, (QStringList{"tool", "sensorlogd"}));
        QVERIFY(m_db.installed.contains(QStringLiteral("sensorlogd")));

        // The next release updates it too: the installed copy has the same vendor.
        m_backend->installs.clear();
        const auto again = install(r.value.app, [] { InstallOptions o; o.allowReinstall = true; return o; }());
        QVERIFY2(again.ok(), qPrintable(again.error.message));
    }

    void aSystemPackageIsNotACompanionEvenWhenRequired()
    {
        // The release ships sailfish-browser, which the app requires, but the
        // installed one comes from the system vendor.
        m_db.installed.insert(QStringLiteral("sailfish-browser"), installedInfo(QStringLiteral("sailfish-browser"), QStringLiteral("1-1"),
                                                                                  QStringLiteral("jolla")));
        serveRelease(QStringLiteral("v2.0"),
                     {QStringLiteral("tool-needs-browser-2.0-aarch64"), QStringLiteral("browser-99-noarch")});
        const App app = checkedApp();
        const auto r = install(app);
        QVERIFY(!r.ok());
        QVERIFY2(r.error.message.contains(QLatin1String("not part of")), qPrintable(r.error.message));
        QCOMPARE(m_backend->installs.size(), 0);
    }

    void subpackagesInstallTogether()
    {
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-data-2.0-noarch"), QStringLiteral("tool-2.0-aarch64")});
        const App app = checkedApp();
        // The arch filter keeps a noarch subpackage next to the native app.
        QCOMPARE(app.latestAssets.size(), 2);
        const auto r = install(app);
        QVERIFY2(r.ok(), qPrintable(r.error.message));
        QCOMPARE(r.value.app.id, QStringLiteral("tool"));
        QCOMPARE(m_backend->installs.size(), 1);
        QCOMPARE(m_backend->installs.first().size(), 2);
        QVERIFY(m_db.installed.contains(QStringLiteral("tool-data")));
        QCOMPARE(r.value.app.receipt.packageNames, (QStringList{"tool", "tool-data"}));

        // Uninstalling removes everything that came with the app, together.
        Downloader downloader;
        RpmInspector inspector(m_db);
        AppInstaller installer(downloader, inspector, *m_backend, m_downloads->path(), m_device);
        Error e;
        installer.uninstall(r.value.app, [&](const Error &err) { e = err; });
        QVERIFY(e.ok());
        QCOMPARE(m_backend->removals, (QStringList{"tool", "tool-data"}));
    }

    void packagesNamedAfterTheRepositoryInstallTogether()
    {
        // The command line tool comes first; the app is the package with the
        // launcher.
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-ir-cli-2.0-aarch64"), QStringLiteral("tool-ir-gui-2.0-aarch64")});
        const App app = checkedApp();
        QCOMPARE(app.latestAssets.size(), 2);
        const auto r = install(app);
        QVERIFY2(r.ok(), qPrintable(r.error.message));
        QCOMPARE(r.value.app.id, QStringLiteral("tool-ir-gui"));
        QCOMPARE(r.value.app.receipt.packageNames, (QStringList{"tool-ir-gui", "tool-ir-cli"}));
        QCOMPARE(m_backend->installs.size(), 1);
        QCOMPARE(m_backend->installs.first().size(), 2);
    }

    void renamedPackageExplainsTheSetting()
    {
        // Installed as "tool"; the new release has the renamed packages.
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-ir-cli-2.0-aarch64"), QStringLiteral("tool-ir-gui-2.0-aarch64")});
        App app = checkedApp();
        app.id = QStringLiteral("tool");
        app.temporaryId = false;
        const auto r = install(app);
        QCOMPARE(int(r.error.kind), int(Error::IdChanged));
        QVERIFY2(r.error.message.contains(QLatin1String("Allow a different package name")), qPrintable(r.error.message));
        app.settings.set(Keys::allowIdChange, true);
        const auto ok = install(app);
        QVERIFY2(ok.ok(), qPrintable(ok.error.message));
        QCOMPARE(ok.value.app.id, QStringLiteral("tool-ir-gui"));
    }

    void oneInstallPerAppAtATime()
    {
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-aarch64")});
        const App app = checkedApp();
        // Another process (the background job) is installing this app.
        QLockFile other(m_downloads->path() + QLatin1Char('/') + App::temporaryIdFor(app.url) + QStringLiteral(".lock"));
        QVERIFY(other.tryLock(0));
        QCOMPARE(int(install(app).error.kind), int(Error::Busy));
        other.unlock();
        QVERIFY(install(app).ok());
        // Released again once the install reported: the next one is not blocked.
        InstallOptions again;
        again.allowReinstall = true;
        QVERIFY(install(app, again).error.kind != Error::Busy);
    }

    void unrelatedPackagesAreNeverInstalled()
    {
        // A release must not replace another package (here a system one)
        // alongside the app. A noarch one is there because it fits every
        // device: the app installs without it.
        const RpmInfo browser = installedInfo(QStringLiteral("sailfish-browser"), QStringLiteral("1-1"), QStringLiteral("jolla"));
        m_db.installed.insert(browser.name, browser);
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("browser-99-noarch"), QStringLiteral("tool-2.0-aarch64")});
        const App app = checkedApp();
        QCOMPARE(app.latestAssets.size(), 2);
        const auto r = install(app);
        QVERIFY2(r.ok(), qPrintable(r.error.message));
        QCOMPARE(m_backend->installs.size(), 1);
        QCOMPARE(m_backend->installs.first().size(), 1);
        QVERIFY(m_backend->installs.first().first().contains(QLatin1String("tool-2.0")));
        QCOMPARE(m_db.installed.value(browser.name).evr.toString(), QStringLiteral("1-1"));
        QVERIFY(r.value.warnings.join(QLatin1Char(' ')).contains(QLatin1String("sailfish-browser")));
        // The receipt names what was installed, in step with the checksums.
        const InstallReceipt &receipt = r.value.app.receipt;
        QCOMPARE(receipt.packageNames, QStringList{"tool"});
        QCOMPARE(receipt.skippedPackages, QStringList{"sailfish-browser"});
        QCOMPARE(receipt.assetNames, QStringList{QFileInfo(m_rpms.value(QStringLiteral("tool-2.0-aarch64"))).fileName()});
        QCOMPARE(receipt.sha256s.size(), 1);
        // Nothing of either package stays in the download folder.
        QVERIFY(QDir(m_downloads->path()).entryList({QStringLiteral("*.rpm")}).isEmpty());
        // The next update can still be automatic.
        App next = r.value.app;
        next.latestVersion = QStringLiteral("v3.0");
        UpdateStatus available;
        available.state = UpdateState::UpdateAvailable;
        QString why;
        QVERIFY2(autoUpdateEligible(next, available, &why), qPrintable(why));

        // A native one was built for this device: the user must decide.
        m_backend->installs.clear();
        m_db.installed.clear();
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-aarch64"), QStringLiteral("sensorlogd-1.0-aarch64")});
        const auto native = install(checkedApp());
        QCOMPARE(int(native.error.kind), int(Error::InvalidSetting));
        QVERIFY(native.error.message.contains(QLatin1String("sensorlogd")));
        QVERIFY(m_backend->installs.isEmpty());
    }

    void unprefixedNamesDoNotReachSystemPackages()
    {
        // "harbour-sailfish" makes "sailfish-browser" look like its part.
        m_db.installed.insert(QStringLiteral("sailfish-browser"),
                              installedInfo(QStringLiteral("sailfish-browser"), QStringLiteral("1-1"), QStringLiteral("jolla")));
        serveRelease(QStringLiteral("v2.0"),
                     {QStringLiteral("harbour-sailfish-2.0-aarch64"), QStringLiteral("browser-99-noarch")});
        const auto r = install(checkedApp());
        QVERIFY2(r.ok(), qPrintable(r.error.message));
        QCOMPARE(r.value.app.receipt.packageNames, QStringList{"harbour-sailfish"});
        QCOMPARE(m_db.installed.value(QStringLiteral("sailfish-browser")).vendor, QStringLiteral("jolla"));
    }

    void versionedConflictsAreLeftToThePackageManager()
    {
        serveRelease(QStringLiteral("v2.0"),
                     {QStringLiteral("tool-2.0-aarch64"), QStringLiteral("tool-addon-2.0-aarch64")});
        const auto r = install(checkedApp());
        QVERIFY2(r.ok(), qPrintable(r.error.message));
        QCOMPARE(r.value.app.receipt.packageNames, (QStringList{"tool", "tool-addon"}));
    }

    void librariesOfLibrariesInstallWithTheApp_data()
    {
        QTest::addColumn<QStringList>("order");
        // Whatever order the release lists them in.
        QTest::newRow("app first") << QStringList{"tool-needs-lib-2.0-aarch64", "keel-ui-1.0-aarch64", "keel-core-1.0-aarch64"};
        QTest::newRow("app last") << QStringList{"keel-core-1.0-aarch64", "keel-ui-1.0-aarch64", "tool-needs-lib-2.0-aarch64"};
    }

    void librariesOfLibrariesInstallWithTheApp()
    {
        // The app needs keel-ui by a soname, and keel-ui needs keel-core.
        QFETCH(QStringList, order);
        serveRelease(QStringLiteral("v2.0"), order);
        App app = checkedApp();
        QCOMPARE(app.latestAssets.size(), 3);
        app.id = QStringLiteral("tool");
        app.temporaryId = false;
        const auto r = install(app);
        QVERIFY2(r.ok(), qPrintable(r.error.message));
        QStringList names = r.value.app.receipt.packageNames;
        QCOMPARE(names.first(), QStringLiteral("tool"));
        names.sort();
        QCOMPARE(names, (QStringList{"keel-core", "keel-ui", "tool"}));
        QCOMPARE(m_backend->installs.first().size(), 3);
    }

    void refusedTokenIsNamedWhenTheFileIsPrivate()
    {
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-aarch64")});
        const App app = checkedApp();
        const QString path = QStringLiteral("/dl/") + app.latestAssets.first().name;
        MiniHttpServer::Route denied;
        denied.status = 403;
        m_server->route(QStringLiteral("/denied"), denied);
        MiniHttpServer::Route missing;
        missing.status = 404;
        m_server->route(path, missing);

        Downloader downloader;
        RpmInspector inspector(m_db);
        AppInstaller installer(downloader, inspector, *m_backend, m_downloads->path(), m_device);
        const QString deniedUrl = m_server->url(QStringLiteral("/denied"));
        installer.setDownloadPreparer([deniedUrl](const Asset &, DownloadRequest &request) { request.url = deniedUrl; });
        Result<InstallResult> result;
        bool done = false;
        installer.install(app, InstallOptions(), nullptr, [&](const Result<InstallResult> &r) {
            result = r;
            done = true;
        });
        QVERIFY(QTest::qWaitFor([&]() { return done; }, 10000));
        QVERIFY(!result.ok());
        QCOMPARE(result.error.httpStatus, 403);
        QVERIFY2(result.error.message.contains(QLatin1String("access token")), qPrintable(result.error.message));
        QCOMPARE(m_server->hits(QStringLiteral("/denied")), 1); // no endless retry
        QCOMPARE(m_server->hits(path), 1);
        // The app is not locked: another attempt starts over.
        QCOMPARE(int(install(app).error.kind) != int(Error::Busy), true);
    }

    void wrongArchRejected()
    {
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-armv7hl")});
        App app = checkedApp();
        QCOMPARE(app.latestAssets.size(), 0); // filtered at check time...
        app.latestAssets.clear();
        // ...and rejected at install time even if the filter was bypassed.
        App bypass = app;
        bypass.settings.set(Keys::autoAssetFilterByArch, false);
        bypass = checkedApp(bypass);
        QCOMPARE(bypass.latestAssets.size(), 1);
        QCOMPARE(int(install(bypass).error.kind), int(Error::WrongArch));
    }

    void vendorChangeWarns()
    {
        m_db.installed.insert(QStringLiteral("tool"), installedInfo(QStringLiteral("tool"), QStringLiteral("1.0-1"), QStringLiteral("chum")));
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-meego")});
        const auto r = install(checkedApp());
        QVERIFY2(r.ok(), qPrintable(r.error.message));
        QCOMPARE(r.value.warnings.size(), 1);
        QVERIFY(r.value.warnings.first().contains(QLatin1String("meego")));
    }

    void backendFailurePropagates()
    {
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-aarch64")});
        m_backend->failWith = Error::make(Error::NotAuthorized, QStringLiteral("not privileged"));
        const auto r = install(checkedApp());
        QCOMPARE(int(r.error.kind), int(Error::NotAuthorized));
        QCOMPARE(QDir(m_downloads->path()).entryList(QDir::Files).size(), 0);
    }

    void successWithoutEffectIsAnError()
    {
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-aarch64")});
        m_backend->pretendSuccessOnly = true;
        QCOMPARE(int(install(checkedApp()).error.kind), int(Error::Install));
    }

    void verifierCanBlockOrWarn()
    {
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-aarch64")});
        const App app = checkedApp();
        QStringList seenSha;
        auto blocking = [&](const App &, const QStringList &files, const QStringList &sha256s,
                            std::function<void(const AppInstaller::Verification &)> done) {
            QCOMPARE(files.size(), 1);
            QVERIFY(QFile::exists(files.first())); // checked before install, while the file exists
            seenSha = sha256s;
            AppInstaller::Verification v;
            v.error = Error::make(Error::Verification, QStringLiteral("no attestation"));
            done(v);
        };
        const auto blocked = install(app, InstallOptions(), blocking);
        QCOMPARE(int(blocked.error.kind), int(Error::Verification));
        QVERIFY(m_backend->installs.isEmpty());
        QCOMPARE(seenSha.size(), 1);
        QCOMPARE(seenSha.first().size(), 64);

        auto warning = [](const App &, const QStringList &, const QStringList &,
                          std::function<void(const AppInstaller::Verification &)> done) {
            AppInstaller::Verification v;
            v.warnings << QStringLiteral("Build provenance not confirmed");
            v.status = QStringLiteral("attestation:missing");
            done(v);
        };
        const auto warned = install(app, InstallOptions(), warning);
        QVERIFY2(warned.ok(), qPrintable(warned.error.message));
        QVERIFY(warned.value.warnings.contains(QStringLiteral("Build provenance not confirmed")));
        QCOMPARE(warned.value.app.receipt.verification, QStringLiteral("attestation:missing"));
        QCOMPARE(warned.value.app.receipt.sha256s, seenSha);
    }

    void trackOnlyCannotInstall()
    {
        serveRelease(QStringLiteral("v2.0"), {QStringLiteral("tool-2.0-aarch64")});
        App app = checkedApp();
        app.settings.set(Keys::trackOnly, true);
        QCOMPARE(int(install(app).error.kind), int(Error::InvalidSetting));
    }

    void uninstall()
    {
        m_db.installed.insert(QStringLiteral("tool"), installedInfo(QStringLiteral("tool"), QStringLiteral("2.0-1")));
        App app = App::fromUrl(QStringLiteral("https://github.com/me/tool"));
        Downloader downloader;
        RpmInspector inspector(m_db);
        AppInstaller installer(downloader, inspector, *m_backend, m_downloads->path(), m_device);
        Error e;
        installer.uninstall(app, [&](const Error &err) { e = err; });
        QCOMPARE(int(e.kind), int(Error::Package)); // temporary id: never installed by us
        app.id = QStringLiteral("tool");
        app.temporaryId = false;
        installer.uninstall(app, [&](const Error &err) { e = err; });
        QVERIFY(e.ok());
        QCOMPARE(m_backend->removals, QStringList{"tool"});
    }

    void uninstallKeepsSharedPackages()
    {
        // Another app needs the library, by a capability it provides: the
        // package manager would refuse to remove it, and with it the app.
        const App app = appWith({QStringLiteral("libshared"), QStringLiteral("tool-data")});
        m_db.provides.insert(QStringLiteral("libshared"), {QStringLiteral("libshared.so.1()(64bit)")});
        m_db.requirements.insert(QStringLiteral("tool"), {QStringLiteral("libshared.so.1()(64bit)"), QStringLiteral("tool-data")});
        m_db.installed.insert(QStringLiteral("other"), installedInfo(QStringLiteral("other"), QStringLiteral("1.0-1")));
        m_db.requirements.insert(QStringLiteral("other"), {QStringLiteral("libshared.so.1()(64bit)")});
        QCOMPARE(uninstalled(app), (QStringList{"tool", "tool-data"}));
        QVERIFY(m_db.installed.contains(QStringLiteral("libshared")));
    }

    void uninstallRemovesUnneededPackages()
    {
        // Needed only by the app itself: removed with it.
        const App app = appWith({QStringLiteral("libshared")});
        m_db.provides.insert(QStringLiteral("libshared"), {QStringLiteral("libshared.so.1()(64bit)")});
        m_db.requirements.insert(QStringLiteral("tool"), {QStringLiteral("libshared.so.1()(64bit)")});
        QCOMPARE(uninstalled(app), (QStringList{"tool", "libshared"}));
        QVERIFY(!m_db.installed.contains(QStringLiteral("libshared")));
    }

    void uninstallKeepsWhatAKeptPackageNeeds()
    {
        // libbase is needed only by libshared, which another app needs by name.
        const App app = appWith({QStringLiteral("libbase"), QStringLiteral("libshared")});
        m_db.requirements.insert(QStringLiteral("tool"), {QStringLiteral("libshared"), QStringLiteral("libbase")});
        m_db.requirements.insert(QStringLiteral("libshared"), {QStringLiteral("libbase")});
        m_db.installed.insert(QStringLiteral("other"), installedInfo(QStringLiteral("other"), QStringLiteral("1.0-1")));
        m_db.requirements.insert(QStringLiteral("other"), {QStringLiteral("libshared")});
        QCOMPARE(uninstalled(app), QStringList{"tool"});
        QVERIFY(m_db.installed.contains(QStringLiteral("libbase")));
        QVERIFY(m_db.installed.contains(QStringLiteral("libshared")));
    }
};

QTEST_GUILESS_MAIN(TestAppInstaller)
#include "tst_appinstaller.moc"
