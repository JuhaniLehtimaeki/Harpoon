// End to end: runs the real harpoon-cli against a local "forge" and an rpm
// database of its own. The background job (harpoon-autoupdate) is the same
// program, so this also covers what happens while nobody is watching.

#include "minihttpserver.h"
#include "rpmfactory.h"

#include "app/appstore.h"
#include "app/harpoonsettings.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

using namespace Harpoon;

class TestCli : public QObject
{
    Q_OBJECT

    struct Outcome
    {
        int code = -1;
        QString out;
        QString err;
    };

    RpmFactory m_factory;
    QString m_v1, m_v2;
    std::unique_ptr<QTemporaryDir> m_dir;
    std::unique_ptr<MiniHttpServer> m_server;
    QProcessEnvironment m_env;

    // Without blocking: the server answers from this event loop.
    Outcome cli(const QStringList &arguments)
    {
        QProcess p;
        p.setProcessEnvironment(m_env);
        p.start(QStringLiteral(HARPOON_CLI), arguments);
        Outcome o;
        if (!QTest::qWaitFor([&p]() { return p.state() == QProcess::NotRunning; }, 30000)) {
            p.kill();
            p.waitForFinished();
            o.err = QStringLiteral("timed out");
            return o;
        }
        o.code = p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
        o.out = QString::fromUtf8(p.readAllStandardOutput());
        o.err = QString::fromUtf8(p.readAllStandardError());
        return o;
    }

    void serve(const QString &tag, const QStringList &rpms)
    {
        QJsonArray assets;
        for (const QString &rpm : rpms) {
            QFile f(rpm);
            QVERIFY(f.open(QIODevice::ReadOnly));
            const QString path = QStringLiteral("/dl/") + QFileInfo(rpm).fileName();
            const QByteArray body = f.readAll();
            m_server->routeBody(path, body);
            assets.append(QJsonObject{{QStringLiteral("name"), QFileInfo(rpm).fileName()},
                                      {QStringLiteral("browser_download_url"), m_server->url(path)},
                                      {QStringLiteral("size"), body.size()}});
        }
        const QJsonObject release{{QStringLiteral("tag_name"), tag},
                                  {QStringLiteral("name"), tag},
                                  {QStringLiteral("body"), QStringLiteral("Changes in ") + tag},
                                  {QStringLiteral("published_at"), QStringLiteral("2026-09-01T10:00:00Z")},
                                  {QStringLiteral("assets"), assets}};
        m_server->routeBody(QStringLiteral("/api/v3/repos/me/tool/releases?per_page=100"),
                            QJsonDocument(QJsonArray{release}).toJson(), "application/json");
    }

    QString address() const { return m_server->url(QStringLiteral("/me/tool")); }
    AppStore store() const { return AppStore(m_dir->filePath(QStringLiteral("data/apps"))); }

    // The app's package, put into the test's rpm database.
    bool installed(const QString &rpm)
    {
        QProcess p;
        p.setProcessEnvironment(m_env);
        p.start(m_dir->filePath(QStringLiteral("bin/rpm")), {"-U", "--justdb", "--nodeps", "--nosignature", rpm});
        return p.waitForFinished(30000) && p.exitCode() == 0;
    }

private slots:
    void initTestCase()
    {
        if (!RpmFactory::available())
            QSKIP("rpmbuild not installed");
        m_v1 = m_factory.build(QStringLiteral("tool"), QStringLiteral("1.0"), QStringLiteral("1"), QStringLiteral("noarch"));
        m_v2 = m_factory.build(QStringLiteral("tool"), QStringLiteral("2.0"), QStringLiteral("1"), QStringLiteral("noarch"));
        QVERIFY(!m_v1.isEmpty() && !m_v2.isEmpty());
    }

    void init()
    {
        m_dir.reset(new QTemporaryDir);
        m_server.reset(new MiniHttpServer);
        QVERIFY(QDir(m_dir->path()).mkpath(QStringLiteral("bin")));
        QVERIFY(QDir(m_dir->path()).mkpath(QStringLiteral("db")));
        // harpoon-cli finds this rpm first: the real one, on our database.
        QFile rpm(m_dir->filePath(QStringLiteral("bin/rpm")));
        QVERIFY(rpm.open(QIODevice::WriteOnly));
        rpm.write("#!/bin/sh\nexec " + QStandardPaths::findExecutable(QStringLiteral("rpm")).toUtf8() + " --dbpath '"
                  + m_dir->filePath(QStringLiteral("db")).toUtf8() + "' \"$@\"\n");
        rpm.close();
        QVERIFY(rpm.setPermissions(rpm.permissions() | QFileDevice::ExeOwner));

        m_env = QProcessEnvironment::systemEnvironment();
        m_env.insert(QStringLiteral("PATH"), m_dir->filePath(QStringLiteral("bin")) + QLatin1Char(':') + m_env.value(QStringLiteral("PATH")));
        for (const char *name : {"data", "cache", "config"})
            m_env.insert(QStringLiteral("HARPOON_%1_DIR").arg(QString::fromLatin1(name).toUpper()), m_dir->filePath(QString::fromLatin1(name)));
        for (const char *name : {"http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY", "HARPOON_TOKEN_GITHUB"})
            m_env.remove(QString::fromLatin1(name));
        // No PackageKit and no notifications: never the ones of this computer.
        m_env.insert(QStringLiteral("DBUS_SYSTEM_BUS_ADDRESS"), QStringLiteral("unix:path=/nonexistent"));
        m_env.insert(QStringLiteral("DBUS_SESSION_BUS_ADDRESS"), QStringLiteral("unix:path=/nonexistent"));
        serve(QStringLiteral("v1.0"), QStringList{m_v1});
    }

