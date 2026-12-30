#include "app/autoupdate.h"
#include "app/harpoonsettings.h"

#include <QTemporaryDir>
#include <QtTest>

using namespace Harpoon;

namespace {

App installedApp()
{
    App app = App::fromUrl(QStringLiteral("https://github.com/me/harbour-tool"));
    app.id = QStringLiteral("harbour-tool");
    app.name = QStringLiteral("harbour-tool");
    app.temporaryId = false;
    app.receipt.evr = QStringLiteral("1.0-1");
    app.latestVersion = QStringLiteral("1.1");
    Asset a;
    a.name = QStringLiteral("harbour-tool-1.1-1.aarch64.rpm");
    app.latestAssets << a;
    return app;
}

UpdateStatus updateAvailable()
{
    UpdateStatus s;
    s.state = UpdateState::UpdateAvailable;
    return s;
}

} // namespace

class TestAutoUpdate : public QObject
{
    Q_OBJECT
private slots:
    void eligibility()
    {
        QString why;
        QVERIFY(autoUpdateEligible(installedApp(), updateAvailable(), &why));
        QVERIFY(why.isEmpty());

        UpdateStatus upToDate;
        upToDate.state = UpdateState::UpToDate;
        QVERIFY(!autoUpdateEligible(installedApp(), upToDate));

        // Packages that replace each other: the user has to choose.
        App choosing = installedApp();
        Asset other;
        other.name = QStringLiteral("tool-1.1-1.aarch64.rpm");
        choosing.latestAssets << other;
        choosing.exclusivePackages = {{QStringLiteral("harbour-tool"), QStringLiteral("tool")}};
        QVERIFY(!autoUpdateEligible(choosing, updateAvailable(), &why));
        QCOMPARE(why, QStringLiteral("several builds to choose from"));

        App trackOnly = installedApp();
        trackOnly.settings.set(Keys::trackOnly, true);
        QVERIFY(!autoUpdateEligible(trackOnly, updateAvailable(), &why));
        QCOMPARE(why, QStringLiteral("track only"));

        App excluded = installedApp();
        excluded.settings.set(Keys::excludeFromAutoUpdate, true);
        QVERIFY(!autoUpdateEligible(excluded, updateAvailable(), &why));

        // Installed some other way (no receipt): leave it to the user.
        App foreign = installedApp();
        foreign.receipt = InstallReceipt();
        QVERIFY(!autoUpdateEligible(foreign, updateAvailable(), &why));
        QCOMPARE(why, QStringLiteral("not installed by Harpoon"));

        App temporary = installedApp();
        temporary.temporaryId = true;
        QVERIFY(!autoUpdateEligible(temporary, updateAvailable()));

        App renaming = installedApp();
        renaming.settings.set(Keys::allowIdChange, true);
        QVERIFY(!autoUpdateEligible(renaming, updateAvailable()));

        App noPackage = installedApp();
        noPackage.latestAssets.clear();
        QVERIFY(!autoUpdateEligible(noPackage, updateAvailable()));

        // Same packages as installed: fine. Another package appears: ask.
        App same = installedApp();
        same.receipt.packageNames = QStringList{QStringLiteral("harbour-tool")};
        QVERIFY(autoUpdateEligible(same, updateAvailable()));
        App more = same;
        Asset extra;
        extra.name = QStringLiteral("sailfish-browser-99-1.noarch.rpm");
        more.latestAssets << extra;
        QVERIFY(!autoUpdateEligible(more, updateAvailable(), &why));
        QCOMPARE(why, QStringLiteral("the release's packages changed"));

        // Harpoon installed 1.0-1, the user then installed 1.1-1 from Chum.
        UpdateStatus handInstalled = updateAvailable();
        handInstalled.installedVersion = QStringLiteral("1.1-1");
        QVERIFY(!autoUpdateEligible(installedApp(), handInstalled, &why));
        QCOMPARE(why, QStringLiteral("installed some other way since Harpoon installed it"));
        UpdateStatus ours = updateAvailable();
        ours.installedVersion = QStringLiteral("1.0-1");
        QVERIFY(autoUpdateEligible(installedApp(), ours));

        // The OpenRepos build the user chose (a suffix after the arch).
        App openrepos = same;
        openrepos.latestAssets.first().name = QStringLiteral("harbour-tool-1.1-1.aarch64-openrepos.rpm");
        QVERIFY2(autoUpdateEligible(openrepos, updateAvailable(), &why), qPrintable(why));

        // Failed in the background for this release: not again every run,
        // but a newer release is tried.
        App failed = installedApp();
        failed.backgroundFailure.version = QStringLiteral("1.1");
        failed.backgroundFailure.message = QStringLiteral("Vendor change refused");
        QVERIFY(!autoUpdateEligible(failed, updateAvailable(), &why));
        QCOMPARE(why, QStringLiteral("failed before for this release"));
        failed.latestVersion = QStringLiteral("1.2");
        QVERIFY(autoUpdateEligible(failed, updateAvailable()));
    }

