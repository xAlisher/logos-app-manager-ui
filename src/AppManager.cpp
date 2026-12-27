#include "AppManager.h"

#include "AppSections.h"

#include <logos/installer/CatalogClient.h>
#include <logos/installer/InstallProgress.h>
#include <logos/installer/OnlineWatch.h>
#include <logos/installer/PackageFilter.h>
#include <logos/installer/PackageModel.h>
#include <logos/installer/PackageModules.h>
#include <logos/installer/PackageRows.h>
#include <logos/installer/PackageTrust.h>
#include <logos/installer/RowState.h>

#include <QDebug>
#include <QPointer>
#include <QTimer>

#include <algorithm>
#include <memory>
#include <optional>
#include <utility>

namespace appmanager {

using namespace logos::installer;

namespace {

const QString kAll = QStringLiteral("All");
const QString kAppsInstall = QStringLiteral("apps.install");
const QString kAppsSearch = QStringLiteral("apps.search");
const QString kAppsInstallBatch = QStringLiteral("apps.install_batch");
const QString kLocal = QStringLiteral("local");
const QString kShell = QStringLiteral("main_ui");

QString str(const QVariantMap& row, const char* key)
{
    return row.value(QLatin1String(key)).toString();
}

bool installableHere(const QVariantMap& row)
{
    return row.value(QStringLiteral("isVariantAvailable")).toBool()
        && row.value(QStringLiteral("isSourceAvailable"), true).toBool();
}

// What a resolveFlatDependencies() answer says isn't installed. Not what only
// an optional dependency asks for: Basecamp opens the app without it.
QStringList missingOf(const QVariantList& dependencies)
{
    QStringList missing;
    for (const QVariant& v : dependencies) {
        const QVariantMap d = v.toMap();
        if (str(d, "status") == QLatin1String("not_installed")
            && !d.value(QStringLiteral("optional")).toBool())
            missing << str(d, "name");
    }
    return missing;
}

// One app's end, as a batch's answer has it.
QVariantMap batchResult(const QString& name, const char* outcome, const QString& error = {})
{
    return {{QStringLiteral("name"), name},
            {QStringLiteral("outcome"), QString::fromLatin1(outcome)},
            {QStringLiteral("error"), error}};
}

}  // namespace

AppManager::AppManager(QObject* parent)
    : QObject(parent)
    , m_model(new PackageModel(this))
    , m_progress(new InstallProgress(this))
    , m_filter(new PackageFilter(this))
    , m_sections(new AppSections(this))
    , m_online(new OnlineWatch(this))
    , m_icons(new IconFetcher(m_model, this))
{
    // An app stands for the modules it brings, as Basecamp's tiles always had it.
    m_model->setStatusIncludesDependencies(true);
    m_model->setProgress(m_progress);

    m_filter->setSourceModel(m_model);
    m_filter->setTypeScope({QStringLiteral("ui_qml")});
    m_filter->setExcludedNames({kShell});
    m_filter->setSortRoleByName(QStringLiteral("displayName"));
    m_sections->setSourceModel(m_filter);

    connect(m_filter, &PackageFilter::categoriesChanged, this, [this] {
        QStringList categories{kAll};
        categories << m_filter->categories();
        if (categories == m_categories) return;
        m_categories = categories;
        emit categoriesChanged();
    });
    connect(m_sections, &AppSections::countsChanged, this, &AppManager::countsChanged);
    connect(m_online, &OnlineWatch::onlineChanged, this, &AppManager::onlineChanged);
    connect(m_model, &PackageModel::hostVariantChanged, this, &AppManager::hostVariantChanged);

    // The open app's details follow its row and the rows of what it brings;
    // the counts, whether a row is an app the list could show.
    connect(m_model, &QAbstractItemModel::dataChanged, this,
            [this](const QModelIndex&, const QModelIndex&, const QList<int>& roles) {
                if (roles.isEmpty() || roles.contains(PackageModel::IsInstalledRole)
                    || roles.contains(PackageModel::HasInstallableVersionRole))
                    recount();
                if (!m_detailsName.isEmpty()) refreshDetails();
            });
    auto follow = [this] {
        recount();
        if (!m_detailsName.isEmpty()) refreshDetails();
    };
    connect(m_model, &QAbstractItemModel::rowsInserted, this, follow);
    connect(m_model, &QAbstractItemModel::rowsRemoved, this, follow);
    connect(m_model, &QAbstractItemModel::modelReset, this, follow);
}

AppManager::~AppManager()
{
    endBatches();
}

void AppManager::setModules(PackageModules* packages, InstallModules* installs, Consent* consent)
{
    if (m_catalog) return;
    m_packages = packages;
    m_catalog = new CatalogClient(packages, m_model, this);
    if (m_debounceMs >= 0) m_catalog->setDebounceInterval(m_debounceMs);
    m_installer = new Installer(installs, consent, m_progress, this);
    m_installer->setPackages(m_model);
    if (m_clearDelayMs >= 0) m_installer->setClearDelay(m_clearDelayMs);

    // A load that read everything ends once what its installed apps miss is
    // read too; one that failed ends at once.
    connect(m_catalog, &CatalogClient::loadingChanged, this, [this] {
        if (m_catalog->isLoading()) emit loadingChanged();
    });
    connect(m_catalog, &CatalogClient::loaded, this, &AppManager::loadStateChanged);
    connect(m_catalog, &CatalogClient::loaded, this, &AppManager::readMissingDependencies);
    connect(m_catalog, &CatalogClient::loaded, this, &AppManager::readLogosNames);
    connect(m_catalog, &CatalogClient::loadFailed, this, [this] {
        emit loadingChanged();
        emit loadStateChanged();
        emit loadFailed(m_catalog->loadError());
        // Nothing newer is coming: a batch that read the list again goes with
        // the one there is.
        takePendingBatches();
    });
    connect(m_catalog, &CatalogClient::repositoriesChanged, this, [this] {
        applyRepositories();
        emit repositoriesChanged();
    });
    connect(m_catalog, &CatalogClient::downloadSourceChanged, this, &AppManager::downloadStateChanged);
    connect(m_catalog, &CatalogClient::storageStateChanged, this, &AppManager::downloadStateChanged);
    connect(m_installer, &Installer::finished, this,
            [this](const QString& name, Installer::Outcome outcome, const QString& error) {
                // Trusting a publisher comes with an install, which may then
                // fail with nothing installed.
                if (!m_detailsName.isEmpty()) readTrustedKeys();
                const QString repositoryUrl = m_requests.take(name);
                clearLeftovers();
                emit finished(name, static_cast<int>(outcome), error);
                if (m_batches.isEmpty()) return;
                const auto batch = m_batches.find(repositoryUrl);
                if (batch != m_batches.end() && batch->current == name) {
                    batch->current.clear();
                    const bool done = outcome == Installer::Outcome::Done;
                    const bool cancelled = outcome == Installer::Outcome::Cancelled;
                    ++(done ? batch->done : cancelled ? batch->cancelled : batch->failed);
                    batch->results << batchResult(name, done ? "installed" : cancelled ? "cancelled" : "failed",
                                                  error.left(kMaxResultError));
                    announceBatches();
                }
                // Its batch goes on with the next app, and another that waited
                // for this install with its own.
                QTimer::singleShot(0, this, &AppManager::runBatches);
            });
    connect(m_installer, &Installer::changeEnded, this, &AppManager::changeEnded);
    // A batch's line follows its app from downloading to installing.
    connect(m_progress, &InstallProgress::planStageChanged, this, &AppManager::announceBatches);
}

void AppManager::setIconFetch(IconFetcher::Fetch fetch)
{
    m_icons->setFetch(std::move(fetch));
}

void AppManager::setIconCacheDirectory(const QString& directory)
{
    m_icons->setCacheDirectory(directory);
}

void AppManager::setDebounceInterval(int ms)
{
    m_debounceMs = ms;
    if (m_catalog) m_catalog->setDebounceInterval(ms);
}

void AppManager::setClearDelay(int ms)
{
    m_clearDelayMs = ms;
    if (m_installer) m_installer->setClearDelay(ms);
}

void AppManager::load()
{
    if (m_catalog) m_catalog->load();
}

void AppManager::refresh()
{
    if (!m_catalog) return;
    m_catalog->refresh();
    m_icons->retry();
}

void AppManager::onPackagesChanged()
{
    if (m_catalog) m_catalog->onPackagesChanged();
    if (!m_detailsName.isEmpty()) readTrustedKeys();
}

void AppManager::onCatalogChanged()
{
    if (m_catalog) m_catalog->onCatalogChanged();
}

void AppManager::onStorageStateChanged(const QString& state, const QString& error)
{
    if (m_catalog) m_catalog->onStorageStateChanged(state, error);
}

void AppManager::onSubscriptionArmed()
{
    if (m_catalog) m_catalog->onSubscriptionArmed();
}

void AppManager::onDownloadProgress(const QString& name, quint64 received, quint64 total,
                                    const QString& transport)
{
    m_progress->setDownloadProgress(name, received, total, transport);
    announceBatches();
}

QAbstractItemModel* AppManager::apps() const
{
    return m_sections;
}

QVariantMap AppManager::appRoleIds() const
{
    QVariantMap ids;
    const QHash<int, QByteArray> names = m_sections->roleNames();
    for (auto it = names.cbegin(); it != names.cend(); ++it)
        ids.insert(QString::fromLatin1(it.value()), it.key());
    return ids;
}

void AppManager::setSearchText(const QString& text)
{
    if (text == m_filter->searchText()) return;
    m_filter->setSearchText(text);
    emit filtersChanged();
}

QString AppManager::searchText() const
{
    return m_filter->searchText();
}

void AppManager::setCategory(const QString& category)
{
    const QString c = category == kAll ? QString() : category;
    if (c == m_category) return;
    m_category = c;
    m_filter->setCategoryFilter(c);
    emit filtersChanged();
}

QString AppManager::category() const
{
    return m_category.isEmpty() ? kAll : m_category;
}

void AppManager::setInstallState(int state)
{
    if (state == m_filter->installStateFilter()) return;
    m_filter->setInstallStateFilter(state);
    emit filtersChanged();
}

int AppManager::installState() const
{
    return m_filter->installStateFilter();
}

void AppManager::setShowUnavailable(bool show)
{
    if (show == m_filter->showUnavailable()) return;
    m_filter->setShowUnavailable(show);
    emit filtersChanged();
}

bool AppManager::showUnavailable() const
{
    return m_filter->showUnavailable();
}

QStringList AppManager::categories() const
{
    return m_categories;
}

int AppManager::visibleCount() const
{
    return m_sections->appCount();
}

bool AppManager::loading() const
{
    return m_catalog && (m_catalog->isLoading() || m_readingDependencies);
}

bool AppManager::loaded() const
{
    return m_catalog && m_catalog->hasLoaded();
}

QString AppManager::loadError() const
{
    return m_catalog ? m_catalog->loadError() : QString();
}

bool AppManager::online() const
{
    return m_online->isOnline();
}

QString AppManager::downloadSource() const
{
    return m_catalog ? m_catalog->downloadSource() : QString();
}

QString AppManager::storageState() const
{
    return m_catalog ? m_catalog->storageState() : QString();
}

QString AppManager::hostVariant() const
{
    return m_model->hostVariant();
}

int AppManager::repositoryCount() const
{
    return m_catalog ? m_catalog->repositoryCount() : 0;
}

bool AppManager::install(const QString& name, const QString& repositoryUrl)
{
    return startInstall(name, repositoryUrl, true);
}

bool AppManager::startInstall(const QString& name, const QString& repositoryUrl, bool withPicks)
{
    if (!m_installer || name == kShell) return false;
    const int row = rowOf(name, repositoryUrl);
    if (row < 0) return false;
    QVariantMap r = m_model->rowAt(row);
    // The app's own version is picked on its row.
    if (!withPicks) logos::installer::selectVersion(r, 0);
    if (!isApp(r) || !fromEnabledSource(r)) return false;
    const QString repo = str(r, "repositoryUrl");
    // Installed from a file: no repository to install from.
    if (repo.isEmpty()) return false;
    const auto status = static_cast<InstallStatus>(r.value(QStringLiteral("installStatus")).toInt());
    // An uninstall of it approved, waiting its turn or under way: nothing else
    // is asked of it meanwhile, whatever a menu opened before showed. One that
    // ended, still saying so a while, is no reason.
    if (status == InstallStatus::Installing || m_progress->isRemoving(name)) return false;
    // Nor a second install of its name, another version's or another
    // repository's, before the first ends: the installer says only the name of
    // the one that ended.
    if (isRequested(name)) return false;

    // The app's own action, without what its dependencies add to its badge.
    const QString version = str(r, "version");
    const QString hash = str(r, "hash");
    const QString installedVersion = str(r, "installedVersion");
    const QString installedHash = str(r, "installedHash");
    const bool onDisk = isInstalledRow(r);
    const bool canInstall = installableHere(r);
    const InstallStatus own = installStatusOf(onDisk, installedVersion, installedHash, version, hash);
    const QVariantMap choices = withPicks ? choicesFor(name, repo) : QVariantMap();
    // Installer::upgrade()'s mode, or none for an install.
    std::optional<int> mode;
    switch (resolveRowAction(onDisk, canInstall, own, installedVersion, installedHash, version, hash)) {
    case RowAction::Install:
        break;
    case RowAction::Upgrade:
        mode = 0;
        break;
    case RowAction::Downgrade:
        mode = 1;
        break;
    case RowAction::Reinstall:
        mode = 2;
        break;
    case RowAction::NoOp:
        // Current itself: an install brings what it is missing, what its
        // dependencies need, and what its details changed (changesPending()).
        if (!canInstall || (status == InstallStatus::Installed && !changesPending(name, repo)))
            return false;
        break;
    default:
        return false;
    }
    // Before it is asked: it may end at once.
    m_requests.insert(name, repo);
    if (mode) m_installer->upgrade(name, version, *mode, repo, choices);
    else m_installer->install(name, version, repo, choices);
    return true;
}

bool AppManager::openByName(const QString& name, bool andInstall, const QString& repositoryUrl)
{
    if (name.isEmpty() || name == kShell || !m_catalog) return false;
    // The repository it was picked from, before the rest.
    QStringList order = m_catalog->sourceOrder();
    if (order.removeAll(repositoryUrl) > 0) order.prepend(repositoryUrl);
    for (const QString& key : order) {
        const int row = key == kLocal ? -1 : m_model->rowOf(name, key);
        // Apps only, as the page lists them.
        if (row < 0 || !isApp(m_model->rowAt(row)) || !fromEnabledSource(m_model->rowAt(row))) continue;
        // The person sees what was asked for, installed already or not.
        showDetails(name, key);
        if (andInstall) install(name, key);
        return true;
    }
    return false;
}

bool AppManager::uninstall(const QString& name, const QString& repositoryUrl)
{
    if (!m_installer || name == kShell) return false;
    const int row = rowOf(name, repositoryUrl);
    if (row < 0) return false;
    const QVariantMap r = m_model->rowAt(row);
    const auto status = static_cast<InstallStatus>(r.value(QStringLiteral("installStatus")).toInt());
    // Approved, under way, or removed and still saying so while its row says
    // installed until the list is read again: nothing to ask again.
    const InstallStage stage = m_progress->stage(name);
    if (!isApp(r) || str(r, "installType") != QLatin1String("user") || !isInstalledRow(r)
        || status == InstallStatus::Installing
        || stage == InstallStage::UninstallQueued || stage == InstallStage::Uninstalling)
        return false;
    m_installer->uninstall({name});
    return true;
}

bool AppManager::provides(const QString& intent)
{
    return intent == kAppsInstall || intent == kAppsInstallBatch || intent == kAppsSearch;
}

bool AppManager::deliver(const QString& intent, const QVariantMap& params, const QString& requester,
                         Respond respond)
{
    if (!provides(intent) || !respond) return false;
    if (intent == kAppsInstallBatch)
        return deliverBatch(params, requester, std::move(respond));
    if (intent == kAppsSearch) {
        closeDetails();
        emit searchRequested(params.value(QStringLiteral("query")).toString());
        respond(true, {}, {});
        return true;
    }
    const QString name = params.value(QStringLiteral("name")).toString();
    // Where it was picked, when the request says: two repositories can list it.
    const QString repositoryUrl = params.value(QStringLiteral("repositoryUrl")).toString();
    // Basecamp's own request is the person's click there. Another app's only
    // shows the app: its install is the person's to ask for, here.
    const bool andInstall = requester == kShell;
    if (m_catalog && m_catalog->hasLoaded() && !loading()) {
        const bool taken = openByName(name, andInstall, repositoryUrl);
        respond(taken, taken ? QString() : QStringLiteral("failed"), {});
        return true;
    }
    const int id = ++m_nextDelivery;
    m_deliveries.append({id, name, repositoryUrl, andInstall, std::move(respond)});
    QTimer::singleShot(m_deliveryTimeoutMs, this, [this, id] {
        for (int i = 0; i < m_deliveries.size(); ++i) {
            if (m_deliveries.at(i).id != id) continue;
            const Respond respond = m_deliveries.takeAt(i).respond;
            respond(false, QStringLiteral("failed"), {});
            return;
        }
    });
    return true;
}

// ── Batches from Basecamp's link dialog ─────────────────────────────────────

bool AppManager::deliverBatch(const QVariantMap& params, const QString& requester, Respond respond)
{
    // Basecamp's own request is the person's click in its dialog; another
    // app's would be an install nobody here was asked about.
    if (requester != kShell) {
        qWarning().noquote() << "AppManager: a batch install from" << requester << "refused";
        respond(false, QStringLiteral("bad_request"), {});
        return true;
    }
    const QString repositoryUrl = params.value(QStringLiteral("repositoryUrl")).toString();
    // Counted as sent, before anything is made of them; and one result for
    // each, so a name twice, or none, is no request this can answer.
    const QVariantList asked = params.value(QStringLiteral("names")).toList();
    bool wellFormed = !repositoryUrl.isEmpty() && !asked.isEmpty() && asked.size() <= kMaxBatch;
    QStringList names;
    for (int i = 0; wellFormed && i < asked.size(); ++i) {
        const QString n = asked.at(i).toString();
        wellFormed = !n.isEmpty() && !names.contains(n);
        names.append(n);
    }
    if (!wellFormed) {
        respond(false, QStringLiteral("bad_request"), {});
        return true;
    }
    // One at a time per repository, so its count says what it means. One
    // already answered, its last app still installing, gives way.
    bool taken = false;
    if (const auto running = m_batches.constFind(repositoryUrl); running != m_batches.cend())
        taken = bool(running->respond);
    for (const PendingBatch& p : std::as_const(m_pendingBatches)) taken = taken || p.repositoryUrl == repositoryUrl;
    if (taken) {
        respond(false, QStringLiteral("failed"), {});
        return true;
    }
    // The repository was just added: the list may not have it yet. It waits
    // for a load that does, or for the deadline.
    const quint64 serial = ++m_batchSerial;
    m_pendingBatches.append({serial, repositoryUrl, names, std::move(respond)});
    QTimer::singleShot(m_batchWaitMs, this, [this, serial] { takePendingBatches(serial); });
    // From now, not from when it begins: so does intents_module count.
    QTimer::singleShot(m_batchAnswerMs, this, [this, serial] {
        for (auto it = m_batches.begin(); it != m_batches.end(); ++it) {
            if (it->serial != serial) continue;
            const QString repositoryUrl = it.key();
            answerBatch(repositoryUrl, *it);
            runBatch(repositoryUrl);
            return;
        }
    });
    takePendingBatches();
    return true;
}

bool AppManager::listsRepository(const QString& repositoryUrl) const
{
    for (int r = 0; r < m_model->rowCount(); ++r)
        if (m_model->index(r).data(PackageModel::RepositoryUrlRole).toString() == repositoryUrl) return true;
    return false;
}

void AppManager::takePendingBatches(quint64 deadline)
{
    bool readAgain = false;
    for (int i = 0; i < m_pendingBatches.size();) {
        PendingBatch& p = m_pendingBatches[i];
        const bool listed = listsRepository(p.repositoryUrl);
        // At the deadline, with what the list has. Before it, once a load has
        // read the repository. Whether each app may install is runBatch()'s to
        // say, when its turn comes.
        if (p.serial != deadline) {
            const bool settled = m_catalog && m_catalog->hasLoaded() && !loading();
            const bool all = std::all_of(p.names.cbegin(), p.names.cend(), [this, &p](const QString& n) {
                return m_model->rowOf(n, p.repositoryUrl) >= 0;
            });
            // The list may be older than the request: read once more before a
            // name counts as not listed.
            const bool stale = settled && !all && !p.readAgain;
            if (stale) p.readAgain = readAgain = true;
            if (!settled || stale || !listed) {
                ++i;
                continue;
            }
        }
        PendingBatch taken = m_pendingBatches.takeAt(i);
        taken.listRead = m_catalog && m_catalog->hasLoaded() && !loading() && loadError().isEmpty();
        if (listed) beginBatch(std::move(taken));
        else taken.respond(false, QStringLiteral("failed"), {});
    }
    if (readAgain) m_catalog->load();
}

void AppManager::beginBatch(PendingBatch taken)
{
    qInfo().noquote() << "AppManager: installing" << taken.names.size() << "apps from" << taken.repositoryUrl
                      << "as Basecamp's link dialog asked";
    Batch b;
    b.names = taken.names;
    b.serial = taken.serial;
    b.listRead = taken.listRead;
    b.respond = std::move(taken.respond);
    m_batches.insert(taken.repositoryUrl, b);
    announceBatches();
    runBatch(taken.repositoryUrl);
}

void AppManager::runBatches()
{
    const QStringList repositories = m_batches.keys();
    for (const QString& repositoryUrl : repositories) runBatch(repositoryUrl);
}

void AppManager::runBatch(const QString& repositoryUrl)
{
    auto it = m_batches.find(repositoryUrl);
    if (it == m_batches.end() || !it->running || !it->current.isEmpty()) return;
    while (it->next < it->names.size()) {
        const QString name = it->names.at(it->next++);
        const int row = m_model->rowOf(name, repositoryUrl);
        const bool installed = isInstalled(name, repositoryUrl);
        // Basecamp was told already that these didn't start (answerBatch()).
        if (!it->respond && !installed && !isComing(name)) {
            ++it->cancelled;
            continue;
        }
        if (row < 0) {
            ++it->failed;
            it->results << (it->listRead
                ? batchResult(name, "not_listed")
                : batchResult(name, "failed", QStringLiteral("The list of apps couldn't be read again, so it isn't "
                                                             "known whether the repository has it.")));
            continue;
        }
        const QVariantMap r = m_model->rowAt(row);
        // Only an app from a repository that is on installs; one on disk
        // already is left as it is: a batch installs, never upgrades.
        if (!isApp(r) || !fromEnabledSource(r)) {
            ++it->failed;
            it->results << batchResult(name, "unavailable");
            continue;
        }
        if (installed) {
            ++it->done;
            it->results << batchResult(name, "installed_already");
            continue;
        }
        // Asked for already (the person's own click): how that ends is this
        // batch's outcome too.
        if (isRequested(name) && m_requests.value(name) == repositoryUrl) {
            it->current = name;
            announceBatches();
            return;
        }
        // On its way from another repository, or because another app needs it:
        // looked at again once that ends (runBatches()).
        if (isComing(name)) {
            --it->next;
            announceBatches();
            return;
        }
        it->current = name;   // before it starts: its finished() may come at once
        if (startInstall(name, repositoryUrl, false)) {
            announceBatches();
            return;
        }
        // It can't be installed here: no build for this system.
        it->current.clear();
        ++it->failed;
        it->results << batchResult(name, "unavailable");
    }
    it->running = false;
    qInfo().noquote() << "AppManager: batch from" << repositoryUrl << "ended:" << it->done << "installed,"
                      << it->failed << "not," << it->cancelled << "cancelled";
    const quint64 serial = it->serial;
    QTimer::singleShot(m_batchClearMs, this, [this, repositoryUrl, serial] {
        const auto b = m_batches.find(repositoryUrl);
        if (b == m_batches.end() || b->serial != serial) return;
        m_batches.erase(b);
        announceBatches();
    });
    announceBatches();
    // Basecamp's request is answered now, with what became of each.
    answerBatch(repositoryUrl, *it);
}

bool AppManager::isRequested(const QString& name) const
{
    return m_requests.contains(name);
}

bool AppManager::isComing(const QString& name) const
{
    return isRequested(name) || m_progress->isInFlight(name);
}

void AppManager::clearLeftovers()
{
    if (!m_requests.isEmpty()) return;
    const QStringList names = m_progress->activeNames();
    for (const QString& name : names)
        if (m_progress->isInFlight(name)) m_progress->clear(name);
}

bool AppManager::isInstalled(const QString& name, const QString& repositoryUrl) const
{
    // Installed just now, the list may not have it on disk yet.
    if (m_progress->stage(name) == InstallStage::Installed) return true;
    const int row = m_model->rowOf(name, repositoryUrl);
    return row >= 0 && isInstalledRow(m_model->rowAt(row));
}

void AppManager::answerBatch(const QString& repositoryUrl, Batch& batch)
{
    const Respond respond = std::exchange(batch.respond, {});
    if (!respond) return;
    QVariantList results = batch.results;
    QStringList left = batch.names.mid(batch.next);
    if (!batch.current.isEmpty()) left.prepend(batch.current);
    for (const QString& name : std::as_const(left)) {
        // Installed out of its turn, by the person or for another app.
        if (isInstalled(name, repositoryUrl))
            results << batchResult(name, "installed_already");
        // An install asked for can't be called off, whoever asked, so it may
        // still succeed.
        else if (isComing(name))
            results << batchResult(name, "failed",
                                   QStringLiteral("It wasn't finished when App Manager had to answer; "
                                                  "check whether it is installed before retrying."));
        else
            results << batchResult(name, "cancelled");
    }
    respond(true, {}, {{QStringLiteral("results"), results}});
}

void AppManager::endBatches()
{
    QHash<QString, Batch> batches = std::exchange(m_batches, {});
    for (auto it = batches.begin(); it != batches.end(); ++it) answerBatch(it.key(), it.value());
    const QList<PendingBatch> pending = std::exchange(m_pendingBatches, {});
    for (const PendingBatch& p : pending) p.respond(false, QStringLiteral("failed"), {});
}

void AppManager::announceBatches()
{
    const QVariantMap now = batches();
    if (now == m_announcedBatches) return;
    m_announcedBatches = now;
    emit batchesChanged();
}

QVariantMap AppManager::batches() const
{
    QVariantMap out;
    for (auto it = m_batches.cbegin(); it != m_batches.cend(); ++it) {
        const Batch& b = it.value();
        const int total = b.names.size();
        double fraction = 0;
        if (!b.current.isEmpty()) {
            const InstallStage stage = m_progress->planStage(b.current);
            if (stage == InstallStage::Installing || stage == InstallStage::Installed) {
                fraction = 0.95;
            } else {
                const quint64 got = m_progress->planDownloadReceived(b.current);
                const quint64 all = m_progress->planDownloadTotal(b.current);
                if (all > 0) fraction = 0.9 * double(std::min(got, all)) / double(all);
            }
        }
        const int ended = b.done + b.failed + b.cancelled;
        const int percent = total > 0 ? int(100.0 * (ended + fraction) / total) : 0;
        out.insert(it.key(), QVariantMap{
            {QStringLiteral("state"), b.running ? QStringLiteral("installing")
                                     : b.failed > 0 ? QStringLiteral("failed") : QStringLiteral("done")},
            {QStringLiteral("total"), total},
            {QStringLiteral("done"), b.done},
            {QStringLiteral("failed"), b.failed},
            {QStringLiteral("cancelled"), b.cancelled},
            {QStringLiteral("current"), b.current},
            // The one being installed, counted from 1, for "Installing 2 of 3".
            {QStringLiteral("position"), std::min(total, ended + 1)},
            {QStringLiteral("percent"), std::clamp(percent, 0, 100)},
        });
    }
    return out;
}

void AppManager::takeDeliveries()
{
    takePendingBatches();
    const QList<Delivery> waiting = std::exchange(m_deliveries, {});
    for (const Delivery& d : waiting) {
        const bool taken = openByName(d.name, d.install, d.repositoryUrl);
        d.respond(taken, taken ? QString() : QStringLiteral("failed"), {});
    }
}

void AppManager::showDetails(const QString& name, const QString& repositoryUrl)
{
    const int row = rowOf(name, repositoryUrl);
    if (row < 0 || !isApp(m_model->rowAt(row)) || !fromEnabledSource(m_model->rowAt(row))) return;
    if (name != m_detailsName || repositoryUrl != m_detailsRepositoryUrl) forgetPicks();
    m_detailsName = name;
    m_detailsRepositoryUrl = repositoryUrl;
    refreshDetails();
    readTrustedKeys();
}

void AppManager::closeDetails()
{
    forgetPicks();
    m_detailsName.clear();
    m_detailsRepositoryUrl.clear();
    refreshDetails();
}

void AppManager::selectVersion(const QString& name, const QString& repositoryUrl, const QString& version)
{
    // Of what the open details show: two repositories can list the same name.
    const bool own = !m_detailsName.isEmpty() && name == m_detailsName
        && repositoryUrl == m_detailsRepositoryUrl;
    if (!own && !showsPackage(name, repositoryUrl)) return;
    const int row = rowOf(name, repositoryUrl);
    if (row < 0 || version.isEmpty()) return;
    // By its name, not its place: a list that changed since the view showed
    // it moves the place. One it no longer lists is no pick.
    const QVariantList versions = m_model->rowAt(row).value(QStringLiteral("availableVersions")).toList();
    int index = -1;
    for (int i = 0; i < versions.size() && index < 0; ++i)
        if (versions.at(i).toMap().value(QStringLiteral("version")).toString() == version) index = i;
    if (index < 0) return;
    // The app's own version is its row's, as its tile shows it; another
    // package's is only the details'.
    if (own) {
        m_model->selectVersion(row, index);
        return;
    }
    if (m_versions.value(name).toString() == version) return;
    m_versions.insert(name, version);
    refreshDetails();
}

void AppManager::setOptional(const QString& name, bool selected)
{
    if (m_detailsName.isEmpty() || m_optional.value(name, !selected).toBool() == selected) return;
    m_optional.insert(name, selected);
    refreshDetails();
}

QVariantMap AppManager::choicesFor(const QString& name, const QString& repositoryUrl) const
{
    if (name != m_detailsName || repositoryUrl != str(m_details, "repositoryUrl")) return {};
    QVariantMap versions, optional;
    for (const QVariant& v : m_details.value(QStringLiteral("packages")).toList()) {
        const QVariantMap p = v.toMap();
        if (p.value(QStringLiteral("subject")).toBool()) continue;
        // Ticked or not; what comes with one isn't a choice.
        if (p.contains(QStringLiteral("selected")))
            optional.insert(str(p, "name"), p.value(QStringLiteral("selected")).toBool());
        // What isn't picked, Basecamp's resolver chooses as the details did.
        if (p.value(QStringLiteral("picked")).toBool())
            versions.insert(str(p, "name"), str(p, "version"));
    }
    QVariantMap choices;
    if (!versions.isEmpty()) choices.insert(QStringLiteral("versions"), versions);
    if (!optional.isEmpty()) choices.insert(QStringLiteral("optional"), optional);
    return choices;
}

void AppManager::forgetPicks()
{
    m_optional.clear();
    m_versions.clear();
    // The app's own version is picked on its row: back to the newest, as its
    // tile shows it.
    const int row = rowOf(m_detailsName, m_detailsRepositoryUrl);
    if (row >= 0) m_model->selectVersion(row, 0);
}

bool AppManager::changesPending(const QString& name, const QString& repositoryUrl) const
{
    if (name != m_detailsName || repositoryUrl != str(m_details, "repositoryUrl")) return false;
    for (const QVariant& v : m_details.value(QStringLiteral("packages")).toList()) {
        const QVariantMap p = v.toMap();
        // An optional one ticked, or coming with one that is; one it needs, at
        // the version picked.
        const bool asked = p.value(QStringLiteral("optional")).toBool()
            ? !(p.contains(QStringLiteral("selected")) && !p.value(QStringLiteral("selected")).toBool())
            : p.value(QStringLiteral("picked")).toBool() && !p.value(QStringLiteral("subject")).toBool();
        if (!asked) continue;
        switch (static_cast<RowAction>(p.value(QStringLiteral("rowAction")).toInt())) {
        case RowAction::Install:
        case RowAction::Upgrade:
        case RowAction::Downgrade:
        case RowAction::Reinstall:
        case RowAction::Retry:
            return true;
        default:
            break;
        }
    }
    return false;
}

int AppManager::rowOf(const QString& name, const QString& repositoryUrl) const
{
    if (name.isEmpty()) return -1;
    if (!repositoryUrl.isEmpty()) return m_model->rowOf(name, repositoryUrl);
    // A local app has no repository; the model's rowOf() reads none as any.
    for (int r = 0; r < m_model->rowCount(); ++r) {
        const QModelIndex at = m_model->index(r);
        if (at.data(PackageModel::NameRole).toString() == name
            && at.data(PackageModel::RepositoryUrlRole).toString().isEmpty())
            return r;
    }
    return -1;
}

void AppManager::applyRepositories()
{
    const QVariantMap labels = m_catalog->repositoryLabels();
    m_filter->setSourceOrder(m_catalog->sourceOrder());
    m_sections->setTitles(labels);
    QStringList hidden;
    QStringList unreachable;
    int enabled = 0;
    for (const QVariant& v : m_catalog->repositories()) {
        const QVariantMap r = v.toMap();
        const QString url = str(r, "url");
        if (!r.value(QStringLiteral("enabled"), true).toBool()) {
            hidden << url;
            continue;
        }
        ++enabled;
        if (!str(r, "resolveError").isEmpty()) unreachable << labels.value(url, url).toString();
    }
    m_enabledRepositoryCount = enabled;
    m_unreachableRepositories = unreachable;
    m_disabledRepositories = QSet<QString>(hidden.cbegin(), hidden.cend());
    m_sections->setHidden(hidden);
    recount();
    // Turned off with its details open: they close, as its apps leave the list.
    refreshDetails();
}

void AppManager::readMissingDependencies()
{
    QStringList apps;
    if (m_readDependencies) {
        for (int r = 0; r < m_model->rowCount(); ++r) {
            const QVariantMap row = m_model->rowAt(r);
            const QString name = str(row, "name");
            if (isApp(row) && isInstalledRow(row) && !apps.contains(name)) apps << name;
        }
    }
    const int reading = ++m_dependencyReads;
    m_readingDependencies = true;
    const auto missing = std::make_shared<QHash<QString, QStringList>>();
    // One for each app and one for this loop, so an answer that comes at once
    // can't end it early.
    const auto left = std::make_shared<int>(int(apps.size()) + 1);
    QPointer<AppManager> self(this);
    const auto answered = [self, reading, apps, missing, left] {
        if (--*left > 0 || !self || reading != self->m_dependencyReads) return;
        self->applyMissingDependencies(apps, *missing);
    };
    for (const QString& name : apps) {
        m_readDependencies(name, [name, missing, answered](const QVariantList& dependencies, bool read) {
            // Unread, an app keeps what the last read said.
            if (read) missing->insert(name, missingOf(dependencies));
            answered();
        });
    }
    answered();
}

void AppManager::applyMissingDependencies(const QStringList& apps,
                                          const QHash<QString, QStringList>& missing)
{
    const QSet<QString> marked = m_missingDependencies;
    for (const QString& name : marked) {
        if (apps.contains(name)) continue;
        m_model->setMissingDependencies(name, {});
        m_missingDependencies.remove(name);
    }
    for (auto it = missing.cbegin(); it != missing.cend(); ++it) {
        m_model->setMissingDependencies(it.key(), it.value());
        if (it.value().isEmpty()) m_missingDependencies.remove(it.key());
        else m_missingDependencies.insert(it.key());
    }
    m_readingDependencies = false;
    emit loadingChanged();
    // Another load on its way: they wait for it.
    if (!loading()) takeDeliveries();
}

void AppManager::recount()
{
    int apps = 0;
    int available = 0;
    for (int r = 0; r < m_model->rowCount(); ++r) {
        const QModelIndex at = m_model->index(r);
        if (!isApp(at.data(PackageModel::TypeRole).toString(), at.data(PackageModel::NameRole).toString())
            || !fromEnabledSource(at.data(PackageModel::RepositoryUrlRole).toString()))
            continue;
        ++apps;
        // As the list hides it when it doesn't show unavailable apps.
        if (at.data(PackageModel::HasInstallableVersionRole).toBool()
            || at.data(PackageModel::IsInstalledRole).toBool())
            ++available;
    }
    if (apps == m_appCount && available == m_availableCount) return;
    m_appCount = apps;
    m_availableCount = available;
    emit countsChanged();
}

bool AppManager::isApp(const QVariantMap& row)
{
    return isApp(str(row, "type"), str(row, "name"));
}

bool AppManager::isApp(const QString& type, const QString& name)
{
    return type == QLatin1String("ui_qml") && name != kShell;
}

bool AppManager::fromEnabledSource(const QVariantMap& row) const
{
    return fromEnabledSource(str(row, "repositoryUrl"));
}

bool AppManager::fromEnabledSource(const QString& repositoryUrl) const
{
    return repositoryUrl.isEmpty() || !m_disabledRepositories.contains(repositoryUrl);
}

bool AppManager::showsPackage(const QString& name, const QString& repositoryUrl) const
{
    for (const QVariant& v : m_details.value(QStringLiteral("packages")).toList()) {
        const QVariantMap p = v.toMap();
        if (!p.value(QStringLiteral("subject")).toBool() && str(p, "name") == name
            && str(p, "repositoryUrl") == repositoryUrl)
            return true;
    }
    return false;
}

void AppManager::readTrustedKeys()
{
    if (!m_packages) return;
    // An older read may answer last, with the keyring as it was before.
    const int asked = ++m_keyReads;
    QPointer<AppManager> self(this);
    m_packages->listTrustedKeys([self, asked](const QVariantList& keys, bool read) {
        if (!self || asked != self->m_keyReads
            || (self->m_keysAnswered && keys == self->m_trustedKeys && read == self->m_keysRead))
            return;
        self->m_trustedKeys = keys;
        self->m_keysRead = read;
        self->m_keysAnswered = true;
        self->refreshDetails();
    });
}

void AppManager::readLogosNames()
{
    logos::trust::OfficialNames names;
    if (logos::trust::hostReservesLogosNames() && m_catalog)
        names = logos::trust::OfficialNames(m_catalog->logosNames(), m_catalog->defaultRepositoryUrl());
    if (names.names == m_logosNames.names && names.indexUrl == m_logosNames.indexUrl) return;
    qInfo().noquote() << QStringLiteral("AppManager: Logos's names held: %1").arg(names.names.size());
    m_logosNames = std::move(names);
    // The keyring may answer as before, and refresh nothing.
    if (m_keysAnswered && !m_detailsName.isEmpty()) refreshDetails();
}

void AppManager::refreshDetails()
{
    QVariantMap details;
    const int row = rowOf(m_detailsName, m_detailsRepositoryUrl);
    const QVariantMap shown = row >= 0 ? m_model->rowAt(row) : QVariantMap();
    if (row >= 0 && fromEnabledSource(shown)) {
        details = shown;
        QVariantList packages = m_model->packagesBroughtBy(row, m_optional, m_versions);
        // Nothing said of who signed what until the keyring answers.
        if (m_keysAnswered) {
            const QVariantMap trust =
                trustOfBrought(*m_model, packages, m_trustedKeys, m_keysRead, m_detailsName, m_logosNames);
            for (QVariant& v : packages) {
                QVariantMap p = v.toMap();
                p.insert(QStringLiteral("trust"), trust.value(str(p, "name")));
                v = p;
            }
            // Who signed the app: what it is, not a row a plan leaves as it is.
            QVariantMap own = trust.value(m_detailsName).toMap();
            own.remove(QStringLiteral("installed"));
            details.insert(QStringLiteral("trust"), own);
        }
        details.insert(QStringLiteral("packages"), packages);
    } else if (!m_detailsName.isEmpty()) {
        // Gone from every list, or its repository turned off: closed for
        // good, not reopened if it comes back.
        forgetPicks();
        m_detailsName.clear();
        m_detailsRepositoryUrl.clear();
    }
    if (details == m_details) return;
    m_details = details;
    emit detailsChanged();
}

}  // namespace appmanager
