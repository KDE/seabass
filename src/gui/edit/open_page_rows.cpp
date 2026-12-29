// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/open_page_rows.hpp"

#include <QCoreApplication>
#include <QMetaObject>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <utility>

#include "application/path_key.hpp"
#include "application/prefetch_registry.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/running_reads.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;
using infrastructure::StickCatalogStamps;
using infrastructure::StickDatabaseStamp;

namespace
{

struct Libraries
{
    std::string rekordbox;
    std::string engine;

    bool any() const { return !rekordbox.empty() || !engine.empty(); }
    bool operator==(const Libraries &) const = default;
};

Libraries librariesOn(const std::string &root)
{
    const auto at = [&root](const char *name) {
        std::error_code ec;
        const fs::path folder = pathFromUtf8(root) / name;
        return fs::is_directory(folder, ec) ? pathToUtf8(folder) : std::string();
    };
    return {at("PIONEER"), at("Engine Library")};
}

bool fileChanged(const StickDatabaseStamp::File &was, const StickDatabaseStamp::File &is)
{
    if (!was.looked || !is.looked) {
        return false;  // nobody can tell
    }
    if (was.present != is.present || was.size != is.size || (was.headRead && is.headRead && was.head != is.head)) {
        return true;
    }
    if (was.headRead && is.headRead && is.head.starts_with("whole:")) {
        return false;  // all of its content is the same (stampCatalog())
    }
    // FAT keeps its times in steps of two seconds, and one that Seabass wrote
    // itself may have been finer until the stick was unplugged.
    const auto apart = was.modified < is.modified ? is.modified - was.modified : was.modified - is.modified;
    return is.present && apart > std::chrono::seconds(2);
}

// Nothing when it was stopped: a whole database may have to be read.
std::optional<bool> databasesChanged(const StickCatalogStamps &before, const Libraries &libraries,
                                     const application::CancellationToken &stop)
{
    StickCatalogStamps now;
    for (const fs::path &file : infrastructure::stickCatalogFiles(libraries.rekordbox, libraries.engine)) {
        const auto was = before.find(pathToUtf8(file));
        now.emplace(pathToUtf8(file), infrastructure::stampCatalog(file, was == before.end() ? nullptr : &was->second, stop));
        if (stop.cancelled()) {
            return std::nullopt;
        }
    }
    for (const auto &[path, was] : before) {
        now.try_emplace(path);  // gone: a stamp of nothing
    }
    return std::any_of(now.begin(), now.end(), [&before](const auto &entry) {
        const auto found = before.find(entry.first);
        const StickDatabaseStamp was = found == before.end() ? StickDatabaseStamp{} : found->second;
        const StickDatabaseStamp &is = entry.second;
        return fileChanged(was.db, is.db) || fileChanged(was.wal, is.wal) || fileChanged(was.journal, is.journal);
    });
}

// Whether the stick was changed since `before`; nothing when it was stopped.
std::optional<bool> changedSince(const StickCatalogStamps &before, const std::string &root,
                                 const application::CancellationToken &stop)
{
    const Libraries libraries = librariesOn(root);
    if (!libraries.any()) {
        return false;  // gone again, or formatted: the page hears of that another way
    }
    std::optional<bool> changed = databasesChanged(before, libraries, stop);
    if (changed == false) {
        changed = LibraryCatalogCache::instance().analysisFilesChangedWhileAway(root, stop);
    }
    // What a stick that is being pulled says is no change.
    if (stop.cancelled() || !(librariesOn(root) == libraries)) {
        return std::nullopt;
    }
    return changed;
}

}  // namespace

OpenPageRows::OpenPageRows(QObject *parent) : QObject(parent)
{
    RunningReads::instance().onShutdown(this, [this] {
        for (Rows &rows : m_rows) {
            rows.gone.cancel();
        }
    });
}

OpenPageRows::~OpenPageRows()
{
    RunningReads::instance().removeShutdownHook(this);
    for (Rows &rows : m_rows) {
        rows.gone.cancel();
    }
    application::PrefetchRegistry::instance().forgetOwner(this);
}

