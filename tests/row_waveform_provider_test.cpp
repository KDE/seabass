// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The row waveform strips (Extra large rows): a strip asked for twice is
// drawn once and comes back identical, the cache's cap evicts the least
// recently used, a cache that cannot be made costs nothing but the cache,
// changed cues are another strip, a request cancelled before it starts
// draws nothing, and an id survives the trip through the provider.

#include <QCoreApplication>
#include <QGuiApplication>
#include <QByteArray>
#include <QImage>
#include <QTemporaryDir>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <chrono>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>
#include <thread>

#include <sqlite3.h>

#include "gui/cover_cache.hpp"
#include "gui/qt_path.hpp"
#include "gui/row_waveform_image_provider.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_path_index.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass::gui;

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            std::cerr << __FILE__ << ":" << __LINE__ << ": FAILED: " #cond << std::endl;      \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (0)

namespace
{

fs::path g_scratch;

QString db(const char *name)
{
    return pathToQString(g_scratch / name / "row-waveforms.db");
}

std::vector<seabass::domain::WaveformColumn> columns(double seed = 0)
{
    std::vector<seabass::domain::WaveformColumn> c;
    for (int i = 0; i < 300; ++i) {
        c.push_back({0.2 + 0.001 * ((i + int(seed * 100)) % 200), 0.4, 0.1 + 0.002 * (i % 50)});
    }
    return c;
}

RowStripRequest request(const QString &sourceId = "1", int width = 320, int height = 48)
{
    RowStripRequest r;
    r.format = "rekordbox";
    r.sourceId = sourceId;
    r.durationMs = 240000;
    r.size = QSize(width, height);
    RowStripCue cue;
    cue.positionMs = 30000;
    cue.hot = true;
    cue.number = 1;
    cue.color = QColor("#ff0000");
    r.cues.push_back(cue);
    return r;
}

const std::atomic<bool> notCancelled{false};

QImage get(RowWaveformService &service, const RowStripRequest &r)
{
    QString error;
    const QImage image = service.strip(r, notCancelled, error);
    CHECK(error.isEmpty());
    return image;
}

void aSecondRequestIsServedFromTheCacheAndRendersNothing()
{
    RowWaveformService service(db("hit"));
    service.injectAnalysis("1", columns(), "rekordbox-3band");
    const QImage first = get(service, request());
    CHECK(!first.isNull());
    CHECK(first.size() == QSize(320, 48));
    CHECK(service.renderCount() == 1);
    const QImage second = get(service, request());
    CHECK(service.renderCount() == 1 && "the second request drew nothing");
    CHECK(second.convertToFormat(QImage::Format_ARGB32) == first.convertToFormat(QImage::Format_ARGB32));

    // And a second run of the app: the memory layer gone, the file stays.
    service.cache()->dropMemory();
    const QImage third = get(service, request());
    CHECK(service.renderCount() == 1);
    CHECK(third.convertToFormat(QImage::Format_ARGB32) == first.convertToFormat(QImage::Format_ARGB32));
    // Another size is another strip.
    CHECK(!get(service, request("1", 200, 48)).isNull());
    CHECK(service.renderCount() == 2);
}

void theCapEvictsTheLeastRecentlyUsed()
{
    // A cap of about five strips, however large one is stored.
    std::int64_t one = 0;
    {
        RowWaveformService probe(db("evict-probe"));
        probe.injectAnalysis("1", columns(0), "rekordbox-3band");
        get(probe, request("1"));
        one = probe.cache()->storedBytes();
    }
    CHECK(one > 0);
    const std::int64_t cap = one * 5 + one / 2;
    RowWaveformService service(db("evict"), cap, 1024 * 1024);
    for (int i = 0; i < 20; ++i) {
        service.injectAnalysis(QString::number(i + 1), columns(i), "rekordbox-3band");
    }
    for (int i = 0; i < 20; ++i) {
        CHECK(!get(service, request(QString::number(i + 1))).isNull());
        CHECK(service.cache()->storedBytes() <= cap);
    }
    CHECK(service.renderCount() == 20);
    service.cache()->dropMemory();
    get(service, request("20"));
    CHECK(service.renderCount() == 20 && "the newest is kept");
    get(service, request("1"));
    CHECK(service.renderCount() == 21 && "the oldest went first");
}

void aLongListsStripsAllStay()
{
    // 600 rows at a wide row's size, once through and once again: the cap
    // is for a real library, so the second pass draws nothing.
    RowWaveformService service(db("long"));
    for (int i = 0; i < 600; ++i) {
        service.injectAnalysis(QString::number(i + 1), columns(i), "rekordbox-3band");
    }
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < 600; ++i) {
            CHECK(!get(service, request(QString::number(i + 1), 640, 112)).isNull());
        }
    }
    std::cout << "long list: bytes " << service.cache()->storedBytes() << " renders " << service.renderCount()
              << std::endl;
    CHECK(service.renderCount() == 600);
}

