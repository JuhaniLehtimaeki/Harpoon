#include "app/appinstaller.h"
#include "app/appstore.h"
#include "app/autoupdate.h"
#include "app/packagebuilds.h"
#include "app/problemreport.h"
#include "app/updatestatus.h"
#include "pipeline/assetfilter.h"

#include <QTemporaryDir>
#include <QUrlQuery>
#include <QtTest>

using namespace Harpoon;

Q_DECLARE_METATYPE(Harpoon::UpdateState)

namespace {
RpmInfo rpm(const QString &name, const QString &evr, const QString &vendor = QString())
{
    RpmInfo i;
    i.name = name;
    i.evr = parseEvr(evr);
    i.arch = QStringLiteral("aarch64");
    i.vendor = vendor;
    return i;
}
} // namespace

namespace {

QList<Asset> releaseAssets(const QStringList &names)
{
    QList<Asset> out;
    for (const QString &n : names) {
        Asset a;
        a.name = n;
        a.url = QStringLiteral("https://github.com/o/r/releases/download/v1/") + n;
        out << a;
    }
    return out;
}

QList<Asset> afterChoice(const QList<Asset> &assets, const BuildChoice &choice, const DeviceInfo &device)
{
    AppSettings settings;
    settings.set(Keys::assetFilterRegEx, choice.filter);
    settings.set(Keys::invertAssetFilter, choice.invert);
    return filterAssets(assets, settings, device).value;
}

} // namespace

class TestApp : public QObject
{
    Q_OBJECT
private slots:
    void rpmFileNames_data()
    {
        QTest::addColumn<QString>("file");
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("evr");
        QTest::addColumn<QString>("arch");
        QTest::newRow("plain") << "harbour-thing-1.2.3-1.aarch64.rpm" << "harbour-thing" << "1.2.3-1" << "aarch64";
        QTest::newRow("dotted release") << "harpoon-0.6.0-1.sfos5.1.aarch64.rpm" << "harpoon" << "0.6.0-1.sfos5.1"
                                        << "aarch64";
        QTest::newRow("suffix after arch") << "harbour-bitsailor-1.8.1-1.aarch64-openrepos.rpm" << "harbour-bitsailor"
                                           << "1.8.1-1" << "aarch64";
        QTest::newRow("letters in version") << "rawfish-1.3.1.alpha.9.testing-9.aarch64.rpm" << "rawfish"
                                            << "1.3.1.alpha.9.testing-9" << "aarch64";
        QTest::newRow("git describe") << "harbour-x-0.7.0.6.g56b71a34.dirty-1.aarch64.rpm" << "harbour-x"
                                      << "0.7.0.6.g56b71a34.dirty-1" << "aarch64";
        QTest::newRow("noarch") << "harbour-x-data-2-1.noarch.rpm" << "harbour-x-data" << "2-1" << "noarch";
        QTest::newRow("not nevra") << "harbour-x-arm64.rpm" << "" << "" << "";
    }

    void rpmFileNames()
    {
        QFETCH(QString, file);
        QFETCH(QString, name);
        QFETCH(QString, evr);
        QFETCH(QString, arch);
        const RpmFileName parsed = parseRpmFileName(file);
        QCOMPARE(parsed.name, name);
        QCOMPARE(parsed.isValid() ? parsed.evr.toString() : QString(), evr);
        QCOMPARE(parsed.arch, arch);
    }

    void buildChoices_data()
    {
        QTest::addColumn<QStringList>("files");     // this release, for the device
        QTest::addColumn<QStringList>("nextFiles"); // a later release, same builds in the same order
        QTest::addColumn<QStringList>("labels");
        QTest::addColumn<QString>("package");
        QTest::newRow("bitsailor")
            << QStringList{"harbour-bitsailor-1.8.1-1.aarch64-openrepos.rpm", "harbour-bitsailor-1.8.1-1.aarch64-store.rpm"}
            << QStringList{"harbour-bitsailor-1.9.0-1.aarch64-openrepos.rpm", "harbour-bitsailor-1.9.0-1.aarch64-store.rpm"}
            << QStringList{"openrepos", "store"} << "harbour-bitsailor";
        QTest::newRow("rawfish")
            << QStringList{"rawfish-1.3.1-9.aarch64.rpm", "rawfish-1.3.1.alpha.9.testing-9.aarch64.rpm"}
            << QStringList{"rawfish-1.3.2-1.aarch64.rpm", "rawfish-1.3.2.alpha.1.testing-1.aarch64.rpm"}
            << QStringList{"", "alpha testing"} << "rawfish";
        // A companion package survives the choice when the builds can be told
        // apart by leaving the others out.
        QTest::newRow("with a companion")
            << QStringList{"harbour-a-1-1.aarch64-openrepos.rpm", "harbour-a-1-1.aarch64-store.rpm", "harbour-a-data-1-1.noarch.rpm"}
            << QStringList{"harbour-a-2-1.aarch64-openrepos.rpm", "harbour-a-2-1.aarch64-store.rpm", "harbour-a-data-2-1.noarch.rpm"}
            << QStringList{"openrepos", "store"} << "harbour-a";
    }