void OpenPageRows::note(const std::vector<Page> &pages)
{
    std::vector<Rows> now;
    bool anyNew = false;
    bool ageChanged = false;
    for (const Page &page : pages) {
        const auto noted = std::find_if(m_rows.begin(), m_rows.end(), [&page](const Rows &rows) {
            return rows.page == page.page && rows.root == page.root;
        });
        if (noted != m_rows.end()) {
            now.push_back(std::move(*noted));
            m_rows.erase(noted);
            continue;
        }
        Rows rows;
        rows.page = page.page;
        rows.root = page.root;
        rows.libraryId = page.libraryId;
        const auto below = std::find_if(now.rbegin(), now.rend(), [&page](const Rows &under) {
            return page.showsReadBelow && under.page != page.page && under.root == page.root;
        });
        if (below != now.rend()) {
            rows.readAs = below->readAs;
            rows.away = below->away;
            rows.readsAtReturn = below->readsAtReturn;
            rows.age = below->age;
            want(rows, below->wanted);
            ageChanged = ageChanged || rows.age != Age::Fresh;
        } else {
            want(rows, Wanted::Stamp);
        }
        now.push_back(std::move(rows));
        anyNew = true;
    }
    for (Rows &closed : m_rows) {
        closed.gone.cancel();
        // The page may still be open, on another stick.
        ageChanged = ageChanged || closed.age != Age::Fresh;
    }
    m_rows = std::move(now);
    if (anyNew) {
        ask();
    }
    if (ageChanged) {
        emit changed();
    }
}

bool OpenPageRows::grow(Rows &rows, Age age)
{
    if (rows.age >= age) {
        return false;
    }
    rows.age = age;
    return true;
}

void OpenPageRows::want(Rows &rows, Wanted wanted)
{
    rows.wanted = wanted;
    rows.turn = ++m_turn;
}

void OpenPageRows::stickGone(const QString &libraryId)
{
    for (Rows &rows : m_rows) {
        if (rows.libraryId == libraryId) {
            rows.gone.cancel();
            rows.away = true;
            rows.readsAtReturn = false;
            want(rows, Wanted::Nothing);
        }
    }
}

void OpenPageRows::stickBack(const QString &libraryId, const QString &mountPoint)
{
    bool any = false;
    bool aged = false;
    for (Rows &rows : m_rows) {
        if (rows.libraryId != libraryId || !rows.away
            || !application::samePath(rows.root.toStdString(), mountPoint.toStdString())) {
            continue;
        }
        rows.away = false;
        rows.gone = application::CancellationToken();
        if (rows.readAs || std::exchange(rows.readsAtReturn, false)) {
            want(rows, rows.readAs ? Wanted::Compare : Wanted::Stamp);
            any = true;
        } else {
            // It went before it was stamped.
            aged = grow(rows, Age::MayBeOld) || aged;
        }
    }
    if (any) {
        ask();
    }
    if (aged) {
        emit changed();
    }
}

void OpenPageRows::written(const QString &libraryId)
{
    bool any = false;
    bool aged = false;
    for (Rows &rows : m_rows) {
        // A write that a pull cut off ends while the stick is away: what it
        // left there is compared like anything else.
        if (rows.libraryId == libraryId && !rows.away) {
            // Back, and written to before it was compared: that would find
            // Seabass's own write now, whether or not a player's is there too.
            aged = (rows.wanted == Wanted::Compare && grow(rows, Age::MayBeOld)) || aged;
            // The stamp from before the write is no longer the stick's.
            rows.readAs.reset();
            want(rows, Wanted::Stamp);
            any = true;
        }
    }
    if (any) {
        ask();
    }
    if (aged) {
        emit changed();
    }
}

void OpenPageRows::readAgain(const QObject *page)
{
    bool wasOld = false;
    bool any = false;
    for (Rows &rows : m_rows) {
        if (rows.page == page) {
            wasOld = std::exchange(rows.age, Age::Fresh) != Age::Fresh || wasOld;
            rows.readAs.reset();
            if (rows.away) {
                // What it reads of a stick that is not there is nothing old.
                rows.readsAtReturn = true;
            } else {
                want(rows, Wanted::Stamp);
                any = true;
            }
        }
    }
    if (any) {
        ask();
    }
    if (wasOld) {
        emit changed();
    }
}

OpenPageRows::Age OpenPageRows::ageOf(const QObject *page) const
{
    Age age = Age::Fresh;
    for (const Rows &rows : m_rows) {
        if (page && rows.page == page) {
            age = std::max(age, rows.age);
        }
    }
    return age;
}

