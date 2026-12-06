// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/damaged_audio_view.hpp"

#include <QFutureWatcher>

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <utility>

#include "application/path_key.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "gui/edit/damaged_audio.hpp"
#include "gui/future_result.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

// One stick's ledger as last read: its file's size and time then, and
// each track with something said, by its key.
struct DamagedAudioLedgerRead
{
    // What the ledger says of one track with something said: the sentence,
    // which libraries hold Seabass's grid of that decode, and where the
    // audio is damaged, in ms of the decoded audio (the waveform's marks,
    // #197); none where the ledger says nothing of that.
    struct Said
    {
        std::string sentence;
        bool inRekordbox = false;
        bool inEngine = false;
        std::optional<std::int64_t> damagedAtMs;
        std::optional<std::int64_t> unreadableFromMs;

        bool operator==(const Said &) const = default;
    };
    std::uintmax_t size = 0;
    std::filesystem::file_time_type written{};
    std::map<std::string, Said> said;
};

namespace
{

namespace fs = std::filesystem;

std::atomic<int> ledgerReads{0};

// For a test: a read that has read its ledger waits here, its answer
// not yet kept or handed back, while reads are held.
struct ReadHold
{
    std::mutex mutex;
    std::condition_variable released;
    bool held = false;
    int waiting = 0;
};

ReadHold &readHold()
{
    static ReadHold hold;
    return hold;
}

void waitWhileHeld()
{
    ReadHold &hold = readHold();
    std::unique_lock<std::mutex> lock(hold.mutex);
    ++hold.waiting;
    hold.released.wait(lock, [&hold] { return !hold.held; });
    --hold.waiting;
}

std::mutex &cacheMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::map<std::string, std::shared_ptr<const DamagedAudioLedgerRead>> &cache()
{
    static std::map<std::string, std::shared_ptr<const DamagedAudioLedgerRead>> ledgers;
    return ledgers;
}

// Moved for a root each time its stick goes away (forgetLedger), under
// cacheMutex(): a read begun before is not kept for the next stick at
// that mount, whose ledger may have the same size and time.
std::map<std::string, std::uint64_t> &cacheGenerations()
{
    static std::map<std::string, std::uint64_t> generations;
    return generations;
}

// The stick root of a library and a file's key in its ledger, from the
// strings alone; empty when the file is not on that stick.
std::pair<std::string, std::string> rootAndKeyOf(const std::string &libraryPath, const std::string &filePath)
{
    if (libraryPath.empty() || filePath.empty()) {
        return {};
    }
    const std::string root = infrastructure::paths::normalStickRootForCatalogPath(libraryPath);
    const std::string relative = application::stickRelativePathOf(filePath, root);
    if (root.empty() || relative.empty()) {
        return {};
    }
    return {root, application::normalizedPathKey(relative)};
}

// The ledger of the stick at `root`, read once and kept until its file's
// size or time changes; null, and nothing kept, for a stick without one
// or one whose read failed. `reread` reads it whatever its size and time say: a save can
// rewrite it at the same size within FAT32's two seconds of mtime. Reads
// the stick (its file's size and time, at least): not for the GUI thread.
//
// The cache is asked and filled under its lock; the ledger is read
// without it, so a stick that stops answering holds up its own look-up
// only, never one of another stick. Two look-ups of the same changed
// ledger at once both read it, and the second's copy takes the first's
// place: the same file, the same answer.
std::shared_ptr<const DamagedAudioLedgerRead> ledgerOf(const std::string &root, bool reread = false)
{
    const fs::path file = infrastructure::paths::stickAnalysisLedger(pathFromUtf8(root));
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(file, ec);
    if (ec) {
        return nullptr;
    }
    const fs::file_time_type written = seabass::infrastructure::lastWriteTime(file, ec);
    if (ec) {
        return nullptr;
    }
    std::uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(cacheMutex());
        generation = cacheGenerations()[root];
    }
    if (!reread) {
        std::lock_guard<std::mutex> lock(cacheMutex());
        const auto cached = cache().find(root);
        if (cached != cache().end() && cached->second->size == size && cached->second->written == written) {
            return cached->second;
        }
    }
    auto read = std::make_shared<DamagedAudioLedgerRead>();
    read->size = size;
    read->written = written;
    std::string error;
    ++ledgerReads;
    for (const auto &[path, entry] : infrastructure::local::readAnalysisLedger(pathFromUtf8(root), &error)) {
        const std::optional<DamagedAudio> damaged = damagedAudioFromLedgerField(entry.damagedAudio);
        if (damaged) {
            // The ledger keeps whole ms, cut; the seconds are those ms, so
            // the mark is put exactly where the words say.
            const auto msOf = [](const std::optional<double> &seconds) {
                return seconds ? std::optional<std::int64_t>(static_cast<std::int64_t>(std::floor(*seconds * 1000.0)))
                               : std::nullopt;
            };
            read->said.emplace(path, DamagedAudioLedgerRead::Said{damagedAudioSentence(*damaged),
                                                                  !entry.rekordboxGrid.empty(),
                                                                  !entry.engineGrid.empty(),
                                                                  msOf(damaged->damagedAtSeconds),
                                                                  msOf(damaged->unreadableFromSeconds)});
        }
    }
    // A read that failed (one cut short by a stick pulled, a file the
    // system refused, one not in the format) says nothing and is not kept:
    // kept under the size and time taken before it, it would answer for
    // the same file read well later.
    if (!error.empty()) {
        return nullptr;
    }
    std::shared_ptr<const DamagedAudioLedgerRead> kept = std::move(read);
    waitWhileHeld();
    {
        std::lock_guard<std::mutex> lock(cacheMutex());
        // The stick went away while this was read: what it read is the
        // caller's to drop or show, never kept for the next stick here.
        if (cacheGenerations()[root] == generation) {
            cache().insert_or_assign(root, kept);
        }
    }
    return kept;
}