    void buildChoices()
    {
        QFETCH(QStringList, files);
        QFETCH(QStringList, nextFiles);
        QFETCH(QStringList, labels);
        QFETCH(QString, package);
        auto assetsOf = [](const QStringList &names) {
            QList<Asset> out;
            for (const QString &n : names) {
                Asset a;
                a.name = n;
                a.url = QStringLiteral("https://github.com/o/r/releases/download/v1/") + n;
                out << a;
            }
            return out;
        };
        QString name;
        const QList<BuildChoice> choices = Harpoon::buildChoices(assetsOf(files), &name);
        QCOMPARE(name, package);
        QCOMPARE(choices.size(), labels.size());
        DeviceInfo device;
        device.arch = QStringLiteral("aarch64");
        for (int i = 0; i < choices.size(); ++i) {
            QCOMPARE(choices.at(i).assetName, files.at(i));
            QCOMPARE(choices.at(i).label, labels.at(i));
            QVariantMap values{{QString::fromLatin1(Keys::assetFilterRegEx), choices.at(i).filter}};
            if (choices.at(i).invert)
                values.insert(QString::fromLatin1(Keys::invertAssetFilter), true);
            const AppSettings settings(values);
            // This release and the next: only the chosen build of the package
            // is left, so there is nothing to choose any more.
            for (const QStringList &release : {files, nextFiles}) {
                const auto kept = filterAssets(assetsOf(release), settings, device);
                QVERIFY(kept.ok());
                QStringList keptNames;
                for (const Asset &a : kept.value)
                    keptNames << a.name;
                QVERIFY2(keptNames.contains(release.at(i)), qPrintable(keptNames.join(QLatin1Char(' '))));
                QVERIFY2(Harpoon::buildChoices(kept.value).isEmpty(), qPrintable(keptNames.join(QLatin1Char(' '))));
            }
        }
        QVERIFY(Harpoon::buildChoices(assetsOf({files.first()})).isEmpty());
    }

    void numberedBuildChoices_data()
    {
        QTest::addColumn<QStringList>("files");
        QTest::addColumn<QList<QStringList>>("kept"); // for each choice
        QTest::newRow("same numbers")
            << QStringList{"a-cli-1-430.aarch64.rpm", "a-cli-1-452.aarch64.rpm", "a-gui-1-430.aarch64.rpm", "a-gui-1-452.aarch64.rpm"}
            << QList<QStringList>{{"a-cli-1-430.aarch64.rpm", "a-gui-1-430.aarch64.rpm"},
                                  {"a-cli-1-452.aarch64.rpm", "a-gui-1-452.aarch64.rpm"}};
        QTest::newRow("numbered separately")
            << QStringList{"a-cli-1-430.aarch64.rpm", "a-cli-1-452.aarch64.rpm", "a-gui-1-13.aarch64.rpm", "a-gui-1-12.aarch64.rpm"}
            << QList<QStringList>{{"a-cli-1-430.aarch64.rpm", "a-gui-1-12.aarch64.rpm"},
                                  {"a-cli-1-452.aarch64.rpm", "a-gui-1-13.aarch64.rpm"}};
        QTest::newRow("told apart by version")
            << QStringList{"a-1.0-1.aarch64.rpm", "a-1.1-1.aarch64.rpm", "a-x-1.0-1.aarch64.rpm", "a-x-1.1-1.aarch64.rpm"}
            << QList<QStringList>{{"a-1.0-1.aarch64.rpm", "a-x-1.0-1.aarch64.rpm"}, {"a-1.1-1.aarch64.rpm", "a-x-1.1-1.aarch64.rpm"}};
        QTest::newRow("version here, release there")
            << QStringList{"a-1.0-1.aarch64.rpm", "a-1.1-1.aarch64.rpm", "a-x-1-1.aarch64.rpm", "a-x-1-2.aarch64.rpm"}
            << QList<QStringList>{{"a-1.0-1.aarch64.rpm", "a-x-1-1.aarch64.rpm"}, {"a-1.1-1.aarch64.rpm", "a-x-1-1.aarch64.rpm"}};
        QTest::newRow("one data package")
            << QStringList{"a-1.0-1.aarch64.rpm", "a-1.1-1.aarch64.rpm", "a-data-1-1.noarch.rpm"}
            << QList<QStringList>{{"a-1.0-1.aarch64.rpm", "a-data-1-1.noarch.rpm"}, {"a-1.1-1.aarch64.rpm", "a-data-1-1.noarch.rpm"}};
        QTest::newRow("three and two")
            << QStringList{"a-1-1.aarch64.rpm", "a-1-2.aarch64.rpm", "a-1-3.aarch64.rpm", "a-x-1-8.aarch64.rpm", "a-x-1-9.aarch64.rpm"}
            << QList<QStringList>{{"a-1-1.aarch64.rpm", "a-x-1-9.aarch64.rpm"},
                                  {"a-1-2.aarch64.rpm", "a-x-1-9.aarch64.rpm"},
                                  {"a-1-3.aarch64.rpm", "a-x-1-9.aarch64.rpm"}};
    }