bool OpenPageRows::isOld(const QObject *page) const
{
    return ageOf(page) == Age::Old;
}

bool OpenPageRows::mayBeOld(const QObject *page) const
{
    return ageOf(page) == Age::MayBeOld;
}

bool OpenPageRows::idle() const
{
    return !m_ask.asking()
        && std::none_of(m_rows.begin(), m_rows.end(), [](const Rows &rows) { return rows.wanted != Wanted::Nothing; });
}

void OpenPageRows::ask()
{
    struct Job
    {
        std::uint64_t turn = 0;
        std::string root;
        std::optional<StickCatalogStamps> before;  // set: compare with it
        application::CancellationToken gone;
    };
    // All that is open, as only the newest ask is kept.
    std::vector<Job> jobs;
    for (const Rows &rows : m_rows) {
        if (rows.wanted != Wanted::Nothing) {
            jobs.push_back({rows.turn, rows.root.toStdString(),
                            rows.wanted == Wanted::Compare ? rows.readAs : std::nullopt, rows.gone});
        }
    }
    if (jobs.empty()) {
        return;
    }
    // Called on the thread a write ends on, and perhaps once this is gone: on
    // the GUI thread, where it goes, it is known whether it has.
    const std::function<void()> again = [there = std::weak_ptr<OpenPageRows *>(m_there)] {
        if (QCoreApplication *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(app, [there] {
                if (const auto rows = there.lock()) {
                    (*rows)->ask();
                }
            }, Qt::QueuedConnection);
        }
    };
    m_ask.ask([jobs = std::move(jobs), again, owner = static_cast<const void *>(this)] {
        std::vector<Answer> answers;
        // The end of the process waits for it, as for any read.
        if (!RunningReads::instance().enterUnlessEnding()) {
            return answers;
        }
        const std::unique_ptr<RunningReads, void (*)(RunningReads *)> counted(&RunningReads::instance(),
                                                                              [](RunningReads *reads) { reads->leave(); });
        std::map<std::string, StickCatalogStamps> stamped;  // two pages on one stick
        for (const Job &job : jobs) {
            if (job.gone.cancelled()) {
                continue;
            }
            Answer answer;
            answer.turn = job.turn;
            const application::CancellationToken yield;
            application::PrefetchRegistry::Ticket ticket = application::PrefetchRegistry::instance().begin(
                job.root, yield, owner, "open-page-rows:" + job.root, again);
            if (ticket.admitted()) {
                ticket.workingHere();
                const application::CancellationToken stop = application::CancellationToken::either(job.gone, yield);
                if (job.before) {
                    const std::optional<bool> isChanged = changedSince(*job.before, job.root, stop);
                    answer.done = isChanged.has_value();
                    answer.isChanged = isChanged.value_or(false);
                } else if (const auto taken = stamped.find(job.root); taken != stamped.end()) {
                    answer.done = true;
                    answer.stamps = taken->second;
                } else {
                    const Libraries libraries = librariesOn(job.root);
                    if (libraries.any()) {
                        answer.stamps = infrastructure::stampStickCatalogs(libraries.rekordbox, libraries.engine, {}, stop);
                    }
                    answer.done = !stop.cancelled();
                    if (!answer.done || !(librariesOn(job.root) == libraries)) {
                        answer.stamps.reset();  // of a stick that was going
                    } else if (answer.stamps) {
                        stamped.emplace(job.root, *answer.stamps);
                    }
                }
            }
            answers.push_back(std::move(answer));
        }
        return answers;
    });
}

void OpenPageRows::onAnswers(std::vector<Answer> &&answers)
{
    bool anyOld = false;
    for (Answer &answer : answers) {
        const auto rows = std::find_if(m_rows.begin(), m_rows.end(), [&answer](const Rows &r) {
            return r.wanted != Wanted::Nothing && r.turn == answer.turn;
        });
        if (rows == m_rows.end() || !answer.done) {
            continue;
        }
        if (rows->wanted == Wanted::Stamp) {
            rows->readAs = std::move(answer.stamps);
        } else if (answer.isChanged) {
            anyOld = grow(*rows, Age::Old) || anyOld;
        }
        rows->wanted = Wanted::Nothing;
    }
    if (anyOld) {
        emit changed();
    }
}

}  // namespace seabass::gui