void aFolderInTheWayFallsBackToRenderingWithoutAnError()
{
    const fs::path file = g_scratch / "blocked" / "row-waveforms.db";
    fs::create_directories(file);  // a folder where the file should be
    RowWaveformService service(pathToQString(file));
    service.injectAnalysis("1", columns(), "rekordbox-3band");
    CHECK(!get(service, request()).isNull());
    CHECK(!get(service, request()).isNull());
    CHECK(service.renderCount() >= 1);
    CHECK(fs::is_directory(file));
}

void aDamagedFileIsMadeAgain()
{
    const fs::path file = g_scratch / "damaged" / "row-waveforms.db";
    fs::create_directories(file.parent_path());
    {
        std::ofstream out(file, std::ios::binary);
        out << "this is not a database, not at all, not even close to one........";
    }
    RowWaveformService service(pathToQString(file));
    service.injectAnalysis("1", columns(), "rekordbox-3band");
    CHECK(!get(service, request()).isNull());
    get(service, request());
    CHECK(service.renderCount() == 1 && "the remade cache keeps it");
}

void changedCuesAreAnotherKeyAndANewStrip()
{
    RowWaveformService service(db("cues"));
    service.injectAnalysis("1", columns(), "rekordbox-3band");
    RowStripRequest a = request();
    RowStripRequest b = request();
    b.cues[0].positionMs = 60000;
    RowStripRequest c = request();
    c.cues[0].color = QColor("#00ff00");
    const QString ka = service.cacheKey(a);
    CHECK(!ka.isEmpty());
    CHECK(ka == service.cacheKey(request()));
    CHECK(ka != service.cacheKey(b));
    CHECK(ka != service.cacheKey(c));
    const QImage ia = get(service, a);
    const QImage ib = get(service, b);
    CHECK(service.renderCount() == 2);
    CHECK(ia != ib);
    get(service, c);
    CHECK(service.renderCount() == 3);
}

// An analysis file Seabass rewrites in place keeps its key (path, size, and
// on FAT a time that is 2 s): the write hook drops the folder's strips, and
// only that folder's.
void aWriteInAFolderDropsItsStripsAndOnlyThose()
{
    RowWaveformService service(db("written"));
    service.injectAnalysis("1", columns(0), "rekordbox-3band", "/t/f1/");
    service.injectAnalysis("2", columns(0.3), "rekordbox-3band", "/t/f2/");
    const QImage before = get(service, request("1"));
    get(service, request("2"));
    CHECK(service.renderCount() == 2);
    const int lookups = service.analysisLookups();
    get(service, request("1"));
    get(service, request("2"));
    CHECK(service.renderCount() == 2 && "both kept");
    CHECK(service.analysisLookups() == lookups && "a hit looks at no analysis");
    // Rewritten in place: the same file key, other data.
    service.injectAnalysis("1", columns(0.7), "rekordbox-3band", "/t/f1/");
    seabass::infrastructure::noteAnalysisFileWritten("/t/f1/ANLZ0000.DAT");
    const QImage after = get(service, request("1"));
    CHECK(service.renderCount() == 3 && "drawn again");
    CHECK(before != after && "shows the new data");
    get(service, request("2"));
    CHECK(service.renderCount() == 3 && "another folder's strip is still kept");
    // Also from the database, not only the memory layer.
    service.cache()->dropMemory();
    get(service, request("2"));
    CHECK(service.renderCount() == 3);
    seabass::infrastructure::noteAnalysisFileWritten("/t/f2/ANLZ0001.EXT");
    service.cache()->dropMemory();
    get(service, request("2"));
    CHECK(service.renderCount() == 4 && "the database's copy went too");
}