// The stick at `root` went away: what was read of its ledger is not the
// next stick's at that mount.
void forgetLedger(const std::string &root)
{
    std::lock_guard<std::mutex> lock(cacheMutex());
    cache().erase(root);
    ++cacheGenerations()[root];
}

// What `ledger` says of the track keyed `key` in the library `format`, or
// null: rekordbox's two libraries share the analysis files, so the grid
// recorded for rekordbox; any other format, or none, is not one the ledger
// says anything of.
const DamagedAudioLedgerRead::Said *saidIn(const DamagedAudioLedgerRead *ledger, const std::string &format,
                                           const std::string &key)
{
    if (ledger == nullptr) {
        return nullptr;
    }
    const auto found = ledger->said.find(key);
    if (found == ledger->said.end()) {
        return nullptr;
    }
    const bool held = format == "engine"                               ? found->second.inEngine
                      : format == "rekordbox" || format == "onelibrary" ? found->second.inRekordbox
                                                                        : false;
    return held ? &found->second : nullptr;
}

std::string remarkIn(const DamagedAudioLedgerRead *ledger, const std::string &format, const std::string &key)
{
    const DamagedAudioLedgerRead::Said *said = saidIn(ledger, format, key);
    return said ? said->sentence : std::string();
}

}  // namespace

std::string damagedAudioRemarkOf(const std::string &format, const std::string &libraryPath,
                                 const std::string &filePath)
{
    try {
        const auto [root, key] = rootAndKeyOf(libraryPath, filePath);
        if (root.empty()) {
            return {};
        }
        return remarkIn(ledgerOf(root).get(), format, key);
    } catch (const std::exception &) {
        return {};
    }
}

int damagedAudioLedgerReadsForTesting()
{
    return ledgerReads.load();
}

int damagedAudioLedgerReadsHeldForTesting()
{
    std::lock_guard<std::mutex> lock(readHold().mutex);
    return readHold().waiting;
}

void holdDamagedAudioLedgerReadsForTesting(bool hold)
{
    {
        std::lock_guard<std::mutex> lock(readHold().mutex);
        readHold().held = hold;
    }
    readHold().released.notify_all();
}

DamagedAudioView::DamagedAudioView(QObject *parent) : QObject(parent) {}

void DamagedAudioView::request(const QString &format, const QString &libraryPath, const QString &filePath)
{
    const QString key = format + QLatin1Char('\n') + libraryPath + QLatin1Char('\n') + filePath;
    // Another track's remark is not this one's: gone at once.
    if (key != m_key) {
        m_key = key;
        take({});
    }
    const std::string fmt = format.toStdString();
    const std::string library = libraryPath.toStdString();
    const std::string file = filePath.toStdString();
    m_request.restart(
        key, QString::fromStdString(infrastructure::paths::normalStickRootForCatalogPath(library)),
        [fmt, library, file](application::CancellationToken cancel) {
            return cancel.cancelled() ? std::string() : damagedAudioRemarkOf(fmt, library, file);
        },
        {[this](std::string &&remark) { take(QString::fromStdString(remark)); }, [this](const QString &) { take({}); },
         [] {}});
}

void DamagedAudioView::release()
{
    m_request.cancel();
    m_key.clear();
    take({});
}

void DamagedAudioView::take(const QString &remark)
{
    if (remark == m_remark) {
        return;
    }
    m_remark = remark;
    emit changed();
}

DamagedAudioMarks::DamagedAudioMarks(QObject *parent) : QObject(parent)
{
    // A restored backup or a clone replaced the stick's files: its ledger
    // too, maybe.
    connect(&StickEvents::instance(), &StickEvents::stickContentsChanged, this, &DamagedAudioMarks::refresh);
    connect(&StickEvents::instance(), &StickEvents::stickGone, this, &DamagedAudioMarks::forgetBelow);
}

