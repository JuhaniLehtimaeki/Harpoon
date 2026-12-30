#include "applistmodel.h"

#include "app/packagebuilds.h"

#include <algorithm>

namespace Harpoon {

AppListModel::AppListModel(QObject *parent) : QAbstractListModel(parent) {}

int AppListModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_entries.size();
}

QVariant AppListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() >= m_entries.size())
        return QVariant();
    const Entry &e = m_entries.at(index.row());
    switch (role) {
    case IdRole: return e.app.id;
    case NameRole: return e.displayName.isEmpty() ? e.app.name : e.displayName;
    case IconRole: return e.iconPath;
    case AuthorRole: return e.app.author;
    case UrlRole: return e.app.url;
    case SourceRole: return e.app.sourceId;
    case InstalledVersionRole: return e.status.installedVersion;
    case LatestVersionRole: return e.status.latestVersion;
    case StateRole: return int(toState(e.status.state));
    case LastErrorRole: return e.app.lastError;
    case WaitingForBuildsRole: return e.app.waitingForBuilds;
    case InstallFailedRole: return !e.installProblem.isEmpty();
    case NeedsBuildChoiceRole: return e.needsBuildChoice;
    case TrackOnlyRole: return e.app.settings.getBool(Keys::trackOnly);
    case PrereleaseRole: return e.app.latestPrerelease;
    case ReleaseDateRole: return e.app.latestDate;
    case BusyRole: return e.busy;
    case StageRole: return e.stage;
    case ProgressRole: return e.progress;
    case HasUpdateRole: return e.status.state == UpdateState::UpdateAvailable;
    case SectionRole:
        if (e.status.state == UpdateState::UpdateAvailable)
            return QStringLiteral("updates");
        return m_order == Order::Author ? QStringLiteral("by:") + authorHeading(e.app.author) : QStringLiteral("apps");
    default: return QVariant();
    }
}

QHash<int, QByteArray> AppListModel::roleNames() const
{
    return {
        {IdRole, "appId"},
        {NameRole, "name"},
        {AuthorRole, "author"},
        {UrlRole, "url"},
        {SourceRole, "sourceId"},
        {InstalledVersionRole, "installedVersion"},
        {LatestVersionRole, "latestVersion"},
        {StateRole, "state"},
        {LastErrorRole, "lastError"},
        {WaitingForBuildsRole, "waitingForBuilds"},
        {InstallFailedRole, "installFailed"},
        {NeedsBuildChoiceRole, "needsBuildChoice"},
        {TrackOnlyRole, "trackOnly"},
        {PrereleaseRole, "prerelease"},
        {ReleaseDateRole, "releaseDate"},
        {BusyRole, "busy"},
        {StageRole, "stage"},
        {ProgressRole, "progress"},
        {HasUpdateRole, "hasUpdate"},
        {IconRole, "icon"},
        {SectionRole, "section"},
    };
}

QString AppListModel::authorHeading(const QString &author) const
{
    // "Foo" and "foo" are one developer (see lessThan()) and need one
    // spelling, whichever row asks.
    QString heading = author;
    for (const Entry &e : m_entries)
        if (e.app.author < heading && e.app.author.compare(author, Qt::CaseInsensitive) == 0)
            heading = e.app.author;
    return heading;
}

AppListModel::State AppListModel::toState(UpdateState state)
{
    switch (state) {
    case UpdateState::NotChecked: return NotChecked;
    case UpdateState::NotInstalled: return NotInstalled;
    case UpdateState::UpToDate: return UpToDate;
    case UpdateState::UpdateAvailable: return UpdateAvailable;
    case UpdateState::Unknown: return Unknown;
    }
    return Unknown;
}

int AppListModel::failedCount() const
{
    int n = 0;
    for (const Entry &e : m_entries)
        if (!e.app.lastError.isEmpty() && !e.app.waitingForBuilds)
            ++n;
    return n;
}

int AppListModel::installedCount() const
{
    int n = 0;
    for (const Entry &e : m_entries)
        if (!e.installed.name.isEmpty())
            ++n;
    return n;
}