// A strip drawn while an analysis file of its folder was being written may
// come from the old file under the same key: it is shown, not kept. The
// write lands from inside the drawing, not on a timer.
void aStripDrawnDuringAWriteIsNotKept()
{
    RowWaveformService service(db("during"));
    service.injectAnalysis("1", columns(0), "rekordbox-3band", "/t/f3/");
    service.setRenderHook([] { seabass::infrastructure::noteAnalysisFileWritten("/t/f3/ANLZ0002.DAT"); });
    get(service, request("1"));
    service.setRenderHook({});
    get(service, request("1"));
    CHECK(service.renderCount() == 2 && "the first was not kept");
    get(service, request("1"));
    CHECK(service.renderCount() == 2);
}

// A write that lands after the strip passed the check that none had, but
// before it is kept, has its folder forgotten by the next lookup: the check
// and the keeping are one step under the lock the forgetting takes. The
// hook is that moment; a second thread writes and looks up there.
void aWriteJustBeforeKeepingStillDropsTheStrip()
{
    RowWaveformService service(db("keep-race"));
    service.injectAnalysis("1", columns(0), "rekordbox-3band", "/t/f5/");
    service.injectAnalysis("2", columns(0.4), "rekordbox-3band", "/t/f5/");
    std::thread other;
    std::atomic<bool> once{false};
    // Set by the other thread once its write is noted, just before it asks
    // for a strip (which forgets the folder's strips first).
    std::atomic<bool> aboutToForget{false};
    service.setKeepHook([&] {
        if (once.exchange(true)) {
            return;
        }
        other = std::thread([&] {
            seabass::infrastructure::noteAnalysisFileWritten("/t/f5/ANLZ0005.DAT");
            aboutToForget.store(true);
            get(service, request("2"));  // forgets the folder's strips first
        });
        // Until the other thread is at its forgetting, then a moment for it
        // to be inside (blocked on the lock held here, or past it).
        while (!aboutToForget.load()) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    });
    get(service, request("1"));
    other.join();
    CHECK(service.renderCount() == 2);
    get(service, request("1"));
    CHECK(service.renderCount() == 3 && "the strip kept before the folder was forgotten is gone");
}

