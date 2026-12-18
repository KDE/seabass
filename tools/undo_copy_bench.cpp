// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Times the undo copy of an Analyse again save: what it declares, what it
// copies, and where the time goes.
//
// A save of Analyse again stages one ReanalyseTrackChange per track, and
// before the first of them writes anything, the save loop copies every file
// they declare into the stick's undo record (SaveContext::backupAllNow()).
// This builds a stick from tests/fixtures/anonymized_library (rekordbox 7's
// export of 1161 tracks, with its analysis files and OneLibrary, and an
// Engine library), stages N real ReanalyseTrackChanges on it, and runs
// exactly the save loop's undo copy: the declarations, the count, the copy.
//
// The stick is a folder on the local disk. A real stick is slower by a
// factor the folder cannot show, so the figures that decide are counted, not
// timed: the files and bytes read, the bytes written into the record, the
// flushes. The projection at the end prices them at what RV2 measured
// (docs/write-path-performance.md and the stick performance card: 34 MB/s
// read, 3.5 MB/s written, 716 small files opened a second).
//
//   undo_copy_bench <work-dir> <tracks> [options]
//     --second       the tracks were analysed again before: their kept
//                    originals (Seabass/rekordbox-analysis, engine-analysis)
//                    and the analysis ledger are on the stick
//     --mdb-mb N     m.db grown to about N MB with album art, the way a
//                    stick whose library has covers holds it
//     --anlz-kb N    each track's .EXT and .2EX grown by N kB of waveform:
//                    the fixture's analysis files had their waveforms taken
//                    out, and rekordbox's own come to about 250 kB a track
//                    (PWV3 to PWV7 of a five minute track)
//     --reuse        keep a stick made by an earlier run in <work-dir>
//
// <work-dir> must be on a disk, never /tmp (RAM). Nothing outside it is
// written. Never point it at a real stick.

#include <QString>

#include <functional>

#include <fcntl.h>
#include <unistd.h>
#include <zlib.h>

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/reanalyse_track_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/backup_bench_hooks.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/work_counters.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using seabass::gui::pathToQString;
using Clock = std::chrono::steady_clock;

namespace
{

double since(Clock::time_point t0)
{
    return std::chrono::duration<double>(Clock::now() - t0).count();
}

// Ticks and labels with the time each came, so the longest still stretch
// of the bar can be told.
class TimedReporter : public application::ProgressReporter
{
public:
    Clock::time_point began = Clock::now();
    std::size_t total = 0;
    std::vector<std::pair<double, std::size_t>> ticks;
    void start(const std::string &, std::size_t t) override { total = t; }
    std::function<void()> onTick;
    void tick(std::size_t current) override
    {
        ticks.emplace_back(since(began), current);
        if (onTick) {
            onTick();
        }
    }
    void finish() override {}
    void warn(const std::string &) override {}
};

void writeBytes(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!out) {
        throw std::runtime_error("cannot write " + pathToUtf8(file));
    }
}