    void numberedBuildChoices()
    {
        QFETCH(QStringList, files);
        QFETCH(QList<QStringList>, kept);
        const QList<Asset> assets = releaseAssets(files);
        const QList<BuildChoice> choices = Harpoon::buildChoices(assets);
        QCOMPARE(choices.size(), kept.size());
        DeviceInfo device;
        device.arch = QStringLiteral("aarch64");
        for (int i = 0; i < choices.size(); ++i) {
            QStringList names;
            for (const Asset &a : afterChoice(assets, choices.at(i), device))
                names << a.name;
            names.sort();
            QCOMPARE(names, kept.at(i));
        }
    }

    void choicesForTwoPackagesAreBothKept()
    {
        const QList<Asset> assets = releaseAssets({"a-1-1.aarch64-openrepos.rpm", "a-1-1.aarch64-store.rpm",
                                                   "a-b-1-1.aarch64-x.rpm", "a-b-1-1.aarch64-y.rpm"});
        DeviceInfo device;
        device.arch = QStringLiteral("aarch64");
        AppSettings settings;
        // Each choice as the app's page makes it, until none is left.
        QList<Asset> left = assets;
        int made = 0;
        for (QList<BuildChoice> choices = Harpoon::buildChoices(left); !choices.isEmpty(); choices = Harpoon::buildChoices(left)) {
            QVERIFY2(++made <= 2, "the choices never end");
            settings.set(Keys::assetFilterRegEx, combinedBuildFilter(settings.getString(Keys::assetFilterRegEx),
                                                                     settings.getBool(Keys::invertAssetFilter), choices.first()));
            settings.set(Keys::invertAssetFilter, choices.first().invert);
            left = filterAssets(assets, settings, device).value;
        }
        QCOMPARE(made, 2);
        QCOMPARE(left.size(), 2);
        QCOMPARE(left.at(0).name, QStringLiteral("a-1-1.aarch64-openrepos.rpm"));
        QCOMPARE(left.at(1).name, QStringLiteral("a-b-1-1.aarch64-x.rpm"));
    }

    void packageChoiceSets()
    {
        const QList<Asset> assets = releaseAssets({"r-all-1-1.aarch64.rpm", "r-cli-1-1.aarch64.rpm", "r-gui-1-1.aarch64.rpm",
                                                   "r-all-data-1-1.noarch.rpm"});
        // The all-in-one package replaces two that go together.
        const QList<QStringList> pairs{{"r-all", "r-cli"}, {"r-all", "r-gui"}, {"r-all", "gone"}};
        const QList<BuildChoice> choices = packageChoices(assets, pairs);
        QCOMPARE(choices.size(), 2);
        QCOMPARE(choices.at(0).label, QStringLiteral("r-all"));
        QCOMPARE(choices.at(1).label, QStringLiteral("r-cli + r-gui"));
        DeviceInfo device;
        device.arch = QStringLiteral("aarch64");
        // A package whose name only starts the same is not left out.
        QStringList names;
        for (const Asset &a : afterChoice(assets, choices.at(1), device))
            names << a.name;
        QCOMPARE(names, (QStringList{"r-cli-1-1.aarch64.rpm", "r-gui-1-1.aarch64.rpm", "r-all-data-1-1.noarch.rpm"}));
        QCOMPARE(afterChoice(assets, choices.at(0), device).size(), 2);
        // The next release keeps to the choice.
        const QList<Asset> next = releaseAssets({"r-all-2.1~rc1-3.sfos5.aarch64.rpm", "r-cli-2.1~rc1-3.sfos5.aarch64.rpm"});
        QCOMPARE(afterChoice(next, choices.at(0), device).value(0).name, next.at(0).name);
        QCOMPARE(afterChoice(next, choices.at(0), device).size(), 1);
        // Only one of them left, or none of the pairs here: nothing to ask.
        QVERIFY(packageChoices(releaseAssets({"r-all-1-1.aarch64.rpm"}), pairs).isEmpty());
        QVERIFY(packageChoices(assets, {}).isEmpty());
        QVERIFY(packageChoices(assets, {{"r-all"}, {"r-all", "r-all"}}).isEmpty()); // damaged records
    }

    void independentQuestionsEnd()
    {
        // Two unrelated pairs, and two builds of one of the packages.
        App app = App::fromUrl(QStringLiteral("https://github.com/o/r"));
        const QList<Asset> assets = releaseAssets({"a-1-1.aarch64.rpm", "b-1-1.aarch64.rpm", "c-1-1.aarch64-x.rpm",
                                                   "c-1-1.aarch64-y.rpm", "d-1-1.aarch64.rpm"});
        app.exclusivePackages = {{"a", "b"}, {"c", "d"}};
        DeviceInfo device;
        device.arch = QStringLiteral("aarch64");
        app.latestAssets = assets;
        int asked = 0;
        while (!Harpoon::buildChoices(app).isEmpty()) {
            QVERIFY2(++asked <= 3, "the choices never end");
            app.settings = withBuildChoice(app.settings, Harpoon::buildChoices(app).first());
            app.latestAssets = filterAssets(assets, app.settings, device).value;
        }
        QCOMPARE(asked, 3);
        QCOMPARE(app.latestAssets.size(), 2);
        QCOMPARE(app.latestAssets.at(0).name, QStringLiteral("a-1-1.aarch64.rpm"));
        QCOMPARE(app.latestAssets.at(1).name, QStringLiteral("c-1-1.aarch64-x.rpm"));
    }