    void backgroundFailureIsKept()
    {
        App app = installedApp();
        app.backgroundFailure.version = QStringLiteral("1.1");
        app.backgroundFailure.kind = QStringLiteral("Install");
        app.backgroundFailure.message = QStringLiteral("PackageKit error 12: conflicts");
        app.backgroundFailure.when = QDateTime(QDate(2026, 11, 3), QTime(4, 0), Qt::UTC);
        const auto back = App::fromJson(app.toJson());
        QVERIFY(back.ok());
        QCOMPARE(back.value.backgroundFailure.version, QStringLiteral("1.1"));
        QCOMPARE(back.value.backgroundFailure.kind, QStringLiteral("Install"));
        QCOMPARE(back.value.backgroundFailure.message, QStringLiteral("PackageKit error 12: conflicts"));
        QCOMPARE(back.value.backgroundFailure.when, app.backgroundFailure.when);
        QVERIFY(!App::fromJson(installedApp().toJson()).value.backgroundFailure.isValid());
    }

    void notification()
    {
        NotificationRequest r = autoUpdateNotification({QStringLiteral("Tides")}, {});
        QCOMPARE(r.summary, QStringLiteral("Tides was updated"));
        QCOMPARE(r.itemCount, 1);
        QCOMPARE(r.remoteMethod, QStringLiteral("showUpdates"));

        r = autoUpdateNotification({QStringLiteral("Tides"), QStringLiteral("Maps")}, {QStringLiteral("Notes")});
        QCOMPARE(r.summary, QStringLiteral("2 apps were updated"));
        QCOMPARE(r.body, QStringLiteral("Tides, Maps\nCould not update Notes"));
        QCOMPARE(r.itemCount, 3);

        r = autoUpdateNotification({}, {QStringLiteral("Notes")});
        QCOMPARE(r.summary, QStringLiteral("Could not update Notes"));
        // And why.
        r = autoUpdateNotification({}, {QStringLiteral("Notes")}, QStringLiteral("Vendor change refused"));
        QCOMPARE(r.body, QStringLiteral("Vendor change refused"));
    }

    void settingIsOffByDefaultAndBackedUp()
    {
        QTemporaryDir dir;
        HarpoonSettings settings(dir.filePath(QStringLiteral("harpoon.conf")));
        QVERIFY(!settings.autoUpdate());
        QSignalSpy changed(&settings, &HarpoonSettings::changed);
        settings.setAutoUpdate(true);
        QVERIFY(settings.autoUpdate());
        QCOMPARE(changed.count(), 1);
        QCOMPARE(settings.exportable(false).value(QStringLiteral("autoUpdate")).toBool(), true);

        HarpoonSettings other(dir.filePath(QStringLiteral("other.conf")));
        other.restore(settings.exportable(false));
        QVERIFY(other.autoUpdate());
    }
};

QTEST_GUILESS_MAIN(TestAutoUpdate)
#include "tst_autoupdate.moc"
