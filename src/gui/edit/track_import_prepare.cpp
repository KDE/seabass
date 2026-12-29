// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/track_import_prepare.hpp"

#include <QCollator>
#include <QFileInfo>
#include <QStorageInfo>
#include <QThread>
#include <QStringList>

#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>

#include "application/path_key.hpp"
#include "application/playlist_name_rule.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/ports/track_metadata_probe.hpp"
#include "application/ports/track_tag_reader.hpp"
#include "domain/sync_planning.hpp"
#include "domain/track_import_plan.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_catalogs.hpp"
#include "gui/unsupported_schema.hpp"
#include "infrastructure/cleanup/audio_file_walk.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/system/thread_priority.hpp"

#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#include "infrastructure/audio/taglib_tag_reader.hpp"
#endif

namespace seabass::gui
{

namespace
{

namespace fs = std::filesystem;
using infrastructure::longPathSafe;

// Whether two files hold the same bytes; false when either cannot be
// read to its end, and on a cancel (the caller asks the token after the
// plan). Two files of a few GB are read piece by piece, so a cancel is
// answered within one piece.
bool sameBytes(const std::string &a, const std::string &b, const application::CancellationToken &cancel)
{
    std::ifstream left(longPathSafe(pathFromUtf8(a)), std::ios::binary);
    std::ifstream right(longPathSafe(pathFromUtf8(b)), std::ios::binary);
    if (!left || !right) {
        return false;
    }
    std::vector<char> one(1 << 16);
    std::vector<char> other(1 << 16);
    while (true) {
        if (cancel.cancelled()) {
            return false;
        }
        left.read(one.data(), static_cast<std::streamsize>(one.size()));
        right.read(other.data(), static_cast<std::streamsize>(other.size()));
        if (left.bad() || right.bad() || left.gcount() != right.gcount()) {
            return false;
        }
        if (!std::equal(one.begin(), one.begin() + left.gcount(), other.begin())) {
            return false;
        }
        if (left.gcount() == 0) {
            return left.eof() && right.eof();
        }
    }
}

// sameBytes() for a whole plan. Every two files of one size are compared,
// and a folder of takes or stems of one length is many of them: each file's
// start is read once and its hash kept, and only two that start alike are
// read against each other. Fifteen hundred files of one size were over a
// million reads before.
class SameBytes
{
public:
    explicit SameBytes(const application::CancellationToken &cancel) : m_cancel(cancel) {}

    bool operator()(const std::string &a, const std::string &b)
    {
        if (m_cancel.cancelled()) {
            return false;
        }
        const std::optional<std::size_t> one = startOf(a);
        const std::optional<std::size_t> other = startOf(b);
        return one && other && *one == *other && sameBytes(a, b, m_cancel);
    }

private:
    // None when the file cannot be read; it is tried again the next time.
    std::optional<std::size_t> startOf(const std::string &file)
    {
        if (const auto known = m_starts.find(file); known != m_starts.end()) {
            return known->second;
        }
        std::ifstream in(longPathSafe(pathFromUtf8(file)), std::ios::binary);
        if (!in) {
            return std::nullopt;
        }
        std::string start(1 << 16, '\0');
        in.read(start.data(), static_cast<std::streamsize>(start.size()));
        if (in.bad()) {
            return std::nullopt;
        }
        start.resize(static_cast<std::size_t>(in.gcount()));
        return m_starts.emplace(file, std::hash<std::string>{}(start)).first->second;
    }