    void missingDependencies_data()
    {
        QTest::addColumn<QString>("message");
        QTest::addColumn<QString>("missing");
        // As reported in issues #17 and #26.
        QTest::newRow("name") << "PackageKit error 13: nothing provides 'flatpak' needed by the to be installed firefox-sailfish-0.2.3-1.aarch64"
                              << "flatpak";
        QTest::newRow("version") << "PackageKit error 13: nothing provides 'embedlite-components-qt5-next153 >= 2.0.0' needed by the to be "
                                    "installed harbour-webnest-0.3.0-0.2.2611300219.aarch64"
                                 << "embedlite-components-qt5-next153 >= 2.0.0";
        QTest::newRow("unquoted") << "nothing provides libfoo.so.1()(64bit) needed by harbour-x-1-1.aarch64" << "libfoo.so.1()(64bit)";
        QTest::newRow("conflict") << "PackageKit error 13: a-1 conflicts with 'b' provided by b-1" << "";
        QTest::newRow("cut off") << "nothing provides " << "";
        QTest::newRow("empty") << "" << "";
    }

    void missingDependencies()
    {
        QFETCH(QString, message);
        QFETCH(QString, missing);
        const Error error = Error::make(Error::Install, message);
        QCOMPARE(missingDependency(error), missing);
        // For the app's developer to answer, not for Harpoon's.
        QCOMPARE(isAppPackageProblem(error), !missing.isEmpty());
    }

    void combinedFilters()
    {
        BuildChoice words;
        words.filter = QStringLiteral("store");
        words.invert = true;
        QCOMPARE(combinedBuildFilter(QString(), false, words), QStringLiteral("store"));
        QCOMPARE(combinedBuildFilter(QStringLiteral("store"), true, words), QStringLiteral("store")); // not doubled
        QCOMPARE(combinedBuildFilter(QStringLiteral("harbour"), false, words), QStringLiteral("store"));
        // Lists of files do not pile up from release to release.
        BuildChoice files;
        files.filter = QStringLiteral("^(b\\.rpm)$");
        files.invert = true;
        QCOMPARE(combinedBuildFilter(QStringLiteral("^(a\\.rpm)$"), true, files), files.filter);
    }

    void storedFolderFiltersAreUpgraded()
    {
        // What Harpoon 0.8.1 to 0.8.4 stored for Whisperfish's variants.
        App app = App::fromUrl(QStringLiteral("https://gitlab.com/whisperfish/whisperfish"));
        app.settings.set(Keys::assetFilterRegEx, QStringLiteral("(?i)[-_.+~](harbour)(/|$)"));
        const auto loaded = App::fromJson(app.toJson());
        QVERIFY(loaded.ok());
        const QRegularExpression filter(loaded.value.settings.getString(Keys::assetFilterRegEx));
        QVERIFY(filter.isValid());
        const QString base = QStringLiteral("https://gitlab.com/api/v4/projects/w%2Fw/packages/generic/harbour-whisperfish/");
        const QString file = QStringLiteral("/harbour-whisperfish-0.6.0-1.aarch64.rpm");
        QVERIFY(filter.match(base + QStringLiteral("0.6.0-beta.46-harbour") + file).hasMatch());
        QVERIFY(filter.match(base + QStringLiteral("0.6.0-dev-harbour.b6331.07a5b711") + file).hasMatch());
        QVERIFY(!filter.match(base + QStringLiteral("0.6.0-dev.b6331.07a5b711") + file).hasMatch());
        // Filters people wrote are theirs.
        for (const char *own : {"harbour(/|$)", "(?i)store", ""})
            QCOMPARE(upgradedBuildFilter(QString::fromLatin1(own)), QString::fromLatin1(own));
        // And upgrading twice changes nothing.
        QCOMPARE(upgradedBuildFilter(filter.pattern()), filter.pattern());
    }

