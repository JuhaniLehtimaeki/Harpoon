#include "pipeline/assetfilter.h"

#include "version/rpmversion.h"

#include <QHash>
#include <QRegularExpression>
#include <QSet>

namespace Harpoon {

namespace {

const QStringList &knownArches()
{
    static const QStringList arches = {QStringLiteral("aarch64"), QStringLiteral("armv7hl"), QStringLiteral("i486"),
                                       QStringLiteral("x86_64"), QStringLiteral("noarch")};
    return arches;
}

// The package name in a standard RPM file name, "name-version-release.arch.rpm"
// ("harbour-foo-daemon-1.0-1.aarch64.rpm" -> "harbour-foo-daemon"); empty for
// other names.
QString rpmNameOf(const QString &assetName)
{
    static const QRegularExpression pattern(
        QStringLiteral("^(.+)-[^-]+-[^-]+\\.(aarch64|armv7hl|armv7l|armv7tnhl|i486|i586|i686|x86_64|noarch)"
                       "(?:[-_.][^/]*)?\\.rpm$"));
    const auto m = pattern.match(assetName);
    return m.hasMatch() ? m.captured(1) : QString();
}

} // namespace

bool isInstallableRpm(const QString &assetName)
{
    const QString name = assetName.toLower();
    if (!name.endsWith(QLatin1String(".rpm")) || name.endsWith(QLatin1String(".src.rpm")))
        return false;
    static const QRegularExpression debug(QStringLiteral("-debug(info|source)[-.]"));
    return !debug.match(name).hasMatch();
}

QString rpmArchOf(const QString &assetName)
{
    const QString name = assetName.toLower();

    static const QRegularExpression suffix(QStringLiteral("\\.([a-z0-9_]+)\\.rpm$"));
    const auto m = suffix.match(name);
    if (m.hasMatch()) {
        const QString arch = DeviceInfo::normalizeArch(m.captured(1));
        if (knownArches().contains(arch))
            return arch;
    }

    // Non-standard names such as "app-arm64.rpm" or "app_armv7hl_sfos4.rpm".
    static const QRegularExpression alias(QStringLiteral(
        "(?<![a-z0-9])(aarch64|arm64|armv7hl|armv7l|armhf|i486|i586|i686|x86_64|amd64|noarch)(?![a-z0-9])"));
    const auto a = alias.match(name);
    if (a.hasMatch()) {
        const QString arch = a.captured(1) == QLatin1String("armhf") ? QStringLiteral("armv7hl")
                                                                     : DeviceInfo::normalizeArch(a.captured(1));
        if (knownArches().contains(arch))
            return arch;
    }
    return QString();
}

QString sfosTagOf(const QString &assetName)
{
    static const QRegularExpression tag(QStringLiteral("sfos[-_]?(\\d+(?:\\.\\d+)*)"),
                                        QRegularExpression::CaseInsensitiveOption);
    const auto m = tag.match(assetName);
    return m.hasMatch() ? m.captured(1) : QString();
}

Result<QList<Asset>> filterAssets(const QList<Asset> &assets, const AppSettings &settings, const DeviceInfo &device)
{
    QList<Asset> out;
    for (const Asset &asset : assets)
        if (isInstallableRpm(asset.name))
            out << asset;

    const QString filter = settings.getString(Keys::assetFilterRegEx);
    if (!filter.isEmpty()) {
        const QRegularExpression pattern(filter);
        if (!pattern.isValid())
            return Result<QList<Asset>>::failure(Error::make(
                Error::InvalidSetting, QStringLiteral("Invalid asset filter regex: %1").arg(pattern.errorString())));
        const bool invert = settings.getBool(Keys::invertAssetFilter);
        QList<Asset> kept;
        for (const Asset &asset : out) {
            const bool hit = pattern.match(asset.name).hasMatch() || pattern.match(asset.url).hasMatch();
            if (hit != invert)
                kept << asset;
        }
        out = kept;
    }

    if (settings.getBool(Keys::autoAssetFilterByArch, true) && !device.arch.isEmpty()) {
        QList<Asset> native, noarch;
        bool anyKnownArch = false;
        for (const Asset &asset : out) {
            const QString arch = rpmArchOf(asset.name);
            if (!arch.isEmpty())
                anyKnownArch = true;
            if (arch == device.arch)
                native << asset;
            else if (arch == QLatin1String("noarch"))
                noarch << asset;
        }
        if (!native.isEmpty()) {
            // A noarch package fits every device. Keep the ones that are not
            // another build of a native package, so that a release's packages
            // install together (harbour-foo.noarch with harbour-foo-daemon.aarch64,
            // or app.aarch64 with app-data.noarch), while a native build still wins
            // over a noarch build of the same package.
            // "app-arm64.rpm" does not say which package it is: then a
            // noarch file may be the same one, and is left out.
            QSet<QString> nativeNames;
            for (const Asset &asset : native)
                nativeNames.insert(rpmNameOf(asset.name));
            const bool allNamed = !nativeNames.contains(QString());
            QList<Asset> kept;
            for (const Asset &asset : out) {
                const QString arch = rpmArchOf(asset.name);
                const QString name = rpmNameOf(asset.name);
                if (arch == device.arch
                    || (arch == QLatin1String("noarch") && allNamed && !name.isEmpty() && !nativeNames.contains(name)))
                    kept << asset;
            }
            out = kept;
        } else if (!noarch.isEmpty())
            out = noarch;
        else if (anyKnownArch)
            out.clear(); // packages exist, just not for this device
    }

    if (out.size() > 1 && settings.getBool(Keys::preferSfosVersionTag, true) && !device.osVersion.isEmpty()) {
        // Per package: an app tagged for each release can come with a data
        // package that has no tag.
        QHash<QString, QString> best;
        QSet<QString> tagged;
        for (const Asset &asset : out) {
            const QString tag = sfosTagOf(asset.name);
            if (tag.isEmpty())
                continue;
            const QString name = rpmNameOf(asset.name);
            tagged.insert(name);
            if (rpmVerCmp(tag, device.osVersion) > 0)
                continue;
            // A tag like "4.6" applies to every 4.6.x release.
            if (!best.contains(name) || rpmVerCmp(tag, best.value(name)) > 0)
                best.insert(name, tag);
        }
        if (!best.isEmpty()) {
            QList<Asset> kept;
            for (const Asset &asset : out) {
                const QString name = rpmNameOf(asset.name);
                if (tagged.contains(name) ? best.contains(name) && sfosTagOf(asset.name) == best.value(name)
                                          : !name.isEmpty())
                    kept << asset;
            }
            out = kept;
        }
    }

    return Result<QList<Asset>>::success(out);
}

} // namespace Harpoon