std::string readBytes(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::string deflated(const std::string &bytes)
{
    uLongf size = compressBound(static_cast<uLong>(bytes.size()));
    std::string out(size, '\0');
    compress2(reinterpret_cast<Bytef *>(out.data()), &size, reinterpret_cast<const Bytef *>(bytes.data()),
              static_cast<uLong>(bytes.size()), 6);
    out.resize(size);
    return out;
}

void growEngineDb(const fs::path &db, std::uint64_t wantBytes)
{
    sqlite3 *handle = nullptr;
    if (sqlite3_open(pathToUtf8(db).c_str(), &handle) != SQLITE_OK) {
        throw std::runtime_error("cannot open " + pathToUtf8(db));
    }
    std::mt19937_64 random(42);
    // In the main file, where the stick keeps it after a checkpoint, and
    // where its size can be told.
    sqlite3_exec(handle, "PRAGMA journal_mode=DELETE", nullptr, nullptr, nullptr);
    sqlite3_exec(handle, "BEGIN", nullptr, nullptr, nullptr);
    sqlite3_stmt *insert = nullptr;
    sqlite3_prepare_v2(handle, "INSERT INTO AlbumArt (hash, albumArt) VALUES (?, ?)", -1, &insert, nullptr);
    for (int i = 0; fs::file_size(db) < wantBytes; ++i) {
        // A cover as Engine keeps it: a JPEG, which deflate cannot shrink.
        std::string cover(60 * 1024, '\0');
        for (char &c : cover) {
            c = static_cast<char>(random());
        }
        const std::string hash = "bench-" + std::to_string(i);
        sqlite3_bind_text(insert, 1, hash.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_blob(insert, 2, cover.data(), static_cast<int>(cover.size()), SQLITE_TRANSIENT);
        if (sqlite3_step(insert) != SQLITE_DONE) {
            throw std::runtime_error(std::string("cannot grow m.db: ") + sqlite3_errmsg(handle));
        }
        sqlite3_reset(insert);
        if (i % 64 == 63) {
            sqlite3_exec(handle, "COMMIT; BEGIN", nullptr, nullptr, nullptr);
        }
    }
    sqlite3_finalize(insert);
    sqlite3_exec(handle, "COMMIT", nullptr, nullptr, nullptr);
    sqlite3_close(handle);
}

// A waveform as the player's analysis holds it: one height a step, moving
// a little from the last, with a colour beside it. Deflate halves it, about
// as it does rekordbox's own.
std::string waveform(std::mt19937_64 &random, std::uint64_t bytes)
{
    std::string out(bytes, '\0');
    int height = 16;
    for (std::uint64_t i = 0; i + 1 < bytes; i += 2) {
        height = std::clamp(height + static_cast<int>(random() % 7) - 3, 0, 31);
        out[i] = static_cast<char>(height);
        out[i + 1] = static_cast<char>(0xE0 | (random() % 4));
    }
    return out;
}

void growWaveforms(const fs::path &pioneer, std::uint64_t bytesPerTrack)
{
    std::mt19937_64 random(7);
    for (const auto &entry : fs::recursive_directory_iterator(pioneer / "USBANLZ")) {
        const std::string ext = pathToUtf8(entry.path().extension());
        if (ext == ".EXT" || ext == ".2EX") {
            std::ofstream out(entry.path(), std::ios::binary | std::ios::app);
            const std::string bytes = waveform(random, ext == ".EXT" ? bytesPerTrack * 2 / 5 : bytesPerTrack * 3 / 5);
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }
    }
}

// Every .DAT of the fixture, in a stable order.
std::vector<fs::path> datFiles(const fs::path &pioneer)
{
    std::vector<fs::path> dats;
    for (const auto &entry : fs::recursive_directory_iterator(pioneer / "USBANLZ")) {
        if (entry.path().extension() == ".DAT") {
            dats.push_back(entry.path());
        }
    }
    std::sort(dats.begin(), dats.end());
    return dats;
}

void dropFromCache(const fs::path &root)
{
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_regular_file()) {
            const int fd = ::open(entry.path().c_str(), O_RDONLY);
            if (fd >= 0) {
#ifdef __linux__
                ::fdatasync(fd);
                ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
#else
                // macOS has no posix_fadvise: the pages stay cached, so
                // a cold run there measures less than a real stick.
                ::fsync(fd);
#endif
                ::close(fd);
            }
        }
    }
}

