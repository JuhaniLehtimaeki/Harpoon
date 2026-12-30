#pragma once

#include "applistmodel.h"
#include "app/harpoonsettings.h"

#include "app/appchecker.h"
#include "app/appstore.h"
#include "app/backgroundscheduler.h"
#include "app/problemreport.h"
#include "net/downloader.h"
#include "net/httptransport.h"
#include "pipeline/deviceinfo.h"
#include "pkg/packagebackend.h"
#include "pkg/rpminspector.h"
#include "sources/sourceregistry.h"

#include <QHash>
#include <QObject>
#include <QSet>
#include <QVariantMap>

#include <functional>
#include <memory>

namespace Harpoon {

class AppInstaller;

// Everything the controller needs from the outside world. Null pointers are
// replaced by the real implementations; tests inject fakes.
struct ControllerEnvironment
{
    QString dataDir;                     // app records; empty: AppStore default
    QString cacheDir;                    // downloads; empty: CacheLocation/downloads
    DeviceInfo device;                   // arch empty: DeviceInfo::detect()
    HttpTransport *transport = nullptr;
    ProcessRunner *runner = nullptr;
    PackageBackend *backend = nullptr;   // forces a backend regardless of settings
    HarpoonSettings *settings = nullptr;
    BackgroundScheduler *scheduler = nullptr;
    QString backupDir;                   // exports; empty: DocumentsLocation
    QString applicationsDir;             // .desktop files; empty: /usr/share/applications
    QString iconsDir;                    // launcher icons; empty: /usr/share/icons/hicolor
};

// The QML-facing API. Owns the core objects and keeps AppListModel in sync
// with the app store, update checks and installs. All operations are
// asynchronous; results arrive as model changes and signals.
class HarpoonController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(Harpoon::AppListModel *apps READ apps CONSTANT)
    Q_PROPERTY(Harpoon::HarpoonSettings *settings READ settings CONSTANT)
    Q_PROPERTY(bool checking READ checking NOTIFY checkingChanged)
    // False until the apps have been read for the first time.
    Q_PROPERTY(bool loaded READ loaded NOTIFY loadedChanged)
    Q_PROPERTY(QString deviceArch READ deviceArch CONSTANT)
    Q_PROPERTY(QString osVersion READ osVersion CONSTANT)
    Q_PROPERTY(QVariantList sources READ sources CONSTANT)
    // [{key, name}] for the token fields in settings: each source that uses
    // tokens, plus each self-hosted server among the tracked apps.
    Q_PROPERTY(QVariantList tokenTargets READ tokenTargets NOTIFY tokenTargetsChanged)
    Q_PROPERTY(QDateTime lastCheckAll READ lastCheckAll NOTIFY checkingChanged)

public:
    explicit HarpoonController(ControllerEnvironment env = ControllerEnvironment(), QObject *parent = nullptr);
    ~HarpoonController() override;

    AppListModel *apps() { return &m_model; }
    HarpoonSettings *settings() { return m_settings; }
    bool checking() const { return m_checksRunning > 0; }
    QString deviceArch() const { return m_device.arch; }
    QString osVersion() const { return m_device.osVersion; }
    QVariantList sources() const;
    QVariantList tokenTargets() const;
    QDateTime lastCheckAll() const { return m_lastCheckAll; }

    // Reloads records from disk and re-reads installed versions.
    bool loaded() const { return m_loaded; }
    Q_INVOKABLE void reload();
    // reload(), then `then` once the list is there (rpm answers asynchronously).
    void reloadThen(std::function<void()> then);
    // Takes in what changed on disk since (the background job checks,
    // installs and renames apps), leaving apps that are busy here alone.
    Q_INVOKABLE void refresh();

    // Parses a scanned QR code or opened link (harpoon://add?... or a plain
    // http(s) URL): {ok, url, sourceId, packageName, error}.
    Q_INVOKABLE QVariantMap parseAddLink(const QString &text) const;
    // Whether an opened link is for Harpoon: a harpoon:// link, or an address
    // a source recognises (tracked already or not). Not an ordinary web page.
    bool isAppLink(const QString &text) const;
    // What to put in a QR code so another Harpoon can add this app: the
    // plain URL when its host identifies the source, else a harpoon://add
    // link. Empty for an unknown id.
    Q_INVOKABLE QString shareLink(const QString &id) const;

    // Checks the URL without saving: {ok, standardUrl, sourceId, sourceName, error}.
    Q_INVOKABLE QVariantMap inspectUrl(const QString &url, const QString &sourceId = QString(),
                                       const QString &packageName = QString()) const;
    // Tracks a new app after a first successful check (or always with force).
    // Emits addFinished.
    Q_INVOKABLE void addApp(const QString &url, const QString &sourceId, const QVariantMap &settings,
                            bool force = false);

    Q_INVOKABLE void checkAll();
    // Checks apps whose last check is older than maxAgeMinutes (or never).
    Q_INVOKABLE void checkStale(int maxAgeMinutes);
    Q_INVOKABLE void check(const QString &id);
    Q_INVOKABLE void install(const QString &id, bool reinstall = false, bool downgrade = false);
    Q_INVOKABLE void updateAll();
    Q_INVOKABLE void uninstall(const QString &id);
    Q_INVOKABLE void removeApp(const QString &id);
    Q_INVOKABLE void acknowledge(const QString &id);

