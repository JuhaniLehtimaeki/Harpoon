#include "rpmfactory.h"
#include "pkg/rpminspector.h"

#include <QtTest>

using namespace Harpoon;

namespace {
// Answers every rpm call with the same canned result.
class CannedRunner : public ProcessRunner
{
public:
    ProcessResult result;
    ProcessResult run(const QString &, const QStringList &, int) override { return result; }
};

// The real rpm, on a database of its own.
class DatabaseRunner : public ProcessRunner
{
public:
    explicit DatabaseRunner(const QString &path) : m_path(path) {}
    ProcessResult run(const QString &program, const QStringList &arguments, int timeoutMs) override
    {
        return m_real.run(program, QStringList{QStringLiteral("--dbpath"), m_path} + arguments, timeoutMs);
    }

private:
    QString m_path;
    SystemProcessRunner m_real;
};
} // namespace

class TestRpmInspector : public QObject
{
    Q_OBJECT
private slots:
    void databaseErrorIsNotNotInstalled()
    {
        CannedRunner runner;
        RpmInspector inspector(runner);
        runner.result.started = true;
        runner.result.exitCode = 1;
        runner.result.standardOutput = "package harbour-x is not installed\n";
        QVERIFY(inspector.queryInstalled(QStringLiteral("harbour-x")).ok());
        QVERIFY(inspector.queryInstalled(QStringLiteral("harbour-x")).value.isEmpty());
        // Several misses: exit code is their count.
        runner.result.exitCode = 2;
        runner.result.standardOutput = "package a is not installed\npackage b is not installed\n";
        QVERIFY(inspector.installedPackages({QStringLiteral("a"), QStringLiteral("b")}).ok());

        runner.result.standardOutput.clear();
        runner.result.standardError = "error: cannot open Packages database in /var/lib/rpm\n";
        const auto one = inspector.queryInstalled(QStringLiteral("harbour-x"));
        QCOMPARE(int(one.error.kind), int(Error::Package));
        QVERIFY(one.error.message.contains(QLatin1String("cannot open Packages database")));
        QVERIFY(!inspector.installedPackages({QStringLiteral("harbour-x")}).ok());
    }

    void parseOutput()
    {
        const QByteArray out = "package foo is not installed\n"
                               "@@harbour-x\t(none)\t1.2\t3.sfos\taarch64\t(none)\tA summary\twith tab\n"
                               "@@harbour-x\t2\t1.3\t1\taarch64\tmeego\tNewer\n";
        const QList<RpmInfo> infos = RpmInspector::parse(out);
        QCOMPARE(infos.size(), 2);
        QCOMPARE(infos.at(0).name, QStringLiteral("harbour-x"));
        QCOMPARE(infos.at(0).evr.epoch, 0);
        QCOMPARE(infos.at(0).evr.toString(), QStringLiteral("1.2-3.sfos"));
        QCOMPARE(infos.at(0).vendor, QString());
        QCOMPARE(infos.at(0).summary, QStringLiteral("A summary\twith tab"));
        QCOMPARE(infos.at(1).evr.toString(), QStringLiteral("2:1.3-1"));
        QCOMPARE(infos.at(1).vendor, QStringLiteral("meego"));
        QCOMPARE(infos.at(1).nevra(), QStringLiteral("harbour-x-2:1.3-1.aarch64"));
    }

    void realPackageFile()
    {
        if (!RpmFactory::available())
            QSKIP("rpmbuild not installed");
        RpmFactory factory;
        const QString path = factory.build(QStringLiteral("harbour-demo"), QStringLiteral("1.4.2"),
                                           QStringLiteral("3"), QStringLiteral("aarch64"),
                                           QStringLiteral("meego"), 1);
        QVERIFY(!path.isEmpty());
        SystemProcessRunner runner;
        RpmInspector inspector(runner);
        const auto info = inspector.inspectFile(path);
        QVERIFY2(info.ok(), qPrintable(info.error.message));
        QCOMPARE(info.value.name, QStringLiteral("harbour-demo"));
        QCOMPARE(info.value.evr.epoch, 1);
        QCOMPARE(info.value.evr.version, QStringLiteral("1.4.2"));
        QCOMPARE(info.value.evr.release, QStringLiteral("3"));
        QCOMPARE(info.value.arch, QStringLiteral("aarch64"));
        QCOMPARE(info.value.vendor, QStringLiteral("meego"));
        QCOMPARE(info.value.summary, QStringLiteral("Test package"));
    }