    const application::CancellationToken &m_cancel;
    std::unordered_map<std::string, std::size_t> m_starts;
};

std::uint64_t sizeOf(const fs::path &file)
{
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(longPathSafe(file), ec);
    return ec ? 0 : static_cast<std::uint64_t>(size);
}

// The stick's own spelling of `file`, from its root, for a sentence.
std::string onStick(const std::string &file, const std::string &root)
{
    return file.size() > root.size() && file.compare(0, root.size(), root) == 0
               ? file.substr(root.size() + (file[root.size()] == '/' ? 1 : 0))  // path-ok: a file path below the stick root
               : file;
}

std::string nameOf(const std::string &file)
{
    return pathToUtf8(pathFromUtf8(file).filename());
}

// The key of `file` from `folder` down, or nothing when it is not in it.
std::optional<std::string> keyBelow(const std::string &file, const std::string &folder)
{
    std::string start = application::normalizedPathKey(folder);
    while (!start.empty() && start.back() == '/') {
        start.pop_back();
    }
    start += '/';
    const std::string key = application::normalizedPathKey(file);
    return key.starts_with(start) ? std::optional<std::string>(key.substr(start.size())) : std::nullopt;
}

// An offered file by the path that says where it is (#494): below the
// stick's root when it is on that stick, whatever link it was reached
// through, and by its own place when a link on the stick leads off it.
std::string whereItIs(const std::string &file, const std::string &root)
{
    const auto real = [](const std::string &path) {
        return pathToUtf8(pathFromQString(QFileInfo(pathToQString(pathFromUtf8(path))).canonicalFilePath()));
    };
    const std::string realFile = real(file);
    const std::string realRoot = real(root);
    if (realFile.empty() || realRoot.empty()) {
        return file;
    }
    if (!keyBelow(realFile, realRoot)) {
        return keyBelow(file, root) ? realFile : file;
    }
    const fs::path below = pathFromUtf8(realFile).lexically_relative(pathFromUtf8(realRoot));
    const std::string onStick = pathToUtf8(pathFromUtf8(root) / below);
    return application::normalizedPathKey(onStick) == application::normalizedPathKey(file) ? file : onStick;
}

// Whether `file` is on the stick in a place no music is taken from.
bool isInNoPlaceForMusic(const std::string &file, const std::string &root)
{
    const auto below = keyBelow(file, root);
    return below && domain::isNoPlaceForMusic(*below);
}

// Of a file that some of the stick's libraries list and `lacking` do not:
// which those are, and what brings it there. Sync after rekordbox Export
// adds to Engine what rekordbox has, but for a track that was in both when it
// last ran and that Engine no longer lists; nothing in Seabass adds a track
// to one of the other libraries alone.
std::string onlyInSome(const std::vector<std::string> &lacking, bool rekordboxHasIt)
{
    if (lacking.empty()) {
        return {};
    }
    std::string names;
    for (std::size_t i = 0; i < lacking.size(); ++i) {
        names += (i == 0 ? "" : i + 1 == lacking.size() ? " and " : ", ") + domain::catalogDisplayName(lacking[i]);
    }
    std::string text = ", but not in " + names + ". Nothing was added";
    if (rekordboxHasIt && std::find(lacking.begin(), lacking.end(), "engine") != lacking.end()) {
        text += ". Sync after rekordbox Export adds it to " + domain::catalogDisplayName("engine")
                + ", unless it was taken out there since the last sync";
    }
    return text;
}

std::string whyNot(const domain::ImportPlanEntry &entry, const std::string &root, const std::vector<std::string> &lacking,
                   bool rekordboxHasIt)
{
    using domain::ImportVerdict;
    switch (entry.verdict) {
    case ImportVerdict::AlreadyOnStick:
        return "is on the stick already, as " + onStick(entry.existingPath, root)
               + (entry.inLibrary ? onlyInSome(lacking, rekordboxHasIt) : ", but in no library. " + howToAddFromStick(entry));
    case ImportVerdict::PossibleDuplicate:
        return "may be the track the stick has as " + onStick(entry.existingPath, root);
    case ImportVerdict::OfferedTwice:
        return "is the same file as " + nameOf(entry.existingPath);
    case ImportVerdict::UnsupportedFormat:
        return "is not a format every library on this stick lists";
    case ImportVerdict::Unreadable:
        return "could not be read as audio";
    case ImportVerdict::TooLargeForFilesystem:
        return "is larger than one file may be on this stick";
    case ImportVerdict::DoesNotFit:
        return entry.inPlace ? "is on the stick already, but there is no room for its analysis and its place in the libraries"
                             : "does not fit on the stick";
    case ImportVerdict::Import:
        break;
    }
    return {};
}

}  // namespace

std::uint64_t ImportBar::analysisUnits(std::uint64_t bytes, std::size_t files)
{
    constexpr std::uint64_t MiB = 1024 * 1024;
    return std::max<std::uint64_t>(bytes / MiB * AnalysisUnitsPerMiB + (bytes % MiB) * AnalysisUnitsPerMiB / MiB,
                                   static_cast<std::uint64_t>(files));
}

ImportBar::ImportBar(ImportProgressSink sink)
    : m_sink(std::move(sink))
{
}

void ImportBar::plan(const std::vector<std::pair<ImportProgress::Step, std::uint64_t>> &stretches)
{
    if (!m_stretches.empty()) {
        return;
    }
    m_stretches = stretches;
    m_total = 0;
    for (const auto &[step, units] : m_stretches) {
        m_total += units;
    }
    // A plan of nothing still has an end to reach.
    if (m_total == 0) {
        m_total = 1;
    }
}

std::uint64_t ImportBar::positionOf(const ImportProgress &at) const
{
    std::uint64_t start = 0;
    for (const auto &[step, units] : m_stretches) {
        if (step != at.step) {
            start += units;
            continue;
        }
        // How far into its stretch the step is, as a share.
        double share = 0.0;
        if (step == ImportProgress::Step::Analysis && at.totalBytes > 0) {
            share = static_cast<double>(at.doneBytes) / static_cast<double>(at.totalBytes);
        } else if ((step == ImportProgress::Step::Analysis || step == ImportProgress::Step::Files
                    || step == ImportProgress::Step::Check)
                   && at.total > 0) {
            share = static_cast<double>(at.done) / static_cast<double>(at.total);
        }
        share = std::clamp(share, 0.0, 1.0);
        // The check's stretch: the check itself, then the covers it
        // counts.
        if (step == ImportProgress::Step::Check && at.total > 0) {
            const std::uint64_t fixed = std::min(units, CheckUnits);
            return start + fixed + static_cast<std::uint64_t>(std::floor(share * static_cast<double>(units - fixed)));
        }
        return start + static_cast<std::uint64_t>(std::floor(share * static_cast<double>(units)));
    }
    // A step the plan does not have: where the bar is.
    return m_reached;
}

void ImportBar::report(ImportProgress at)
{
    if (m_total > 0) {
        // Only end() reaches the end: the last file of the analysis done
        // is not yet the work done.
        m_reached = std::max(m_reached, std::min(positionOf(at), m_total - 1));
    }
    at.barDone = m_reached;
    at.barTotal = m_total;
    if (m_sink) {
        m_sink(at);
    }
}

void ImportBar::end(ImportProgress::Step step)
{
    if (m_total == 0) {
        plan({});
    }
    m_reached = m_total;
    ImportProgress at;
    at.step = step;
    at.barDone = m_reached;
    at.barTotal = m_total;
    if (m_sink) {
        m_sink(at);
    }
}

ImportProgressSink ImportBar::sink()
{
    return [this](const ImportProgress &at) { report(at); };
}

std::vector<std::shared_ptr<const ImportAnalysis>> analyseFiles(const std::vector<std::string> &files,
                                                                const ImportAnalyser &analyser, int jobs,
                                                                const application::CancellationToken &cancel,
                                                                const ImportProgressSink &progress,
                                                                std::vector<std::string> *whyNot)
{
    const std::size_t count = files.size();
    std::vector<std::shared_ptr<const ImportAnalysis>> made(count);
    // One slot a file, each written by the one worker that has it.
    std::vector<std::string> why(count);
    std::atomic<std::size_t> next{0};
    std::atomic<std::size_t> done{0};
    std::mutex reporting;
    std::exception_ptr thrown;
    std::atomic<bool> failed{false};
    // Under `reporting`: the files the workers have in hand, and the one
    // last done.
    std::vector<std::string> inHand;
    std::string lastDone;
    // Each file weighs on the bar by its size.
    std::vector<std::uint64_t> sizes(count);
    std::uint64_t totalBytes = 0;
    for (std::size_t i = 0; i < count; ++i) {
        sizes[i] = sizeOf(pathFromUtf8(files[i]));
        totalBytes += sizes[i];
    }
    std::uint64_t doneBytes = 0;
    const auto report = [&](std::size_t doneNow) {
        if (progress) {
            ImportProgress at{ImportProgress::Step::Analysis, doneNow, count, lastDone, inHand};
            at.doneBytes = doneBytes;
            at.totalBytes = totalBytes;
            progress(at);
        }
    };
    const auto work = [&]() {
        for (;;) {
            const std::size_t index = next.fetch_add(1);
            // One that failed fails the run: the rest of the files are
            // not analysed for nothing.
            if (index >= count || cancel.cancelled() || failed.load()) {
                return;
            }
            // The report too: nothing may leave a thread's function.
            try {
                const std::string name = nameOf(files[index]);
                {
                    const std::lock_guard<std::mutex> lock(reporting);
                    inHand.push_back(name);
                    report(done.load());
                }
                made[index] = analyser(files[index], cancel, &why[index]);
                const std::lock_guard<std::mutex> lock(reporting);
                if (const auto at = std::find(inHand.begin(), inHand.end(), name); at != inHand.end()) {
                    inHand.erase(at);
                }
                lastDone = name;
                doneBytes += sizes[index];
                report(done.fetch_add(1) + 1);
            } catch (...) {
                failed.store(true);
                const std::lock_guard<std::mutex> lock(reporting);
                if (!thrown) {
                    thrown = std::current_exception();
                }
                return;
            }
        }
    };
    report(0);
    // Each worker below normal priority (lowerThisThreadPriority()): the
    // copy ahead of the same files, the window and the rest of the
    // computer go first, and the analysis takes every core they leave.
    // One worker too runs on a thread of its own, since the lowering
    // cannot be undone on the caller's.
    const int workers = static_cast<int>(std::min<std::size_t>(std::max(1, jobs), std::max<std::size_t>(count, 1)));
    if (count > 0) {
        std::vector<std::unique_ptr<QThread>> threads;
        for (int w = 0; w < workers; ++w) {
            threads.emplace_back(QThread::create([&work]() {
                infrastructure::system::lowerThisThreadPriority();
                work();
            }));
            threads.back()->start();
        }
        for (const auto &thread : threads) {
            thread->wait();
        }
    }
    if (thrown) {
        std::rethrow_exception(thrown);
    }
    cancel.throwIfCancelled();
    if (whyNot != nullptr) {
        *whyNot = std::move(why);
    }
    return made;
}

namespace
{

// The plan of prepareTrackImport(), on its bar: the stick read, the
// offered files walked and their tags read, planTrackImport() asked.
PlannedImport planOn(const ImportRequest &request, const application::CancellationToken &cancel, ImportBar &bar)
{
    const auto report = [&](ImportProgress::Step step, std::size_t done, std::size_t total, const std::string &file,
                            std::vector<std::string> inHand = {}) {
        bar.report({step, done, total, file, std::move(inHand)});
    };
    report(ImportProgress::Step::Stick, 0, 0, {});
    PlannedImport planned;
    PlannedImport &prepared = planned;
    const std::string libraryPath =
        request.rekordboxPath.isEmpty() ? request.enginePath.toStdString() : request.rekordboxPath.toStdString();
    if (libraryPath.empty()) {
        prepared.refusal = "There is no stick to import onto.";
        return planned;
    }
    const fs::path root = pathFromUtf8(libraryPath).parent_path();
    planned.rootText = pathToGenericUtf8(root);
    const std::string &rootText = planned.rootText;

    // The stick: its libraries, every row of them, every audio file.
    application::NullProgressReporter quiet;
    planned.read = readAllStickCatalogs(libraryPath, quiet, cancel);
    const StickCatalogRead &read = planned.read;
    if (!read.failed.empty()) {
        std::string names;
        for (const std::string &name : read.failed) {
            names += (names.empty() ? "" : ", ") + name;
        }
        prepared.refusal = "This stick has a library that could not be read (" + names
                           + "). A track belongs in every library of a stick, so nothing is imported.";
        return planned;
    }
    // Without a playlist to put them in, the tracks can go in all the same.
    if (!read.enginePlaylistsUnread.empty() && (request.playlist || !request.foundPlaylists.empty())) {
        prepared.refusal = playlistsUnreadRefusal(read);
        return planned;
    }
    const std::vector<std::string> present = read.catalogs.present();
    if (present.empty()) {
        prepared.refusal = "This stick has no library to import tracks into.";
        return planned;
    }

    ImportTarget &target = planned.target;
    target.stickRoot = pathToQString(root);
    target.coverReader = request.coverReader;
    target.analysisPlanned = static_cast<bool>(request.analyser);
    std::set<std::string> formats;
    for (const std::string &format : present) {
        formats.insert(format);
        target.libraries << QString::fromStdString(format);
        const QString path = QString::fromStdString(catalogPathForFormat(libraryPath, format));
        (format == "engine" ? target.enginePath : target.pioneerRoot) = path;
    }

    domain::ImportStick &stick = planned.stick;
    stick.root = rootText;
    for (const auto *catalog : {&read.catalogs.rekordbox, &read.catalogs.engine, &read.catalogs.oneLibrary}) {
        if (*catalog) {
            stick.libraryTracks.insert(stick.libraryTracks.end(), (*catalog)->begin(), (*catalog)->end());
        }
    }
    // Follow: this walk and the one of the offered folders below only
    // read, and nothing they list is deleted.
    for (const auto &file :
         infrastructure::cleanup::walkAudioFiles(rootText, cancel, infrastructure::cleanup::LinkedRoot::Follow).files) {
        stick.files.push_back({file.filePath, file.fileSizeBytes});
    }
    cancel.throwIfCancelled();
    const QStorageInfo storage(target.stickRoot);
    stick.freeBytes = storage.isValid() && storage.bytesAvailable() > 0 ? static_cast<std::uint64_t>(storage.bytesAvailable()) : 0;
    stick.clusterBytes = storage.isValid() && storage.blockSize() > 0 ? static_cast<std::uint64_t>(storage.blockSize()) : 0;
    stick.maxFileBytes = domain::maxFileBytesFor(QString::fromLatin1(storage.fileSystemType()).toLower().toStdString());
    // What the save asks for once the files are copied (#470), and 32 MB for
    // what grows with the tracks.
    std::vector<BackupTarget> libraries;
    if (!target.pioneerRoot.isEmpty()) {
        const std::string pioneer = target.pioneerRoot.toStdString();
        libraries.push_back({pathToUtf8(pathFromUtf8(pioneer) / "rekordbox" / "export.pdb"), {}});
        libraries.push_back({infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), {}});
    }
    if (!target.enginePath.isEmpty()) {
        libraries.push_back({pathToUtf8(pathFromUtf8(target.enginePath.toStdString()) / "Database2" / "m.db"), {}});
    }
    stick.reserveBytes = SaveContext::roomToSave(libraries) + 32ull * 1024 * 1024;
    if (request.roomForTracksForTesting) {
        stick.freeBytes = stick.reserveBytes + *request.roomForTracksForTesting;
    }
    // And for each track, what the save writes beside its audio file.
    stick.sideWrites = domain::importSideWrites(formats, static_cast<bool>(request.analyser),
                                                static_cast<bool>(request.coverReader));
    stick.acceptedExtensions = domain::importableExtensions(formats);