std::string mb(std::uint64_t bytes)
{
    char text[32];
    std::snprintf(text, sizeof text, "%.1f MB", static_cast<double>(bytes) / 1e6);
    return text;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 3) {
        std::cerr << "usage: undo_copy_bench <work-dir> <tracks> [--second] [--mdb-mb N] [--anlz-kb N] [--reuse]\n";
        return 2;
    }
    const fs::path work = fs::absolute(argv[1]);
    const int tracks = std::atoi(argv[2]);
    bool second = false;
    bool reuse = false;
    std::uint64_t mdbBytes = 0;
    std::uint64_t anlzBytes = 0;
    for (int i = 3; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--second") {
            second = true;
        } else if (arg == "--reuse") {
            reuse = true;
        } else if (arg == "--anlz-kb" && i + 1 < argc) {
            anlzBytes = std::strtoull(argv[++i], nullptr, 10) * 1000;
        } else if (arg == "--mdb-mb" && i + 1 < argc) {
            mdbBytes = std::strtoull(argv[++i], nullptr, 10) * 1000 * 1000;
        } else {
            std::cerr << "unknown option " << arg << "\n";
            return 2;
        }
    }
    const std::string workText = pathToUtf8(work);
    if (workText.rfind("/tmp", 0) == 0 || workText.rfind("/dev/shm", 0) == 0) {
        std::cerr << "the work dir must be on a disk, not " << workText << "\n";
        return 2;
    }

    const fs::path stick = work / "stick";
    const fs::path pioneer = stick / "PIONEER";
    const fs::path engine = stick / "Engine Library";
    const fs::path fixture = fs::path(SEABASS_SOURCE_DIR) / "tests/fixtures/anonymized_library";
    if (!reuse || !fs::exists(stick)) {
        fs::remove_all(stick);
        fs::create_directories(stick);
        fs::copy(fixture / "rekordbox", pioneer, fs::copy_options::recursive);
        fs::copy(fixture / "engine", engine, fs::copy_options::recursive);
        if (mdbBytes > 0) {
            growEngineDb(engine / "Database2" / "m.db", mdbBytes);
        }
        if (anlzBytes > 0) {
            growWaveforms(pioneer, anlzBytes);
        }
    }
    fs::remove_all(pathFromUtf8(infrastructure::backup::backupDirForStickRoot(pathToUtf8(stick))));
    fs::remove(stick / "Seabass" / "seabass.log");
    fs::remove_all(infrastructure::paths::stickKeptRekordboxAnalysisDir(stick));
    fs::remove_all(infrastructure::paths::stickKeptEngineAnalysisDir(stick));
    fs::remove(infrastructure::paths::stickAnalysisLedger(stick));

    const std::vector<fs::path> dats = datFiles(pioneer);
    const int count = std::min<int>(tracks, static_cast<int>(dats.size()));
    // A grid of 120 BPM over four minutes, from a known file: the change
    // needs a grid, and a provenance to add the track to the ledger.
    auto analysis = std::make_shared<gui::ImportAnalysis>();
    for (int beat = 0; beat < 480; ++beat) {
        analysis->beats.push_back({500.0 * beat, beat % 4 + 1});
    }
    analysis->bpm = 120.0;
    analysis->provenance.emplace();
    std::vector<std::shared_ptr<gui::ReanalyseTrackChange>> changes;
    for (int i = 0; i < count; ++i) {
        const std::string stickPath = "/Contents/Bench/track-" + std::to_string(i) + ".mp3";
        const std::string audio = pathToUtf8(stick) + stickPath;
        // As the rows name it: from the stick's root.
        const std::string dat = "/" + pathToUtf8(fs::relative(dats[i], stick));
        std::vector<gui::ReanalyseTrackChange::AnalysisFileOf> files{{QStringLiteral("rekordbox"), dat},
                                                                     {QStringLiteral("onelibrary"), dat}};
        changes.push_back(std::make_shared<gui::ReanalyseTrackChange>(
            audio, stickPath, pathToQString(stick), pathToQString(pioneer), pathToQString(engine),
            std::move(files), analysis, std::string(), QStringLiteral("Track %1").arg(i), QStringLiteral("Bench"),
            count));
    }
    if (second) {
        // What the first Analyse again left on the stick: each track's
        // original analysis kept (rekordbox's three files, gzipped as the
        // kept store writes them, and its record), Engine's kept, and one
        // ledger line per track.
        std::string ledger;
        for (int i = 0; i < count; ++i) {
            const std::string key = "contents/bench/track-" + std::to_string(i) + ".mp3";
            std::string anlz;
            for (const char *ext : {".DAT", ".EXT", ".2EX"}) {
                fs::path file = dats[i];
                file.replace_extension(ext);
                anlz += readBytes(file);
            }
            writeBytes(infrastructure::local::keptRekordboxAnalysisFile(stick, key), deflated(anlz));
            writeBytes(infrastructure::local::keptRekordboxRecordFile(stick, key), std::string(600, 'r'));
            writeBytes(infrastructure::local::keptEngineAnalysisFile(stick, key), std::string(4096, 'e'));
            ledger += key + "\tgrid\t" + std::string(120, 'g') + "\n";
        }
        writeBytes(infrastructure::paths::stickAnalysisLedger(stick), deflated(ledger));
    }

    application::CancellationToken token;
    TimedReporter progress;
    QStringList statuses;
    gui::SaveContext ctx(token, progress, [&](const QString &s) { statuses << s; }, pathToQString(pioneer),
                         pathToQString(engine));

    // What the save loop does before the first change, in its order.
    dropFromCache(stick);
    auto t0 = Clock::now();
    std::vector<gui::BackupTarget> upfront;
    for (const auto &change : changes) {
        for (const auto &target : change->filesToBackup(ctx)) {
            upfront.push_back(target);
        }
    }
    const double tDeclare = since(t0);

    // What was declared, by kind.
    std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> byKind;  // files, bytes
    std::set<std::string> distinct;
    for (const auto &target : upfront) {
        if (!distinct.insert(target.file).second) {
            continue;
        }
        const fs::path file = pathFromUtf8(target.file);
        std::string kind = pathToUtf8(file.filename());
        const std::string text = target.file;
        if (text.find("/USBANLZ/") != std::string::npos) {
            kind = "ANLZ" + pathToUtf8(file.extension());
        } else if (text.find("rekordbox-analysis") != std::string::npos) {
            kind = "kept rekordbox analysis" + std::string(text.ends_with(".tsv.gz") ? " (.tsv.gz)" : " (record)");
        } else if (text.find("engine-analysis") != std::string::npos) {
            kind = "kept Engine analysis";
        } else if (text.find("cue-origins") != std::string::npos) {
            kind = "cue origins";
        }
        std::error_code ec;
        const auto size = fs::file_size(file, ec);
        auto &[files, bytes] = byKind[kind];
        ++files;
        bytes += ec ? 0 : size;
    }

    t0 = Clock::now();
    const std::uint64_t units = ctx.countBackupUnits(upfront);
    const double tCount = since(t0);

    infrastructure::stick_backup::BackupStepTimes steps;
    infrastructure::stick_backup::backupStepTimesForBench = &steps;
    const auto durableBefore = infrastructure::WorkCounters::instance().snapshot().durableFileWrites;
    // How much of the archive was on the medium when the bar's last tick
    // came: the rest is what the barrier waits for with the bar still.
    std::uint64_t settled = 0;
    std::uint64_t settledAtLastTick = 0;
    infrastructure::stick_backup::archiveSettledHookForTesting() = [&](std::uint64_t to) { settled = to; };
    progress.onTick = [&] { settledAtLastTick = settled; };
    progress.start("Saving changes", static_cast<std::size_t>(units));
    progress.began = Clock::now();
    t0 = Clock::now();
    ctx.backupAllNow(upfront, true, units);
    const double tCopy = since(t0);
    infrastructure::stick_backup::backupStepTimesForBench = nullptr;
    const auto durable = infrastructure::WorkCounters::instance().snapshot().durableFileWrites - durableBefore;

    std::uint64_t archiveBytes = 0;
    std::uint64_t records = 0;
    for (const auto &entry : fs::recursive_directory_iterator(pathFromUtf8(infrastructure::backup::backupDirForStickRoot(pathToUtf8(stick))))) {
        if (entry.is_regular_file() && entry.path().filename() == "backup.zip") {
            archiveBytes += entry.file_size();
            ++records;
        }
    }

    std::uint64_t declaredFiles = 0;
    std::uint64_t declaredBytes = 0;
    std::cout << "declared by " << count << " Analyse again change(s), " << upfront.size() << " target(s), "
              << distinct.size() << " distinct:\n";
    for (const auto &[kind, figures] : byKind) {
        std::cout << "  " << kind << ": " << figures.first << " file(s), " << mb(figures.second) << "\n";
        declaredFiles += figures.first;
        declaredBytes += figures.second;
    }
    double longestStill = 0;
    double stillFrom = 0;
    double last = 0;
    for (const auto &[at, value] : progress.ticks) {
        if (at - last > longestStill) {
            longestStill = at - last;
            stillFrom = last;
        }
        last = at;
    }
    if (tCopy - last > longestStill) {
        longestStill = tCopy - last;
        stillFrom = last;
    }
    std::cout << "first_tick=" << (progress.ticks.empty() ? 0.0 : progress.ticks.front().first)
              << " last_tick=" << last << " still_from=" << stillFrom << "\n";
    std::cout << "units=" << units << " ticks=" << progress.ticks.size() << " records=" << records << "\n";
    std::cout << "declared_files=" << declaredFiles << " declared_bytes=" << declaredBytes
              << " archive_bytes=" << archiveBytes << " durable_writes=" << durable << "\n";
    std::cout << "t_declare=" << tDeclare << " t_count=" << tCount << " t_copy=" << tCopy << "\n";
    std::cout << "copy_crc=" << steps.crc << " copy_sha=" << steps.sha << " copy_append=" << steps.append << "\n";
    std::cout << "longest_still=" << longestStill << " s (of " << tCopy << " s)\n";
    for (const QString &status : statuses) {
        std::cout << "status: " << status.toStdString() << "\n";
    }
    const std::uint64_t unsettled = archiveBytes - std::min(archiveBytes, settledAtLastTick);
    std::cout << "unsettled_at_last_tick=" << unsettled << " still_at_end_on_rv2=" << static_cast<double>(unsettled) / 3.5e6
              << " s\n";
    // On RV2: every file opened, every byte read once, every archive byte
    // written once.
    const double projected = static_cast<double>(declaredFiles) / 716.0
        + static_cast<double>(declaredBytes) / 34e6 + static_cast<double>(archiveBytes) / 3.5e6;
    std::cout << "projected_on_rv2=" << projected << " s (open " << static_cast<double>(declaredFiles) / 716.0
              << ", read " << static_cast<double>(declaredBytes) / 34e6 << ", write "
              << static_cast<double>(archiveBytes) / 3.5e6 << ")\n";
    return 0;
}