    // Changes one per-app setting; an empty string or null removes it.
    Q_INVOKABLE void setAppSetting(const QString &id, const QString &key, const QVariant &value);
    Q_INVOKABLE void setAppName(const QString &id, const QString &name);
    // For a release with several builds of the app (appDetails' buildChoices):
    // keeps the chosen one (its "key", the asset's URL) through a package
    // filter, then checks again.
    Q_INVOKABLE void chooseBuild(const QString &id, const QString &key);
    // Points the app at another address (sourceId empty: by host) after a
    // check of it, keeping its settings and installed package. Emits
    // addressChangeFinished.
    Q_INVOKABLE void setAppAddress(const QString &id, const QString &url, const QString &sourceId);
    // Puts Harpoon itself on the list, once: if the user stops tracking it,
    // it stays off. Not counted until it worked (offline first start).
    void trackSelfOnce();
    // All details of one app for the details page.
    Q_INVOKABLE QVariantMap appDetails(const QString &id) const;
    // The app's last failed install or update, for the error page: {updating,
    // appName, version, message, kind, advice, appProblem, title, report,
    // issueUrl, appUrl, when}. Empty when there is none.
    Q_INVOKABLE QVariantMap installProblem(const QString &id) const;
    // Only {busy, stage, progress}: cheap, for pages following a download
    // (appChanged with busyOnly) without rebuilding all of appDetails().
    Q_INVOKABLE QVariantMap appProgress(const QString &id) const;

    // Writes a backup to the documents folder: {ok, path, error}.
    Q_INVOKABLE QVariantMap exportBackup(bool includeTokens);
    // Adds apps from a backup file (path or file:// URL): {ok, added, skipped, error}.
    Q_INVOKABLE QVariantMap importBackup(const QString &path, bool withSettings);

    // Enables or disables the systemd timer to match the settings.
    Q_INVOKABLE void syncBackgroundSchedule();

signals:
    void checkingChanged();
    void loadedChanged();
    void addFinished(bool ok, const QString &idOrError);
    // id is the app's id afterwards; error is empty on success.
    // An install or update failed (not declined); installProblem() has the story.
    void installFailed(const QString &id);
    void addressChangeFinished(const QString &id, bool ok, const QString &error);
    // An install, uninstall or check finished. message is user-presentable.
    void operationFinished(const QString &id, bool ok, const QString &message);
    // Emitted after an id changed (temporary id -> RPM name).
    void appIdChanged(const QString &oldId, const QString &newId);
    // Changing the background schedule failed.
    void backgroundError(const QString &message);
    void tokenTargetsChanged();

private:
    // installed: what rpm reports for the app's package (empty: not installed).
    AppListModel::Entry makeEntry(const App &app, const RpmInfo &installed) const;
    // Puts the app in the model. Without installed, it shows what was known
    // and asks rpm in the background (queryInstalled()).
    void show(const App &app, const QString &oldId = QString(), const RpmInfo *installed = nullptr);
    void queryInstalled(const QString &id);
    void queryInstalled(const QStringList &ids); // one rpm run
    QString localizedStage(const QString &stage) const;
    QString styledNotes(const QString &id, const QString &changelog) const;
    App recordToEdit(const AppListModel::Entry &e) const;
    // addApp() reporting to `done` (ok, id or error, waiting for builds, name)
    // instead of the addFinished signal.
    void addAppThen(const QString &url, const QString &sourceId, const QVariantMap &settings, bool force,
                    std::function<void(bool, const QString &, bool, const QString &)> done);
    QString problemAdvice(const Error &error) const;
    QVariantMap problemToVariant(const InstallProblem &problem) const;
    // false when nothing was stored (a reason went out as operationFinished).
    bool storeAndShow(const App &app, const QString &oldId = QString(), const RpmInfo *installed = nullptr);
    // Which of the packages in a temporary-id app's release are installed
    // (empty for other apps), asked without blocking.
    void installedCandidates(const App &app, std::function<void(const QSet<QString> &)> done);
    bool adoptInstalled(App &app, const QSet<QString> &installed) const;
    PackageBackend &backend();
    QHash<QString, QVariantMap> tokenConfigs() const;
    AppChecker &checker();
    void beginCheck();
    void endCheck();

    bool m_loaded = false;
    QString m_cacheDir;
    QString m_applicationsDir;
    QString m_iconsDir;
    DeviceInfo m_device;
    AppStore m_store;
    SourceRegistry m_registry;
    AppListModel m_model;

    std::unique_ptr<HttpTransport> m_ownTransport;
    std::unique_ptr<ProcessRunner> m_ownRunner;
    std::unique_ptr<PackageBackend> m_packageKit;
    std::unique_ptr<PackageBackend> m_handler;
    HttpTransport *m_transport;
    ProcessRunner *m_runner;
    PackageBackend *m_forcedBackend;
    HarpoonSettings *m_settings;
    BackgroundScheduler *m_scheduler;
    QString m_backupDir;
    std::unique_ptr<RpmInspector> m_inspector;
    Downloader m_downloader;
    std::unique_ptr<AppChecker> m_checker;
    int m_checksRunning = 0;
    QHash<QString, int> m_installedQueries; // id -> generation of the latest rpm query
    bool m_collectQueries = false;          // refresh(): gather queryInstalled() ids
    QStringList m_collectedQueries;
    int m_reloads = 0;                      // generation of the latest reload()
    // id -> (changelog, its StyledText): appDetails() is read often.
    mutable QHash<QString, QPair<QString, QString>> m_styledNotes;
    QDateTime m_lastCheckAll;
};

} // namespace Harpoon