    // What was offered, a folder as its audio files: each by where it is
    // (whereItIs), and beside it by the path it was offered or walked by.
    std::vector<std::string> sources;
    std::vector<std::string> asOffered;
    for (const std::string &offered : request.offered) {
        std::error_code ec;
        if (fs::is_directory(longPathSafe(pathFromUtf8(offered)), ec)) {
            auto walked =
                infrastructure::cleanup::walkAudioFiles(offered, cancel, infrastructure::cleanup::LinkedRoot::Follow).files;
            // As a file manager lists a folder: by name without regard
            // to case, "2" before "10", each level of folders on its own.
            QCollator collator;
            collator.setNumericMode(true);
            collator.setCaseSensitivity(Qt::CaseInsensitive);
            std::vector<std::pair<QStringList, std::string>> keyed;
            for (const auto &file : walked) {
                keyed.emplace_back(QString::fromStdString(file.filePath).split(QLatin1Char('/')), file.filePath);  // path-ok: a file path, sorted folder by folder
            }
            std::stable_sort(keyed.begin(), keyed.end(), [&](const auto &a, const auto &b) {
                const qsizetype shared = std::min(a.first.size(), b.first.size());
                for (qsizetype i = 0; i < shared; ++i) {
                    if (const int order = collator.compare(a.first[i], b.first[i]); order != 0) {
                        return order < 0;
                    }
                }
                return a.first.size() < b.first.size() || (a.first.size() == b.first.size() && a.second < b.second);
            });
            for (size_t i = 0; i < walked.size(); ++i) {
                walked[i].filePath = keyed[i].second;
            }
            // The whole stick, or a folder with a bin in it: what is in the
            // bin or among the undo copies was not meant, and is not listed
            // as refused either. Offered by itself, such a folder is.
            const bool meant = isInNoPlaceForMusic(whereItIs(offered, rootText) + "/x", rootText);
            for (const auto &file : walked) {
                std::string source = whereItIs(file.filePath, rootText);
                if (meant || !isInNoPlaceForMusic(source, rootText)) {
                    sources.push_back(std::move(source));
                    asOffered.push_back(file.filePath);
                }
            }
        } else {
            sources.push_back(whereItIs(offered, rootText));
            asOffered.push_back(offered);
        }
    }
    // What the person took out of the batch is not offered again.
    for (std::size_t i = sources.size(); i-- > 0;) {
        if (request.leftOutByPerson.count(sources[i]) > 0) {
            sources.erase(sources.begin() + static_cast<std::ptrdiff_t>(i));
            asOffered.erase(asOffered.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }

    // The work is known now: the bar's plan. The analysis is planned for
    // every file offered that has none from before; the ones that are not
    // staged are not analysed, and the files that are move the bar the
    // further each.
    std::uint64_t offeredBytes = 0;
    for (const std::string &source : sources) {
        if (request.analysedBefore.count(source) == 0) {
            offeredBytes += sizeOf(pathFromUtf8(source));
        }
    }
    std::vector<std::pair<ImportProgress::Step, std::uint64_t>> stretches{
        {ImportProgress::Step::Stick, ImportBar::StickUnits},
        {ImportProgress::Step::Files, ImportBar::UnitsPerFileRead * sources.size()},
        {ImportProgress::Step::Check,
         ImportBar::CheckUnits + (request.coverReader ? ImportBar::UnitsPerCoverRead * sources.size() : 0)}};
    if (request.analyser) {
        stretches.emplace_back(ImportProgress::Step::Analysis, ImportBar::analysisUnits(offeredBytes, sources.size()));
    }
    bar.plan(stretches);

#ifdef SEABASS_HAVE_TAGLIB
    infrastructure::audio::TagLibMetadataProbe probe;
    infrastructure::audio::TagLibTagReader tags;
#else
    application::NullTrackMetadataProbe probe;
    application::NullTrackTagReader tags;
#endif
    std::vector<domain::ImportFile> files;
    for (const std::string &source : sources) {
        cancel.throwIfCancelled();
        report(ImportProgress::Step::Files, files.size(), sources.size(), nameOf(source), {nameOf(source)});
        domain::ImportFile file;
        file.file.format = "disk";
        file.file.sourceId = source;
        file.file.filePath = source;
        file.file.filename = nameOf(source);
        file.file.fileSizeBytes = sizeOf(pathFromUtf8(source));
        if (const auto metadata = probe.read(source)) {
            file.readable = true;
            file.file.title = metadata->title;
            file.file.artist = metadata->artist;
            file.file.album = metadata->album;
            file.file.durationSeconds = metadata->durationSeconds;
        }
        files.push_back(std::move(file));
    }

    report(ImportProgress::Step::Check, 0, 0, {});
    domain::ImportPlanTools tools;
    tools.pathKey = [](const std::string &path) { return application::normalizedPathKey(path); };
    SameBytes sameBytesOf(cancel);
    tools.sameBytes = [&sameBytesOf](const std::string &a, const std::string &b) { return sameBytesOf(a, b); };
    tools.composed = [](const std::string &path) { return application::composedPathSpelling(path); };
    domain::ImportChoices choices;
    choices.importAnyway = request.importAnyway;
    planned.plan = planTrackImport(files, stick, tools, choices);
    cancel.throwIfCancelled();
    // One entry per file, in the order offered: a file by where it is, and
    // by the path it came by (a link onto the stick is re-spelled).
    for (std::size_t i = 0; i < planned.plan.entries.size(); ++i) {
        planned.entryOf.emplace(planned.plan.entries[i].offered.file.filePath, i);
        if (i < asOffered.size()) {
            planned.entryOf.emplace(asOffered[i], i);
        }
    }
    return planned;
}

// prepareTrackImport()'s work, on its bar.
PreparedImport prepareTrackImportOn(const ImportRequest &request, const application::CancellationToken &cancel,
                                    ImportBar &bar)
{
    PlannedImport planned = planOn(request, cancel, bar);
    PreparedImport prepared;
    if (!planned.refusal.empty()) {
        prepared.refusal = std::move(planned.refusal);
        return prepared;
    }
    const StickCatalogRead &read = planned.read;
    const ImportTarget &target = planned.target;
    const std::string &rootText = planned.rootText;
    const domain::ImportStick &stick = planned.stick;
    const domain::ImportPlan &plan = planned.plan;
#ifdef SEABASS_HAVE_TAGLIB
    infrastructure::audio::TagLibMetadataProbe probe;
    infrastructure::audio::TagLibTagReader tags;
#else
    application::NullTrackMetadataProbe probe;
    application::NullTrackTagReader tags;
#endif

    // What each library says of a file the stick has, for the files
    // offered that are on it already.
    struct Listed
    {
        OnStickTrack track;
        std::map<std::string, std::set<std::string>> playlistsIn;  // by library
    };
    std::map<std::string, Listed> listed;
    const std::pair<const char *, const std::optional<std::vector<domain::Track>> *> byLibrary[] = {
        {"rekordbox", &read.catalogs.rekordbox}, {"onelibrary", &read.catalogs.oneLibrary}, {"engine", &read.catalogs.engine}};
    for (const auto &[library, catalog] : byLibrary) {
        if (!*catalog) {
            continue;
        }
        for (const domain::Track &row : **catalog) {
            Listed &known = listed[application::normalizedPathKey(row.filePath)];
            if (!known.track.listedIn.contains(QLatin1String(library))) {
                known.track.listedIn << QLatin1String(library);
            } else if (!known.track.severalRowsIn.contains(QLatin1String(library))) {
                known.track.severalRowsIn << QLatin1String(library);
            }
            if (known.track.title.isEmpty()) {
                known.track.title = QString::fromStdString(row.title);
            }
            for (const auto &membership : row.playlists) {
                known.playlistsIn[library].insert(membership.name);
            }
        }
    }
    const OnStickLookup onStick = [&](const std::string &file, const std::string &playlist) {
        const auto known = listed.find(application::normalizedPathKey(file));
        if (known == listed.end()) {
            return OnStickTrack{};
        }
        OnStickTrack track = known->second.track;
        // By the name, its accent stored either way (#512): a library
        // may spell the playlist its own way.
        const std::string wanted = application::playlistNameKey(playlist);
        for (const auto &[library, playlists] : known->second.playlistsIn) {
            if (std::any_of(playlists.begin(), playlists.end(),
                            [&](const std::string &name) { return application::playlistNameKey(name) == wanted; })) {
                track.inPlaylist << QString::fromStdString(library);
            }
        }
        return track;
    };

    // A playlist made new is not made beside another that reads the same:
    // Browse's New Playlist refuses that name too (#324).
    // Nor beside one whose name is the same with its accents stored
    // another way (#512); one that differs only in capitals is made, and
    // the result says so.
    std::string lookAlikeNote;
    if (request.playlist && request.playlist->create && !request.playlist->titles.empty()) {
        const PlaylistTitlesWhereabouts titled =
            playlistWhereaboutsByTitles(target.pioneerRoot, target.enginePath, request.playlist->titles);
        if (const std::string same = sameNameWords(titled, "Choose another name for the new playlist."); !same.empty()) {
            prepared.refusal = same;
            return prepared;
        }
        lookAlikeNote = capitalsOnlyWords(titled, "\"" + request.playlist->path
                                                      + "\" is made beside it when you Save. If you meant that one, "
                                                        "discard this import and import into that one.");
        const QStringList &shared = titled.spellingShared;
        if (!shared.isEmpty()) {
            std::string in;
            for (const QString &library : shared) {
                in += (in.empty() ? "" : ", ") + domain::catalogDisplayName(library.toStdString());
            }
            prepared.refusal = "There is already a playlist or folder that reads \"" + request.playlist->path + "\" (in " + in
                               + "). Choose another name.";
            return prepared;
        }
    }
    // Each copy offered twice under the source that carries it.
    {
        std::map<std::string, std::string> earlier;
        for (const domain::ImportPlanEntry &entry : plan.entries) {
            if (entry.verdict == domain::ImportVerdict::OfferedTwice && !entry.existingPath.empty()) {
                earlier[entry.offered.file.filePath] = entry.existingPath;
            }
        }
        for (const auto &[copy, first] : earlier) {
            std::string carrier = first;
            for (std::size_t hops = 0; hops < earlier.size() && earlier.count(carrier) > 0; ++hops) {
                carrier = earlier.at(carrier);
            }
            prepared.copiesOf[carrier].push_back(copy);
        }
    }
    // The stick's playlist trees, read once for every playlist found in
    // the folders (#461), on the bar as the check and with Cancel after.
    std::optional<PlaylistTreesRead> trees;
    if (!request.foundPlaylists.empty()) {
        bar.report({ImportProgress::Step::Check, 0, 0, {}, {}});
        cancel.throwIfCancelled();
        trees = readPlaylistTrees(target.pioneerRoot, target.enginePath);
        cancel.throwIfCancelled();
    }
    prepared.staged = stageTrackImport(plan, target, tags, probe, request.date, request.playlist, onStick,
                                       request.foundPlaylists, trees ? &*trees : nullptr);
    if (!prepared.staged.refusal.empty()) {
        prepared.refusal = prepared.staged.refusal;
        return prepared;
    }
    if (!lookAlikeNote.empty() && !prepared.staged.createdIn.isEmpty()) {
        prepared.staged.note = prepared.staged.note.empty() ? lookAlikeNote : lookAlikeNote + " " + prepared.staged.note;
    }
    std::map<std::string, LeftOut> leftOut;
    for (const LeftOut &left : prepared.staged.leftOut) {
        leftOut[left.sourceFile] = left;
    }
    for (const domain::ImportPlanEntry &entry : plan.entries) {
        const std::string &source = entry.offered.file.filePath;
        const auto left = leftOut.find(source);
        if (entry.verdict == domain::ImportVerdict::AlreadyOnStick
            && (left != leftOut.end()
                || std::find(prepared.staged.addedToPlaylist.begin(), prepared.staged.addedToPlaylist.end(), source)
                       != prepared.staged.addedToPlaylist.end())) {
            // Staged into the playlist, or left out of it with a reason
            // of its own.
            if (left != leftOut.end()) {
                prepared.notImported.push_back(left->second);
            }
        } else if (entry.verdict != domain::ImportVerdict::Import) {
            // Nothing to do only when every library of the stick lists
            // it, as the staging asks of a file for a playlist: one that
            // only some list is not where an import would have put it.
            bool everywhere = entry.verdict == domain::ImportVerdict::AlreadyOnStick && entry.inLibrary;
            std::vector<std::string> lacking;
            bool rekordboxHasIt = false;
            if (everywhere) {
                const auto known = listed.find(application::normalizedPathKey(entry.existingPath));
                everywhere = known != listed.end();
                if (everywhere) {
                    for (const QString &library : target.libraries) {
                        if (!known->second.track.listedIn.contains(library)) {
                            lacking.push_back(library.toStdString());
                        }
                    }
                    rekordboxHasIt = known->second.track.listedIn.contains(QLatin1String("rekordbox"));
                    everywhere = lacking.empty();
                }
            }
            const bool noRoom = entry.verdict == domain::ImportVerdict::DoesNotFit;
            if (noRoom && request.leftOutForRoom.count(source) > 0) {
                // Let go for want of room before, and said then.
                continue;
            }
            prepared.notImported.push_back({source, whyNot(entry, rootText, lacking, rekordboxHasIt), everywhere, false, noRoom, entry.costBytes});
            if (entry.verdict == domain::ImportVerdict::PossibleDuplicate) {
                prepared.possibleDuplicates.push_back(source);
            }
        } else if (left != leftOut.end()) {
            prepared.notImported.push_back(left->second);
        } else {
            prepared.bytesToCopy += entry.inPlace ? 0 : entry.offered.file.fileSizeBytes;
            prepared.inPlace += entry.inPlace ? 1 : 0;
        }
    }
    // Not every file fits: counted, and unless the person said to import
    // what fits, asked before anything is copied, analysed or staged.
    // Counted of what was just offered: the batch that waits was asked
    // about when it was offered, and so were the files let go then.
    ImportNoRoom noRoom;
    for (const domain::ImportPlanEntry &entry : plan.entries) {
        const std::string &source = entry.offered.file.filePath;
        if (entry.verdict == domain::ImportVerdict::DoesNotFit && request.leftOutForRoom.count(source) == 0) {
            ++noRoom.left;
            noRoom.needBytes += entry.costBytes;
            noRoom.leftFiles.push_back(source);
        } else if (entry.verdict == domain::ImportVerdict::Import && request.waiting.count(source) == 0) {
            ++noRoom.fit;
        }
    }
    if (noRoom.left > 0) {
        noRoom.onStick = static_cast<int>(
            std::count_if(prepared.staged.addedToPlaylist.begin(), prepared.staged.addedToPlaylist.end(),
                          [&](const std::string &source) { return request.waiting.count(source) == 0; }));
        noRoom.roomLeftBytes = plan.roomLeftBytes;
        noRoom.reserveBytes = stick.reserveBytes;
        noRoom.anythingFits = noRoom.fit > 0 || noRoom.onStick > 0;
        prepared.noRoom = noRoom;
        if (!request.importWhatFits) {
            prepared.ask = true;
            prepared.staged = {};
            prepared.notImported.clear();
            prepared.possibleDuplicates.clear();
            prepared.bytesToCopy = 0;
            prepared.inPlace = 0;
            return prepared;
        }
    }
    if (request.onPlanned) {
        std::vector<infrastructure::track_import::CopyAheadFile> planned;
        for (const auto &change : prepared.staged.changes) {
            const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change);
            if (import && !import->stickSource() && !import->inPlace()) {
                planned.push_back({pathFromUtf8(import->sourceFile()), pathFromUtf8(import->destinationFile())});
            }
        }
        if (!planned.empty()) {
            request.onPlanned(std::move(planned));
        }
    }
    // Each staged track's cover, small, for its row in the track list
    // until Save (which reads it again, at its own sizes, for the rows).
    if (request.coverReader) {
        std::vector<std::shared_ptr<ImportTrackChange>> withCover;
        for (const auto &change : prepared.staged.changes) {
            const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change);
            if (import && import->withCover()) {
                withCover.push_back(import);
            }
        }
        // On the bar, as the check's last stretch: a cover a track.
        for (std::size_t i = 0; i < withCover.size(); ++i) {
            cancel.throwIfCancelled();
            const auto &import = withCover[i];
            bar.report({ImportProgress::Step::Check, i, withCover.size(), nameOf(import->sourceFile()),
                        {nameOf(import->sourceFile())}});
            if (const std::optional<CoverPictures> pictures = request.coverReader(import->sourceFile());
                pictures && !pictures->small.empty()) {
                prepared.covers.emplace(import->id(), pictures->small);
            }
        }
        if (!withCover.empty()) {
            bar.report({ImportProgress::Step::Check, withCover.size(), withCover.size(), {}, {}});
        }
    }
    if (request.analyser) {
        std::vector<std::shared_ptr<ImportTrackChange>> imports;
        for (const auto &change : prepared.staged.changes) {
            if (auto import = std::dynamic_pointer_cast<ImportTrackChange>(change)) {
                imports.push_back(std::move(import));
            }
        }
        // prepared.staged.staged names their source files, in the same
        // order.
        const std::size_t count = std::min(imports.size(), prepared.staged.staged.size());
        const std::vector<std::string> files(prepared.staged.staged.begin(),
                                             prepared.staged.staged.begin() + static_cast<std::ptrdiff_t>(count));
        // An analysis made before is taken as it is, and so is a reason
        // given before; the rest are analysed.
        std::vector<std::shared_ptr<const ImportAnalysis>> made(count);
        std::vector<std::string> whyNot(count);
        std::vector<std::string> toAnalyse;
        std::vector<std::size_t> analysing;
        for (std::size_t i = 0; i < count; ++i) {
            if (const auto before = request.analysedBefore.find(files[i]);
                before != request.analysedBefore.end() && before->second) {
                made[i] = before->second;
            } else if (const auto reason = request.notAnalysedBefore.find(files[i]);
                       reason != request.notAnalysedBefore.end()) {
                whyNot[i] = reason->second;
            } else {
                toAnalyse.push_back(files[i]);
                analysing.push_back(i);
            }
        }
        std::vector<std::string> why;
        std::vector<std::shared_ptr<const ImportAnalysis>> fresh =
            analyseFiles(toAnalyse, request.analyser, request.analysisJobs, cancel, bar.sink(), &why);
        for (std::size_t k = 0; k < analysing.size(); ++k) {
            made[analysing[k]] = std::move(fresh[k]);
            whyNot[analysing[k]] = std::move(why[k]);
        }
        for (std::size_t i = 0; i < count; ++i) {
            // An analysis that says of no file is of a file that changed
            // while it was read: the save would leave it out, so it counts
            // as none, and the track is named.
            if (made[i] && !made[i]->provenance) {
                made[i].reset();
                whyNot[i] = NotAnalysedWhy::FileChanged;
            }
            if (made[i]) {
                ++prepared.analysed;
                prepared.withGrid += made[i]->beats.empty() ? 0 : 1;
                if (made[i]->followsTempo && !made[i]->beats.empty()) {
                    prepared.followedGrids.push_back(nameOf(prepared.staged.staged[i]));
                }
                if (made[i]->beats.empty()) {
                    imports[i]->setNotAnalysed(NotAnalysedWhy::NoBeat);
                }
                imports[i]->setAnalysis(std::move(made[i]));
            } else {
                imports[i]->setNotAnalysed(whyNot[i].empty() ? std::string(NotAnalysedWhy::NotAnalysed) : whyNot[i]);
            }
        }
    }
    return prepared;
}

}  // namespace

PlannedImport planTrackImportFor(const ImportRequest &request, const application::CancellationToken &cancel,
                                 const ImportProgressSink &progress)
{
    ImportBar bar(progress);
    PlannedImport planned = planOn(request, cancel, bar);
    bar.end(ImportProgress::Step::Check);
    return planned;
}

std::string playlistsUnreadRefusal(const StickCatalogRead &read)
{
    if (read.enginePlaylistsUnread.empty()) {
        return {};
    }
    return enginePlaylistsUnreadMessage(read.enginePlaylistsUnread,
                                        QStringLiteral("which tracks its playlists have already is not known and nothing was "
                                                       "imported"))
        .toStdString();
}

PreparedImport prepareTrackImport(const ImportRequest &request, const application::CancellationToken &cancel,
                                  const ImportProgressSink &progress)
{
    // One bar from the offer to what is staged.
    ImportBar bar(progress);
    PreparedImport prepared = prepareTrackImportOn(request, cancel, bar);
    // Refused or staged, the work is done: the bar at its end, as the
    // step it ended in.
    bar.end(request.analyser && !prepared.staged.staged.empty() ? ImportProgress::Step::Analysis
                                                               : ImportProgress::Step::Check);
    return prepared;
}

}  // namespace seabass::gui