    void buildChoicesByFolderCoverDevBuilds()
    {
        // Forum: Whisperfish's nightly folders carry the variant in the middle
        // ("0.6.0-dev-harbour.b6331.07a5b711"), its releases at the end.
        auto assetsIn = [](const QStringList &folders) {
            QList<Asset> out;
            for (const QString &folder : folders) {
                Asset a;
                a.name = QStringLiteral("harbour-w-0.6.0-1.aarch64.rpm");
                a.url = QStringLiteral("https://gitlab.com/api/v4/projects/w%2Fw/packages/generic/harbour-w/") + folder
                        + QLatin1Char('/') + a.name;
                out << a;
            }
            return out;
        };
        const QList<Asset> releases = assetsIn({"0.6.0-beta.46", "0.6.0-beta.46-harbour"});
        const QList<Asset> nightlies = assetsIn({"0.6.0-dev.b6331.07a5b711", "0.6.0-dev-harbour.b6331.07a5b711"});
        DeviceInfo device;
        device.arch = QStringLiteral("aarch64");
        for (const QList<Asset> &chosenOn : {releases, nightlies}) {
            const QList<BuildChoice> choices = Harpoon::buildChoices(chosenOn);
            QCOMPARE(choices.size(), 2);
            for (int i = 0; i < choices.size(); ++i) {
                QVariantMap values{{QString::fromLatin1(Keys::assetFilterRegEx), choices.at(i).filter}};
                if (choices.at(i).invert)
                    values.insert(QString::fromLatin1(Keys::invertAssetFilter), true);
                for (const QList<Asset> &release : {releases, nightlies}) {
                    const auto kept = filterAssets(release, AppSettings(values), device);
                    QVERIFY(kept.ok());
                    QCOMPARE(kept.value.size(), 1);
                    QCOMPARE(kept.value.first().url, release.at(i).url);
                }
            }
        }
    }

    void buildChoicesKeepTheOtherPackages()
    {
        // Issue #2: the CLI and the GUI of a release each come in two builds,
        // told apart only by their release numbers; choosing one build must
        // keep the same build of the other package.
        const QStringList names{"rawfish-ir-cli-0.3.9-430.aarch64.rpm", "rawfish-ir-cli-0.3.9-452.aarch64.rpm",
                                "rawfish-ir-gui-0.3.9-430.aarch64.rpm", "rawfish-ir-gui-0.3.9-452.aarch64.rpm"};
        QList<Asset> assets;
        for (const QString &n : names) {
            Asset a;
            a.name = n;
            a.url = QStringLiteral("https://github.com/o/r/releases/download/v1/") + n;
            assets << a;
        }
        const QList<BuildChoice> choices = Harpoon::buildChoices(assets);
        QCOMPARE(choices.size(), 2);
        DeviceInfo device;
        device.arch = QStringLiteral("aarch64");
        const QStringList wanted{"430", "452"};
        for (int i = 0; i < choices.size(); ++i) {
            QVariantMap values{{QString::fromLatin1(Keys::assetFilterRegEx), choices.at(i).filter}};
            if (choices.at(i).invert)
                values.insert(QString::fromLatin1(Keys::invertAssetFilter), true);
            const auto kept = filterAssets(assets, AppSettings(values), device);
            QVERIFY(kept.ok());
            QStringList keptNames;
            for (const Asset &a : kept.value)
                keptNames << a.name;
            keptNames.sort();
            const QString number = choices.at(i).assetName.contains(QLatin1String("-430.")) ? wanted.at(0) : wanted.at(1);
            QCOMPARE(keptNames, (QStringList{QStringLiteral("rawfish-ir-cli-0.3.9-%1.aarch64.rpm").arg(number),
                                             QStringLiteral("rawfish-ir-gui-0.3.9-%1.aarch64.rpm").arg(number)}));
            QVERIFY(Harpoon::buildChoices(kept.value).isEmpty());
        }
    }

    void releasePackageNotNewer()
    {
        // Issue #1: the release is newer by its tag, but its package was built
        // with the installed version number.
        App app = App::fromUrl(QStringLiteral("https://codeberg.org/me/harbour-x"));
        app.id = QStringLiteral("harbour-x");
        app.temporaryId = false;
        app.latestVersion = QStringLiteral("v0.7.1-rc1");
        Asset asset;
        asset.name = QStringLiteral("harbour-x-0.7.0.6.g56b71a34.dirty-1.aarch64.rpm");
        app.latestAssets << asset;
        RpmInfo installed;
        installed.name = QStringLiteral("harbour-x");
        installed.evr = parseEvr(QStringLiteral("0.7.0.6.g56b71a34.dirty-1"));
        QCOMPARE(updateStatusByVersion(app, installed).state, UpdateState::UpdateAvailable);
        UpdateStatus s = updateStatusFor(app, installed);
        QCOMPARE(s.state, UpdateState::UpToDate);
        QCOMPARE(s.reason, QStringLiteral("releasePackageNotNewer"));
        QCOMPARE(s.offeredPackageVersion, QStringLiteral("0.7.0.6.g56b71a34.dirty-1"));

        // An epoch is not in file names, so it does not make them older.
        RpmInfo withEpoch = installed;
        withEpoch.evr.epoch = 1;
        QCOMPARE(updateStatusFor(app, withEpoch).state, UpdateState::UpToDate);
        app.latestAssets.first().name = QStringLiteral("harbour-x-0.7.1-1.aarch64.rpm");
        QCOMPARE(updateStatusFor(app, withEpoch).state, UpdateState::UpdateAvailable);

        // Fixed by the developer: an update again.
        app.latestAssets.first().name = QStringLiteral("harbour-x-0.7.1~rc1-1.aarch64.rpm");
        QCOMPARE(updateStatusFor(app, installed).state, UpdateState::UpdateAvailable);
        // File names that say nothing about the package do not decide.
        app.latestAssets.first().name = QStringLiteral("harbour-x-arm64.rpm");
        QCOMPARE(updateStatusFor(app, installed).state, UpdateState::UpdateAvailable);
    }