    void notAnRpm()
    {
        if (QStandardPaths::findExecutable(QStringLiteral("rpm")).isEmpty())
            QSKIP("rpm not installed");
        QTemporaryFile f;
        QVERIFY(f.open());
        f.write("this is not an rpm");
        f.flush();
        SystemProcessRunner runner;
        RpmInspector inspector(runner);
        QCOMPARE(int(inspector.inspectFile(f.fileName()).error.kind), int(Error::Package));
        QCOMPARE(int(inspector.inspectFile(QStringLiteral("/nonexistent.rpm")).error.kind), int(Error::Package));
    }

    void notInstalled()
    {
        if (QStandardPaths::findExecutable(QStringLiteral("rpm")).isEmpty())
            QSKIP("rpm not installed");
        SystemProcessRunner runner;
        RpmInspector inspector(runner);
        const auto r = inspector.installedPackage(QStringLiteral("harpoon-surely-not-installed"));
        QVERIFY(r.ok());
        QVERIFY(r.value.name.isEmpty());
    }

    void namesNeverBecomeOptions()
    {
        // rpm expands %(...) in option arguments: a crafted package name or
        // asset file name must never reach its command line.
        QVERIFY(isValidRpmName(QStringLiteral("harbour-foilauth")));
        QVERIFY(isValidRpmName(QStringLiteral("libstdc++")));
        QVERIFY(!isValidRpmName(QStringLiteral("--eval=%(touch /tmp/x)")));
        QVERIFY(!isValidRpmName(QStringLiteral("-q")));
        QVERIFY(!isValidRpmName(QStringLiteral("a b")));
        QVERIFY(!isValidRpmName(QStringLiteral("../x")));
        QVERIFY(!isValidRpmName(QString()));

        struct Recorder : ProcessRunner {
            QList<QStringList> calls;
            ProcessResult run(const QString &, const QStringList &arguments, int) override
            {
                calls << arguments;
                ProcessResult r;
                r.started = true;
                r.exitCode = 1;
                return r;
            }
        } recorder;
        RpmInspector inspector(recorder);
        QVERIFY(inspector.installedPackage(QStringLiteral("--eval=%(touch /tmp/x)")).value.name.isEmpty());
        QVERIFY(recorder.calls.isEmpty()); // never ran rpm
        inspector.installedPackage(QStringLiteral("harbour-x"));
        QCOMPARE(recorder.calls.size(), 1);
        QCOMPARE(recorder.calls.first().mid(recorder.calls.first().size() - 2),
                 (QStringList{QStringLiteral("--"), QStringLiteral("harbour-x")}));
    }