// The real key path (no injected analysis) over a copy of a fixture stick:
// the export.pdb index, the analysis files' stamps; and a hit reads no
// analysis.
void aRealRekordboxStripIsKeptAndDroppedByAWrite()
{
    const fs::path stick = g_scratch / "real" / "PIONEER";
    fs::create_directories(stick.parent_path());
    fs::copy(fs::path(SEABASS_FIXTURES_DIR) / "cue-offsets" / "stick" / "PIONEER", stick,
             fs::copy_options::recursive);
    const seabass::infrastructure::rekordbox::AnlzPathIndex index(seabass::pathToUtf8(stick));
    QString sourceId;
    fs::path dat;
    for (std::uint32_t id = 1; id < 400000 && sourceId.isEmpty(); ++id) {
        if (const auto path = index.pathFor(id)) {
            const fs::path candidate = stick / seabass::infrastructure::rekordbox::anlzSiblingRelativePath(*path, ".DAT");
            if (fs::is_regular_file(candidate)) {
                sourceId = QString::number(id);
                dat = candidate;
            }
        }
    }
    CHECK(!sourceId.isEmpty());
    RowWaveformService service(db("real"));
    RowStripRequest r = request(sourceId);
    r.libraryPath = pathToQString(stick);
    CHECK(!service.cacheKey(r).isEmpty());
    const QImage first = get(service, r);
    CHECK(!first.isNull());
    CHECK(service.renderCount() == 1 && service.readCount() == 1);
    const int lookups = service.analysisLookups();
    const QImage hit = get(service, r);
    CHECK(service.renderCount() == 1 && service.analysisLookups() == lookups && "a hit reads no analysis");
    CHECK(hit.convertToFormat(QImage::Format_ARGB32) == first.convertToFormat(QImage::Format_ARGB32));
    CHECK(service.indexParseCount() == 1);

    // Rewritten in place with the same size and time: only the write's note
    // tells. Not noted, still the kept strip; noted, drawn again.
    const auto time = fs::last_write_time(dat);
    {
        std::ifstream in(dat, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        std::ofstream out(dat, std::ios::binary | std::ios::trunc);
        out << bytes;
    }
    fs::last_write_time(dat, time);
    get(service, r);
    CHECK(service.renderCount() == 1 && "an unnoted rewrite with the same key is not seen");
    seabass::infrastructure::noteAnalysisFileWritten(seabass::pathToUtf8(dat));
    get(service, r);
    CHECK(service.renderCount() == 2 && "a noted write drops it");
}

// Rows asked for together on a stick whose export.pdb is read once, and a pdb
// that cannot be read once too: not once per row.
void theIndexIsParsedOnceAtATime()
{
    const fs::path stick = g_scratch / "parse" / "PIONEER";
    fs::create_directories(stick.parent_path());
    fs::copy(fs::path(SEABASS_FIXTURES_DIR) / "cue-offsets" / "stick" / "PIONEER", stick,
             fs::copy_options::recursive);
    {
        RowWaveformService service(db("parse"));
        std::vector<std::thread> threads;
        for (int i = 0; i < 4; ++i) {
            threads.emplace_back([&, i] {
                RowStripRequest r = request(QString::number(100 + i));
                r.libraryPath = pathToQString(stick);
                QString error;
                service.strip(r, notCancelled, error);
            });
        }
        for (std::thread &t : threads) {
            t.join();
        }
        CHECK(service.indexParseCount() == 1 && "four rows at once parsed the pdb once");
    }
    {
        // Junk where the pdb should be.
        const fs::path pdb = stick / "rekordbox" / "export.pdb";
        {
            std::ofstream out(pdb, std::ios::binary | std::ios::trunc);
            out << "not a pdb";
        }
        RowWaveformService service(db("parse-junk"));
        for (int i = 0; i < 5; ++i) {
            RowStripRequest r = request(QString::number(100 + i));
            r.libraryPath = pathToQString(stick);
            QString error;
            CHECK(service.strip(r, notCancelled, error).isNull());
            CHECK(!error.isEmpty());
        }
        CHECK(service.indexParseCount() == 1 && "a pdb that cannot be read is parsed once");
    }
}

// A pdb read while it is being written fails to parse; once it is whole again,
// with the same size and time (a FAT stick's clock is 2 s), it is believed to
// be damaged only for a short life: inside it not parsed again, after it read
// again and its strips come back.
void aPdbThatFailedToParseIsReadAgainAfterItsLife()
{
    const fs::path stick = g_scratch / "pdb-retry" / "PIONEER";
    fs::create_directories(stick.parent_path());
    fs::copy(fs::path(SEABASS_FIXTURES_DIR) / "cue-offsets" / "stick" / "PIONEER", stick,
             fs::copy_options::recursive);
    const fs::path pdb = stick / "rekordbox" / "export.pdb";
    const seabass::infrastructure::rekordbox::AnlzPathIndex index(seabass::pathToUtf8(stick));
    QString sourceId;
    fs::path dat;
    for (std::uint32_t id = 1; id < 400000 && sourceId.isEmpty(); ++id) {
        if (const auto path = index.pathFor(id)) {
            const fs::path candidate = stick / seabass::infrastructure::rekordbox::anlzSiblingRelativePath(*path, ".DAT");
            if (fs::is_regular_file(candidate)) {
                sourceId = QString::number(id);
                dat = candidate;
            }
        }
    }
    CHECK(!sourceId.isEmpty());
    const auto stamp = fs::last_write_time(pdb);
    const auto size = fs::file_size(pdb);
    const fs::path whole = pdb.parent_path() / "export.pdb.whole";
    fs::copy_file(pdb, whole);
    {
        // The same size and time as the good one, but not a pdb.
        std::ofstream out(pdb, std::ios::binary | std::ios::trunc);
        out << std::string(size, 'x');
    }
    fs::last_write_time(pdb, stamp);

    RowWaveformService service(db("pdb-retry"));
    // A long life for the first half, so a slow machine cannot end it early.
    service.setFailedIndexLifeMs(60000);
    RowStripRequest r = request(sourceId);
    r.libraryPath = pathToQString(stick);
    QString error;
    CHECK(service.strip(r, notCancelled, error).isNull() && "no strip from a pdb that cannot be read");
    CHECK(service.indexParseCount() == 1);

    fs::copy_file(whole, pdb, fs::copy_options::overwrite_existing);
    fs::last_write_time(pdb, stamp);
    CHECK(fs::file_size(pdb) == size);
    // Inside the life: still believed damaged, not parsed again, even after
    // an analysis file write.
    seabass::infrastructure::noteAnalysisFileWritten(seabass::pathToUtf8(dat));
    CHECK(service.strip(r, notCancelled, error).isNull() && "inside its life the failure stands");
    CHECK(service.indexParseCount() == 1 && "a failed parse is not repeated inside its life");
    // After it: parsed again, and the whole pdb gives strips.
    // (The life is read at the lookup: none, so the entry has expired.)
    service.setFailedIndexLifeMs(0);
    const QImage strip = get(service, r);
    CHECK(!strip.isNull() && "after its life the pdb is read again, the same size and time");
    CHECK(service.indexParseCount() == 2);
}

// A stick's export.pdb Seabass rewrote with the same size inside the same 2 s
// (FAT's clock): its write is noted, and the index of that stick, not of
// another, is read again.
void aPdbSeabassRewroteIsReadAgain()
{
    QString sourceId;
    const auto makeStick = [&](const char *name) {
        const fs::path stick = g_scratch / name / "PIONEER";
        fs::create_directories(stick.parent_path());
        fs::copy(fs::path(SEABASS_FIXTURES_DIR) / "cue-offsets" / "stick" / "PIONEER", stick,
                 fs::copy_options::recursive);
        return stick;
    };
    const fs::path stick = makeStick("pdb-write-a");
    const fs::path other = makeStick("pdb-write-b");
    const seabass::infrastructure::rekordbox::AnlzPathIndex index(seabass::pathToUtf8(stick));
    for (std::uint32_t id = 1; id < 400000 && sourceId.isEmpty(); ++id) {
        if (const auto path = index.pathFor(id)) {
            if (fs::is_regular_file(stick / seabass::infrastructure::rekordbox::anlzSiblingRelativePath(*path, ".DAT"))) {
                sourceId = QString::number(id);
            }
        }
    }
    CHECK(!sourceId.isEmpty());
    RowWaveformService service(db("pdb-write"));
    RowStripRequest r = request(sourceId);
    r.libraryPath = pathToQString(stick);
    RowStripRequest rOther = request(sourceId);
    rOther.libraryPath = pathToQString(other);
    CHECK(!get(service, r).isNull());
    CHECK(!get(service, rOther).isNull());
    CHECK(service.indexParseCount() == 2);

    // Another valid pdb of the same size: the analysis folders' name changed
    // in place, so no .DAT is found. Written by the write path Seabass uses,
    // then the old time put back.
    const fs::path pdb = stick / "rekordbox" / "export.pdb";
    const auto stamp = fs::last_write_time(pdb);
    const auto size = fs::file_size(pdb);
    std::string bytes;
    {
        std::ifstream in(pdb, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    for (std::size_t at = bytes.find("USBANLZ"); at != std::string::npos; at = bytes.find("USBANLZ", at)) {
        bytes[at + 6] = 'X';
    }
    const fs::path scratch = g_scratch / "pdb-write-a" / "new-export.pdb";
    {
        std::ofstream out(scratch, std::ios::binary | std::ios::trunc);
        out << bytes;
    }
    CHECK(seabass::infrastructure::copyFileDurablyAtomic(seabass::pathToUtf8(scratch), seabass::pathToUtf8(pdb)));
    fs::last_write_time(pdb, stamp);
    CHECK(fs::file_size(pdb) == size);
    {
        // Still a pdb that parses, with the track in it under the new name.
        const seabass::infrastructure::rekordbox::AnlzPathIndex rewritten(seabass::pathToUtf8(stick));
        const auto path = rewritten.pathFor(sourceId.toUInt());
        CHECK(path && path->find("USBANLX") != std::string::npos);
    }

    QString error;
    CHECK(service.strip(r, notCancelled, error).isNull() && "the new pdb has no analysis for the track");
    CHECK(service.indexParseCount() == 3 && "the rewritten pdb is parsed again");
    CHECK(!get(service, rOther).isNull());
    CHECK(service.indexParseCount() == 3 && "another stick's index is kept");
}

// An Engine library's Database2/m.db Seabass rewrote with the same size inside
// the same 2 s (FAT's clock), no -wal beside it: the durable write notes it,
// and that stick's strips, not another's, are drawn again from the new
// waveform.
void anEngineDbSeabassRewroteIsDrawnAgain()
{
    const fs::path source = fs::path(SEABASS_FIXTURES_DIR) / "cue-offsets" / "stick" / "Engine Library";
    const auto makeStick = [&](const char *name) {
        const fs::path lib = g_scratch / name / "Engine Library";
        fs::create_directories(lib / "Database2");
        fs::copy_file(source / "Database2" / "m.db", lib / "Database2" / "m.db");
        return lib;
    };
    const fs::path lib = makeStick("eng-a");
    const fs::path other = makeStick("eng-b");
    const fs::path mdb = lib / "Database2" / "m.db";
    CHECK(!fs::exists(lib / "Database2" / "m.db-wal"));

    RowWaveformService service(db("eng-write"));
    RowStripRequest r = request("91");
    r.format = "engine";
    r.libraryPath = pathToQString(lib);
    RowStripRequest rOther = r;
    rOther.libraryPath = pathToQString(other);
    const QImage first = get(service, r);
    CHECK(!first.isNull());
    CHECK(!get(service, rOther).isNull());
    CHECK(service.renderCount() == 2);
    CHECK(get(service, r) == first);
    CHECK(service.renderCount() == 2 && "the second request is served from the cache");

    // Another valid m.db of the same size: the track's overview waveform
    // inverted, in a copy; written by the write path Seabass uses, then the
    // old time put back.
    const fs::path scratch = g_scratch / "eng-a" / "new-m.db";
    fs::copy_file(mdb, scratch, fs::copy_options::overwrite_existing);
    {
        sqlite3 *handle = nullptr;
        CHECK(sqlite3_open(seabass::pathToUtf8(scratch).c_str(), &handle) == SQLITE_OK);
        sqlite3_stmt *select = nullptr;
        CHECK(sqlite3_prepare_v2(handle, "SELECT overviewWaveFormData FROM PerformanceData WHERE trackId = 91", -1,
                                 &select, nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(select) == SQLITE_ROW);
        QByteArray plain = qUncompress(QByteArray(static_cast<const char *>(sqlite3_column_blob(select, 0)),
                                                  sqlite3_column_bytes(select, 0)));
        sqlite3_finalize(select);
        CHECK(plain.size() > 24);
        for (qsizetype i = 24; i < plain.size(); ++i) {
            plain[i] = static_cast<char>(~plain[i]);
        }
        const QByteArray packed = qCompress(plain);
        sqlite3_stmt *update = nullptr;
        CHECK(sqlite3_prepare_v2(handle, "UPDATE PerformanceData SET overviewWaveFormData = ?1 WHERE trackId = 91", -1,
                                 &update, nullptr) == SQLITE_OK);
        sqlite3_bind_blob(update, 1, packed.constData(), static_cast<int>(packed.size()), SQLITE_TRANSIENT);
        CHECK(sqlite3_step(update) == SQLITE_DONE);
        sqlite3_finalize(update);
        CHECK(sqlite3_close(handle) == SQLITE_OK);
    }
    const auto stamp = fs::last_write_time(mdb);
    const auto size = fs::file_size(mdb);
    CHECK(fs::file_size(scratch) == size && "the new m.db has the old one's size");
    CHECK(seabass::infrastructure::copyFileDurablyAtomic(seabass::pathToUtf8(scratch), seabass::pathToUtf8(mdb)));
    fs::last_write_time(mdb, stamp);
    CHECK(fs::file_size(mdb) == size);
    CHECK(fs::last_write_time(mdb) == stamp);
    CHECK(!fs::exists(lib / "Database2" / "m.db-wal"));

    const QImage again = get(service, r);
    CHECK(!again.isNull());
    CHECK(service.renderCount() == 3 && "the rewritten m.db's strip is drawn again");
    CHECK(again != first && "and from the new waveform");
    CHECK(!get(service, rOther).isNull());
    CHECK(service.renderCount() == 3 && "another stick's strip is kept");
}

void aRequestCancelledBeforeItStartsRendersNothing()
{
    RowWaveformService service(db("cancel"));
    service.injectAnalysis("1", columns(), "rekordbox-3band");
    const std::atomic<bool> cancelled{true};
    QString error;
    const QImage image = service.strip(request(), cancelled, error);
    CHECK(image.isNull());
    CHECK(service.renderCount() == 0);
    CHECK(service.readCount() == 0);
}

void anIdSurvivesTheTrip()
{
    RowStripRequest r = request("a b/ü?#%1");
    r.libraryPath = "/media/x y/PIONEER";
    r.revision = 3;
    r.cues.push_back({1000, false, 5000, QColor(), 0});
    const QString id = RowWaveformImageProvider::idFor(r);
    RowStripRequest back;
    CHECK(RowWaveformImageProvider::requestFromId(id, back));
    CHECK(back.format == r.format && back.libraryPath == r.libraryPath && back.sourceId == r.sourceId);
    CHECK(back.revision == 3 && back.cues.size() == 2 && back.cues[1].loopEndMs == 5000);
    CHECK(back.cues[0] == r.cues[0]);
    CHECK(!RowWaveformImageProvider::requestFromId("zz", back));
}

}  // namespace

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    // A folder of this run's own: two runs at once do not share one.
    fs::create_directories(seabass::testing::scratchRoot());
    QTemporaryDir scratchDir(pathToQString(seabass::testing::scratchRoot() / "row-waveform-provider-test-XXXXXX"));
    CHECK(scratchDir.isValid());
    g_scratch = pathFromQString(scratchDir.path());

    aSecondRequestIsServedFromTheCacheAndRendersNothing();
    theCapEvictsTheLeastRecentlyUsed();
    aLongListsStripsAllStay();
    aFolderInTheWayFallsBackToRenderingWithoutAnError();
    aDamagedFileIsMadeAgain();
    changedCuesAreAnotherKeyAndANewStrip();
    aWriteInAFolderDropsItsStripsAndOnlyThose();
    aStripDrawnDuringAWriteIsNotKept();
    aWriteJustBeforeKeepingStillDropsTheStrip();
    aRealRekordboxStripIsKeptAndDroppedByAWrite();
    theIndexIsParsedOnceAtATime();
    aPdbThatFailedToParseIsReadAgainAfterItsLife();
    aPdbSeabassRewroteIsReadAgain();
    anEngineDbSeabassRewroteIsDrawnAgain();
    aRequestCancelledBeforeItStartsRendersNothing();
    anIdSurvivesTheTrip();
    std::cout << "row_waveform_provider_test: all cases passed\n";
    return 0;
}