    void usageAndMistakes()
    {
        QCOMPARE(cli({}).code, 1);
        const Outcome help = cli({"--help"});
        QCOMPARE(help.code, 0);
        QVERIFY(help.out.contains(QLatin1String("Usage: harpoon-cli")));
        QCOMPARE(cli({"frobnicate"}).code, 1);
        // A mistyped option is not ignored.
        const Outcome typo = cli({"install", "tool", "--reinstal"});
        QCOMPARE(typo.code, 1);
        QVERIFY(typo.err.contains(QLatin1String("--reinstal")));
        const Outcome unknown = cli({"show", "nothing"});
        QCOMPARE(unknown.code, 2);
        QVERIFY(unknown.err.contains(QLatin1String("No tracked app")));
    }

    void trackAnInstalledAppAndFindItsUpdate()
    {
        QVERIFY(installed(m_v1));
        const Outcome added = cli({"add", address(), "--source", "GitHub"});
        QVERIFY2(added.code == 0, qPrintable(added.out + added.err));
        // Recognised as the installed package, not as something to install.
        QVERIFY(store().load(QStringLiteral("tool")).ok());
        QVERIFY(cli({"list"}).out.contains(QLatin1String("up to date")));
        QVERIFY(cli({"add", address(), "--source", "GitHub"}).code != 0); // once is enough

        serve(QStringLiteral("v2.0"), QStringList{m_v2});
        const Outcome checked = cli({"check"});
        QVERIFY2(checked.code == 0, qPrintable(checked.err));
        QVERIFY2(checked.out.contains(QLatin1String("update available")), qPrintable(checked.out));
        const Outcome shown = cli({"show", "tool"});
        QCOMPARE(shown.code, 0);
        QVERIFY(shown.out.contains(QLatin1String("Changes in v2.0")));

        QVERIFY(installed(m_v2));
        QVERIFY(cli({"list"}).out.contains(QLatin1String("up to date")));
    }

    void failedCheckKeepsWhatIsKnown()
    {
        QCOMPARE(cli({"add", address(), "--source", "GitHub"}).code, 0);
        MiniHttpServer::Route broken;
        broken.status = 500;
        m_server->route(QStringLiteral("/api/v3/repos/me/tool/releases?per_page=100"), broken);
        QCOMPARE(cli({"check", "--quiet"}).code, 3);
        const QList<App> apps = store().loadAll();
        QCOMPARE(apps.size(), 1);
        QCOMPARE(apps.first().latestVersion, QStringLiteral("v1.0"));
        QVERIFY(!apps.first().lastError.isEmpty());
    }

    void backgroundUpdateLeavesAQuestionToTheUser()
    {
        // The new release has the app twice, for the store and regular.
        const QString store2 = m_factory.build(QStringLiteral("harbour-tool"), QStringLiteral("2.0"), QStringLiteral("1"), QStringLiteral("noarch"));
        QVERIFY(installed(m_v1));
        QCOMPARE(cli({"add", address(), "--source", "GitHub"}).code, 0);
        QCOMPARE(cli({"auto-update", "on"}).code, 0);
        App app = store().load(QStringLiteral("tool")).value;
        app.receipt.evr = QStringLiteral("1.0-1");
        app.receipt.version = QStringLiteral("v1.0");
        QVERIFY(store().save(app).ok());
        serve(QStringLiteral("v2.0"), QStringList{m_v2, store2});

        const QStringList job{"check", "--quiet", "--auto-update"};
        const Outcome first = cli(job);
        QCOMPARE(first.code, 0);
        app = store().load(QStringLiteral("tool")).value;
        QCOMPARE(app.exclusivePackages.size(), 1);
        QVERIFY(!app.backgroundFailure.isValid());
        const QString file = QStringLiteral("/dl/") + QFileInfo(m_v2).fileName();
        QCOMPARE(m_server->hits(file), 1);
        QCOMPARE(cli(job).code, 0);
        QCOMPARE(m_server->hits(file), 1); // not downloaded to ask again

        // On the command line, with a command for each answer that works as printed.
        const Outcome asked = cli({"install", "tool"});
        QCOMPARE(asked.code, 2);
        const QRegularExpression command(QStringLiteral("  tool:\\n    harpoon-cli set tool '([^']+)' (\\S+)"));
        const auto m = command.match(asked.err);
        QVERIFY2(m.hasMatch(), qPrintable(asked.err));
        QCOMPARE(cli({"set", "tool", m.captured(1), m.captured(2)}).code, 0);
        QCOMPARE(cli({"check", "tool"}).code, 0);
        app = store().load(QStringLiteral("tool")).value;
        QCOMPARE(app.latestAssets.size(), 1);
        QCOMPARE(app.latestAssets.first().name, QFileInfo(m_v2).fileName());
    }