    void severalBuildsAreNotUpdatedAutomatically()
    {
        App app = App::fromUrl(QStringLiteral("https://github.com/me/harbour-x"));
        app.id = QStringLiteral("harbour-x");
        app.temporaryId = false;
        app.receipt.evr = QStringLiteral("1-1");
        for (const char *n : {"harbour-x-2-1.aarch64-openrepos.rpm", "harbour-x-2-1.aarch64-store.rpm"}) {
            Asset a;
            a.name = QString::fromLatin1(n);
            app.latestAssets << a;
        }
        UpdateStatus status;
        status.state = UpdateState::UpdateAvailable;
        QString why;
        QVERIFY(!autoUpdateEligible(app, status, &why));
        QCOMPARE(why, QStringLiteral("several builds to choose from"));
    }

    void problemReport()
    {
        InstallProblem p;
        p.app = App::fromUrl(QStringLiteral("https://github.com/me/harbour-thing"));
        p.app.id = QStringLiteral("harbour-thing");
        p.app.latestVersion = QStringLiteral("1.2");
        p.app.latestTag = QStringLiteral("v1.2");
        Asset asset;
        asset.name = QStringLiteral("harbour-thing-1.2-1.aarch64.rpm");
        p.app.latestAssets << asset;
        p.installedEvr = QStringLiteral("1.1-1");
        p.device.arch = QStringLiteral("aarch64");
        p.device.osVersion = QStringLiteral("5.0.0.62");
        p.backend = QStringLiteral("packagekit");
        p.stage = QStringLiteral("Installing harbour-thing-1.2-1.aarch64.rpm");
        p.error = Error::make(Error::WrongArch, QStringLiteral("harbour-thing is built for armv7hl, this device is aarch64"));
        p.when = QDateTime(QDate(2026, 10, 6), QTime(12, 0), Qt::UTC);

        QCOMPARE(installAction(p), QStringLiteral("Update"));
        QCOMPARE(installProblemTitle(p), QStringLiteral("Update of harbour-thing failed: WrongArch"));
        QVERIFY(isAppPackageProblem(p.error));
        QVERIFY(!isAppPackageProblem(Error::make(Error::Network, QStringLiteral("timed out"))));
        const QString report = Harpoon::installProblemReport(p);
        for (const char *line : {"failed at \"Installing harbour-thing-1.2-1.aarch64.rpm\".",
                                 "harbour-thing is built for armv7hl, this device is aarch64",
                                 "- SailfishOS: 5.0.0.62 (aarch64)", "- Install backend: packagekit",
                                 "- App: harbour-thing (harbour-thing)", "- Installed: 1.1-1",
                                 "- Release: 1.2 (tag v1.2)", "- Packages: harbour-thing-1.2-1.aarch64.rpm",
                                 "- Error kind: WrongArch", "- Time: 2026-10-06T12:00:00Z"})
            QVERIFY2(report.contains(QLatin1String(line)), line);

        // Title and body survive the trip through the URL, newlines and all.
        const QUrl url = newIssueUrl(QStringLiteral("https://github.com/o/r"), QStringLiteral("A & B"), report);
        QCOMPARE(url.host(), QStringLiteral("github.com"));
        QCOMPARE(url.path(), QStringLiteral("/o/r/issues/new"));
        const QUrlQuery query(url);
        QCOMPARE(query.queryItemValue(QStringLiteral("title"), QUrl::FullyDecoded), QStringLiteral("A & B"));
        QCOMPARE(query.queryItemValue(QStringLiteral("body"), QUrl::FullyDecoded), report);
    }

    void movedToAnotherAddress()
    {
        App app = App::fromUrl(QStringLiteral("https://github.com/me/harbour-thing"));
        app.id = QStringLiteral("harbour-thing");
        app.temporaryId = false;
        app.settings.set("trackOnly", true);
        app.latestVersion = QStringLiteral("1.0");
        app.receipt.evr = QStringLiteral("1.0-1");
        App moved = app.movedTo(QStringLiteral("https://codeberg.org/you/thing"), QStringLiteral("Forgejo"));
        QCOMPARE(moved.id, QStringLiteral("harbour-thing"));
        QVERIFY(!moved.temporaryId);
        QCOMPARE(moved.url, QStringLiteral("https://codeberg.org/you/thing"));
        QCOMPARE(moved.sourceId, QStringLiteral("Forgejo"));
        QCOMPARE(moved.name, QStringLiteral("thing")); // the automatic name follows
        QCOMPARE(moved.author, QStringLiteral("you"));
        QVERIFY(moved.settings.getBool("trackOnly"));
        QCOMPARE(moved.receipt.evr, QStringLiteral("1.0-1"));
        QVERIFY(moved.latestVersion.isEmpty());

        // A chosen name stays; a temporary id follows the address.
        App temp = App::fromUrl(QStringLiteral("https://github.com/me/harbour-thing"));
        temp.name = QStringLiteral("My thing");
        moved = temp.movedTo(QStringLiteral("https://codeberg.org/you/thing"), QString());
        QCOMPARE(moved.name, QStringLiteral("My thing"));
        QVERIFY(moved.temporaryId);
        QCOMPARE(moved.id, App::temporaryIdFor(QStringLiteral("https://codeberg.org/you/thing")));
    }