QDateTime AppListModel::lastChecked() const
{
    QDateTime newest;
    for (const Entry &e : m_entries)
        if (e.app.lastCheck.isValid() && (!newest.isValid() || e.app.lastCheck > newest))
            newest = e.app.lastCheck;
    return newest;
}

int AppListModel::installableUpdatesCount() const
{
    int n = 0;
    for (const Entry &e : m_entries)
        if (e.status.state == UpdateState::UpdateAvailable && !e.app.settings.getBool(Keys::trackOnly)
            && !e.needsBuildChoice)
            ++n;
    return n;
}

int AppListModel::updatesCount() const
{
    int n = 0;
    for (const Entry &e : m_entries)
        if (e.status.state == UpdateState::UpdateAvailable)
            ++n;
    return n;
}

AppListModel::Order AppListModel::orderFromName(const QString &name)
{
    if (name == QLatin1String("author"))
        return Order::Author;
    return name == QLatin1String("date") ? Order::Date : Order::Name;
}

void AppListModel::setOrder(Order order)
{
    if (order == m_order)
        return;
    // The headings change with the order: views start over.
    beginResetModel();
    m_order = order;
    sortEntries(m_entries);
    endResetModel();
    emit summaryChanged(); // updateNames
}

void AppListModel::sortEntries(QList<Entry> &entries) const
{
    std::stable_sort(entries.begin(), entries.end(), [this](const Entry &a, const Entry &b) { return lessThan(a, b); });
}

bool AppListModel::lessThan(const Entry &a, const Entry &b) const
{
    const bool aUpdate = a.status.state == UpdateState::UpdateAvailable;
    const bool bUpdate = b.status.state == UpdateState::UpdateAvailable;
    if (aUpdate != bUpdate)
        return aUpdate;
    if (m_order == Order::Author) {
        if (a.app.author.isEmpty() != b.app.author.isEmpty())
            return b.app.author.isEmpty();
        const int byAuthor = QString::localeAwareCompare(a.app.author.toLower(), b.app.author.toLower());
        if (byAuthor != 0)
            return byAuthor < 0;
    } else if (m_order == Order::Date && a.app.latestDate != b.app.latestDate) {
        if (a.app.latestDate.isValid() != b.app.latestDate.isValid())
            return a.app.latestDate.isValid();
        return a.app.latestDate > b.app.latestDate;
    }
    const QString aName = a.displayName.isEmpty() ? a.app.name : a.displayName;
    const QString bName = b.displayName.isEmpty() ? b.app.name : b.displayName;
    const int byName = QString::localeAwareCompare(aName.toLower(), bName.toLower());
    return byName != 0 ? byName < 0 : a.app.id < b.app.id;
}

QStringList AppListModel::updateNames(int max) const
{
    QStringList names;
    for (const Entry &e : m_entries) {
        if (names.size() >= max)
            break;
        if (e.status.state == UpdateState::UpdateAvailable)
            names << (e.displayName.isEmpty() ? e.app.name : e.displayName);
    }
    return names;
}

AppListModel::Entry AppListModel::withDerived(Entry e)
{
    e.needsBuildChoice = !buildChoices(e.app).isEmpty();
    return e;
}

void AppListModel::setEntries(QList<Entry> entries)
{
    beginResetModel();
    m_entries.clear();
    for (const Entry &e : entries)
        m_entries << withDerived(e);
    sortEntries(m_entries);
    endResetModel();
    emit countChanged();
    emit updatesCountChanged();
    emit summaryChanged();
}

int AppListModel::indexOf(const QString &id) const
{
    for (int i = 0; i < m_entries.size(); ++i)
        if (m_entries.at(i).app.id == id)
            return i;
    return -1;
}

const AppListModel::Entry *AppListModel::entry(const QString &id) const
{
    const int i = indexOf(id);
    return i < 0 ? nullptr : &m_entries.at(i);
}