    void failedBackgroundUpdateIsRememberedNotRepeated()
    {
        QVERIFY(installed(m_v1));
        QCOMPARE(cli({"add", address(), "--source", "GitHub"}).code, 0);
        QCOMPARE(cli({"auto-update", "on"}).code, 0);
        // As if Harpoon had installed it: only then it updates by itself.
        App app = store().load(QStringLiteral("tool")).value;
        app.receipt.evr = QStringLiteral("1.0-1");
        app.receipt.version = QStringLiteral("v1.0");
        app.receipt.packageNames = QStringList{QStringLiteral("tool")};
        QVERIFY(store().save(app).ok());

        serve(QStringLiteral("v2.0"), QStringList{m_v2});
        const QString file = QStringLiteral("/dl/") + QFileInfo(m_v2).fileName();
        const QStringList job{"check", "--notify", "--quiet", "--auto-update"};
        QCOMPARE(cli(job).code, 3); // there is no PackageKit here
        QCOMPARE(m_server->hits(file), 1);
        const App failed = store().load(QStringLiteral("tool")).value;
        QCOMPARE(failed.backgroundFailure.version, QStringLiteral("v2.0"));
        QVERIFY(!failed.backgroundFailure.message.isEmpty());
        QCOMPARE(failed.receipt.evr, QStringLiteral("1.0-1"));
        // The next run does not download it again.
        QCOMPARE(cli(job).code, 0);
        QCOMPARE(m_server->hits(file), 1);
        // Nothing is left behind in the cache.
        QVERIFY(!QDirIterator(m_dir->filePath(QStringLiteral("cache")), {QStringLiteral("*.rpm*")}, QDir::Files,
                              QDirIterator::Subdirectories).hasNext());
    }

    void settingsBackupAndRemove()
    {
        QCOMPARE(cli({"add", address(), "--source", "GitHub", "--set", "includePrereleases=true"}).code, 0);
        const QString id = store().loadAll().value(0).id;
        QCOMPARE(cli({"set", id, "assetFilterRegEx=tool"}).code, 0);
        AppSettings settings = store().load(id).value.settings;
        QVERIFY(settings.getBool(Keys::includePrereleases));
        QCOMPARE(settings.getString(Keys::assetFilterRegEx), QStringLiteral("tool"));

        // Tokens only leave the phone when asked to.
        QCOMPARE(cli({"token", "GitHub", "ghp_secret"}).code, 0);
        const QString plain = m_dir->filePath(QStringLiteral("plain.json"));
        const QString full = m_dir->filePath(QStringLiteral("full.json"));
        QCOMPARE(cli({"export", plain}).code, 0);
        QCOMPARE(cli({"export", full, "--include-tokens"}).code, 0);
        QFile plainFile(plain), fullFile(full);
        QVERIFY(plainFile.open(QIODevice::ReadOnly) && fullFile.open(QIODevice::ReadOnly));
        QVERIFY(!plainFile.readAll().contains("ghp_secret"));
        QVERIFY(fullFile.readAll().contains("ghp_secret"));

        QCOMPARE(cli({"remove", id}).code, 0);
        QVERIFY(store().loadAll().isEmpty());
        const Outcome imported = cli({"import", plain});
        QVERIFY2(imported.code == 0, qPrintable(imported.err));
        const QList<App> apps = store().loadAll();
        QCOMPARE(apps.size(), 1);
        QCOMPARE(apps.first().url, address());
        QCOMPARE(apps.first().settings.getString(Keys::assetFilterRegEx), QStringLiteral("tool"));
    }

    void linkRoundTrip()
    {
        const Outcome link = cli({"link", address(), "--source", "GitHub"});
        QCOMPARE(link.code, 0);
        QVERIFY2(link.out.startsWith(QLatin1String("harpoon://add?")), qPrintable(link.out));
        const Outcome added = cli({"add", link.out.trimmed()});
        QVERIFY2(added.code == 0, qPrintable(added.err));
        QCOMPARE(store().loadAll().value(0).url, address());
        QVERIFY(cli({"link", "not a url"}).code != 0);
    }
};

QTEST_GUILESS_MAIN(TestCli)
#include "tst_cli.moc"
