#include "app/packagebuilds.h"

#include "app/installedmatch.h"

#include <QFileInfo>
#include <QMap>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>
#include <QStringList>

#include <algorithm>

namespace Harpoon {

namespace {

const QString kWordsStart = QStringLiteral("(?i)[-_.+~](");
const QString kArches = QStringLiteral("aarch64|armv7hl|armv7l|armv7tnhl|i486|i586|i686|x86_64|noarch");
const QString kFolderEnd = QStringLiteral("([-_.+~][^/]*)?/[^/]*$");

// A filter that names files (or addresses) of one release.
bool namesFiles(const QString &filter)
{
    return filter.startsWith(QLatin1String("^(")) && filter.endsWith(QLatin1String(")$"));
}

// Which version and release of another package goes with the chosen build:
// the same one, else the same release number, else the same version, else the
// one at the same place (430 and 452 with 12 and 13), else the newest.
Evr counterpartOf(const Evr &chosen, const QList<Evr> &siblings, const QList<Evr> &candidates)
{
    for (const Evr &e : candidates)
        if (compareEvr(e, chosen) == 0)
            return e;
    for (const Evr &e : candidates)
        if (e.release == chosen.release)
            return e;
    for (const Evr &e : candidates)
        if (e.version == chosen.version && siblings.size() > 1 && siblings.first().version != siblings.last().version)
            return e;
    if (siblings.size() == candidates.size())
        for (int i = 0; i < siblings.size(); ++i)
            if (compareEvr(siblings.at(i), chosen) == 0)
                return candidates.at(i);
    return candidates.last();
}

// The different versions of the files, oldest first.
QList<Evr> evrsOf(const QList<Asset> &assets)
{
    QList<Evr> out;
    for (const Asset &a : assets) {
        const Evr evr = parseRpmFileName(a.name).evr;
        bool known = evr.version.isEmpty();
        for (const Evr &e : out)
            known = known || compareEvr(e, evr) == 0;
        if (!known)
            out << evr;
    }
    std::sort(out.begin(), out.end(), [](const Evr &a, const Evr &b) { return compareEvr(a, b) < 0; });
    return out;
}

// Words in a file name that contain a letter: "harbour", "openrepos",
// "alpha"; not "1", "8" or "rpm".
QSet<QString> wordsOf(const QString &fileName)
{
    static const QRegularExpression separators(QStringLiteral("[-_.+~]+"));
    static const QRegularExpression letter(QStringLiteral("[A-Za-z]"));
    QSet<QString> words;
    QString base = fileName;
    if (base.endsWith(QLatin1String(".rpm"), Qt::CaseInsensitive))
        base.chop(4);
    for (const QString &w : base.split(separators))
        if (w.contains(letter))
            words.insert(w.toLower());
    return words;
}

// inFolder: the words are in the last folder of a URL ("…-beta.46-harbour/",
// "…-dev-harbour.b6331.07a5b711/"), not in a file name.
QString wordsPattern(QStringList words, bool inFolder = false)
{
    words.sort();
    QStringList escaped;
    for (const QString &w : words)
        escaped << QRegularExpression::escape(w);
    // Whole words only: "store" must not match "restore".
    return kWordsStart + escaped.join(QLatin1Char('|')) + QLatin1Char(')')
           + (inFolder ? kFolderEnd : QStringLiteral("([-_.+~]|$)"));
}

// The folder a file is in, last part of its URL's path before the file name.
QString folderOf(const QString &url)
{
    const QStringList segments = QUrl(url).path().split(QLatin1Char('/'), QString::SkipEmptyParts);
    return segments.size() >= 2 ? segments.at(segments.size() - 2) : QString();
}

QString packageNameOf(const QString &fileName)
{
    return rpmNameFromFileName(fileName);
}

} // namespace

RpmFileName parseRpmFileName(const QString &fileName)
{
    static const QRegularExpression pattern(
        QStringLiteral("^(.+)-([^-]+)-([^-]+)\\.(%1)(?:[-_.][^/]*)?\\.rpm$").arg(kArches));
    RpmFileName out;
    const auto m = pattern.match(QFileInfo(fileName).fileName());
    if (!m.hasMatch())
        return out;
    out.name = m.captured(1);
    out.evr.version = m.captured(2);
    out.evr.release = m.captured(3);
    out.arch = m.captured(4);
    return out;
}

QList<BuildChoice> buildChoices(const QList<Asset> &assets, QString *packageName)
{
    QMap<QString, QList<Asset>> byPackage;
    for (const Asset &asset : assets) {
        const QString name = packageNameOf(asset.name);
        if (!name.isEmpty())
            byPackage[name] << asset;
    }
    QList<Asset> group;
    QString groupName;
    for (auto it = byPackage.constBegin(); it != byPackage.constEnd(); ++it)
        if (it.value().size() > 1) {
            group = it.value();
            groupName = it.key();
            if (packageName)
                *packageName = it.key();
            break;
        }
    if (group.isEmpty())
        return {};

    // What tells the builds apart: their file names, or when those are the
    // same, the folders they are in.
    bool sameNames = false;
    for (int i = 0; i < group.size(); ++i)
        for (int j = i + 1; j < group.size(); ++j)
            if (group.at(i).name == group.at(j).name)
                sameNames = true;
    QList<QSet<QString>> words;
    for (const Asset &a : group)
        words << wordsOf(sameNames ? folderOf(a.url) : a.name);
    // The words only one build has.
    QList<QSet<QString>> own;
    for (int i = 0; i < group.size(); ++i) {
        QSet<QString> mine = words.at(i);
        for (int j = 0; j < group.size(); ++j)
            if (j != i)
                mine.subtract(words.at(j));
        own << mine;
    }

    QList<BuildChoice> choices;
    for (int i = 0; i < group.size(); ++i) {
        BuildChoice c;
        c.assetName = group.at(i).name;
        c.key = group.at(i).url;
        QStringList label = own.at(i).values();
        label.sort();
        c.label = label.join(QLatin1Char(' '));
        QSet<QString> others;
        for (int j = 0; j < group.size(); ++j)
            if (j != i)
                others.unite(own.at(j));
        if (!others.isEmpty()) {
            // Leave out the other builds: the release's other packages stay.
            c.filter = wordsPattern(others.values(), sameNames);
            c.invert = true;
        } else if (!own.at(i).isEmpty()) {
            c.filter = wordsPattern(own.at(i).values(), sameNames);
        } else {
            // Told apart only by numbers. Leave out exactly the other builds,
            // and those of the release's other packages that go with them (the
            // CLI and the GUI of one beta each come in two builds). Packages
            // in one build, or in builds told apart by words, stay.
            QStringList leaveOut;
            for (int j = 0; j < group.size(); ++j)
                if (j != i)
                    leaveOut << (sameNames ? group.at(j).url : group.at(j).name);
            const Evr mine = parseRpmFileName(group.at(i).name).evr;
            for (auto it = byPackage.constBegin(); it != byPackage.constEnd(); ++it) {
                const QList<Evr> evrs = evrsOf(it.value());
                if (it.key() == groupName || evrs.size() < 2)
                    continue;
                const Evr keep = counterpartOf(mine, evrsOf(group), evrs);
                for (const Asset &a : it.value())
                    if (compareEvr(parseRpmFileName(a.name).evr, keep) != 0)
                        leaveOut << a.name;
            }
            for (QString &name : leaveOut)
                name = QRegularExpression::escape(name);
            c.filter = QStringLiteral("^(%1)$").arg(leaveOut.join(QLatin1Char('|')));
            c.invert = true;
        }
        choices << c;
    }
    return choices;
}

QList<BuildChoice> packageChoices(const QList<Asset> &assets, const QList<QStringList> &exclusivePackages)
{
    QMap<QString, QList<Asset>> byPackage;
    for (const Asset &asset : assets) {
        const QString name = parseRpmFileName(asset.name).name;
        if (!name.isEmpty())
            byPackage[name] << asset;
    }
    QMap<QString, QSet<QString>> excludes;
    for (const QStringList &pair : exclusivePackages) {
        if (pair.size() != 2 || pair.at(0) == pair.at(1) || !byPackage.contains(pair.at(0)) || !byPackage.contains(pair.at(1)))
            continue;
        excludes[pair.at(0)].insert(pair.at(1));
        excludes[pair.at(1)].insert(pair.at(0));
    }
    if (excludes.isEmpty())
        return {};

    // One question at a time: the packages connected to the first one.
    QStringList related{excludes.firstKey()};
    for (int i = 0; i < related.size(); ++i)
        for (const QString &other : excludes.value(related.at(i)))
            if (!related.contains(other))
                related << other;
    related.sort();

    // Packages that exclude the same ones go together (a CLI and a GUI that
    // both exclude the all-in-one package).
    QList<QSet<QString>> leaveOut;
    QList<QStringList> kept;
    for (const QString &name : related) {
        const int same = leaveOut.indexOf(excludes.value(name));
        if (same >= 0) {
            kept[same] << name;
        } else {
            leaveOut << excludes.value(name);
            kept << QStringList{name};
        }
    }

    QList<BuildChoice> choices;
    for (int i = 0; i < kept.size(); ++i) {
        BuildChoice c;
        QStringList files;
        for (const QString &name : kept.at(i))
            for (const Asset &a : byPackage.value(name)) {
                files << a.name;
                if (c.key.isEmpty())
                    c.key = a.url;
            }
        c.assetName = files.join(QStringLiteral(", "));
        c.label = kept.at(i).join(QStringLiteral(" + "));
        QStringList names;
        for (const QString &name : leaveOut.at(i))
            names << QRegularExpression::escape(name);
        names.sort();
        // The whole package name, whatever its version: "foo" is neither
        // "harbour-foo" nor "foo-data".
        c.filter = QStringLiteral("^(?:%1)-[^-]+-[^-]+\\.(?:%2)[-_.]").arg(names.join(QLatin1Char('|')), kArches);
        c.invert = true;
        choices << c;
    }
    return choices;
}

QList<BuildChoice> buildChoices(const App &app)
{
    const QList<BuildChoice> packages = packageChoices(app.latestAssets, app.exclusivePackages);
    return packages.isEmpty() ? buildChoices(app.latestAssets) : packages;
}

AppSettings withBuildChoice(const AppSettings &settings, const BuildChoice &choice)
{
    QVariantMap values = settings.values();
    values.insert(QString::fromLatin1(Keys::assetFilterRegEx),
                  combinedBuildFilter(settings.getString(Keys::assetFilterRegEx), settings.getBool(Keys::invertAssetFilter), choice));
    if (choice.invert)
        values.insert(QString::fromLatin1(Keys::invertAssetFilter), true);
    else
        values.remove(QString::fromLatin1(Keys::invertAssetFilter));
    return AppSettings(values);
}

QString combinedBuildFilter(const QString &current, bool currentInvert, const BuildChoice &choice)
{
    // Two filters that leave out builds can be joined. One that names the
    // files of a release is replaced by the next of its kind, which covers
    // the whole release, so that it does not grow with every release.
    if (current.isEmpty() || !currentInvert || !choice.invert || current == choice.filter
        || (namesFiles(current) && namesFiles(choice.filter)))
        return choice.filter;
    return QStringLiteral("(?:%1)|(?:%2)").arg(current, choice.filter);
}

QString upgradedBuildFilter(const QString &filter)
{
    const QString oldEnd = QStringLiteral(")(/|$)");
    if (!filter.startsWith(kWordsStart) || !filter.endsWith(oldEnd))
        return filter;
    return filter.left(filter.size() - oldEnd.size()) + QLatin1Char(')') + kFolderEnd;
}

} // namespace Harpoon