DamagedAudioMarks::~DamagedAudioMarks() = default;

std::pair<std::shared_ptr<const DamagedAudioLedgerRead>, std::string> DamagedAudioMarks::lookup(
    const QString &libraryPath, const QString &filePath)
{
    try {
        const auto [root, key] = rootAndKeyOf(libraryPath.toStdString(), filePath.toStdString());
        if (root.empty()) {
            return {};
        }
        const auto known = m_known.find(root);
        if (known == m_known.end() || m_stale.contains(root)) {
            check(root);
        }
        return {known == m_known.end() ? nullptr : known->second, key};
    } catch (const std::exception &) {
        return {};
    }
}

QString DamagedAudioMarks::remarkFor(const QString &format, const QString &libraryPath, const QString &filePath)
{
    const auto [read, key] = lookup(libraryPath, filePath);
    return QString::fromStdString(remarkIn(read.get(), format.toStdString(), key));
}

QVariantMap DamagedAudioMarks::marksFor(const QString &format, const QString &libraryPath, const QString &filePath)
{
    const auto [read, key] = lookup(libraryPath, filePath);
    const DamagedAudioLedgerRead::Said *said = saidIn(read.get(), format.toStdString(), key);
    QVariantMap marks;
    marks.insert(QStringLiteral("remark"), said ? QString::fromStdString(said->sentence) : QString());
    marks.insert(QStringLiteral("damagedAtMs"),
                 said && said->damagedAtMs ? static_cast<double>(*said->damagedAtMs) : -1.0);
    marks.insert(QStringLiteral("unreadableFromMs"),
                 said && said->unreadableFromMs ? static_cast<double>(*said->unreadableFromMs) : -1.0);
    return marks;
}

void DamagedAudioMarks::refresh()
{
    // A stick whose read is under way is checked again once it is in: that
    // read may have begun before the save.
    for (const auto &[root, read] : m_known) {
        m_stale.insert(root);
        m_reread.insert(root);
    }
    for (const std::string &root : m_checking) {
        m_stale.insert(root);
        m_reread.insert(root);
    }
    bump();
}

void DamagedAudioMarks::check(const std::string &root)
{
    if (!m_checking.insert(root).second) {
        return;
    }
    m_stale.erase(root);
    const bool reread = m_reread.erase(root) > 0;
    const std::uint64_t generation = m_generation[root];
    auto *watcher = new QFutureWatcher<std::shared_ptr<const DamagedAudioLedgerRead>>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, root, generation] {
        // A stick that could not be read says nothing.
        std::shared_ptr<const DamagedAudioLedgerRead> read = takeResult(*watcher);
        watcher->deleteLater();
        // The stick went away while this read ran: its answer is the old
        // stick's, and the root's check, if any, is another one.
        if (generation != m_generation[root]) {
            return;
        }
        m_checking.erase(root);
        take(root, std::move(read));
        if (m_stale.contains(root)) {
            check(root);
        }
    });
    watcher->setFuture(runRead([root, reread]() -> std::shared_ptr<const DamagedAudioLedgerRead> {
        try {
            return ledgerOf(root, reread);
        } catch (const std::exception &) {
            return nullptr;
        }
    }));
}

void DamagedAudioMarks::take(const std::string &root, std::shared_ptr<const DamagedAudioLedgerRead> read)
{
    const auto known = m_known.find(root);
    // The same as before (the file unchanged, or read again and saying the
    // same): nothing to redraw.
    if (known != m_known.end()
        && (known->second == read
            || (known->second != nullptr && read != nullptr && known->second->said == read->said))) {
        return;
    }
    m_known.insert_or_assign(root, std::move(read));
    bump();
}

void DamagedAudioMarks::forgetBelow(const QString &mountPoint)
{
    const std::string gone = infrastructure::paths::normalStickRoot(mountPoint.toStdString());
    const auto below = [&gone](const std::string &root) {
        return root == gone || root.starts_with(gone + "/") || root.starts_with(gone + "\\");
    };
    std::set<std::string> roots;
    for (const auto &[root, read] : m_known) {
        if (below(root)) {
            roots.insert(root);
        }
    }
    for (const std::string &root : m_checking) {
        if (below(root)) {
            roots.insert(root);
        }
    }
    for (const std::string &root : roots) {
        m_known.erase(root);
        m_stale.erase(root);
        m_reread.erase(root);
        // A read still under way answers for the stick that went; one that
        // hangs no longer holds up a check of the next stick here.
        m_checking.erase(root);
        ++m_generation[root];
        forgetLedger(root);
    }
    if (!roots.empty()) {
        bump();
    }
}

void DamagedAudioMarks::bump()
{
    ++m_revision;
    emit revisionChanged();
}

}  // namespace seabass::gui