    void fromUrl()
    {
        const App a = App::fromUrl(QStringLiteral("https://github.com/sailfishos-chum/sailfishos-chum-gui"));
        QCOMPARE(a.name, QStringLiteral("sailfishos-chum-gui"));
        QCOMPARE(a.author, QStringLiteral("sailfishos-chum"));
        QVERIFY(a.temporaryId);
        QVERIFY(a.id.startsWith(QLatin1String("tmp-")));
        QCOMPARE(a.id.size(), 16);
        QCOMPARE(a.id, App::temporaryIdFor(a.url));
    }

    void jsonRoundTrip()
    {
        App a = App::fromUrl(QStringLiteral("https://codeberg.org/me/tool"), QStringLiteral("Forgejo"));
        a.settings.set(Keys::includePrereleases, true);
        a.settings.set(Keys::assetFilterRegEx, QStringLiteral("^tool-\\d"));
        a.latestVersion = QStringLiteral("1.2.3");
        a.latestTag = QStringLiteral("v1.2.3");
        a.latestDate = QDateTime::fromString(QStringLiteral("2026-01-02T03:04:05Z"), Qt::ISODate);
        a.changelog = QStringLiteral("Line 1\nLine 2");
        Asset asset;
        asset.name = QStringLiteral("tool-1.2.3-1.aarch64.rpm");
        asset.url = QStringLiteral("https://codeberg.org/dl/tool.rpm");
        asset.size = 1234;
        asset.sha256 = QStringLiteral("ab12");
        a.latestAssets << asset;
        a.receipt.version = QStringLiteral("1.2.2");
        a.receipt.evr = QStringLiteral("1.2.2-1");
        a.receipt.assetNames << QStringLiteral("tool-1.2.2-1.aarch64.rpm");
        a.receipt.installedAt = QDateTime::currentDateTimeUtc();
        a.lastError = QStringLiteral("No builds yet");
        a.waitingForBuilds = true;

        const auto b = App::fromJson(a.toJson());
        QVERIFY2(b.ok(), qPrintable(b.error.message));
        QCOMPARE(b.value.toJson(), a.toJson());
        QCOMPARE(b.value.sourceId, QStringLiteral("Forgejo"));
        QVERIFY(b.value.waitingForBuilds);
        QVERIFY(b.value.settings.getBool(Keys::includePrereleases));
        QCOMPARE(b.value.latestAssets.first().size, qint64(1234));
        QCOMPARE(b.value.latestDate, a.latestDate);
    }

    void rejectsFutureSchema()
    {
        QJsonObject o = App::fromUrl(QStringLiteral("https://github.com/a/b")).toJson();
        o.insert(QStringLiteral("schemaVersion"), App::kSchemaVersion + 1);
        QCOMPARE(int(App::fromJson(o).error.kind), int(Error::Storage));
    }

    void store()
    {
        QTemporaryDir dir;
        AppStore store(dir.filePath(QStringLiteral("apps")));
        App a = App::fromUrl(QStringLiteral("https://github.com/a/b"));
        QVERIFY(store.save(a).ok());
        QVERIFY(store.contains(a.id));
        QCOMPARE(store.load(a.id).value.url, a.url);

        // Temporary id -> real RPM name.
        const QString oldId = a.id;
        a.id = QStringLiteral("harbour-b");
        a.temporaryId = false;
        QVERIFY(store.replace(oldId, a).ok());
        QVERIFY(!store.contains(oldId));
        QCOMPARE(store.loadAll().size(), 1);
        QCOMPARE(store.loadAll().first().id, QStringLiteral("harbour-b"));

        // Ids that are not package names are refused (they would escape the
        // directory, or reach rpm's command line).
        App evil = a;
        evil.id = QStringLiteral("../../etc/passwd");
        QVERIFY(!store.save(evil).ok());
        evil.id = QStringLiteral("--eval=%(id)");
        QVERIFY(!store.save(evil).ok());
        QCOMPARE(QDir(dir.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), QStringList{"apps"});

        // Corrupt files are reported, not fatal.
        QFile junk(dir.filePath(QStringLiteral("apps/junk.json")));
        QVERIFY(junk.open(QIODevice::WriteOnly));
        junk.write("{not json");
        junk.close();
        QStringList errors;
        QCOMPARE(store.loadAll(&errors).size(), 1);
        QCOMPARE(errors.size(), 1);

        QVERIFY(store.remove(QStringLiteral("harbour-b")).ok());
        QVERIFY(!store.contains(QStringLiteral("harbour-b")));
    }