    void relationsOfARealPackage()
    {
        if (!RpmFactory::available())
            QSKIP("rpmbuild not installed");
        RpmFactory factory;
        const QString path = factory.build(QStringLiteral("harbour-demo"), QStringLiteral("1.0"), QStringLiteral("1"),
                                           QStringLiteral("aarch64"), QStringLiteral("chum"), 0, {},
                                           {"libfoo.so.1()(64bit)", "bar >= 2"},
                                           {"Provides: demo-api = 3", "Conflicts: other", "Conflicts: old < 2.0"});
        SystemProcessRunner runner;
        const auto r = RpmInspector(runner).relationsOf(path);
        QVERIFY2(r.ok(), qPrintable(r.error.message));
        QVERIFY(r.value.provides.contains(QStringLiteral("harbour-demo")));
        QVERIFY(r.value.provides.contains(QStringLiteral("demo-api")));
        QStringList requirements = r.value.requirements;
        requirements.sort();
        QCOMPARE(requirements, (QStringList{"bar", "libfoo.so.1()(64bit)"})); // no rpmlib(...)
        QCOMPARE(r.value.conflicts, QStringList{"other"}); // the versioned one is left to rpm

        // None of them: no "(none)" entries.
        const QString plain = factory.build(QStringLiteral("plain"), QStringLiteral("1"), QStringLiteral("1"), QStringLiteral("noarch"));
        const auto none = RpmInspector(runner).relationsOf(plain);
        QVERIFY(none.ok());
        QVERIFY(none.value.requirements.isEmpty());
        QVERIFY(none.value.conflicts.isEmpty());

        QVERIFY(!RpmInspector(runner).relationsOf(QStringLiteral("/no/such.rpm")).ok());
    }

    void requiredByInARealDatabase()
    {
        // The other tests answer these queries with a fake: this one checks
        // that rpm itself says what the fake says.
        if (!RpmFactory::available())
            QSKIP("rpmbuild not installed");
        RpmFactory factory;
        QTemporaryDir db;
        DatabaseRunner runner(db.path());
        const QStringList files{
            factory.build(QStringLiteral("libkeel"), QStringLiteral("1"), QStringLiteral("1"), QStringLiteral("noarch"),
                          QStringLiteral("chum"), 0, {}, {}, {"Provides: libkeel.so.1()(64bit)"}),
            factory.build(QStringLiteral("app-by-name"), QStringLiteral("1"), QStringLiteral("1"), QStringLiteral("noarch"),
                          QStringLiteral("chum"), 0, {}, {"libkeel"}),
            factory.build(QStringLiteral("app-by-soname"), QStringLiteral("1"), QStringLiteral("1"), QStringLiteral("noarch"),
                          QStringLiteral("chum"), 0, {}, {"libkeel.so.1()(64bit)"}),
            factory.build(QStringLiteral("stranger"), QStringLiteral("1"), QStringLiteral("1"), QStringLiteral("noarch"))};
        const ProcessResult added = runner.run(QStringLiteral("rpm"),
                                               QStringList{"-i", "--justdb", "--nodeps", "--nosignature"} + files, 60000);
        if (added.exitCode != 0)
            QSKIP("rpm cannot write a database here");
        RpmInspector inspector(runner);
        QCOMPARE(inspector.queryInstalled(QStringLiteral("libkeel")).value.size(), 1);
        const auto r = inspector.requiredBy(QStringLiteral("libkeel"));
        QVERIFY2(r.ok(), qPrintable(r.error.message));
        QStringList names = r.value;
        names.sort();
        QCOMPARE(names, (QStringList{"app-by-name", "app-by-soname"}));
        const auto none = inspector.requiredBy(QStringLiteral("stranger"));
        QVERIFY2(none.ok(), qPrintable(none.error.message));
        QVERIFY(none.value.isEmpty());
        const auto missing = inspector.requiredBy(QStringLiteral("not-installed"));
        QVERIFY2(missing.ok(), qPrintable(missing.error.message));
        QVERIFY(missing.value.isEmpty());
    }

    void requiredByFailsWhenTheDatabaseDoes()
    {
        // Uninstall keeps a package when it cannot tell; it must not read a
        // broken database as "nothing needs it".
        CannedRunner runner;
        QVERIFY(!RpmInspector(runner).requiredBy(QStringLiteral("libkeel")).ok()); // rpm did not start
        runner.result.started = true;
        runner.result.exitCode = 1;
        runner.result.standardError = "error: cannot open Packages database in /var/lib/rpm\n";
        QVERIFY(!RpmInspector(runner).requiredBy(QStringLiteral("libkeel")).ok());
        QVERIFY(RpmInspector(runner).requiredBy(QStringLiteral("--eval=%(id)")).value.isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestRpmInspector)
#include "tst_rpminspector.moc"