void AppListModel::resort()
{
    // Rows move one by one: QML keeps their delegates (an open context menu,
    // a running remorse timer). A bare layoutChanged would make every view
    // drop and rebuild all of them.
    QList<Entry> sorted = m_entries;
    sortEntries(sorted);
    for (int i = 0; i < sorted.size(); ++i) {
        if (m_entries.at(i).app.id == sorted.at(i).app.id)
            continue;
        int from = i + 1;
        while (from < m_entries.size() && m_entries.at(from).app.id != sorted.at(i).app.id)
            ++from;
        if (from >= m_entries.size())
            continue; // cannot happen: same entries
        beginMoveRows(QModelIndex(), from, from, QModelIndex(), i);
        m_entries.move(from, i);
        endMoveRows();
    }
}

void AppListModel::upsert(const Entry &given, const QString &oldId)
{
    const Entry entry = withDerived(given);
    const int previousUpdates = updatesCount();
    const int previousInstallable = installableUpdatesCount();
    const int previousFailed = failedCount();
    int row = indexOf(oldId.isEmpty() ? entry.app.id : oldId);
    if (row < 0)
        row = indexOf(entry.app.id);
    if (row < 0) {
        auto pos = std::lower_bound(m_entries.begin(), m_entries.end(), entry,
                                    [this](const Entry &a, const Entry &b) { return lessThan(a, b); });
        const int at = int(pos - m_entries.begin());
        beginInsertRows(QModelIndex(), at, at);
        m_entries.insert(at, entry);
        endInsertRows();
        emit countChanged();
        emit appChanged(entry.app.id, false);
    } else {
        // Busy state is owned by setBusy(); a record update must not clear it.
        Entry merged = entry;
        merged.busy = m_entries.at(row).busy;
        merged.stage = m_entries.at(row).stage;
        merged.progress = m_entries.at(row).progress;
        // A failure from this session stays until an install succeeds; one
        // the background job recorded follows the record.
        const QVariantMap &shown = m_entries.at(row).installProblem;
        if (!shown.isEmpty() && !shown.value(QStringLiteral("background")).toBool())
            merged.installProblem = shown;
        m_entries[row] = merged;
        emit dataChanged(index(row), index(row));
        emit appChanged(merged.app.id, false);
        resort();
    }
    if (updatesCount() != previousUpdates || failedCount() != previousFailed
        || installableUpdatesCount() != previousInstallable)
        emit updatesCountChanged();
    emit summaryChanged();
}

void AppListModel::remove(const QString &id)
{
    const int row = indexOf(id);
    if (row < 0)
        return;
    const int previousUpdates = updatesCount();
    const int previousInstallable = installableUpdatesCount();
    const int previousFailed = failedCount();
    beginRemoveRows(QModelIndex(), row, row);
    m_entries.removeAt(row);
    endRemoveRows();
    emit countChanged();
    if (updatesCount() != previousUpdates || failedCount() != previousFailed
        || installableUpdatesCount() != previousInstallable)
        emit updatesCountChanged();
    emit summaryChanged();
}

void AppListModel::setInstallProblem(const QString &id, const QVariantMap &problem)
{
    const int row = indexOf(id);
    if (row < 0 || m_entries.at(row).installProblem == problem)
        return;
    m_entries[row].installProblem = problem;
    emit dataChanged(index(row), index(row), {InstallFailedRole});
    emit appChanged(id, false);
}

void AppListModel::setBusy(const QString &id, bool busy, const QString &stage, qreal progress)
{
    const int row = indexOf(id);
    if (row < 0)
        return;
    Entry &e = m_entries[row];
    const QString newStage = busy ? stage : QString();
    const qreal newProgress = busy ? progress : -1;
    // Downloads report every chunk; a change below 1% is not worth a repaint
    // of every page showing the app.
    if (e.busy == busy && e.stage == newStage
        && (qFuzzyCompare(e.progress + 2, newProgress + 2) || (newProgress >= 0 && e.progress >= 0
                                                               && qAbs(newProgress - e.progress) < 0.01 && newProgress < 1)))
        return;
    e.busy = busy;
    e.stage = newStage;
    e.progress = newProgress;
    emit dataChanged(index(row), index(row), {BusyRole, StageRole, ProgressRole});
    emit appChanged(id, true);
}

} // namespace Harpoon
