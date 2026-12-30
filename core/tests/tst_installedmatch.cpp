#include "app/installedmatch.h"

#include <QtTest>

using namespace Harpoon;

namespace {
App addedApp(const QStringList &assetNames)
{
    App app = App::fromUrl(QStringLiteral("https://github.com/poetaster/harbour-dwd"));
    for (const QString &name : assetNames) {
        Asset a;
        a.name = name;
        app.latestAssets << a;
    }
    return app;
}
} // namespace

class TestInstalledMatch : public QObject
{
    Q_OBJECT
private slots:
    void namesFromFileNames_data()
    {
        QTest::addColumn<QString>("file");
        QTest::addColumn<QString>("name");
        QTest::newRow("noarch") << "harbour-dwd-1.1.1-1.noarch.rpm" << "harbour-dwd";
        QTest::newRow("aarch64") << "harbour-foilauth-1.1.20-1.aarch64.rpm" << "harbour-foilauth";
        QTest::newRow("dashes in name") << "sailfish-browser-plugin-x-2.0-3.armv7hl.rpm" << "sailfish-browser-plugin-x";
        QTest::newRow("path") << "/cache/0123456789ab-harbour-dwd-1.1.1-1.noarch.rpm" << "0123456789ab-harbour-dwd";
        QTest::newRow("release with a tag") << "harpoon-0.2.0-1.sfos5.1.aarch64.rpm" << "harpoon";
        QTest::newRow("suffix after arch") << "harbour-bitsailor-1.8.1-1.aarch64-openrepos.rpm" << "harbour-bitsailor";
        QTest::newRow("not nevra") << "app.rpm" << "";
        QTest::newRow("not rpm") << "harbour-dwd-1.1.1-1.noarch.zip" << "";
    }

    void namesFromFileNames()
    {
        QFETCH(QString, file);
        QFETCH(QString, name);
        QCOMPARE(rpmNameFromFileName(file), name);
    }

    void adoptsAnInstalledPackage()
    {
        App app = addedApp({QStringLiteral("harbour-dwd-1.1.1-1.noarch.rpm")});
        QVERIFY(app.temporaryId);
        auto installed = [](const QString &n) { return n == QLatin1String("harbour-dwd"); };
        QVERIFY(adoptInstalledPackage(app, installed, {}));
        QCOMPARE(app.id, QStringLiteral("harbour-dwd"));
        QVERIFY(!app.temporaryId);
        // Only once.
        QVERIFY(!adoptInstalledPackage(app, installed, {}));
    }

    void adoptsTheAppNotAPart()
    {
        // Both installed from Chum; the release lists the data package first.
        App app = addedApp({QStringLiteral("harbour-dwd-data-1.1.1-1.noarch.rpm"),
                            QStringLiteral("harbour-dwd-1.1.1-1.noarch.rpm")});
        auto installed = [](const QString &n) { return n.startsWith(QLatin1String("harbour-dwd")); };
        QVERIFY(adoptInstalledPackage(app, installed, {}));
        QCOMPARE(app.id, QStringLiteral("harbour-dwd"));
        // An OpenRepos build, named with a suffix.
        app = addedApp({QStringLiteral("harbour-dwd-1.1.1-1.aarch64-openrepos.rpm")});
        QVERIFY(adoptInstalledPackage(app, installed, {}));
        QCOMPARE(app.id, QStringLiteral("harbour-dwd"));
    }

    void leavesOthersAlone()
    {
        auto installed = [](const QString &n) { return n == QLatin1String("harbour-dwd"); };
        // Not installed.
        App app = addedApp({QStringLiteral("harbour-other-1.0-1.noarch.rpm")});
        QVERIFY(!adoptInstalledPackage(app, installed, {}));
        QVERIFY(app.temporaryId);
        // Another tracked app already is that package.
        app = addedApp({QStringLiteral("harbour-dwd-1.1.1-1.noarch.rpm")});
        QVERIFY(!adoptInstalledPackage(app, installed, {QStringLiteral("harbour-dwd")}));
        QVERIFY(app.temporaryId);
        // No packages in the release.
        app = addedApp({});
        QVERIFY(!adoptInstalledPackage(app, installed, {}));
    }

    void adoptsTheAppNotAPartWithoutThePrefix()
    {
        // Forum: the settings package lacks "harbour-" and is listed first.
        App app = addedApp({QStringLiteral("inari-blue-notifier-settings-1.0-1.noarch.rpm"),
                            QStringLiteral("harbour-inari-blue-notifier-1.0-1.aarch64.rpm")});
        QVERIFY(adoptInstalledPackage(app, [](const QString &) { return true; }, {}));
        QCOMPARE(app.id, QStringLiteral("harbour-inari-blue-notifier"));
    }

    void adoptsTheAppNotADaemonWithTheRepositoryName()
    {
        // The repository is harbour-dwd's; "dwd" would be a part of it.
        App app = App::fromUrl(QStringLiteral("https://github.com/me/dwd"));
        for (const char *file : {"harbour-dwd-1-1.aarch64.rpm", "dwd-1-1.aarch64.rpm"}) {
            Asset a;
            a.name = QString::fromLatin1(file);
            app.latestAssets << a;
        }
        QVERIFY(adoptInstalledPackage(app, [](const QString &) { return true; }, {}));
        QCOMPARE(app.id, QStringLiteral("harbour-dwd"));
    }

    void namedAsPart()
    {
        QVERIFY(isNamedAsPartOf(QStringLiteral("harbour-foo-data"), QStringLiteral("harbour-foo")));
        QVERIFY(isNamedAsPartOf(QStringLiteral("foo-data"), QStringLiteral("harbour-foo")));
        QVERIFY(!isNamedAsPartOf(QStringLiteral("foo"), QStringLiteral("harbour-foo")));
        QVERIFY(!isNamedAsPartOf(QStringLiteral("harbour-foo"), QStringLiteral("harbour-foo")));
        QVERIFY(!isNamedAsPartOf(QStringLiteral("harbour-foobar"), QStringLiteral("harbour-foo")));
        QVERIFY(!isNamedAsPartOf(QStringLiteral("harbour-foo-data"), QStringLiteral("foo")));
        QVERIFY(!isNamedAsPartOf(QStringLiteral("-x"), QStringLiteral("harbour-")));
    }
};

QTEST_GUILESS_MAIN(TestInstalledMatch)
#include "tst_installedmatch.moc"