    void updateStatus_data()
    {
        QTest::addColumn<QString>("latest");
        QTest::addColumn<QString>("installedEvr"); // empty: not installed
        QTest::addColumn<QString>("receiptVersion");
        QTest::addColumn<QString>("receiptEvr");
        QTest::addColumn<UpdateState>("expected");

        QTest::newRow("not checked") << "" << "" << "" << "" << UpdateState::NotChecked;
        QTest::newRow("not installed") << "1.0" << "" << "" << "" << UpdateState::NotInstalled;
        QTest::newRow("same") << "v1.2.0" << "1.2.0-1" << "" << "" << UpdateState::UpToDate;
        QTest::newRow("newer tag") << "v1.3.0" << "1.2.0-1" << "" << "" << UpdateState::UpdateAvailable;
        QTest::newRow("installed newer") << "1.2.0" << "1.3.0-1" << "" << "" << UpdateState::UpToDate;
        QTest::newRow("tag has release") << "0.6.12-1" << "0.6.12-1" << "" << "" << UpdateState::UpToDate;
        QTest::newRow("tag release bump") << "0.6.12-2" << "0.6.12-1" << "" << "" << UpdateState::UpdateAvailable;
        QTest::newRow("date version, receipt matches")
            << "2026-05-01T00:00:00Z" << "20260501-1" << "2026-05-01T00:00:00Z" << "20260501-1" << UpdateState::UpToDate;
        QTest::newRow("date version, newer release")
            << "2026-06-01T00:00:00Z" << "20260501-1" << "2026-05-01T00:00:00Z" << "20260501-1"
            << UpdateState::UpdateAvailable;
        QTest::newRow("date version, installed elsewhere")
            << "2026-06-01T00:00:00Z" << "20260501-1" << "2026-05-01T00:00:00Z" << "20260401-1" << UpdateState::Unknown;
        // Issue #20: the pre-release marker is in the RPM release.
        QTest::newRow("newer rc") << "v1.0.0-rc4" << "1.0.0-rc2" << "" << "" << UpdateState::UpdateAvailable;
        QTest::newRow("same rc") << "v1.0.0-rc4" << "1.0.0-rc4" << "" << "" << UpdateState::UpToDate;
        QTest::newRow("older rc offered") << "v1.0.0-rc2" << "1.0.0-rc4" << "" << "" << UpdateState::UpToDate;
        QTest::newRow("final after rc") << "v1.0.0" << "1.0.0-rc4" << "" << "" << UpdateState::UpdateAvailable;
        QTest::newRow("beta then rc") << "v1.0.0-rc1" << "1.0.0-beta2" << "" << "" << UpdateState::UpdateAvailable;
        QTest::newRow("next version rc") << "v1.1.0-rc1" << "1.0.0-rc4" << "" << "" << UpdateState::UpdateAvailable;
        QTest::newRow("numbered release is no rc") << "v1.0.0" << "1.0.0-2" << "" << "" << UpdateState::UpToDate;
    }

    void updateStatus()
    {
        QFETCH(QString, latest);
        QFETCH(QString, installedEvr);
        QFETCH(QString, receiptVersion);
        QFETCH(QString, receiptEvr);
        QFETCH(UpdateState, expected);
        App app = App::fromUrl(QStringLiteral("https://github.com/a/b"));
        app.latestVersion = latest;
        app.receipt.version = receiptVersion;
        app.receipt.evr = receiptEvr;
        const RpmInfo installed = installedEvr.isEmpty() ? RpmInfo() : rpm(QStringLiteral("b"), installedEvr);
        const UpdateStatus s = updateStatusFor(app, installed);
        QCOMPARE(updateStateName(s.state), updateStateName(expected));
    }

    void trackOnlyStatus()
    {
        App app = App::fromUrl(QStringLiteral("https://github.com/a/b"));
        app.settings.set(Keys::trackOnly, true);
        app.latestVersion = QStringLiteral("2.0");
        QCOMPARE(updateStatusFor(app, RpmInfo()).state, UpdateState::UpdateAvailable);
        app.acknowledgedVersion = QStringLiteral("2.0");
        QCOMPARE(updateStatusFor(app, RpmInfo()).state, UpdateState::UpToDate);
    }

    void mainPackage()
    {
        const QList<RpmInfo> pkgs{rpm(QStringLiteral("tool-data"), QStringLiteral("1-1")),
                                  rpm(QStringLiteral("tool"), QStringLiteral("1-1")),
                                  rpm(QStringLiteral("tool-plugins"), QStringLiteral("1-1"))};
        QCOMPARE(AppInstaller::mainPackageIndex(pkgs, QString(), QStringLiteral("x")), 1);
        QCOMPARE(AppInstaller::mainPackageIndex(pkgs, QStringLiteral("tool-data"), QString()), 0);
        QCOMPARE(AppInstaller::mainPackageIndex(pkgs, QStringLiteral("other"), QString()), -1);

        const QList<RpmInfo> unrelated{rpm(QStringLiteral("alpha"), QStringLiteral("1-1")),
                                       rpm(QStringLiteral("harbour-beta"), QStringLiteral("1-1"))};
        QCOMPARE(AppInstaller::mainPackageIndex(unrelated, QString(), QStringLiteral("harbour-beta")), 1);
        QCOMPARE(AppInstaller::mainPackageIndex(unrelated, QString(), QStringLiteral("zzz")), 0);
    }
};

QTEST_GUILESS_MAIN(TestApp)
#include "tst_app.moc"
