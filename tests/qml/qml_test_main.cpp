// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <QQmlContext>
#include <QQmlEngine>
#if SEABASS_HAVE_SDL3
#include <SDL3/SDL.h>
#endif
#if SEABASS_HAVE_QUICK_PRIVATE
#include <QtQmlModels/private/qqmlobjectmodel_p.h>
#include <QtQuick/private/qquickitemview_p_p.h>
#endif
#include <QBuffer>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QStorageInfo>
#include <QElapsedTimer>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QTemporaryDir>
#include <filesystem>
#include <fstream>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <cerrno>
#include <thread>
#include <utility>
#include "application/path_key.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "application/prefetch_registry.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "application/sync_analysis_policy.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "infrastructure/paths/read_access.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/scan_library.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_beat_grid_reader.hpp"
#include "infrastructure/work_counters.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "infrastructure/local/playlist_tracks_children_file.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/qt_workarounds.hpp"
#include "gui/app_color_scheme.hpp"
#include "gui/app_settings_controller.hpp"
#include "gui/controls_style.hpp"
#include "gui/cover_image_provider.hpp"
#include "gui/cover_cache.hpp"
#include "gui/playback_controller.hpp"
#include "gui/row_waveform_image_provider.hpp"
#include "gui/interface_font.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "../fixture_copy.hpp"
#include "../onelibrary_rows_fixture.hpp"
#include "../analysis_read_hold.hpp"
#include "../wait_until.hpp"
#include "../nothing_else_running.hpp"
#include "../scratch_path.hpp"
#include "../wrong_checksum_backup.hpp"
#include "gui/seabass_settings.hpp"
#include "synth_track/synth_track.hpp"
#include "gui/edit/stick_trouble_notes.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/save_activity.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/changes/restore_backed_up_analysis_change.hpp"
#include "gui/edit/pending_change.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/sticks_compared.hpp"
#include "infrastructure/local/backup_stick_note_file.hpp"
#include "gui/edit/save_loop.hpp"
#include "application/ports/cancellation_token.hpp"
#include "gui/sync_controller.hpp"
#include "gui/rekordbox_export_sync_list_model.hpp"
#include "gui/cleanup_controller.hpp"
#include "gui/duplicates_controller.hpp"
#include "gui/engine_library_creator_controller.hpp"
#include "gui/metadata_backup_controller.hpp"
#include "gui/metadata_restore_controller.hpp"
#include "gui/restore_stick_backup_controller.hpp"
#include "gui/stick_backup_controller.hpp"
#include "gui/edit/direct_write_hold.hpp"
#include "infrastructure/track_import/stick_import_marks.hpp"
#include "gui/stick_catalogs.hpp"
#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/metadata_restore.hpp"
#include "gui/format_usb_controller.hpp"
#include "gui/library_catalog_cache.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/rekordbox/anlz_path_index.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include <QAccessible>
#include <QScopeGuard>
#include <QQuickItem>
#include <QQuickWindow>
#include <QWheelEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QPointer>
#include <djinterop/djinterop.hpp>
#include <djinterop/engine/v3/beat_data_blob.hpp>
#include <djinterop/engine/v3/overview_waveform_data_blob.hpp>
#include <djinterop/engine/v3/track_data_blob.hpp>
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "gui/library_consistency_controller.hpp"
#include "gui/scan_controller.hpp"
#include "gui/keep_recording_controller.hpp"
#include "gui/recordings_controller.hpp"
#include "infrastructure/local/local_keep_recording_files.hpp"
#include "gui/async_request.hpp"
#include "gui/stick_events.hpp"
#include "gui/process_end.hpp"
#include "storm_fixture.hpp"
#include "engine_grid_fixture.hpp"
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <cstring>
#include <optional>
#include <QBuffer>
#include <QColor>
#include <QDebug>
#include <QFile>
#include <QImage>
#include <QSettings>
#include <QLoggingCategory>
#include <QThreadPool>
#include <QUrl>
#include <QString>
#include <QStringList>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QtQuickTest/quicktest.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <map>
#include <set>
#include <mutex>
#include <memory>
#include <stdexcept>
#include <thread>
#include <random>
#include <string>
#include <system_error>

#include <sqlite3.h>
#include <iterator>
#include "../engine_rates_fixture.hpp"
#include "../moved_grid_fixture.hpp"
#include "../folder_music_fixture.hpp"
#include "../twin_files_fixture.hpp"
#include "infrastructure/long_paths.hpp"
// Last: on Windows it brings in windows.h's macros, which the headers
// above need not meet.
#include "../folder_link.hpp"

// The fixtures' waits and holds, shorter than a test's own (hang_limit.hpp):
// ctest gives a QML file ten minutes, and these have to end before that to
// say which it was. The hold outlasts the wait, so the case fails first.
constexpr int QmlWaitMs = 4 * 60 * 1000;
constexpr std::chrono::milliseconds QmlHold = std::chrono::minutes(5);

// Runs every tst_*.qml file found under the directory passed via -input
// (see the add_test() call in CMakeLists.txt) against a real QQmlEngine --
// TestCase, SignalSpy, mouseClick() etc. all work exactly as they would
// driving the real app, just against QML components in isolation rather
// than the full running application.
//
// `screenshotDir` is exposed to the tests from SEABASS_SCREENSHOT_DIR:
// when set, tests that render a whole page also save it as a PNG there
// (grabImage(page).save(...)), so a layout can be looked at for real
// rather than only asserted about. Empty (the default, and under ctest)
// means no files are written.
// Fills a Sync Cue Points page's own controller with a small fixed
// analysis, so tst_SyncPage.qml can measure the page and screenshot it
// without a stick: two decisions (one side of the first carries a 0:00
// memory cue) and five tracks ready to sync, one of which already has one
// of the cues it is about to receive. The page builds its controller
// itself, so the test finds it by objectName and hands it here.
// Copies of the committed Engine library for the cover-art tests, and the
// one place they are cleaned up again.
//
// Copies, not the fixture itself: pointing a page at a library opens an
// edit session on the stick it sits on, which writes Seabass/backups and a
// .write.lock beside it. Run against tests/fixtures/anonymized_library
// that lands in the source tree -- it did, once, before this existed.
//
// eraseImages() additionally turns every AlbumArt row into a proper hash
// and empties Artwork/, leaving a library whose only cover-art fault is
// deleted image files. The fixture as committed carries the other fault as
// well (1467 imported paths beside 95 of these), so it cannot show what
// Library Health says about this one on its own -- and that is the branch
// which used to offer a rekordbox re-import for pictures no import ever
// wrote. A copy of the real library rather than a hand-made database,
// because the page runs the whole Engine scan, which wants an Engine
// library and reports an error for anything less: an error would leave the
// artwork counts at zero, which is the state the test would then be
// asserting.
class ArtworkFixture : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;

    ~ArtworkFixture() override
    {
        std::error_code ec;
        for (const QString &root : m_roots) {
            std::filesystem::remove_all(seabass::gui::pathFromQString(root), ec);
        }
    }

    // The "Engine Library" path to point a page at, or empty on failure
    // (which the test then fails on, rather than skipping).
    Q_INVOKABLE QString libraryCopy(const QString &fromLibrary) { return copy(fromLibrary, false); }
    // The one cue of an Engine track: a hot cue on pad 1.
    Q_INVOKABLE bool setOnlyHotCue(const QString &library, int trackId, double positionMs)
    {
        try {
            seabass::domain::CuePoint cue;
            cue.kind = seabass::domain::CuePoint::Kind::Hot;
            cue.hotCueNumber = 1;
            cue.positionMs = positionMs;
            seabass::infrastructure::engine::LibdjinteropEngineCueWriter(seabass::pathToUtf8(seabass::gui::pathFromQString(library)))
                .writeHotCues(std::to_string(trackId), {cue});
            return true;
        } catch (const std::exception &e) {
            qWarning("setOnlyHotCue: %s", e.what());
            return false;
        }
    }
    Q_INVOKABLE QString libraryWithMissingImages(const QString &fromLibrary) { return copy(fromLibrary, true); }

    // The same, and then `emptyRows` of the art rows emptied outright, so
    // the library carries a missing-image fault and a hash-less-row fault
    // at once and neither imported paths nor anything repairable. That is
    // the shape where a closing sentence picked by whichever count was
    // zero attached itself to the wrong fault.
    Q_INVOKABLE QString libraryWithMissingImagesAndEmptyRows(const QString &fromLibrary, int emptyRows)
    {
        const QString library = copy(fromLibrary, true);
        if (library.isEmpty()) {
            return {};
        }
        sqlite3 *db = nullptr;
        const std::string file = seabass::pathToUtf8(seabass::gui::pathFromQString(library) / "Database2" / "m.db");
        if (sqlite3_open(file.c_str(), &db) != SQLITE_OK) {
            sqlite3_close(db);
            return {};
        }
        // Never id 1, which is Engine's own "no cover" row: emptying that
        // one would be indistinguishable from a library with no art.
        const std::string sql = "UPDATE AlbumArt SET hash = NULL WHERE id IN (SELECT id FROM AlbumArt WHERE id > 1 "
            "ORDER BY id LIMIT " + std::to_string(emptyRows) + ");";
        const bool ok = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
        sqlite3_close(db);
        return ok ? library : QString();
    }

    // A copy where every track points at one art row whose albumArt holds
    // a number: a value no blob handle opens, so the audit cannot read it
    // to check it. Nothing else is wrong with the covers, which is the one
    // shape where a page could call the library healthy.
    Q_INVOKABLE QString libraryWithUncheckedCovers(const QString &fromLibrary)
    {
        const QString library = copy(fromLibrary, false);
        if (library.isEmpty()) {
            return {};
        }
        sqlite3 *db = nullptr;
        const std::string file = seabass::pathToUtf8(seabass::gui::pathFromQString(library) / "Database2" / "m.db");
        if (sqlite3_open(file.c_str(), &db) != SQLITE_OK) {
            sqlite3_close(db);
            return {};
        }
        const bool ok = sqlite3_exec(db,
                                     "INSERT OR REPLACE INTO AlbumArt (id, hash, albumArt) VALUES "
                                     "(99999, 'abcdef0123', 12345); UPDATE Track SET albumArtId = 99999;",
                                     nullptr, nullptr, nullptr)
            == SQLITE_OK;
        sqlite3_close(db);
        return ok ? library : QString();
    }

    // What every running save is doing now (save_activity.hpp): for a test
    // that gave up waiting for one to finish, so its failure says where the
    // save stopped (#144).
    Q_INVOKABLE QString saveActivity() const { return seabass::gui::save_activity::snapshot(); }

    // A copy whose imported art paths have a picture with their number
    // beside it, under the stick's own PIONEER/Artwork, and nothing else:
    // the picture may be another song's (#641).
    Q_INVOKABLE QString libraryWithNumberedPicturesOnly(const QString &fromLibrary)
    {
        const QString library = copy(fromLibrary, false);
        return !library.isEmpty() && writeLinkedImages(library) > 0 ? library : QString();
    }

    // The same, with each song's cover in its own tags too: the page has
    // something to offer, so pressing its button can be shown to stage
    // rather than write.
    Q_INVOKABLE QString libraryWithRepairableArt(const QString &fromLibrary)
    {
        const QString library = copy(fromLibrary, false);
        if (library.isEmpty()) {
            return {};
        }
        return writeLinkedImages(library) > 0 && writeCoversIntoSongs(library) > 0 ? library : QString();
    }

    // A copy on a stick named STICK, the label the fixture's links
    // name, with every linked image beside it: what a Denon player's own
    // import leaves, every cover shown by a player for as long as the
    // stick keeps that name.
    Q_INVOKABLE QString libraryOnItsPlayerStick(const QString &fromLibrary)
    {
        const QString library = copy(fromLibrary, false, QStringLiteral("STICK"));
        if (library.isEmpty()) {
            return {};
        }
        return writeLinkedImages(library) > 0 ? library : QString();
    }

    // The same, with each song's cover in its own tags too.
    Q_INVOKABLE QString libraryOnItsPlayerStickWithTaggedSongs(const QString &fromLibrary)
    {
        const QString library = libraryOnItsPlayerStick(fromLibrary);
        return !library.isEmpty() && writeCoversIntoSongs(library) > 0 ? library : QString();
    }

    // The same as libraryOnItsPlayerStick(), with the fixture's rekordbox
    // library beside it as PIONEER: it has most of the songs, names the
    // same picture for nearly all of them, and lacks some (#641).
    Q_INVOKABLE QString libraryBesideRekordboxOnItsPlayerStick(const QString &fromLibrary)
    {
        namespace fs = std::filesystem;
        const QString library = libraryOnItsPlayerStick(fromLibrary);
        if (library.isEmpty()) {
            return {};
        }
        const fs::path stick = seabass::gui::pathFromQString(library).parent_path();
        std::error_code ec;
        fs::copy(seabass::gui::pathFromQString(fromLibrary).parent_path() / "rekordbox", stick / "PIONEER",
                 fs::copy_options::recursive, ec);
        sqlite3 *db = nullptr;
        // As a stick has it: the songs beside the library, not inside it.
        const bool ok = !ec
            && sqlite3_open(seabass::pathToUtf8(stick / "Engine Library" / "Database2" / "m.db").c_str(), &db) == SQLITE_OK
            && sqlite3_exec(db, "UPDATE Track SET path = '../' || path WHERE path LIKE 'Contents/%';", nullptr, nullptr, nullptr)
                == SQLITE_OK;
        sqlite3_close(db);
        return ok ? library : QString();
    }

    // A copy with `groups` more duplicate pairs beside the fixture's own:
    // "Song N" in folderA and in folderB, each pair its own length and N MB
    // big, so a Clean Up scan lists enough groups to scroll and ticking
    // them frees something.
    Q_INVOKABLE QString libraryWithDuplicateGroups(const QString &fromLibrary, int groups)
    {
        const QString library = copy(fromLibrary, false);
        if (library.isEmpty()) {
            return {};
        }
        sqlite3 *db = nullptr;
        if (sqlite3_open(seabass::pathToUtf8(seabass::gui::pathFromQString(library) / "Database2" / "m.db").c_str(), &db)
            != SQLITE_OK) {
            sqlite3_close(db);
            return {};
        }
        bool ok = true;
        for (int i = 1; ok && i <= groups; ++i) {
            for (const char *folder : {"folderA", "folderB"}) {
                const std::string n = std::to_string(i);
                const std::string sql =
                    "INSERT INTO Track (length, path, filename, title, artist, albumArtId, rating, fileType, "
                    "isAnalyzed, dateCreated, dateAdded, isAvailable, isMetadataOfPackedTrackChanged, "
                    "isPerfomanceDataOfPackedTrackChanged, isMetadataImported, pdbImportKey, isBeatGridLocked, "
                    "originDatabaseUuid, streamingFlags, explicitLyrics, lastEditTime, isPlayed) "
                    "SELECT length + " + std::to_string(i * 10) + ", '../" + folder + "/Song " + n + ".mp3', 'Song "
                    + n + ".mp3', 'Song " + n + "', artist, albumArtId, rating, fileType, isAnalyzed, dateCreated, "
                    "dateAdded, isAvailable, isMetadataOfPackedTrackChanged, isPerfomanceDataOfPackedTrackChanged, "
                    "isMetadataImported, pdbImportKey, isBeatGridLocked, originDatabaseUuid, streamingFlags, "
                    "explicitLyrics, lastEditTime, isPlayed FROM Track WHERE id = 1;";
                ok = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
                // The file itself, sparse: sizes are read from the disk,
                // never from the catalog.
                const std::filesystem::path file =
                    seabass::gui::pathFromQString(library).parent_path() / folder / ("Song " + n + ".mp3");
                std::error_code ec;
                std::filesystem::create_directories(file.parent_path(), ec);
                std::ofstream(file, std::ios::binary).close();
                std::filesystem::resize_file(file, static_cast<std::uintmax_t>(i) * 1024 * 1024, ec);
                ok = ok && !ec;
            }
        }
        sqlite3_close(db);
        return ok ? library : QString();
    }

    // Points Engine row `trackId` of a library copy at `relativePath`
    // (Engine's own form, "../folderA/Song.wav"), filename with it: for a
    // case about which copy is which file, or about the files' formats.
    Q_INVOKABLE bool setTrackPath(const QString &library, int trackId, const QString &relativePath)
    {
        sqlite3 *db = nullptr;
        if (sqlite3_open(seabass::pathToUtf8(seabass::gui::pathFromQString(library) / "Database2" / "m.db").c_str(), &db)
            != SQLITE_OK) {
            sqlite3_close(db);
            return false;
        }
        sqlite3_stmt *stmt = nullptr;
        bool ok = sqlite3_prepare_v2(db, "UPDATE Track SET path = ?1, filename = ?2 WHERE id = ?3;", -1, &stmt, nullptr)
            == SQLITE_OK;
        if (ok) {
            const QByteArray path = relativePath.toUtf8();
            const QByteArray name = relativePath.section(QLatin1Char('/'), -1).toUtf8();
            sqlite3_bind_text(stmt, 1, path.constData(), static_cast<int>(path.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, name.constData(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 3, trackId);
            ok = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) == 1;
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return ok;
    }

    // Ten seconds of silence with tags and, unless `colour` is empty, a
    // front cover of it with a darker ring.
    Q_INVOKABLE bool writeTaggedMp3(const QString &file, const QString &title, const QString &artist, const QString &album,
                                    const QString &colour)
    {
        std::string picture;
        if (!colour.isEmpty()) {
            QImage image(400, 400, QImage::Format_RGB32);
            const QColor base(colour);
            for (int y = 0; y < image.height(); ++y) {
                for (int x = 0; x < image.width(); ++x) {
                    const double r = std::hypot(x - 200.0, y - 200.0);
                    image.setPixelColor(x, y, r > 90.0 && r < 150.0 ? base.darker(180) : base);
                }
            }
            QByteArray bytes;
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            if (!image.save(&buffer, "PNG")) {
                return false;
            }
            picture = bytes.toStdString();
        }
        const std::filesystem::path path = seabass::gui::pathFromQString(file);
        seabass::test_fixture::folder_music::writeTaggedMp3(path, title.toStdString(), artist.toStdString(),
                                                            album.toStdString(), picture);
        std::error_code ec;
        return std::filesystem::file_size(path, ec) > 0 && !ec;
    }

    // A mono 16-bit WAV at 22050 Hz with a beat in it: `seconds` long, a
    // short low thump with a click on top every beat of `bpm`, the first
    // at 0.25 s; from halfway every beat of `thenBpm` where one is given.
    Q_INVOKABLE bool writeBeatWav(const QString &file, double seconds, double bpm, double thenBpm = 0.0)
    {
        const int rate = 22050;
        const std::uint32_t frames = static_cast<std::uint32_t>(seconds * rate);
        std::vector<double> samples(frames, 0.0);
        std::mt19937 rng(7);
        std::uniform_real_distribution<double> noise(-1.0, 1.0);
        for (double at = 0.25; at < seconds; at += 60.0 / (thenBpm > 0.0 && at > seconds / 2.0 ? thenBpm : bpm)) {
            const std::uint32_t first = static_cast<std::uint32_t>(at * rate);
            for (std::uint32_t i = first; i < frames && i < first + rate / 5; ++i) {
                const double t = static_cast<double>(i - first) / rate;
                samples[i] += 0.7 * std::sin(2.0 * 3.141592653589793 * 90.0 * t) * std::exp(-t * 25.0)
                    + 0.25 * noise(rng) * std::exp(-t * 300.0);
            }
        }
        std::vector<char> out;
        auto put = [&out](std::uint32_t value, int bytes) {
            for (int i = 0; i < bytes; ++i) {
                out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
            }
        };
        out.insert(out.end(), {'R', 'I', 'F', 'F'});
        put(36 + frames * 2, 4);
        out.insert(out.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
        put(16, 4);
        put(1, 2);
        put(1, 2);
        put(static_cast<std::uint32_t>(rate), 4);
        put(static_cast<std::uint32_t>(rate) * 2, 4);
        put(2, 2);
        put(16, 2);
        out.insert(out.end(), {'d', 'a', 't', 'a'});
        put(frames * 2, 4);
        for (const double sample : samples) {
            put(static_cast<std::uint16_t>(static_cast<std::int16_t>(std::clamp(sample, -1.0, 1.0) * 30000.0)), 2);
        }
        std::error_code ec;
        std::filesystem::create_directories(seabass::gui::pathFromQString(file).parent_path(), ec);
        std::ofstream stream(seabass::gui::pathFromQString(file), std::ios::binary);
        stream.write(out.data(), static_cast<std::streamsize>(out.size()));
        return static_cast<bool>(stream);
    }

    // A synthetic dance track (tools/synth_track) steady at `bpm`, its
    // drum hits scattered `jitterMs` around the beat like a live
    // drummer's, as a mono 16-bit WAV at 44.1 kHz. At 126 BPM and 12 ms
    // the analysis follows the scatter, and with a whole BPM preferred
    // keeps one straight grid at 126 (GridShape::StraightWholeBpm).
    Q_INVOKABLE bool writeScatteredBeatWav(const QString &file, double bpm, double jitterMs)
    {
        seabass::synth::SynthTrackSpec spec = *seabass::synth::synthPreset("house-124");
        spec.tempo.segments = {{1000, bpm, bpm}};
        spec.jitterMs = jitterMs;
        const seabass::synth::SynthTrack track = seabass::synth::renderSynthTrack(spec);
        std::error_code ec;
        std::filesystem::create_directories(seabass::gui::pathFromQString(file).parent_path(), ec);
        std::string error;
        return seabass::synth::writeWav16(seabass::pathToUtf8(seabass::gui::pathFromQString(file)), track.samples,
                                          track.sampleRate, &error);
    }

    // Makes Engine row `toId` of a library copy a copy of row `fromId` as
    // the duplicate finder sees one: the same title, artist, length and
    // file size, with its own path kept. For a case that needs a
    // duplicate pair the fixture does not hold.
    Q_INVOKABLE bool makeEngineDuplicate(const QString &library, int fromId, int toId)
    {
        sqlite3 *db = nullptr;
        if (sqlite3_open(seabass::pathToUtf8(seabass::gui::pathFromQString(library) / "Database2" / "m.db").c_str(), &db)
            != SQLITE_OK) {
            sqlite3_close(db);
            return false;
        }
        sqlite3_stmt *stmt = nullptr;
        bool ok = sqlite3_prepare_v2(db,
                                     "UPDATE Track SET title = (SELECT title FROM Track WHERE id = ?1), "
                                     "artist = (SELECT artist FROM Track WHERE id = ?1), "
                                     "length = (SELECT length FROM Track WHERE id = ?1), "
                                     "fileBytes = (SELECT fileBytes FROM Track WHERE id = ?1) WHERE id = ?2;",
                                     -1, &stmt, nullptr)
            == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int(stmt, 1, fromId);
            sqlite3_bind_int(stmt, 2, toId);
            ok = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) == 1;
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return ok;
    }

    // A mono 16-bit WAV at 22050 Hz: `leadSamples` of silence, then
    // `seconds` of noise from `seed`. Two files of one seed are one piece
    // of music, the second as many samples later as its lead says.
    Q_INVOKABLE bool writeNoiseWav(const QString &file, double seconds, int leadSamples, int seed)
    {
        const std::uint32_t frames = static_cast<std::uint32_t>(leadSamples + seconds * 22050);
        std::vector<char> out;
        auto put = [&out](std::uint32_t value, int bytes) {
            for (int i = 0; i < bytes; ++i) {
                out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
            }
        };
        out.insert(out.end(), {'R', 'I', 'F', 'F'});
        put(36 + frames * 2, 4);
        out.insert(out.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
        put(16, 4);
        put(1, 2);
        put(1, 2);
        put(22050, 4);
        put(44100, 4);
        put(2, 2);
        put(16, 2);
        out.insert(out.end(), {'d', 'a', 't', 'a'});
        put(frames * 2, 4);
        std::mt19937 rng(static_cast<unsigned>(seed));
        std::uniform_int_distribution<int> noise(-12000, 12000);
        for (std::uint32_t i = 0; i < frames; ++i) {
            const auto sample = static_cast<std::uint16_t>(static_cast<std::int16_t>(i < std::uint32_t(leadSamples) ? 0 : noise(rng)));
            put(sample, 2);
        }
        std::error_code ec;
        std::filesystem::create_directories(seabass::gui::pathFromQString(file).parent_path(), ec);
        std::ofstream stream(seabass::gui::pathFromQString(file), std::ios::binary);
        stream.write(out.data(), static_cast<std::streamsize>(out.size()));
        return static_cast<bool>(stream);
    }

private:
    // Every image the library's imported paths name, written under the
    // stick's own PIONEER/Artwork. How many were written.
    int writeCoversIntoSongs(const QString &library)
    {
        namespace fs = std::filesystem;
        const fs::path root = seabass::gui::pathFromQString(library);
        sqlite3 *db = nullptr;
        sqlite3_stmt *stmt = nullptr;
        int written = 0;
        if (sqlite3_open(seabass::pathToUtf8(root / "Database2" / "m.db").c_str(), &db) == SQLITE_OK
            && sqlite3_prepare_v2(db,
                                  "SELECT t.path FROM Track t JOIN AlbumArt a ON a.id = t.albumArtId "
                                  "WHERE CAST(a.hash AS TEXT) LIKE 'image://%' AND t.path LIKE '%.mp3';",
                                  -1, &stmt, nullptr)
                == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const std::string path = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
                const fs::path song = root / seabass::pathFromUtf8(path);
                std::error_code ec;
                fs::create_directories(song.parent_path(), ec);
                // The path in the picture, so each song's hashes to its own.
                std::ofstream(song, std::ios::binary | std::ios::trunc)
                    << seabass::test_fixture::audio::id3Tag({seabass::test_fixture::audio::apicFrame(3, "\xFF\xD8\xFF" + path)});
                written++;
            }
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return written;
    }

    int writeLinkedImages(const QString &library)
    {
        namespace fs = std::filesystem;
        const fs::path stick = seabass::gui::pathFromQString(library).parent_path();
        sqlite3 *db = nullptr;
        if (sqlite3_open(seabass::pathToUtf8(seabass::gui::pathFromQString(library) / "Database2" / "m.db").c_str(), &db)
            != SQLITE_OK) {
            sqlite3_close(db);
            return 0;
        }
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT hash FROM AlbumArt;", -1, &stmt, nullptr) != SQLITE_OK) {
            sqlite3_close(db);
            return 0;
        }
        int written = 0;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const void *blob = sqlite3_column_blob(stmt, 0);
            const int size = sqlite3_column_bytes(stmt, 0);
            if (blob == nullptr || size <= 0) {
                continue;
            }
            const std::string reference(static_cast<const char *>(blob), static_cast<size_t>(size));
            const auto at = reference.find("PIONEER/Artwork");
            if (at == std::string::npos) {
                continue;
            }
            const fs::path image = stick / reference.substr(at);
            std::error_code ec;
            fs::create_directories(image.parent_path(), ec);
            std::ofstream out(image, std::ios::binary | std::ios::trunc);
            // A real JPEG header: the audit reads the first bytes and
            // refuses to name a repair after a file that is not an image.
            // The name follows it, so each image hashes to its own row.
            out << "\xFF\xD8\xFF" << seabass::pathToUtf8(image.filename());
            written++;
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return written;
    }

    // `stickName`, when given, is the folder the library sits in, which is
    // the label the audit reads for the stick.
    QString copy(const QString &fromLibrary, bool eraseImages, const QString &stickName = {})
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::path root = seabass::testing::scratchRoot()
            / ("seabass_qml_artwork_" + std::to_string(QCoreApplication::applicationPid()) + "_"
               + std::to_string(m_roots.size()));
        fs::remove_all(root, ec);
        if (!stickName.isEmpty()) {
            m_roots.append(seabass::gui::pathToQString(root));
            root /= seabass::gui::pathFromQString(stickName);
        }
        const fs::path library = root / "Engine Library";
        fs::create_directories(root, ec);
        fs::copy(seabass::gui::pathFromQString(fromLibrary), library, fs::copy_options::recursive, ec);
        if (ec) {
            return {};
        }
        m_roots.append(seabass::gui::pathToQString(root));
        if (!eraseImages) {
            return seabass::gui::pathToQString(library);
        }

        // Every image the copy might have had, gone.
        fs::remove_all(library / "Artwork", ec);
        fs::create_directories(library / "Artwork", ec);
        sqlite3 *db = nullptr;
        if (sqlite3_open(seabass::pathToUtf8(library / "Database2" / "m.db").c_str(), &db) != SQLITE_OK) {
            sqlite3_close(db);
            return {};
        }
        // Proper 20-byte hashes, the width Engine's own rows use: the rows
        // are right, and only their files are missing.
        const bool ok =
            sqlite3_exec(db, "UPDATE AlbumArt SET hash = randomblob(20);", nullptr, nullptr, nullptr) == SQLITE_OK;
        sqlite3_close(db);
        return ok ? seabass::gui::pathToQString(library) : QString();
    }

    QStringList m_roots;
};

// A whole stick built from the committed real-scale library: PIONEER and
// "Engine Library" side by side, as a page is handed them. A copy for the
// reason ArtworkFixture gives (a page opens an edit session on the stick,
// which writes beside it), and a fresh one per call on purpose: the
// catalog cache is keyed on the path, so a scan of a new copy really
// reads the library rather than answering from memory, and takes long
// enough to be seen running.
//
// Plus the two questions the stray-cue tests ask of the rekordbox side:
// which track ids it holds, and how many times export.pdb has been parsed
// end to end so far in this process (see WorkCounters).

namespace
{
// A change that waits until the test lets it go: a background save that stays running.
class HeldChange : public seabass::gui::PendingChange
{
public:
    explicit HeldChange(std::atomic<bool> *release, std::atomic<bool> *fail = nullptr) : m_release(release), m_fail(fail)
    {
    }
    QString id() const override { return QStringLiteral("test:held-background-save"); }
    QString description() const override { return QStringLiteral("held"); }
    QString unit() const override { return QStringLiteral("groups"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        while (!m_release->load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (m_fail && m_fail->load()) {
            return seabass::gui::ChangeOutcome::failure(QStringLiteral("The test stick stopped answering."));
        }
        return seabass::gui::ChangeOutcome::success();
    }

private:
    std::atomic<bool> *m_release;
    std::atomic<bool> *m_fail;
};

// A change staged for Save on quit: "ok" saves, "fail" fails as a write
// that could not be made, "held" waits for quitChangesGo and then saves.
// A mode ending in "tree" is a playlist tree edit: saved after the others.
std::atomic<bool> quitChangesGo{false};
// A "held" change is inside apply(): the save has taken it.
std::atomic<bool> quitChangeHeld{false};
// A change of another page that needs files on the stick when it is saved,
// as Library Health's moved file repair or a restore of a kept analysis
// does (#471): Free Up Space's rows for them say so, and cannot be ticked.
class NeedsPlacesChange : public seabass::gui::PendingChange
{
public:
    explicit NeedsPlacesChange(QStringList places) : m_places(std::move(places)) {}
    QString id() const override { return QStringLiteral("test:needs-places"); }
    QString owner() const override { return QStringLiteral("library-health"); }
    QString description() const override { return QStringLiteral("a change that needs files"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    QStringList stickPlacesNeeded() const override { return m_places; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        return seabass::gui::ChangeOutcome::success();
    }

private:
    QStringList m_places;
};

// A change of the page `owner`.
class OwnedChange : public seabass::gui::PendingChange
{
public:
    OwnedChange(QString owner, int number) : m_owner(std::move(owner)), m_number(number) {}
    QString id() const override { return QStringLiteral("test:owned-%1-%2").arg(m_owner).arg(m_number); }
    QString owner() const override { return m_owner; }
    QString description() const override { return QStringLiteral("a change of ") + m_owner; }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        return seabass::gui::ChangeOutcome::success();
    }

private:
    QString m_owner;
    int m_number;
};

class QuitChange : public seabass::gui::PendingChange
{
public:
    explicit QuitChange(QString mode, QStringList reads = {}) : m_mode(std::move(mode)), m_reads(std::move(reads)) {}
    QStringList libraryReadPaths() const override { return m_reads; }
    bool reshapesPlaylistTree() const override { return m_mode.endsWith(QLatin1String("tree")); }
    // One per mode: a session can hold a change that skips beside one
    // that fails.
    QString id() const override { return QStringLiteral("test:quit-change-") + m_mode; }
    QString description() const override { return QStringLiteral("quit change"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        if (m_mode.startsWith(QLatin1String("held"))) {
            quitChangeHeld = true;
            while (!quitChangesGo.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            quitChangeHeld = false;
        }
        if (m_mode == QLatin1String("fail")) {
            return seabass::gui::ChangeOutcome::failure(QStringLiteral("could not write the test change"));
        }
        if (m_mode == QLatin1String("faildiscard")) {
            return seabass::gui::ChangeOutcome::failure(
                QStringLiteral("the stick is not the one these changes were made on: discard them and open it again"));
        }
        if (m_mode.endsWith(QLatin1String("skip"))) {
            return seabass::gui::ChangeOutcome::skip();
        }
        return seabass::gui::ChangeOutcome::success();
    }

private:
    QString m_mode;
    QStringList m_reads;
};

// While set, every durable write fails, as on a stick that is gone.
std::atomic<bool> cutOffPulled{false};

// Appends a line to each file in turn and is pulled after the first: the
// stick goes, with the second file's folder, so nothing about that file
// can be seen when the save ends (#232). Once: saved again, it writes all.
class CutOffChange : public seabass::gui::PendingChange
{
public:
    explicit CutOffChange(std::vector<std::filesystem::path> files) : m_files(std::move(files)) {}
    QString id() const override { return QStringLiteral("test:cut-off-save"); }
    QString description() const override { return QStringLiteral("cut off"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<seabass::gui::BackupTarget> filesToBackup(seabass::gui::SaveContext &) const override
    {
        std::vector<seabass::gui::BackupTarget> targets;
        for (const auto &file : m_files) {
            targets.push_back({seabass::pathToUtf8(file), "cut-off-test"});
        }
        return targets;
    }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        bool first = true;
        for (const auto &file : m_files) {
            if (!first && m_pull) {
                m_pull = false;
                cutOffPulled = true;
                std::error_code ec;
                std::filesystem::path away = file.parent_path();
                away += ".away";
                std::filesystem::rename(file.parent_path(), away, ec);
            }
            first = false;
            std::string bytes;
            {
                // Closed before the write: Windows replaces no open file.
                std::ifstream in(file, std::ios::binary);
                bytes.assign(std::istreambuf_iterator<char>(in), {});
            }
            if (!seabass::infrastructure::writeFileDurablyAtomic(seabass::pathToUtf8(file), bytes + "the change\n")) {
                return seabass::gui::ChangeOutcome::failure(QStringLiteral("could not write the file"));
            }
        }
        return seabass::gui::ChangeOutcome::success();
    }

private:
    std::vector<std::filesystem::path> m_files;
    bool m_pull = true;
};
}  // namespace

class StickFixture : public QObject
{
    Q_OBJECT
public:
    // Asks the system like the original until a test says otherwise. Set here
    // once, before anything measures: later only what it answers changes.
    explicit StickFixture(QObject *parent = nullptr) : QObject(parent)
    {
        if (std::exchange(s_meterSet, true)) {
            return;
        }
        namespace backup = seabass::infrastructure::backup;
        backup::spaceMeterForTesting() = [](const std::filesystem::path &path,
                                            std::error_code &ec) -> std::optional<backup::SpaceFigures> {
            const std::int64_t bytes = s_bytesFree;
            // The computer's own disk, where a save puts its rollback copies,
            // is not full with the stick.
            const bool stick = seabass::application::pathIsAtOrUnder(
                seabass::pathToUtf8(path), seabass::pathToUtf8(seabass::testing::scratchRoot()));
            if (bytes == MeasureTheDisk || !stick) {
                return backup::measureSpaceFigures(path, ec);
            }
            if (bytes == CannotBeMeasured) {
                ec = std::make_error_code(std::errc::not_supported);
                return std::nullopt;
            }
            backup::SpaceFigures figures;
            figures.filesystemBytes = static_cast<std::uint64_t>(bytes);
            return figures;
        };
    }

    // What a write finds free from now on, on the stick copies: for a save on
    // a full stick. Bytes, or one of the two below. A look at the room only: a write
    // itself does not fail.
    Q_INVOKABLE void setBytesFree(double bytes) { s_bytesFree = static_cast<std::int64_t>(bytes); }
    Q_INVOKABLE void setBytesFreeCannotBeMeasured() { s_bytesFree = CannotBeMeasured; }
    Q_INVOKABLE void measureBytesFreeAgain() { s_bytesFree = MeasureTheDisk; }

    ~StickFixture() override
    {
        std::error_code ec;
        for (const QString &root : m_roots) {
            std::filesystem::remove_all(seabass::pathFromUtf8(root.toStdString()), ec);
        }
    }

    // Sync after Rekordbox Export's rows for a proposal built here, no
    // stick: one conflict, four playlist rows (two creates, a rename, a
    // delete), two tracks to add, three memberships, three cue rows to
    // Engine and one of Engine's own, so every small section has several
    // rows. Owned by the fixture.
    Q_INVOKABLE QObject *handBuiltExportSyncRows()
    {
        namespace d = seabass::domain;
        const auto header = [](const std::string &key) {
            d::EngineUpdateItemHeader h;
            h.key = key;
            h.checkedByDefault = true;
            h.reasonText = "hand-built";
            return h;
        };
        const auto track = [](const std::string &name) {
            d::Track t;
            t.title = name;
            t.artist = "Artist";
            t.filename = name + ".mp3";
            t.filePath = "/stick/Contents/" + name + ".mp3";
            return t;
        };
        d::EngineUpdateProposal p;
        d::TrackToRemove gone;
        gone.header = header("track|contents/gone.mp3");
        gone.engine = track("gone");
        gone.pathKey = "contents/gone.mp3";
        d::EngineUpdateConflict conflict;
        conflict.header = header("track|contents/gone.mp3");
        conflict.header.checkedByDefault = false;
        conflict.header.conflict = true;
        conflict.rekordboxSide = "Remove this track from Engine";
        conflict.engineSide = "Keep it in Engine";
        conflict.rekordboxChoice = {gone};
        p.conflicts = {conflict};
        for (std::uint32_t id : {11u, 12u}) {
            d::PlaylistCreate create;
            create.header = header("playlist|" + std::to_string(id));
            create.pdbId = id;
            create.path = "New " + std::to_string(id);
            p.playlistsToCreate.push_back(create);
        }
        d::PlaylistRename rename;
        rename.header = header("playlist|13");
        rename.pdbId = 13;
        rename.fromPath = "Old";
        rename.toPath = "Renamed";
        p.playlistsToRename = {rename};
        d::PlaylistDelete del;
        del.header = header("playlist|14");
        del.pdbId = 14;
        del.path = "Deleted";
        p.playlistsToDelete = {del};
        for (const char *name : {"a", "b"}) {
            d::TrackToAdd add;
            add.header = header(std::string("track|contents/") + name + ".mp3");
            add.rekordbox = track(name);
            add.stickRelativePath = std::string("Contents/") + name + ".mp3";
            add.pathKey = std::string("contents/") + name + ".mp3";
            p.tracksToAdd.push_back(add);
        }
        for (const char *name : {"c", "d", "e"}) {
            d::MembershipEdit m;
            m.header = header(std::string("member|11|contents/") + name + ".mp3");
            m.pdbId = 11;
            m.playlistPath = "New 11";
            m.pathKey = std::string("contents/") + name + ".mp3";
            m.track = track(name);
            p.membership.push_back(m);
        }
        for (const char *name : {"f", "g", "h"}) {
            d::CueEdit cues;
            cues.header = header(std::string("cue|contents/") + name + ".mp3|pad1");
            cues.plan.direction = d::SyncPlan::Direction::ToB;
            cues.plan.match.trackA = track(name);
            cues.plan.match.trackB = track(name);
            cues.pathKey = std::string("contents/") + name + ".mp3";
            p.cuesToEngine.push_back(cues);
        }
        d::EngineOwnItem kept;
        kept.header = header("track|contents/own.mp3");
        kept.header.checkedByDefault = false;
        kept.engine = track("own");
        p.engineOwnKept = {kept};
        auto *model = new seabass::gui::RekordboxExportSyncListModel(this);
        model->setProposal(p, "/stick");
        return model;
    }

    // The same kind of rows at the scale of a real export (3060 rows, every
    // one of the eleven sections, 1300 of them in the three that start
    // folded), their delegates of different heights: a track's row is as
    // tall as its cover, a playlist's is not, every seventh reason wraps.
    // Empty until fillLargeExportSyncRows, so the page sees the reset an
    // analysis makes. Owned by the fixture.
    Q_INVOKABLE QObject *emptyExportSyncRows() { return new seabass::gui::RekordboxExportSyncListModel(this); }
    // A model reset with the large proposal, as an analysis lands.
    Q_INVOKABLE void fillLargeExportSyncRows(QObject *rows)
    {
        if (auto *model = qobject_cast<seabass::gui::RekordboxExportSyncListModel *>(rows)) {
            model->setProposal(largeExportSyncProposal(), "/stick");
        }
    }

    // What the stick's free space reads as to a save (stickBytesAvailable),
    // in bytes; below zero, the stick's own again.
    Q_INVOKABLE void setStickBytesAvailable(double bytes)
    {
        if (bytes < 0) {
            seabass::gui::setStickBytesAvailableForTesting({});
            return;
        }
        const auto answer = static_cast<std::uint64_t>(bytes);
        seabass::gui::setStickBytesAvailableForTesting(
            [answer](const std::string &) { return std::optional<std::uint64_t>(answer); });
    }


    // A change staged on the stick at `stickRoot`, its session labelled
    // `label`, that Save on quit saves as `mode` says (QuitChange).
    Q_INVOKABLE bool stageForQuit(const QString &stickRoot, const QString &label, const QString &mode)
    {
        auto *registry = seabass::gui::EditSessionRegistry::instance();
        const QString catalog = stickRoot + QStringLiteral("/PIONEER");
        auto *session = registry->openSession(registry->libraryIdForPath(catalog), label, catalog);
        return session && session->stage(std::make_unique<QuitChange>(mode));
    }
    // Stages on `session` (a page's) a change of another page that needs
    // `places` when it is saved (NeedsPlacesChange).
    Q_INVOKABLE bool stageNeeding(QObject *session, const QStringList &places)
    {
        auto *edit = qobject_cast<seabass::gui::LibraryEditSession *>(session);
        return edit && edit->stage(std::make_unique<NeedsPlacesChange>(places));
    }
    // Stages `count` changes of the page `owner` on `session`.
    Q_INVOKABLE bool stageAs(QObject *session, const QString &owner, int count)
    {
        auto *edit = qobject_cast<seabass::gui::LibraryEditSession *>(session);
        bool all = edit != nullptr;
        for (int i = 0; all && i < count; ++i) {
            all = edit->stage(std::make_unique<OwnedChange>(owner, i));
        }
        return all;
    }
    Q_INVOKABLE void letQuitChangesGo(bool go) { quitChangesGo = go; }
    Q_INVOKABLE bool quitChangeIsHeld() const { return quitChangeHeld.load(); }
    // As an import that copies its tracks ahead (TrackImportController::
    // holdSaves): a Save of this stick's session is taken and runs later,
    // with runHeldSave(), or not at all, with dropHeldSave(why).
    Q_INVOKABLE bool holdSavesForQuit(const QString &stickRoot)
    {
        auto *session = quitSession(stickRoot);
        if (!session) {
            return false;
        }
        session->setSaveHandledBy([] {});
        return true;
    }
    Q_INVOKABLE void runHeldSave(const QString &stickRoot)
    {
        if (auto *session = quitSession(stickRoot)) {
            session->setSaveHandledBy({});
            session->saveInBackground();
        }
    }
    Q_INVOKABLE void dropHeldSave(const QString &stickRoot, const QString &why)
    {
        if (auto *session = quitSession(stickRoot)) {
            session->setSaveHandledBy({});
            session->setSaveOwed(false, why);
        }
    }
    seabass::gui::LibraryEditSession *quitSession(const QString &stickRoot)
    {
        auto *registry = seabass::gui::EditSessionRegistry::instance();
        return registry->sessionFor(registry->libraryIdForPath(stickRoot + QStringLiteral("/PIONEER")));
    }
    // As stageForQuit(), the change copying tracks from the stick at
    // `readsFrom`'s library as an export does (#371).
    Q_INVOKABLE bool stageForQuitReading(const QString &stickRoot, const QString &label, const QString &mode,
                                         const QString &readsFrom)
    {
        auto *registry = seabass::gui::EditSessionRegistry::instance();
        const QString catalog = stickRoot + QStringLiteral("/PIONEER");
        auto *session = registry->openSession(registry->libraryIdForPath(catalog), label, catalog);
        return session
            && session->stage(std::make_unique<QuitChange>(mode, QStringList{readsFrom + QStringLiteral("/PIONEER")}));
    }

    // A background save on this stick that stays running until
    // releaseBackgroundSave(): what the stick's pages see while a save
    // writes. `tag` true makes it Clean Up Duplicates' (#387), the window's
    // to report; false makes it an import's copy; a string is that tag
    // ("sync", #371). Several sticks can hold one. False when it did not
    // start.
    Q_INVOKABLE bool holdBackgroundSave(const QString &stickRoot, const QVariant &tag = true,
                                        const QString &label = QString())
    {
        const QString tagName = tag.typeId() == QMetaType::Bool
            ? (tag.toBool() ? QStringLiteral("dedup") : QString())
            : tag.toString();
        auto *registry = seabass::gui::EditSessionRegistry::instance();
        const QString catalog = stickRoot + QStringLiteral("/PIONEER");
        Held &held = m_held[stickRoot];
        held.id = registry->libraryIdForPath(catalog);
        held.release = std::make_unique<std::atomic<bool>>(false);
        held.fail = std::make_unique<std::atomic<bool>>(false);
        held.session = registry->openSession(held.id, label.isEmpty() ? QStringLiteral("TESTSTICK") : label, catalog);
        if (!held.session || !held.session->stage(std::make_unique<HeldChange>(held.release.get(), held.fail.get()))) {
            return false;
        }
        held.session->setBackgroundTag(tagName);
        held.session->saveInBackground();
        return held.session->writing() && held.session->writingPassively();
    }
    // Lets a held background save end, failing if `fail`, and leaves its
    // session as it then is (releaseBackgroundSave() closes it).
    Q_INVOKABLE void endBackgroundSave(const QString &stickRoot, bool fail)
    {
        const auto it = m_held.find(stickRoot);
        if (it != m_held.end()) {
            it->second.fail->store(fail);
            it->second.release->store(true);
        }
    }
    Q_INVOKABLE void releaseBackgroundSave(const QString &stickRoot)
    {
        const auto it = m_held.find(stickRoot);
        if (it == m_held.end()) {
            return;
        }
        Held &held = it->second;
        held.release->store(true);
        seabass::tests::waitUntil([&] { return !held.session->writing(); }, QmlWaitMs);
        held.session->setBackgroundTag({});
        seabass::gui::EditSessionRegistry::instance()->closeSession(held.id);
        m_held.erase(it);
    }
    // A save to this stick cut off by a pull after its first write, the
    // stick then back (#232): its change stays staged, and Save puts back
    // what it wrote first. The second file, cutdir/cut.db, went with the
    // pull, so Seabass cannot tell about it. False when it did not end so.
    Q_INVOKABLE bool cutOffSave(const QString &stickRoot)
    {
        namespace fs = std::filesystem;
        const fs::path rekordbox = seabass::gui::pathFromQString(stickRoot) / "PIONEER" / "rekordbox";
        const std::vector<fs::path> files{rekordbox / "cut-stand-in", rekordbox / "cutdir" / "cut.db"};
        for (const auto &file : files) {
            fs::create_directories(file.parent_path());
            std::ofstream(file, std::ios::binary | std::ios::trunc) << "before\n";
        }
        auto *registry = seabass::gui::EditSessionRegistry::instance();
        const QString catalog = stickRoot + QStringLiteral("/PIONEER");
        auto *session = registry->openSession(registry->libraryIdForPath(catalog), QStringLiteral("TESTSTICK"), catalog);
        if (!session || !session->stage(std::make_unique<CutOffChange>(files))) {
            return false;
        }
        cutOffPulled = false;
        seabass::infrastructure::setDurableStepFailureForTests(
            [](const std::string &, seabass::infrastructure::DurableStep) { return cutOffPulled ? EIO : 0; });
        session->save();
        seabass::tests::waitUntil([&] { return !session->writing(); }, QmlWaitMs);
        session->setStickPresent(false, QStringLiteral("hardware"));
        seabass::infrastructure::setDurableStepFailureForTests(nullptr);
        cutOffPulled = false;
        fs::path away = files[1].parent_path();
        away += ".away";
        std::error_code ec;
        fs::rename(away, files[1].parent_path(), ec);
        session->setStickPresent(true, QStringLiteral("hardware"));
        return !session->writing() && session->dirty() && session->saveFinishesInterruptedFirst();
    }
    // How many times each file of cutOffSave() carries the change's line.
    Q_INVOKABLE QString cutOffSaveLines(const QString &stickRoot) const
    {
        namespace fs = std::filesystem;
        const fs::path rekordbox = seabass::gui::pathFromQString(stickRoot) / "PIONEER" / "rekordbox";
        QStringList counts;
        for (const auto &file : {rekordbox / "cut-stand-in", rekordbox / "cutdir" / "cut.db"}) {
            std::ifstream in(file, std::ios::binary);
            const std::string text((std::istreambuf_iterator<char>(in)), {});
            int count = 0;
            for (auto at = text.find("the change\n"); at != std::string::npos; at = text.find("the change\n", at + 1)) {
                ++count;
            }
            counts << QString::number(count);
        }
        return counts.join(QLatin1Char(' '));
    }
    Q_INVOKABLE void releaseAllBackgroundSaves()
    {
        std::vector<QString> roots;
        for (const auto &entry : m_held) {
            roots.push_back(entry.first);
        }
        for (const QString &root : roots) {
            releaseBackgroundSave(root);
        }
    }

    // The stick's root, or empty on failure (which the test then fails
    // on, rather than skipping).
    Q_INVOKABLE QString stickCopy(const QString &fixtureRoot)
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        // Numbered across the whole process, not per test file: a fixture
        // object is made for each file, and a folder name used again would
        // be served from the process-wide catalog cache whenever the copy
        // keeps the files' times, as a copy on Windows does, so a scan
        // there would read nothing and report no rekordbox or Engine step.
        static std::atomic<int> copies{0};
        const fs::path root = seabass::testing::scratchRoot()
            / ("seabass_qml_stick_" + std::to_string(QCoreApplication::applicationPid()) + "_"
               + std::to_string(copies++));
        fs::remove_all(root, ec);
        fs::create_directories(root, ec);
        const fs::path from = seabass::pathFromUtf8(fixtureRoot.toStdString());
        seabass::testing::copyPioneerFixture(from / "rekordbox", root / "PIONEER", ec);
        if (ec) {
            return {};
        }
        fs::copy(from / "engine", root / "Engine Library", fs::copy_options::recursive, ec);
        if (ec) {
            return {};
        }
        m_roots.append(QString::fromStdString(seabass::pathToUtf8(root)));
        return m_roots.last();
    }

    // Damages the entry of one export.pdb track on the stick at
    // `stickRoot` whose file path the file spells once, as a short ASCII
    // string: its header made long ASCII with a length shorter than the
    // header, so the reader leaves the track out (#508). False when no
    // track's path is spelled so.
    Q_INVOKABLE bool damageOneTrackEntry(const QString &stickRoot)
    {
        const std::string root = stickRoot.toStdString();
        const auto path = seabass::pathFromUtf8(root + "/PIONEER/rekordbox/export.pdb");
        std::string bytes;
        {
            std::ifstream in(path, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), {});
        }
        std::vector<seabass::domain::Track> tracks;
        try {
            seabass::infrastructure::rekordbox::KaitaiRekordboxReader reader(root + "/PIONEER");
            tracks = reader.readTracks();
        } catch (const std::exception &) {
            return false;
        }
        for (const auto &track : tracks) {
            // As export.pdb writes it: a reader names it with the system's separators.
            const std::string file = seabass::pathToGenericUtf8(seabass::pathFromUtf8(track.filePath));
            const std::size_t from = file.rfind("/Contents/");
            if (from == std::string::npos) {
                continue;
            }
            const std::string text = file.substr(from);
            const auto at = bytes.find(text);
            if (text.size() > 126 || at == std::string::npos || at == 0 || bytes.find(text, at + 1) != std::string::npos
                || (static_cast<unsigned char>(bytes[at - 1]) & 1) == 0) {
                continue;
            }
            bytes[at - 1] = '\x40';
            bytes[at] = '\x01';
            bytes[at + 1] = '\0';
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out << bytes;
            return static_cast<bool>(out);
        }
        return false;
    }

    // stickCopy() with a stand-in file for each song its libraries name:
    // the fixture has no audio. Two such copies are two sticks alike.
    Q_INVOKABLE QString stickCopyWithSongs(const QString &fixtureRoot)
    {
        const QString stick = stickCopy(fixtureRoot);
        if (stick.isEmpty()) {
            return {};
        }
        try {
            const auto read = seabass::gui::readStickToCompare((stick + QStringLiteral("/PIONEER")).toStdString(),
                                                               seabass::application::NullProgressReporter::instance(),
                                                               seabass::application::CancellationToken::none());
            std::size_t bytes = 1000;
            for (const seabass::domain::Track &song : read.files) {
                if (!seabass::application::pathIsAtOrUnder(song.filePath, read.root) || !song.streamingSource.empty()) {
                    continue;
                }
                const auto file = seabass::pathFromUtf8(song.filePath);
                std::filesystem::create_directories(file.parent_path());
                std::ofstream(file, std::ios::binary) << std::string(++bytes, 'a');
            }
        } catch (const std::exception &e) {
            qWarning() << "stickCopyWithSongs:" << e.what();
            return {};
        }
        forgetCatalogs(stick);
        return stick;
    }

    // Runs `sql` on a stick copy's Engine library, as another program would.
    Q_INVOKABLE bool changeEngineLibrary(const QString &stickRoot, const QString &sql)
    {
        sqlite3 *db = nullptr;
        const std::string file = (stickRoot + "/Engine Library/Database2/m.db").toStdString();
        const bool ok = sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK
            && sqlite3_exec(db, sql.toStdString().c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
        if (!ok) {
            qWarning() << "changeEngineLibrary:" << sqlite3_errmsg(db);
        }
        sqlite3_close(db);
        forgetCatalogs(stickRoot);
        return ok;
    }

    // Why a save of that stick would be refused now, as another reads it.
    Q_INVOKABLE QString readRefusalOf(const QString &stickRoot) const
    {
        return seabass::gui::EditSessionRegistry::instance()->libraryReadRefusal(stickRoot);
    }

    // Leaves on `backup` the note an update from `main` would: what the two
    // have in common as they are. The ids are the sticks' strong ones.
    Q_INVOKABLE QString noteAnUpdate(const QString &main, const QString &mainId, const QString &backup,
                                     const QString &backupId)
    {
        try {
            seabass::application::BackupStickNote note;
            note.mainStick.filesystemUuid = mainId.toStdString();
            note.backup.filesystemUuid = backupId.toStdString();
            note.updatedAtUnix = 1;
            note.writer = "test";
            note.inCommon = seabass::gui::compareTwoSticks((main + QStringLiteral("/PIONEER")).toStdString(), note.mainStick,
                                                           (backup + QStringLiteral("/PIONEER")).toStdString(), note.backup,
                                                           seabass::application::NullProgressReporter::instance(),
                                                           seabass::application::CancellationToken::none())
                                .comparison.inCommon;
            std::string error;
            seabass::infrastructure::local::writeBackupStickNote(seabass::gui::pathFromQString(backup), note,
                                                                 [](const std::string &) {}, &error);
            return QString::fromStdString(error);
        } catch (const std::exception &e) {
            return QString::fromUtf8(e.what());
        }
    }

    // Gives export.pdb's track `trackId` on the stick at `stickRoot` the
    // genre `genre`, a short ASCII one. With `damage`, then damages that
    // genres row as tests/track_field_edit_change_test.cpp's case 32 does:
    // a long ASCII header whose length is shorter than the header, so no
    // reader gets through the genres table (#370).
    Q_INVOKABLE bool setRekordboxGenre(const QString &stickRoot, int trackId, const QString &genre, bool damage)
    {
        const std::string pdb = stickRoot.toStdString() + "/PIONEER/rekordbox/export.pdb";
        const std::string name = genre.toStdString();
        try {
            seabass::infrastructure::rekordbox::PdbRowWriter rows(pdb);
            if (!rows.setTrackGenre(static_cast<std::uint32_t>(trackId), name) || !rows.commit()) {
                return false;
            }
        } catch (const std::exception &) {
            return false;
        }
        if (!damage) {
            return true;
        }
        if (name.empty() || name.size() > 126) {
            return false;
        }
        const auto path = seabass::pathFromUtf8(pdb);
        std::string bytes;
        {
            std::ifstream in(path, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), {});
        }
        const std::string named = std::string(1, static_cast<char>(((name.size() + 1) << 1) | 1)) + name;
        const auto at = bytes.find(named);
        if (at == std::string::npos || bytes.find(named, at + 1) != std::string::npos) {
            return false;
        }
        bytes[at] = '\x40';
        bytes[at + 1] = '\x01';
        bytes[at + 2] = '\0';
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << bytes;
        return static_cast<bool>(out);
    }

    // Points export.pdb's track `trackId` on the stick at `stickRoot` at a
    // genre no genres row has (genre_id 9999), as
    // tests/track_edit_controller_test.cpp's case 8c does: that one
    // track's genre cannot be read, every other track's can (#370).
    Q_INVOKABLE bool danglingRekordboxGenre(const QString &stickRoot, int trackId)
    {
        if (!setRekordboxGenre(stickRoot, trackId, QStringLiteral("Zzdangling"), false)) {
            return false;
        }
        const auto path = seabass::pathFromUtf8(stickRoot.toStdString() + "/PIONEER/rekordbox/export.pdb");
        std::string bytes;
        {
            std::ifstream in(path, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), {});
        }
        const auto u4 = [&](std::size_t at) {
            std::uint32_t v = 0;
            for (int i = 3; i >= 0; --i) {
                v = (v << 8) | static_cast<unsigned char>(bytes[at + static_cast<std::size_t>(i)]);
            }
            return v;
        };
        // The track row: subtype 0x24 0x00, id at 72, genre_id at 60.
        std::size_t row = std::string::npos;
        for (std::size_t at = 0; at + 76 <= bytes.size(); ++at) {
            if (bytes[at] == '\x24' && bytes[at + 1] == '\0' && u4(at + 72) == static_cast<std::uint32_t>(trackId)
                && u4(at + 60) != 0) {
                if (row != std::string::npos) {
                    return false;
                }
                row = at;
            }
        }
        if (row == std::string::npos) {
            return false;
        }
        bytes[row + 60] = '\x0f';
        bytes[row + 61] = '\x27';
        bytes[row + 62] = '\0';
        bytes[row + 63] = '\0';
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << bytes;
        return static_cast<bool>(out);
    }

    // A fixture that is a whole stick already (PIONEER, Engine Library,
    // Contents and whatever else it holds), copied as it is. The stick's
    // root, or empty on failure.
    Q_INVOKABLE QString wholeStickCopy(const QString &stickRoot)
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        static std::atomic<int> copies{0};
        const fs::path root = seabass::testing::scratchRoot()
            / ("seabass_qml_whole_stick_" + std::to_string(QCoreApplication::applicationPid()) + "_"
               + std::to_string(copies++));
        fs::remove_all(root, ec);
        fs::create_directories(root.parent_path(), ec);
        fs::copy(seabass::pathFromUtf8(stickRoot.toStdString()), root, fs::copy_options::recursive, ec);
        if (ec) {
            return {};
        }
        m_roots.append(QString::fromStdString(seabass::pathToUtf8(root)));
        return m_roots.last();
    }

    // Fills the volume of `root` until about `leaveBytes` are free, and says
    // what is free then; -1 when it could not. For the rig's stick alone,
    // which its runner has filled already: one with more than 64 MB free is
    // not that, and gets nothing written. The names are the runner's, which
    // removes them should the test not get to emptyTheRigsStick().
    Q_INVOKABLE double fillTheRigsStick(const QString &root, double leaveBytes) const
    {
        QStorageInfo volume(root);
        if (!qEnvironmentVariableIsSet("SEABASS_RIG_FULL_STICK") || !volume.isValid()
            || volume.bytesAvailable() > 64LL * 1024 * 1024) {
            return -1;
        }
        // Looked at again after each piece: what is free is only known once
        // it is on the stick. In clusters of the rig's sticks.
        constexpr qint64 Cluster = 32 * 1024;
        for (int piece = 0; piece < 8; ++piece) {
            volume.refresh();
            const qint64 clusters = (volume.bytesAvailable() - static_cast<qint64>(leaveBytes)) / Cluster;
            if (clusters < 1) {
                break;
            }
            if (!seabass::infrastructure::writeFileDurablyAtomic(
                    QStringLiteral("%1/RIG-FILLER-undo%2.bin").arg(root).arg(piece).toStdString(),
                    std::string(static_cast<std::size_t>(clusters * Cluster), 'f'))) {
                return -1;
            }
        }
        volume.refresh();
        return static_cast<double>(volume.bytesAvailable());
    }
    Q_INVOKABLE void emptyTheRigsStick(const QString &root) const
    {
        for (int piece = 0; piece < 8; ++piece) {
            QFile::remove(QStringLiteral("%1/RIG-FILLER-undo%2.bin").arg(root).arg(piece));
        }
    }

    // Every file under a stick's root with its SHA-256, sorted: what a test
    // compares to say that nothing was written. Without the databases'
    // "-shm" and "-wal": reading a database makes and removes those. With
    // `withWal` the logs count too, for a comparison with no read between.
    Q_INVOKABLE QStringList filesOf(const QString &stickRoot, bool withWal = false) const
    {
        QStringList files;
        QDirIterator it(stickRoot, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            QFile file(it.next());
            if (file.fileName().endsWith(QLatin1String("-shm")) || (!withWal && file.fileName().endsWith(QLatin1String("-wal")))) {
                continue;
            }
            QCryptographicHash hash(QCryptographicHash::Sha256);
            if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file)) {
                files << file.fileName() + QStringLiteral(" unreadable");
                continue;
            }
            files << file.fileName().mid(stickRoot.size()) + QLatin1Char(' ') + QString::fromLatin1(hash.result().toHex());
        }
        files.sort();
        return files;
    }

    // A row's cue points as the stick holds them now, read past every
    // cache: a DeviceLibrary row's ("rekordbox") from its analysis files,
    // on rekordbox's timeline; an Engine row's as Engine stores them, on
    // its own. Each {hot, number, positionMs, loop, loopEndMs, comment,
    // color}; empty when the row cannot be read. A OneLibrary row
    // ("onelibrary") is named by its content id, its cues read from the
    // analysis file it names, as a player reads them.
    Q_INVOKABLE QVariantList cuesOnStick(const QString &stickRoot, const QString &format, const QString &sourceId)
    {
        QVariantList out;
        try {
            std::vector<seabass::domain::CuePoint> cues;
            if (format == QLatin1String("engine")) {
                seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer((stickRoot + "/Engine Library").toStdString());
                cues = writer.storedCues(sourceId.toStdString()).value_or(std::vector<seabass::domain::CuePoint>{});
            } else if (format == QLatin1String("onelibrary")) {
                if (const auto row = oneLibraryRowWithCues(stickRoot, sourceId)) {
                    cues = row->cues;
                }
            } else {
                seabass::infrastructure::rekordbox::KaitaiRekordboxReader reader((stickRoot + "/PIONEER").toStdString());
                for (const seabass::domain::Track &row : reader.readTracks()) {
                    if (row.sourceId == sourceId.toStdString()) {
                        std::vector<seabass::domain::Track> one{row};
                        reader.fillCues(one);
                        cues = one.front().cues;
                    }
                }
            }
            for (const seabass::domain::CuePoint &cue : cues) {
                out << QVariantMap{{"hot", cue.kind == seabass::domain::CuePoint::Kind::Hot},
                                   {"number", cue.hotCueNumber},
                                   {"positionMs", cue.positionMs},
                                   {"loop", cue.isLoop},
                                   {"loopEndMs", cue.loopEndMs},
                                   {"comment", QString::fromStdString(cue.comment)},
                                   {"color", QString::fromStdString(cue.color)}};
            }
        } catch (const std::exception &) {
            return {};
        }
        return out;
    }

    // The catalog cache forgets every catalog of the stick, as when it is
    // plugged in again: what moveCueOnStick() wrote behind it (a player's
    // edit) is read at the next scan.
    Q_INVOKABLE void forgetCatalogs(const QString &stickRoot)
    {
        seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(stickRoot.toStdString());
    }

    // Moves the row's cue at `index` (as cuesOnStick lists them) by
    // `deltaMs`, written straight to the stick as something other than
    // the page under test would: what a second program does behind it.
    Q_INVOKABLE bool moveCueOnStick(const QString &stickRoot, const QString &format, const QString &sourceId, int index,
                                    double deltaMs)
    {
        try {
            if (format == QLatin1String("engine")) {
                seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer((stickRoot + "/Engine Library").toStdString());
                auto cues = writer.storedCues(sourceId.toStdString());
                if (!cues || index < 0 || index >= static_cast<int>(cues->size())) {
                    return false;
                }
                (*cues)[static_cast<std::size_t>(index)].positionMs += deltaMs;
                writer.writeEngineStoredCues(sourceId.toStdString(), *cues);
                return true;
            }
            const std::string pioneer = (stickRoot + "/PIONEER").toStdString();
            if (format == QLatin1String("onelibrary")) {
                // The row's own analysis file only: another row of the
                // same file may name another one.
                return seabass::testing::moveOneLibraryCue(stickRoot.toStdString(), sourceId.toStdString(), index, deltaMs);
            }
            seabass::infrastructure::rekordbox::KaitaiRekordboxReader reader(pioneer);
            for (const seabass::domain::Track &row : reader.readTracks()) {
                if (row.sourceId != sourceId.toStdString()) {
                    continue;
                }
                std::vector<seabass::domain::Track> one{row};
                reader.fillCues(one);
                std::vector<seabass::domain::CuePoint> cues = one.front().cues;
                if (index < 0 || index >= static_cast<int>(cues.size())) {
                    return false;
                }
                cues[static_cast<std::size_t>(index)].positionMs += deltaMs;
                seabass::infrastructure::rekordbox::RekordboxCueWriter(pioneer).writeHotCues(sourceId.toStdString(), cues);
                return true;
            }
        } catch (const std::exception &) {
        }
        return false;
    }

    // Every cue origins record of the stick as if `path` had moved the cues.
    Q_INVOKABLE bool sayCuesMovedBy(const QString &stickRoot, const QString &path)
    {
        namespace local = seabass::infrastructure::local;
        try {
            const std::filesystem::path root = seabass::pathFromUtf8(stickRoot.toStdString());
            local::StickCueOriginsStore store(root);
            std::vector<seabass::domain::CueOrigins> records;
            for (const auto &file : std::filesystem::directory_iterator(local::cueOriginsFile(root, "0").parent_path())) {
                for (const auto &block : store.load(file.path()).content.blocks) {
                    records.push_back(block.record.value());
                }
            }
            for (auto &record : records) {
                for (auto &line : record.cues) {
                    line.movedBy = line.lastBy = path.toStdString();
                }
                store.keep(record);
            }
            return !records.empty();
        } catch (const std::exception &) {
        }
        return false;
    }
    // Names and colours Engine's cue at `index` of the row, as on a player.
    Q_INVOKABLE bool nameEngineCue(const QString &stickRoot, const QString &sourceId, int index, const QString &name,
                                   const QString &colour)
    {
        try {
            seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer((stickRoot + "/Engine Library").toStdString());
            auto cues = writer.storedCues(sourceId.toStdString());
            cues.value().at(static_cast<std::size_t>(index)).comment = name.toStdString();
            cues->at(static_cast<std::size_t>(index)).color = colour.toStdString();
            writer.writeEngineStoredCues(sourceId.toStdString(), *cues);
            return true;
        } catch (const std::exception &) {
        }
        return false;
    }

    // Gives the OneLibrary row of the DeviceLibrary row `rekordboxId` an
    // analysis file of its own: the row's files copied to a folder of
    // their own and the OneLibrary row pointed at the copy, as an export
    // that keeps the two formats' analysis apart makes it. Until either
    // is written the two hold the same cues. The OneLibrary row's content
    // id, or empty when the two rows did not name one file to start with.
    Q_INVOKABLE QString giveOneLibraryItsOwnAnalysis(const QString &stickRoot, const QString &rekordboxId)
    {
        return ownAnalysisFor(stickRoot, rekordboxId, false).value(QStringLiteral("own")).toString();
    }

    // The same with a second OneLibrary row for the file: the first still
    // names DeviceLibrary's analysis file, the one added (a copy of it in
    // every other column) names a copy of the files of its own, as an
    // export listing one file under two rows leaves it. {shared, own}:
    // the two rows' content ids, or an empty map on failure.
    Q_INVOKABLE QVariantMap addOneLibraryRowWithItsOwnAnalysis(const QString &stickRoot, const QString &rekordboxId)
    {
        return ownAnalysisFor(stickRoot, rekordboxId, true);
    }

    // The OneLibrary rows (content ids) listing the audio file of the
    // DeviceLibrary row `rekordboxId`, in the database's order.
    Q_INVOKABLE QStringList oneLibraryRowsOf(const QString &stickRoot, const QString &rekordboxId)
    {
        QStringList out;
        try {
            const std::string pioneer = (stickRoot + "/PIONEER").toStdString();
            std::string path;
            for (const seabass::domain::Track &row : seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readTracks()) {
                if (row.sourceId == rekordboxId.toStdString()) {
                    path = seabass::application::normalizedPathKey(row.filePath);
                }
            }
            for (const seabass::domain::Track &row :
                 seabass::infrastructure::onelibrary::OneLibraryReader(pioneer, seabass::infrastructure::ReadFor::Writing).readTracks()) {
                if (!path.empty() && seabass::application::normalizedPathKey(row.filePath) == path) {
                    out << QString::fromStdString(row.sourceId);
                }
            }
        } catch (const std::exception &e) {
            qWarning() << "oneLibraryRowsOf:" << e.what();
            return {};
        }
        return out;
    }

    // How many rows the catalog cache holds for a library (format and
    // catalog folder as a page asks for them), read now if it has none.
    Q_INVOKABLE int catalogTrackCount(const QString &format, const QString &path)
    {
        try {
            return static_cast<int>(seabass::gui::LibraryCatalogCache::instance()
                                        .tracksFor(format.toStdString(), path.toStdString(),
                                                   seabass::gui::LibraryCatalogCache::Detail::Tracks)
                                        .size());
        } catch (const std::exception &e) {
            qWarning() << "catalogTrackCount:" << e.what();
            return -1;
        }
    }

    // Takes every track out of a stick copy's Engine library: a library
    // that is there and holds nothing.
    Q_INVOKABLE bool emptyEngineLibrary(const QString &stickRoot)
    {
        sqlite3 *db = nullptr;
        const std::string file = (stickRoot + "/Engine Library/Database2/m.db").toStdString();
        if (sqlite3_open(file.c_str(), &db) != SQLITE_OK) {
            sqlite3_close(db);
            return false;
        }
        const bool ok = sqlite3_exec(db, "DELETE FROM Track;", nullptr, nullptr, nullptr) == SQLITE_OK;
        sqlite3_close(db);
        return ok;
    }

    // A second OneLibrary row for the file of the row `contentId`, naming
    // the same analysis file, its cue table rows copied too. The new row's
    // content id, or empty on failure.
    Q_INVOKABLE QString addOneLibraryRowSharingItsFile(const QString &stickRoot, const QString &contentId)
    {
        try {
            return QString::fromStdString(
                seabass::testing::addOneLibraryRowSharingItsFile(stickRoot.toStdString(), contentId.toStdString()).value_or(std::string()));
        } catch (const std::exception &e) {
            qWarning() << "addOneLibraryRowSharingItsFile:" << e.what();
            return {};
        }
    }

    // Sets the stored path ("/Contents/...") of a OneLibrary row on a
    // stick copy, as another program might have spelt it. Whether it
    // took.
    Q_INVOKABLE bool setOneLibraryPath(const QString &stickRoot, const QString &contentId, const QString &path)
    {
        try {
            namespace ol = seabass::infrastructure::onelibrary;
            const std::string db = ol::OneLibraryCueWriter::dbPathFor((stickRoot + "/PIONEER").toStdString());
            ol::SqlCipherLibrary lib;
            ol::SqlCipherDb conn(lib, db, /*readOnly=*/false);
            conn.exec(ol::oneLibraryKeyPragma(db));
            ol::SqlCipherStatement set(conn, "UPDATE content SET path = ? WHERE content_id = ?");
            set.bindText(1, path.toStdString());
            set.bindInt64(2, contentId.toLongLong());
            set.step();
            ol::SqlCipherStatement read(conn, "SELECT path FROM content WHERE content_id = ?");
            read.bindInt64(1, contentId.toLongLong());
            return read.step() && read.columnText(0) == path.toStdString();
        } catch (const std::exception &e) {
            qWarning() << "setOneLibraryPath:" << e.what();
            return false;
        }
    }

    // Gives OneLibrary's playlists named `from` the name `to`, as written,
    // a "/" in it too (rekordbox allows one in a title): a stick with a
    // playlist whose path is not its folders (#324).
    Q_INVOKABLE bool nameOneLibraryPlaylist(const QString &stickRoot, const QString &from, const QString &to)
    {
        try {
            namespace ol = seabass::infrastructure::onelibrary;
            const std::string db = ol::OneLibraryCueWriter::dbPathFor((stickRoot + "/PIONEER").toStdString());
            ol::SqlCipherLibrary lib;
            ol::SqlCipherDb conn(lib, db, /*readOnly=*/false);
            conn.exec(ol::oneLibraryKeyPragma(db));
            ol::SqlCipherStatement set(conn, "UPDATE playlist SET name = ? WHERE name = ?");
            set.bindText(1, to.toStdString());
            set.bindText(2, from.toStdString());
            set.step();
            ol::SqlCipherStatement read(conn, "SELECT count(*) FROM playlist WHERE name = ?");
            read.bindText(1, to.toStdString());
            return read.step() && read.columnInt64(0) == 1;
        } catch (const std::exception &e) {
            qWarning() << "nameOneLibraryPlaylist:" << e.what();
            return false;
        }
    }

    // A OneLibrary row's stored path, or empty.
    Q_INVOKABLE QString oneLibraryPath(const QString &stickRoot, const QString &contentId)
    {
        try {
            namespace ol = seabass::infrastructure::onelibrary;
            const std::string db = ol::OneLibraryCueWriter::dbPathFor((stickRoot + "/PIONEER").toStdString());
            ol::SqlCipherLibrary lib;
            ol::SqlCipherDb conn(lib, db, /*readOnly=*/true);
            conn.exec(ol::oneLibraryKeyPragma(db));
            ol::SqlCipherStatement read(conn, "SELECT path FROM content WHERE content_id = ?");
            read.bindInt64(1, contentId.toLongLong());
            return read.step() ? QString::fromStdString(read.columnText(0)) : QString();
        } catch (const std::exception &e) {
            qWarning() << "oneLibraryPath:" << e.what();
            return {};
        }
    }

    // A OneLibrary row's cue table (the database's, not its analysis
    // file's), read from the scratch copy through the writer's own
    // connection, each understood entry as {hot, number, positionMs, loop}
    // in cue_id order. Empty when it cannot be read.
    Q_INVOKABLE QVariantList oneLibraryCueTable(const QString &stickRoot, const QString &contentId)
    {
        QVariantList out;
        try {
            seabass::infrastructure::onelibrary::OneLibraryCueWriter writer((stickRoot + "/PIONEER").toStdString());
            for (const seabass::domain::CueTableEntry &entry : writer.cueTableOf(contentId.toLongLong())) {
                if (entry.understood()) {
                    out << QVariantMap{{"hot", entry.cue.kind == seabass::domain::CuePoint::Kind::Hot},
                                       {"number", entry.cue.hotCueNumber},
                                       {"positionMs", entry.cue.positionMs},
                                       {"loop", entry.cue.isLoop}};
                }
            }
        } catch (const std::exception &e) {
            qWarning() << "oneLibraryCueTable:" << e.what();
            return {};
        }
        return out;
    }

    // Gives every hot cue of an Engine row the colour `hex` ("#RRGGBB"),
    // or none when it is empty, written through libdjinterop itself as a
    // player leaves them (no colour is alpha 0), positions and labels as
    // they were.
    Q_INVOKABLE bool setEngineHotCueColours(const QString &stickRoot, const QString &sourceId, const QString &hex)
    {
        try {
            auto db = djinterop::engine::load_database((stickRoot + "/Engine Library").toStdString());
            auto track = db.track_by_id(sourceId.toLongLong());
            if (!track) {
                return false;
            }
            std::vector<std::optional<djinterop::hot_cue>> pads = track->hot_cues();
            bool any = false;
            for (auto &pad : pads) {
                if (pad) {
                    pad->color = hex.isEmpty() ? djinterop::pad_color{}
                                               : djinterop::pad_color{static_cast<std::uint8_t>(hex.mid(1, 2).toUInt(nullptr, 16)),
                                                                      static_cast<std::uint8_t>(hex.mid(3, 2).toUInt(nullptr, 16)),
                                                                      static_cast<std::uint8_t>(hex.mid(5, 2).toUInt(nullptr, 16)), 0xFF};
                    any = true;
                }
            }
            track->set_hot_cues(pads);
            return any;
        } catch (const std::exception &e) {
            qWarning() << "setEngineHotCueColours:" << e.what();
            return false;
        }
    }

    // stickCopy without its Engine Library: a stick with only a rekordbox
    // export, which is what Create Engine Library starts from.
    Q_INVOKABLE QString rekordboxOnlyStickCopy(const QString &fixtureRoot)
    {
        const QString stick = stickCopy(fixtureRoot);
        if (stick.isEmpty()) {
            return {};
        }
        std::error_code ec;
        std::filesystem::remove_all(seabass::gui::pathFromQString(stick) / "Engine Library", ec);
        // A file for every track: Create places no cues without its sample
        // rate (#433).
        const std::string pioneer = (stick + QStringLiteral("/PIONEER")).toStdString();
        for (const auto &track : seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readTracks()) {
            if (!track.filePath.empty()) {
                seabass::testing::writeFileAtRate(seabass::pathFromUtf8(track.filePath), 44100);
            }
        }
        return ec ? QString() : stick;
    }

    // stickCopy() for a test that puts cues into Engine: the fixture holds
    // no audio, and a row without a sample rate takes none (#433).
    Q_INVOKABLE QString stickCopyWithSampleRates(const QString &fixtureRoot)
    {
        const QString stick = stickCopy(fixtureRoot);
        if (!stick.isEmpty()) {
            seabass::testing::giveRowsASampleRate(seabass::gui::pathFromQString(stick) / "Engine Library", true);
        }
        return stick;
    }

    // An empty directory of the test's own, removed with the fixture, for
    // a test that lays out a stick by hand (makeDirectory, touchNew).
    // One that counts as a stick's root, without a library.
    Q_INVOKABLE QString scratchStick()
    {
        const QString root = scratchDirectory();
        return !root.isEmpty() && QDir(root).mkdir(QStringLiteral("PIONEER")) ? root : QString();
    }
    Q_INVOKABLE QString scratchDirectory()
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        static std::atomic<int> made{0};
        const fs::path root = seabass::testing::scratchRoot()
            / ("seabass_qml_scratch_" + std::to_string(QCoreApplication::applicationPid()) + "_"
               + std::to_string(made++));
        fs::remove_all(root, ec);
        fs::create_directories(root, ec);
        if (ec) {
            return {};
        }
        m_roots.append(seabass::gui::pathToQString(root));
        return m_roots.last();
    }

    // A 64 x 64 image in one colour at `file` (a cover the catalog names
    // and the anonymized fixture does not have), its folder made.
    Q_INVOKABLE bool writeColourImage(const QString &file, const QString &colour)
    {
        QDir().mkpath(QFileInfo(file).absolutePath());
        QImage image(64, 64, QImage::Format_RGB32);
        image.fill(QColor(colour));
        return image.save(file);
    }

    // An analysis ledger (Seabass/analysis.tsv.gz) on the stick at
    // `stickRoot`, written as a save writes it: one entry per
    // {path (stick-relative, "/Contents/a.mp3" or "Contents/a.mp3"),
    // damagedAudio ("d102000", "-", "?"), rekordboxGrid, engineGrid
    // (whether that library still holds Seabass's grid; both by default)}.
    Q_INVOKABLE bool writeAnalysisLedger(const QString &stickRoot, const QVariantList &entries)
    {
        seabass::infrastructure::local::AnalysisLedger ledger;
        for (const QVariant &item : entries) {
            const QVariantMap map = item.toMap();
            seabass::infrastructure::local::AnalysisLedgerEntry e;
            // A path cut from a row's own, as the tests do, carries this
            // system's separators; the ledger keys a stick-relative path
            // with "/" (#209: on Windows "\Contents\x.mp3" matched nothing).
            QString path = QDir::fromNativeSeparators(map.value(QStringLiteral("path")).toString());
            while (path.startsWith(QLatin1Char('/'))) {
                path.remove(0, 1);
            }
            e.pathKey = seabass::application::normalizedPathKey(path.toStdString());
            e.fileSize = 1000;
            e.fileMtimeUnix = 1764160000;
            e.libraryVersion = "0.4.0";
            e.tempoMin = "70.00";
            e.tempoMax = "180.00";
            e.analysedAtUnix = 1764163600;
            if (map.value(QStringLiteral("rekordboxGrid"), true).toBool()) {
                e.rekordboxGrid = std::string(64, 'a');
            }
            if (map.value(QStringLiteral("engineGrid"), true).toBool()) {
                e.engineGrid = std::string(64, 'e');
            }
            e.damagedAudio = map.value(QStringLiteral("damagedAudio")).toString().toStdString();
            ledger[e.pathKey] = e;
        }
        std::string error;
        const bool written = seabass::infrastructure::local::writeAnalysisLedger(
            seabass::gui::pathFromQString(stickRoot), ledger, [](const std::string &) {}, &error);
        if (!written) {
            qWarning() << "writeAnalysisLedger:" << QString::fromStdString(error);
        }
        return written;
    }

    // #236: an analysis ledger on the stick at `stickRoot` that says
    // Seabass analysed every Engine track with a grid: its Engine grid the
    // one Engine holds now, its rekordbox grid one no analysis file holds,
    // as when a rekordbox Export has replaced Seabass's analysis since.
    // How many entries, or -1.
    Q_INVOKABLE int plantReplacedSeabassAnalysis(const QString &stickRoot)
    {
        const std::filesystem::path root = seabass::gui::pathFromQString(stickRoot);
        const std::string engine = seabass::pathToUtf8(root / "Engine Library");
        const std::string pioneer = seabass::pathToUtf8(root / "PIONEER");
        const auto keyOf = [&](const std::string &filePath) {
            return seabass::application::normalizedPathKey(seabass::pathToUtf8(
                seabass::pathFromUtf8(filePath).lexically_normal().lexically_relative(root.lexically_normal())));
        };
        seabass::infrastructure::local::AnalysisLedger ledger;
        try {
            // The fixture's Engine rows name copies under "Engine Library/"
            // of rekordbox's files; the page pairs them by file, and keys
            // the analysis by rekordbox's path.
            std::map<std::string, seabass::domain::Track> rekordboxByName;
            for (auto &track : seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll()) {
                if (!track.filePath.empty()) {
                    rekordboxByName.emplace(seabass::pathToUtf8(seabass::pathFromUtf8(track.filePath).filename()),
                                            std::move(track));
                }
            }
            seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer(engine);
            for (const auto &track : seabass::infrastructure::engine::LibdjinteropEngineReader(engine).readAll()) {
                if (track.filePath.empty()) {
                    continue;
                }
                const auto rekordbox =
                    rekordboxByName.find(seabass::pathToUtf8(seabass::pathFromUtf8(track.filePath).filename()));
                const std::string key = rekordbox != rekordboxByName.end() ? keyOf(rekordbox->second.filePath)
                                                                          : keyOf(track.filePath);
                std::string grid = writer.gridFingerprintOf(track.sourceId);
                // The fixture's Engine rows of rekordbox's tracks hold no
                // grid: the one Seabass "left" there is rekordbox's own,
                // written as on a row the player never analysed.
                if (grid.empty() && rekordbox != rekordboxByName.end()) {
                    const auto beats = seabass::infrastructure::rekordbox::readBeatGrid(pioneer, rekordbox->second.sourceId);
                    const double seconds = rekordbox->second.durationSeconds > 0 ? rekordbox->second.durationSeconds
                                                                                 : track.durationSeconds;
                    if (beats.size() >= 2 && seconds > 0) {
                        seabass::application::BeatGridWriteOptions write;
                        write.unanalysed = seabass::application::UnanalysedRowGrid::Fill;
                        write.fileSampleRateHz = 44100.0;
                        write.fileDurationMs = seconds * 1000.0;
                        const auto written = writer.writeBeatGrid(track.sourceId, beats, write);
                        if (written.outcome == seabass::application::BeatGridWriteResult::Outcome::Written) {
                            grid = written.gridFingerprint;
                        }
                    }
                }
                if (grid.empty()) {
                    continue;
                }
                seabass::infrastructure::local::AnalysisLedgerEntry e;
                e.pathKey = key;
                e.fileSize = 1000;
                e.fileMtimeUnix = 1764160000;
                e.libraryVersion = "0.4.0";
                e.tempoMin = "70.00";
                e.tempoMax = "180.00";
                e.analysedAtUnix = 1764163600;
                // A rekordbox grid of Seabass's that no analysis file holds
                // now: every one was replaced by an export since.
                e.rekordboxGrid = std::string(64, 'a');
                e.engineGrid = grid;
                ledger[e.pathKey] = e;
            }
        } catch (const std::exception &e) {
            qWarning() << "plantReplacedSeabassAnalysis:" << e.what();
            return -1;
        }
        std::string error;
        if (!seabass::infrastructure::local::writeAnalysisLedger(root, ledger, [](const std::string &) {}, &error)) {
            qWarning() << "plantReplacedSeabassAnalysis:" << QString::fromStdString(error);
            return -1;
        }
        return static_cast<int>(ledger.size());
    }

    // stickCopy, with one real cover under the stick's PIONEER/Artwork that
    // every Engine track names (the anonymized fixture has its art
    // stripped): the Engine reader's AlbumArt.hash route, as Engine DJ's
    // import writes it. Returns the stick root; the cover's path is
    // stickRoot + "/PIONEER/Artwork/00001/seabass-test-cover.png".
    Q_INVOKABLE QString stickCopyWithEngineCovers(const QString &fixtureRoot)
    {
        namespace fs = std::filesystem;
        const QString stick = stickCopy(fixtureRoot);
        if (stick.isEmpty()) {
            return {};
        }
        const fs::path root = seabass::gui::pathFromQString(stick);
        const fs::path cover = root / "PIONEER" / "Artwork" / "00001" / "seabass-test-cover.png";
        std::error_code ec;
        fs::create_directories(cover.parent_path(), ec);
        QImage image(64, 64, QImage::Format_RGB32);
        image.fill(QColor(40, 140, 200));
        if (ec || !image.save(QString::fromStdString(seabass::pathToUtf8(cover)))) {
            return {};
        }
        sqlite3 *db = nullptr;
        const std::string file = seabass::pathToUtf8(root / "Engine Library" / "Database2" / "m.db");
        if (sqlite3_open(file.c_str(), &db) != SQLITE_OK) {
            sqlite3_close(db);
            return {};
        }
        const bool ok = sqlite3_exec(db,
                                     ("INSERT OR REPLACE INTO AlbumArt (id, hash, albumArt) VALUES "
                                      "(99998, 'image://fileart//media/" + seabass::pathToUtf8(root.filename())
                                      + "/PIONEER/Artwork/00001/seabass-test-cover.png', NULL); "
                                        "UPDATE Track SET albumArtId = 99998;").c_str(),
                                     nullptr, nullptr, nullptr)
            == SQLITE_OK;
        sqlite3_close(db);
        return ok ? stick : QString();
    }

    Q_INVOKABLE QStringList rekordboxTrackIds(const QString &pioneerRoot, int count)
    {
        QStringList ids;
        try {
            seabass::infrastructure::rekordbox::KaitaiRekordboxReader reader(pioneerRoot.toStdString());
            for (const auto &track : reader.readAll()) {
                if (ids.size() >= count) {
                    break;
                }
                ids << QString::fromStdString(track.sourceId);
            }
        } catch (const std::exception &) {
            ids.clear();
        }
        return ids;
    }

    // `audio` copied to where the rekordbox row has its file. Its path, or
    // empty on failure.
    Q_INVOKABLE QString audioWhereTheRowHasIt(const QString &pioneerRoot, const QString &trackId, const QString &audio)
    {
        try {
            const auto files = seabass::infrastructure::rekordbox::findTrackFiles(
                pioneerRoot.toStdString(), static_cast<uint32_t>(trackId.toUInt()));
            if (!files || files->filePath.empty()) {
                return {};
            }
            const std::filesystem::path target = seabass::pathFromUtf8(files->filePath);
            std::filesystem::create_directories(target.parent_path());
            std::filesystem::copy_file(seabass::gui::pathFromQString(audio), target,
                                       std::filesystem::copy_options::overwrite_existing);
            return QString::fromStdString(files->filePath);
        } catch (const std::exception &) {
            return {};
        }
    }

    // A check of analysis files waits at the first one it reads.
    Q_INVOKABLE void holdAnalysisReads(bool held) { seabass::tests::AnalysisReadHold::instance().set(held); }

    // Browse's reads of the rows a save wrote (ScanController::
    // readRowsAgain()) wait, on their own thread, before they read. False
    // lets them go and takes the hold away.
    Q_INVOKABLE void holdRowReads(bool held)
    {
        s_rowReadsHeld = held;
        if (!held) {
            seabass::gui::ScanController::setRowReadGateForTesting({});
            return;
        }
        s_rowReadsWaiting = 0;
        seabass::gui::ScanController::setRowReadGateForTesting([] {
            ++s_rowReadsWaiting;
            seabass::tests::holdUntil("a read of the rows a save wrote", [] { return !s_rowReadsHeld; }, QmlHold);
        });
    }
    // How many came to the hold since it was set.
    Q_INVOKABLE int rowReadsHeld() const { return s_rowReadsWaiting; }

    // One of the track's analysis files in a stick copy, damaged:
    // ".EXT" (the default) leaves its cues unreadable, ".DAT" leaves its
    // waveform undrawable, so no view that draws one starts no check.
    Q_INVOKABLE bool damageAnalysisFile(const QString &pioneerRoot, const QString &trackId,
                                        const QString &suffix = QStringLiteral(".EXT"))
    {
        try {
            const auto analyze = seabass::infrastructure::rekordbox::findAnlzPathForTrackId(
                pioneerRoot.toStdString(), static_cast<uint32_t>(trackId.toUInt()));
            if (!analyze) {
                return false;
            }
            const std::filesystem::path target = seabass::pathFromUtf8(pioneerRoot.toStdString())
                / seabass::pathFromUtf8(seabass::infrastructure::rekordbox::anlzSiblingRelativePath(*analyze,
                                                                                                suffix.toStdString()));
            // Unlinked first: see plantScrollWaveform().
            std::error_code ec;
            if (!std::filesystem::remove(target, ec) || std::filesystem::exists(target)) {
                return false;
            }
            std::ofstream out(target, std::ios::binary | std::ios::trunc);
            out << "rubbish";
            return static_cast<bool>(out);
        } catch (const std::exception &) {
            return false;
        }
    }

    // Writes a .2EX beside the track's analysis file holding a PWV7 of
    // `columns` entries (low 100, mid 50, high 25): the scrolling waveform
    // the anonymised fixture does not carry (the zoomed popup, #104).
    Q_INVOKABLE bool plantScrollWaveform(const QString &pioneerRoot, const QString &trackId, int columns)
    {
        try {
            const auto analyze = seabass::infrastructure::rekordbox::findAnlzPathForTrackId(
                pioneerRoot.toStdString(), static_cast<uint32_t>(trackId.toUInt()));
            if (!analyze) {
                return false;
            }
            const std::string relative = seabass::infrastructure::rekordbox::anlzSiblingRelativePath(*analyze, ".2EX");
            const auto u32 = [](std::string &out, std::uint32_t v) {
                for (int shift = 24; shift >= 0; shift -= 8) {
                    out.push_back(static_cast<char>((v >> shift) & 0xff));
                }
            };
            std::string entries;
            for (int i = 0; i < columns; ++i) {
                entries += std::string{char(100), char(50), char(25)};
            }
            std::string section = "PWV7";
            u32(section, 24);
            u32(section, static_cast<std::uint32_t>(24 + entries.size()));
            u32(section, 3);
            u32(section, static_cast<std::uint32_t>(columns));
            u32(section, 0);
            section += entries;
            std::string file = "PMAI";
            u32(file, 28);
            u32(file, static_cast<std::uint32_t>(28 + section.size()));
            file.append(16, '\0');
            file += section;
            // A stick copy hard-links the committed fixture's analysis
            // files (fixture_copy.hpp): unlinked first, so the write goes
            // to the copy and never through to the fixture.
            const std::filesystem::path target =
                seabass::pathFromUtf8(pioneerRoot.toStdString()) / seabass::pathFromUtf8(relative);
            std::error_code ec;
            std::filesystem::remove(target, ec);
            if (std::filesystem::exists(target)) {
                return false;   // still linked to the fixture: never write through it
            }
            std::ofstream out(target, std::ios::binary | std::ios::trunc);
            out << file;
            return static_cast<bool>(out);
        } catch (const std::exception &) {
            return false;
        }
    }

    // A wheel event as a touchpad sends it, with a phase and pixel
    // deltas (QtTest's mouseWheel has neither), at `x`, `y` in `item`.
    // phase: 0 none, 1 begin, 2 update, 3 end, 4 momentum.
    Q_INVOKABLE void touchpadWheel(QQuickItem *item, double x, double y, double pixelDx, double pixelDy, int phase)
    {
        if (!item || !item->window()) {
            return;
        }
        const QPointF scene = item->mapToScene(QPointF(x, y));
        QWheelEvent event(scene, item->window()->mapToGlobal(scene), QPoint(int(pixelDx), int(pixelDy)),
                          QPoint(int(pixelDx), int(pixelDy)), Qt::NoButton, Qt::NoModifier,
                          static_cast<Qt::ScrollPhase>(phase), false);
        QCoreApplication::sendEvent(item->window(), &event);
    }

    // Moves a file's modification time a minute on, which is what any
    // rewrite of it does, without changing a byte.
    Q_INVOKABLE bool touch(const QString &file)
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path path = seabass::pathFromUtf8(file.toStdString());
        const auto modified = fs::last_write_time(path, ec);
        if (ec) {
            return false;
        }
        fs::last_write_time(path, modified + std::chrono::minutes(1), ec);
        return !ec;
    }

    // A small file at `file`, for a test that needs one to exist.
    Q_INVOKABLE bool touchNew(const QString &file)
    {
        std::ofstream(seabass::gui::pathFromQString(file)) << "x";
        return QFile::exists(file);
    }

    Q_INVOKABLE bool exists(const QString &file) const { return QFile::exists(file); }

    Q_INVOKABLE bool makeDirectory(const QString &directory)
    {
        std::error_code ec;
        std::filesystem::create_directories(seabass::gui::pathFromQString(directory), ec);
        return !ec;
    }

    // Every save from now on finds the stick under its headroom after it
    // went through, and so releases the automatic backups it may
    // (SaveContext::releaseAutomaticBackupsIfTight()); false measures the
    // disk again, as before.
    Q_INVOKABLE void setSavesFindTheStickTight(bool tight)
    {
        if (!tight) {
            seabass::gui::SaveContext::setDefaultMeasuredSpaceForTesting(std::nullopt);
            return;
        }
        seabass::infrastructure::backup::StickSpace space;
        space.capacityBytes = std::uint64_t{64} << 30;
        space.freeBytes = 1;
        seabass::gui::SaveContext::setDefaultMeasuredSpaceForTesting(space);
    }

    // Every save from now on finds the stick with room to spare, whatever
    // this computer's disk has, and so releases no automatic backup: for a
    // test that counts the records a save leaves. setSavesFindTheStickTight
    // (false) measures the disk again.
    Q_INVOKABLE void setSavesFindTheStickRoomy()
    {
        seabass::infrastructure::backup::StickSpace space;
        space.capacityBytes = std::uint64_t{64} << 30;
        space.freeBytes = std::uint64_t{60} << 30;
        seabass::gui::SaveContext::setDefaultMeasuredSpaceForTesting(space);
    }

    // Removes a file (or an empty folder), for a test that breaks a stick
    // copy on purpose. True when the path is gone afterwards.
    Q_INVOKABLE bool removePath(const QString &path)
    {
        std::error_code ec;
        std::filesystem::remove(seabass::gui::pathFromQString(path), ec);
        return !ec && !QFile::exists(path);
    }

    // One track in the run's metadata store, backed up from a stick of
    // `format` labelled `stickLabel` and mounted at `stickRoot`, its file
    // at `relativePath` under it, with one hot cue at one second. For a
    // case about a stored row's origin; take it out again with
    // removeStoredTracksFrom(stickLabel).
    Q_INVOKABLE bool storeBackedUpTrack(const QString &title, const QString &format, const QString &stickLabel,
                                        const QString &stickRoot, const QString &relativePath)
    {
        try {
            seabass::domain::Track track;
            track.format = format.toStdString();
            track.sourceId = "stored-" + title.toStdString();
            track.title = title.toStdString();
            track.artist = "Harness";
            track.durationSeconds = 200.0;
            const std::filesystem::path root = seabass::gui::pathFromQString(stickRoot);
            track.filePath = seabass::pathToUtf8(root / seabass::gui::pathFromQString(relativePath));
            seabass::domain::CuePoint cue;
            cue.kind = seabass::domain::CuePoint::Kind::Hot;
            cue.hotCueNumber = 0;
            cue.positionMs = 1000.0;
            track.cues.push_back(cue);
            seabass::infrastructure::local::MetadataSource source;
            source.stickRoot = root;
            source.libraryId = "harness-" + stickLabel.toStdString();
            source.stickLabel = stickLabel.toStdString();
            seabass::infrastructure::local::MetadataStore store;
            store.store({track}, source, seabass::application::NullProgressReporter::instance(),
                        seabass::application::CancellationToken::none());
        } catch (const std::exception &) {
            return false;
        }
        return true;
    }

    // Takes every row backed up from `stickLabel` out of the run's
    // metadata store. How many went, or -1.
    Q_INVOKABLE int removeStoredTracksFrom(const QString &stickLabel)
    {
        try {
            seabass::infrastructure::local::MetadataStore store;
            std::vector<std::int64_t> ids;
            for (const auto &[id, source] : store.stickSourcesByTrackId()) {
                if (source.stickLabel == stickLabel.toStdString()) {
                    ids.push_back(id);
                }
            }
            return ids.empty() ? 0 : store.removeTracks(ids);
        } catch (const std::exception &) {
            return -1;
        }
    }

    // Makes `directory` the process's working directory and returns the
    // one it replaces, for a case about a relative path resolving against
    // it. The case puts the old one back.
    Q_INVOKABLE QString enterDirectory(const QString &directory)
    {
        const QString previous = QDir::currentPath();
        return QDir::setCurrent(directory) ? previous : QString();
    }

    Q_INVOKABLE double trackDatabaseParses() const
    {
        return static_cast<double>(seabass::infrastructure::WorkCounters::instance().snapshot().trackDatabaseParses);
    }

    // tests/qml-live/tst_LiveInterruptedSave.qml: the marker that tells
    // tools/rig-interrupted-save.sh a save has started writing, and what
    // the first test read, handed to the second through the same file.
    // Written whole and flushed before this returns: the script polls for
    // the file and kills this process the moment it sees it.
    Q_INVOKABLE bool writeText(const QString &file, const QString &text)
    {
        QFile out(file);
        if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            return false;
        }
        const QByteArray bytes = text.toUtf8();
        return out.write(bytes) == bytes.size() && out.flush();
    }

    // The file's text, or empty when it cannot be read.
    Q_INVOKABLE QString readText(const QString &file) const
    {
        QFile in(file);
        if (!in.open(QIODevice::ReadOnly)) {
            return {};
        }
        return QString::fromUtf8(in.readAll());
    }

    Q_INVOKABLE bool fileExists(const QString &file) const { return QFile::exists(file); }

    // rekordbox's analysis kept on the stick (as Analyse again keeps it)
    // for `onStick` tracks whose audio file is there ("/Contents/kept
    // N.wav", made empty) and `gone` tracks whose file is not; the kept
    // files' paths, or empty when one could not be written.
    Q_INVOKABLE QStringList plantKeptAnalyses(const QString &stickRoot, int onStick, int gone)
    {
        namespace fs = std::filesystem;
        const fs::path root = seabass::gui::pathFromQString(stickRoot);
        seabass::infrastructure::local::StickKeptRekordboxAnalysisStore store(root);
        QStringList files;
        try {
            for (int i = 0; i < onStick + gone; ++i) {
                const std::string name = (i < onStick ? "kept " : "gone ") + std::to_string(i) + ".wav";
                seabass::infrastructure::local::KeptRekordboxAnalysis entry;
                entry.pathKey = "contents/" + name;
                entry.stickPath = "/Contents/" + name;
                entry.audioFileSize = 0;
                entry.files.push_back({"/PIONEER/USBANLZ/P000/0000" + std::to_string(1000 + i) + "/ANLZ0000.DAT",
                                       std::string(4000, static_cast<char>(i)), std::nullopt, std::nullopt});
                if (i < onStick) {
                    fs::create_directories(root / "Contents");
                    std::ofstream(root / "Contents" / seabass::pathFromUtf8(name));
                }
                seabass::infrastructure::local::KeptRekordboxRecord record;
                record.pathKey = entry.pathKey;
                store.keep(entry, record);
                files << QString::fromStdString(seabass::pathToUtf8(
                    seabass::infrastructure::local::keptRekordboxAnalysisFile(root, entry.pathKey)));
            }
        } catch (const std::exception &) {
            return {};
        }
        return files;
    }

    // The player's analysis kept on the stick (as Beat Grids & Waveforms
    // keeps it) for a track whose audio file is there ("/Contents/<name>",
    // made empty); the kept file's path, or empty when it could not be
    // written.
    Q_INVOKABLE QString plantKeptEngineAnalysis(const QString &stickRoot, const QString &name)
    {
        namespace fs = std::filesystem;
        const fs::path root = seabass::gui::pathFromQString(stickRoot);
        try {
            const std::string file = name.toStdString();
            fs::create_directories(root / "Contents");
            std::ofstream(root / "Contents" / seabass::pathFromUtf8(file));
            seabass::application::KeptEngineAnalysis entry;
            entry.pathKey = "contents/" + name.toLower().toStdString();
            entry.trackFile = "../Contents/" + file;
            entry.trackId = 1;
            entry.libraryUuid = "planted";
            seabass::infrastructure::local::StickKeptEngineAnalysisStore(root).keep(entry);
            return QString::fromStdString(
                seabass::pathToUtf8(seabass::infrastructure::local::keptEngineAnalysisFile(root, entry.pathKey)));
        } catch (const std::exception &) {
            return {};
        }
    }

    // How many of the object's own children inherit `className`: for a
    // test that a controller has not made something it makes on demand
    // (tst_PlaybackLazyPlayer: no QMediaPlayer before a track, gh#96).
    Q_INVOKABLE int childrenInheriting(QObject *object, const QString &className) const
    {
        if (object == nullptr) {
            return -1;
        }
        const QByteArray name = className.toLatin1();
        int count = 0;
        for (const QObject *child : object->children()) {
            if (child->inherits(name.constData())) {
                ++count;
            }
        }
        return count;
    }

    // A property of the object's first child that inherits `className`,
    // or an invalid value when there is no such child: for a test that
    // what a controller caches before making something reaches it once
    // it is made (tst_PlaybackLazyPlayer: the volume set before the
    // first track is the QAudioOutput's volume afterwards, gh#96).
    Q_INVOKABLE QVariant childProperty(QObject *object, const QString &className, const QString &property) const
    {
        if (object == nullptr) {
            return {};
        }
        const QByteArray name = className.toLatin1();
        for (const QObject *child : object->children()) {
            if (child->inherits(name.constData())) {
                return child->property(property.toLatin1().constData());
            }
        }
        return {};
    }

    // The file's sha256 in hex, or empty when it cannot be read: for a
    // check that a save and its undo left a catalog byte for byte as it
    // was (tst_CueTableRoundTrip, tst_LiveEditMode's W11).
    Q_INVOKABLE QString sha256(const QString &file) const
    {
        QFile in(file);
        if (!in.open(QIODevice::ReadOnly)) {
            return {};
        }
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (!hash.addData(&in)) {
            return {};
        }
        return QString::fromLatin1(hash.result().toHex());
    }

    // writeText() for a file in a stick copy's USBANLZ: those are hard
    // links to the committed fixture (fixture_copy.hpp), and writing one
    // in place would write the fixture. Removed first, so the copy gets a
    // file of its own.
    Q_INVOKABLE bool replaceFileInCopy(const QString &file, const QString &text)
    {
        QFile::remove(file);
        return writeText(file, text);
    }

    // WHALESHARK3's case on a stick copy: the entries of the playlist titled
    // `playlist` given `uuid` as their databaseUuid, a library their tracks
    // do not name as their origin, so a player cannot resolve them. Returns
    // how many entries changed, -1 on failure.
    Q_INVOKABLE int plantUnresolvedEngineEntries(const QString &stickRoot, const QString &playlist, const QString &uuid)
    {
        const std::string file = stickRoot.toStdString() + "/Engine Library/Database2/m.db";
        sqlite3 *db = nullptr;
        if (sqlite3_open(file.c_str(), &db) != SQLITE_OK) {
            sqlite3_close(db);
            return -1;
        }
        sqlite3_stmt *stmt = nullptr;
        int changed = -1;
        if (sqlite3_prepare_v2(db, "UPDATE PlaylistEntity SET databaseUuid = ? WHERE listId = "
                                   "(SELECT id FROM Playlist WHERE title = ?);", -1, &stmt, nullptr) == SQLITE_OK) {
            const std::string u = uuid.toStdString();
            const std::string t = playlist.toStdString();
            sqlite3_bind_text(stmt, 1, u.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, t.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_DONE) {
                changed = sqlite3_changes(db);
            }
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return changed;
    }

    // A stick copy's Engine rows the player has analysed get their beat
    // grid locked, as a DJ locks one on the player. How many rows changed,
    // -1 on failure.
    Q_INVOKABLE int lockAnalysedEngineBeatGrids(const QString &stickRoot)
    {
        const std::string file = stickRoot.toStdString() + "/Engine Library/Database2/m.db";
        sqlite3 *db = nullptr;
        if (sqlite3_open(file.c_str(), &db) != SQLITE_OK) {
            sqlite3_close(db);
            return -1;
        }
        int changed = -1;
        if (sqlite3_exec(db, "UPDATE Track SET isBeatGridLocked = 1 WHERE isAnalyzed = 1;", nullptr, nullptr, nullptr)
            == SQLITE_OK) {
            changed = sqlite3_changes(db);
        }
        sqlite3_close(db);
        return changed;
    }

    // A stick copy's Engine row as after a DJ moved its beat grid on the
    // player, and its overview file gone, so that the next copy writes that
    // file and leaves the grid (moved_grid_fixture.hpp). Where the grid
    // starts then, in samples; -1 on failure.
    Q_INVOKABLE double moveEngineGridAndDropOverviewFile(const QString &stickRoot, int id)
    {
        try {
            const auto library = seabass::pathFromUtf8(stickRoot.toStdString()) / "Engine Library";
            seabass::testing::moveGridOnPlayer(library, id, 4000.0);
            return seabass::testing::removeOverviewFile(library, id) ? seabass::testing::gridStartOf(library, id) : -1.0;
        } catch (const std::exception &) {
            return -1.0;
        }
    }
    // What is kept of the file as an older Seabass left it, without the grid
    // moved on the player (moved_grid_fixture.hpp).
    Q_INVOKABLE bool forgetMovedGridInKept(const QString &stickRoot, const QString &pathOnStick)
    {
        try {
            return seabass::testing::forgetMovedGridInKept(seabass::pathFromUtf8(stickRoot.toStdString()),
                                                           pathOnStick.toStdString());
        } catch (const std::exception &) {
            return false;
        }
    }
    Q_INVOKABLE double engineGridStart(const QString &stickRoot, int id) const
    {
        try {
            return seabass::testing::gridStartOf(seabass::pathFromUtf8(stickRoot.toStdString()) / "Engine Library", id);
        } catch (const std::exception &) {
            return -1.0;
        }
    }

    // One analysed Engine row's beat grid locked, the one with the lowest
    // id. How many rows changed (1), -1 on failure.
    Q_INVOKABLE int lockOneAnalysedEngineBeatGrid(const QString &stickRoot)
    {
        const std::string file = stickRoot.toStdString() + "/Engine Library/Database2/m.db";
        sqlite3 *db = nullptr;
        if (sqlite3_open(file.c_str(), &db) != SQLITE_OK) {
            sqlite3_close(db);
            return -1;
        }
        int changed = -1;
        if (sqlite3_exec(db,
                         "UPDATE Track SET isBeatGridLocked = 1 WHERE id = "
                         "(SELECT MIN(id) FROM Track WHERE isAnalyzed = 1);",
                         nullptr, nullptr, nullptr)
            == SQLITE_OK) {
            changed = sqlite3_changes(db);
        }
        sqlite3_close(db);
        return changed;
    }

    // Every Engine row's beat data, as stored, by track id: the sha256 of
    // the blob in hex, "" for NULL. Read straight from m.db, so a test can
    // count the rows a save really changed. Empty on failure.
    Q_INVOKABLE QVariantMap engineBeatDataDigests(const QString &stickRoot) const
    {
        return performanceDataDigests(stickRoot, "SELECT trackId, beatData FROM PerformanceData;");
    }
    // The same of the overview column (the waveform the player drew).
    Q_INVOKABLE QVariantMap engineOverviewDigests(const QString &stickRoot) const
    {
        return performanceDataDigests(stickRoot, "SELECT trackId, overviewWaveFormData FROM PerformanceData;");
    }
    QVariantMap performanceDataDigests(const QString &stickRoot, const char *sql) const
    {
        const std::string file = stickRoot.toStdString() + "/Engine Library/Database2/m.db";
        sqlite3 *db = nullptr;
        QVariantMap out;
        if (sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            sqlite3_close(db);
            return out;
        }
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const QString id = QString::number(sqlite3_column_int64(stmt, 0));
                const auto *bytes = static_cast<const char *>(sqlite3_column_blob(stmt, 1));
                const int size = sqlite3_column_bytes(stmt, 1);
                out[id] = bytes == nullptr ? QString()
                                           : QString::fromLatin1(QCryptographicHash::hash(QByteArray(bytes, size),
                                                                                          QCryptographicHash::Sha256)
                                                                     .toHex());
            }
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return out;
    }

    // The TESTSHARK stick of tests/fixtures/testshark_t73 put back
    // together the way tests/assemble_t73_stick.cmake does: its PIONEER
    // folder and audio heads, and engine/<db> as the Engine library's m.db.
    // The stick's root, or empty on failure.
    Q_INVOKABLE QString t73StickCopy(const QString &fixtureRoot, const QString &db)
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        static std::atomic<int> copies{0};
        const fs::path root = seabass::testing::scratchRoot()
            / ("seabass_qml_t73_" + std::to_string(QCoreApplication::applicationPid()) + "_"
               + std::to_string(copies++));
        fs::remove_all(root, ec);
        fs::create_directories(root, ec);
        const fs::path from = seabass::pathFromUtf8(fixtureRoot.toStdString());
        fs::copy(from / "stick", root, fs::copy_options::recursive, ec);
        if (ec) {
            return {};
        }
        fs::create_directories(root / "Engine Library" / "Database2", ec);
        fs::copy_file(from / "engine" / seabass::pathFromUtf8(db.toStdString()),
                      root / "Engine Library" / "Database2" / "m.db", ec);
        if (ec) {
            return {};
        }
        m_roots.append(seabass::gui::pathToQString(root));
        return m_roots.last();
    }

    // The TESTSHARK stick in step with its export and without a record yet
    // (as testshark_t73_test's "t73_insync_first"): Sync after rekordbox
    // Export has nothing to do and offers Remember this export.
    Q_INVOKABLE QString t73InStepWithoutRecord(const QString &fixtureRoot)
    {
        return t73StickCopy(fixtureRoot, QStringLiteral("m-after-R3d.db"));
    }

    // Takes Engine rows off a stick copy (removeEngineTrackRows), as a
    // stick whose libraries are not in step has them: their rekordbox
    // tracks are then in no Engine row. How many went, -1 on failure.
    Q_INVOKABLE int removeEngineTracks(const QString &stickRoot, const QVariantList &ids)
    {
        std::vector<std::int64_t> rows;
        for (const QVariant &id : ids) {
            rows.push_back(id.toLongLong());
        }
        std::string error;
        return seabass::infrastructure::engine::removeEngineTrackRows(
            stickRoot.toStdString() + "/Engine Library/Database2/m.db", rows, &error);
    }

    // The grid Engine's row `trackId` plays, its beats in ms on rekordbox's
    // timeline (#453); empty on failure, which the test then fails on.
    Q_INVOKABLE QVariantList engineBeatsMs(const QString &stickRoot, int trackId) const
    {
        QVariantList beats;
        try {
            seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer(stickRoot.toStdString()
                                                                                + "/Engine Library");
            const std::string id = std::to_string(trackId);
            const double shiftMs = writer.cueTimelineShiftMs(id);
            for (const double beat : writer.playedBeatsMs(id)) {
                beats << beat + shiftMs;
            }
        } catch (const std::exception &e) {
            qWarning("engineBeatsMs: %s", e.what());
            beats.clear();
        }
        return beats;
    }

    // How many analyses of the player are kept on a stick copy
    // (Seabass/engine-analysis/*.tsv).
    Q_INVOKABLE int keptEngineAnalyses(const QString &stickRoot) const
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path dir = seabass::infrastructure::paths::stickKeptEngineAnalysisDir(
            seabass::pathFromUtf8(stickRoot.toStdString()));
        int n = 0;
        if (fs::is_directory(dir, ec)) {
            for (const auto &entry : fs::directory_iterator(dir, ec)) {
                n += entry.path().extension() == ".tsv" ? 1 : 0;
            }
        }
        return n;
    }

    // Moves a file inside a stick copy (an Engine 1.x layout made from a
    // 2.x or 3.x one), or a whole folder (a stick's PIONEER pulled
    // aside). False when it did not move.
    Q_INVOKABLE bool moveFile(const QString &from, const QString &to)
    {
        // A folder moves through Qt: MinGW's std::filesystem::rename asks
        // Windows to replace the target, which Windows refuses for any
        // folder, so every folder move failed there (#218).
        if (QFileInfo(from).isDir()) {
            return QDir().rename(from, to);
        }
        std::error_code ec;
        std::filesystem::rename(seabass::gui::pathFromQString(from), seabass::gui::pathFromQString(to), ec);
        return !ec;
    }

    // Copies `from` over `to` and gives `to` back the modification time it
    // had: a file whose size changed and whose time did not.
    Q_INVOKABLE bool copyKeepingTime(const QString &from, const QString &to)
    {
        std::error_code ec;
        const auto target = seabass::gui::pathFromQString(to);
        const auto modified = std::filesystem::last_write_time(target, ec);
        if (ec || !copyFile(from, to)) {
            return false;
        }
        std::filesystem::last_write_time(target, modified, ec);
        return !ec;
    }

    Q_INVOKABLE bool copyFile(const QString &from, const QString &to)
    {
        std::error_code ec;
        std::filesystem::copy_file(seabass::gui::pathFromQString(from), seabass::gui::pathFromQString(to),
                                   std::filesystem::copy_options::overwrite_existing, ec);
        return !ec;
    }

    // Takes a rekordbox track's .DAT analysis file (its beat grid) off a
    // stick copy, as an export that never analysed its grid leaves it; the
    // .EXT, with the waveform, stays. False when there was none to take.
    Q_INVOKABLE bool removeRekordboxBeatGridFile(const QString &stickRoot, const QString &rekordboxTrackId)
    {
        try {
            const std::string pioneer = stickRoot.toStdString() + "/PIONEER";
            const seabass::infrastructure::rekordbox::AnlzPathIndex index(pioneer);
            const auto path = index.pathFor(static_cast<uint32_t>(rekordboxTrackId.toUInt()));
            if (!path) {
                return false;
            }
            std::error_code ec;
            return std::filesystem::remove(seabass::pathFromUtf8(stickRoot.toStdString() + *path), ec);
        } catch (const std::exception &) {
            return false;
        }
    }

    // Every beat of a rekordbox track's grid on a stick copy, `shiftMs` later.
    Q_INVOKABLE bool shiftRekordboxBeatGrid(const QString &stickRoot, const QString &rekordboxTrackId, int shiftMs)
    {
        try {
            const std::string pioneer = stickRoot.toStdString() + "/PIONEER";
            const seabass::infrastructure::rekordbox::AnlzPathIndex index(pioneer);
            const auto path = index.pathFor(static_cast<uint32_t>(rekordboxTrackId.toUInt()));
            if (!path) {
                return false;
            }
            const std::string dat = stickRoot.toStdString() + *path;
            auto anlz = seabass::infrastructure::rekordbox::AnlzFile::readRaw(dat);
            bool moved = false;
            for (auto &section : anlz.sections) {
                if (section.fourcc != 0x5051545au) {  // PQTZ
                    continue;
                }
                const auto readBE = [&](std::size_t at) {
                    std::uint32_t v = 0;
                    for (std::size_t i = 0; i < 4; ++i) {
                        v = (v << 8) | static_cast<std::uint8_t>(section.rawBytes.at(at + i));
                    }
                    return v;
                };
                const std::uint32_t header = readBE(4);
                const std::uint32_t count = readBE(20);
                for (std::uint32_t beat = 0; beat < count; ++beat) {
                    const std::size_t at = header + beat * 8 + 4;
                    const std::uint32_t ms = readBE(at) + static_cast<std::uint32_t>(shiftMs);
                    for (std::size_t i = 0; i < 4; ++i) {
                        section.rawBytes.at(at + i) = static_cast<char>((ms >> (24 - 8 * i)) & 0xff);
                    }
                    moved = true;
                }
            }
            anlz.writeRaw(dat);
            return moved;
        } catch (const std::exception &) {
            return false;
        }
    }

    // What a stick copy's Engine library holds of analysis, read straight
    // from m.db and the overview files beside it, decoded with libdjinterop's
    // own blob code (as tests/engine_analysis_rows.cpp does for the command
    // line): rows, analysed (isAnalyzed = 1), overviews (overviewWaveFormData
    // of 1024 points), gridsSet (beatData with is_beatgrid_set), overviewFiles
    // (.rgb files in the database's uuid folder), matchingFiles (ones of 1024
    // points over their row's own length), analysedIds. Empty on failure.
    Q_INVOKABLE QVariantMap engineAnalysisRows(const QString &stickRoot) const
    {
        namespace fs = std::filesystem;
        using Overview = djinterop::engine::v3::overview_waveform_data_blob;
        using TrackData = djinterop::engine::v3::track_data_blob;
        using BeatData = djinterop::engine::v3::beat_data_blob;
        const fs::path library = seabass::pathFromUtf8(stickRoot.toStdString()) / "Engine Library";
        const std::string file = seabass::pathToUtf8(library / "Database2" / "m.db");
        sqlite3 *db = nullptr;
        QVariantMap out;
        if (sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            sqlite3_close(db);
            return out;
        }
        const auto blob = [](sqlite3_stmt *stmt, int c) {
            std::vector<std::byte> bytes;
            if (sqlite3_column_type(stmt, c) != SQLITE_NULL) {
                const auto *data = static_cast<const std::byte *>(sqlite3_column_blob(stmt, c));
                bytes.assign(data, data + sqlite3_column_bytes(stmt, c));
            }
            return bytes;
        };
        std::string uuid;
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT uuid FROM Information", -1, &stmt, nullptr) == SQLITE_OK
            && sqlite3_step(stmt) == SQLITE_ROW) {
            uuid = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
        }
        sqlite3_finalize(stmt);
        int rows = 0, analysed = 0, overviews = 0, gridsSet = 0;
        QStringList analysedIds;
        std::map<std::int64_t, double> samplesOf;
        if (sqlite3_prepare_v2(db,
                               "SELECT t.id, t.isAnalyzed, p.trackData, p.overviewWaveFormData, p.beatData FROM Track t"
                               " LEFT JOIN PerformanceData p ON p.trackId = t.id",
                               -1, &stmt, nullptr)
            == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                ++rows;
                const std::int64_t id = sqlite3_column_int64(stmt, 0);
                if (sqlite3_column_int(stmt, 1) == 1) {
                    ++analysed;
                    analysedIds << QString::number(id);
                }
                try {
                    if (const auto record = blob(stmt, 2); !record.empty()) {
                        samplesOf[id] = static_cast<double>(TrackData::from_blob(record).samples);
                    }
                    if (const auto overview = blob(stmt, 3);
                        !overview.empty() && Overview::from_blob(overview).waveform_points.size() == 1024) {
                        ++overviews;
                    }
                    if (const auto beats = blob(stmt, 4);
                        !beats.empty() && BeatData::from_blob(beats).is_beatgrid_set == 1) {
                        ++gridsSet;
                    }
                } catch (const std::exception &) {
                    // A blob that does not decode is none of these.
                }
            }
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        int files = 0, matching = 0;
        std::error_code ec;
        const fs::path dir = library / "Database2" / "OverviewData" / seabass::pathFromUtf8(uuid);
        if (!uuid.empty() && fs::is_directory(dir, ec)) {
            for (const auto &entry : fs::directory_iterator(dir, ec)) {
                if (entry.path().extension() != ".rgb") {
                    continue;
                }
                ++files;
                std::ifstream in(entry.path(), std::ios::binary);
                const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                std::vector<std::byte> bytes(text.size());
                std::transform(text.begin(), text.end(), bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
                try {
                    const Overview overview = Overview::from_blob(bytes);
                    const auto row = samplesOf.find(std::stoll(seabass::pathToUtf8(entry.path().stem())));
                    if (overview.waveform_points.size() == 1024 && row != samplesOf.end()
                        && overview.samples_per_waveform_point == row->second / 1024.0) {
                        ++matching;
                    }
                } catch (const std::exception &) {
                }
            }
        }
        out[QStringLiteral("rows")] = rows;
        out[QStringLiteral("analysed")] = analysed;
        out[QStringLiteral("overviews")] = overviews;
        out[QStringLiteral("gridsSet")] = gridsSet;
        out[QStringLiteral("overviewFiles")] = files;
        out[QStringLiteral("matchingFiles")] = matching;
        out[QStringLiteral("analysedIds")] = analysedIds;
        return out;
    }

    // Files a smart playlist in Engine under the playlist of these titles,
    // the way Engine does: by its path, each title with a ";" after it.
    Q_INVOKABLE bool plantEngineSmartlist(const QString &stickRoot, const QStringList &under)
    {
        sqlite3 *db = nullptr;
        const std::string file = (stickRoot + QStringLiteral("/Engine Library/Database2/m.db")).toStdString();
        bool ok = sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK;
        sqlite3_stmt *stmt = nullptr;
        ok = ok
             && sqlite3_prepare_v2(db,
                                   "INSERT INTO Smartlist (listUuid, title, parentPlaylistPath, nextPlaylistPath, nextListUuid, rules) "
                                   "VALUES ('u-planted', 'Smart', ?, '', '', '');",
                                   -1, &stmt, nullptr)
                    == SQLITE_OK;
        const std::string path = (under.join(QLatin1Char(';')) + QLatin1Char(';')).toStdString();
        ok = ok && sqlite3_bind_text(stmt, 1, path.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return ok;
    }

    // How many entries of a stick copy's Engine playlists a player cannot
    // resolve, read straight from m.db; -1 when it cannot be read.
    Q_INVOKABLE int unresolvedEngineEntries(const QString &stickRoot) const
    {
        try {
            int n = 0;
            for (const auto &u : seabass::infrastructure::engine::unresolvedPlaylistEntries(stickRoot.toStdString()
                                                                                             + "/Engine Library")) {
                n += u.entries;
            }
            return n;
        } catch (const std::exception &) {
            return -1;
        }
    }

    // #57: adds a row to a stick copy's OneLibrary cue table, for the cue
    // table pages. contentId -1 picks a row whose table is empty and whose
    // analysis file is read, other than content_id 392 (the fixture's own
    // damaged row). Returns {contentId, dat: the row's analysis .DAT}, or
    // an empty map on failure.
    Q_INVOKABLE QVariantMap plantCueTableRow(const QString &stickRoot, int contentId, int kind, double positionMs)
    {
        namespace ol = seabass::infrastructure::onelibrary;
        try {
            const std::string pioneer = stickRoot.toStdString() + "/PIONEER";
            const auto tracks = ol::OneLibraryReader(pioneer).readAll();
            std::optional<seabass::domain::Track> row;
            {
                const ol::OneLibraryCueTables tables(pioneer);
                for (const auto &t : tracks) {
                    const bool wanted = contentId >= 0 ? t.sourceId == std::to_string(contentId)
                                                       : t.sourceId != "392" && tables.of(std::stoll(t.sourceId)).empty()
                                                             && seabass::domain::analysisFileRead(t) && !t.cues.empty();
                    if (wanted) {
                        row = t;
                        break;
                    }
                }
            }
            if (!row) {
                return {};
            }
            ol::SqlCipherLibrary lib;
            ol::SqlCipherDb db(lib, ol::OneLibraryCueWriter::dbPathFor(pioneer), /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(ol::OneLibraryCueWriter::dbPathFor(pioneer)));
            const std::string usec = std::to_string(static_cast<long long>(positionMs * 1000.0));
            db.exec("INSERT INTO cue (content_id, kind, colorTableIndex, isActiveLoop, inUsec, outUsec) VALUES ("
                    + row->sourceId + ", " + std::to_string(kind) + ", 0, 0, " + usec + ", " + usec + ");");
            return {{QStringLiteral("contentId"), QString::fromStdString(row->sourceId)},
                    {QStringLiteral("dat"), stickRoot + QString::fromStdString(row->analysisFile)}};
        } catch (const std::exception &e) {
            qWarning() << "plantCueTableRow:" << e.what();
            return {};
        }
    }

    // A playlist on a stick copy in only the libraries named ("rekordbox",
    // "onelibrary", "engine"), holding `count` tracks export.pdb and
    // OneLibrary both list, made and filled by Browse's own changes through
    // the save loop, outside any edit session, so the page under test
    // starts with a clean one. Returns the files, or nothing on failure.
    // A playlist inside folders is named by its titles too, top level
    // first (each folder a library lacks made first): its "/"-joined name
    // alone does not say where its folders end (#324).
    Q_INVOKABLE QStringList
    plantPlaylist(const QString &stickRoot, const QString &name, const QStringList &libraries, int count, const QStringList &titles = {})
    {
        namespace gui = seabass::gui;
        namespace ol = seabass::infrastructure::onelibrary;
        const QString pioneer = stickRoot + QStringLiteral("/PIONEER");
        const QString engine = stickRoot + QStringLiteral("/Engine Library");
        QStringList files;
        try {
            seabass::infrastructure::rekordbox::KaitaiRekordboxReader reader(pioneer.toStdString());
            ol::OneLibraryCueWriter oneLibrary(pioneer.toStdString());
            for (const auto &track : reader.readAll()) {
                if (files.size() >= count) {
                    break;
                }
                if (track.filePath.empty() || files.contains(QString::fromStdString(track.filePath))) {
                    continue;
                }
                try {
                    if (!oneLibrary.contentIdsForFile(track.filePath).empty()) {
                        files << QString::fromStdString(track.filePath);
                    }
                } catch (const ol::OneLibraryRowMissing &) {
                }
            }
        } catch (const std::exception &e) {
            qWarning() << "plantPlaylist:" << e.what();
            return {};
        }
        if (files.size() < count) {
            return {};
        }
        std::vector<std::shared_ptr<gui::PendingChange>> changes;
        auto create = std::make_shared<gui::CreatePlaylistChange>(pioneer, engine, name.toStdString(), libraries);
        if (!titles.isEmpty()) {
            std::vector<std::string> spelled;
            for (const QString &title : titles) {
                spelled.push_back(title.toStdString());
            }
            create->makeFoldersFrom(std::move(spelled));
        }
        changes.push_back(std::move(create));
        for (const QString &file : files) {
            changes.push_back(std::make_shared<gui::AddToPlaylistChange>(pioneer, engine, name.toStdString(),
                                                                         file.toStdString(), file, libraries));
        }
        seabass::application::CancellationToken token;
        gui::SaveContext ctx(token, seabass::application::NullProgressReporter::instance(), nullptr, {}, engine);
        const gui::SaveLoopResult result = gui::runSaveLoop(changes, ctx);
        if (!result.error.isEmpty() || !result.skippedIds.isEmpty()) {
            qWarning() << "plantPlaylist:" << result.error << result.skippedIds;
            return {};
        }
        return files;
    }

    // A track of a playlist moved to `toIndex` in one library of a stick
    // copy alone, outside any edit session: what leaves the libraries with
    // different orders. False on failure.
    Q_INVOKABLE bool moveInOneLibrary(const QString &stickRoot, const QString &library, const QString &playlist,
                                      const QString &file, int toIndex)
    {
        namespace gui = seabass::gui;
        const QString engine = stickRoot + QStringLiteral("/Engine Library");
        seabass::application::CancellationToken token;
        gui::SaveContext ctx(token, seabass::application::NullProgressReporter::instance(), nullptr, {}, engine);
        const gui::SaveLoopResult result = gui::runSaveLoop(
            {std::make_shared<gui::MoveInPlaylistChange>(stickRoot + QStringLiteral("/PIONEER"), engine, playlist.toStdString(),
                                                         file.toStdString(), file, toIndex, QStringList{library})},
            ctx);
        return result.error.isEmpty() && result.appliedIds.size() == 1 && result.skippedIds.isEmpty();
    }

    // A playlist renamed in the libraries named, by Browse's own change,
    // outside any edit session. False on failure.
    Q_INVOKABLE bool renamePlaylistIn(const QString &stickRoot, const QStringList &libraries, const QStringList &titles,
                                      const QString &name)
    {
        namespace gui = seabass::gui;
        const QString engine = stickRoot + QStringLiteral("/Engine Library");
        std::vector<std::string> spelled;
        for (const QString &title : titles) {
            spelled.push_back(title.toStdString());
        }
        seabass::application::CancellationToken token;
        gui::SaveContext ctx(token, seabass::application::NullProgressReporter::instance(), nullptr, {}, engine);
        const gui::SaveLoopResult result = gui::runSaveLoop(
            {std::make_shared<gui::RenamePlaylistChange>(stickRoot + QStringLiteral("/PIONEER"), engine,
                                                         titles.join(QLatin1Char('/')).toStdString(), name.toStdString(),
                                                         libraries, spelled)},
            ctx);
        if (!result.error.isEmpty()) {
            qWarning() << "renamePlaylistIn:" << result.error;
        }
        return result.error.isEmpty() && result.appliedIds.size() == 1;
    }

    // A playlist put last into another folder in one Pioneer library of a
    // stick copy, both named by their titles, as another program does it.
    // False on failure.
    Q_INVOKABLE bool movePlaylistIn(const QString &stickRoot, const QString &library, const QStringList &titles,
                                    const QStringList &into)
    {
        const std::string pioneer = (stickRoot + QStringLiteral("/PIONEER")).toStdString();
        const auto idOf = [](const auto &tree, const QStringList &path) {
            std::int64_t at = 0;
            for (const QString &title : path) {
                const auto node = std::find_if(tree.begin(), tree.end(), [&](const auto &n) {
                    return static_cast<std::int64_t>(n.parentId) == at && n.name == title.toStdString();
                });
                if (node == tree.end()) {
                    return std::int64_t{0};
                }
                at = static_cast<std::int64_t>(node->id);
            }
            return at;
        };
        try {
            if (library == QStringLiteral("rekordbox")) {
                seabass::infrastructure::rekordbox::PdbRowWriter rows(pioneer + "/rekordbox/export.pdb");
                const auto tree = rows.playlistTree();
                return rows.movePlaylist(static_cast<std::uint32_t>(idOf(tree, titles)),
                                         static_cast<std::uint32_t>(idOf(tree, into)))
                       && rows.commit();
            }
            seabass::infrastructure::onelibrary::OneLibraryCueWriter writer(pioneer);
            const auto tree = writer.playlistTree();
            return writer.movePlaylistUnder(idOf(tree, titles), idOf(tree, into));
        } catch (const std::exception &e) {
            qWarning() << "movePlaylistIn:" << e.what();
        }
        return false;
    }

    // Playlists made in one library of a stick copy in the order given, each
    // last among its siblings, so the library's own order is the order given
    // (#350). A path with one "/" is "<folder>/<playlist>": the folder is made
    // when it is not there. Written straight to the file, outside any edit
    // session. False on failure.
    Q_INVOKABLE bool plantPlaylistsInOrder(const QString &stickRoot, const QString &library, const QStringList &paths)
    {
        namespace rb = seabass::infrastructure::rekordbox;
        const std::string pioneer = (stickRoot + QStringLiteral("/PIONEER")).toStdString();
        try {
            std::set<std::string> folders;
            const auto split = [](const QString &path) {
                const qsizetype slash = path.indexOf(QLatin1Char('/'));
                return slash < 0 ? std::pair<std::string, std::string>{std::string(), path.toStdString()}
                                 : std::pair<std::string, std::string>{path.left(slash).toStdString(), path.mid(slash + 1).toStdString()};
            };
            if (library == QStringLiteral("rekordbox")) {
                rb::PdbRowWriter rows(pioneer + "/rekordbox/export.pdb");
                std::map<std::string, uint32_t> folderIds;
                for (const QString &path : paths) {
                    const auto [folder, title] = split(path);
                    uint32_t parent = 0;
                    if (!folder.empty()) {
                        if (!folderIds.count(folder)) {
                            folderIds[folder] = rows.createPlaylist(0, folder, true);
                        }
                        parent = folderIds[folder];
                    }
                    rows.createPlaylist(parent, title, false);
                }
                return rows.commit();
            }
            if (library == QStringLiteral("onelibrary")) {
                seabass::infrastructure::onelibrary::OneLibraryCueWriter w(pioneer);
                for (const QString &path : paths) {
                    const auto [folder, title] = split(path);
                    if (!folder.empty() && folders.insert(folder).second) {
                        w.createPlaylist("", folder, true);
                    }
                    w.createPlaylist(folder, title, false);
                }
                return true;
            }
            if (library == QStringLiteral("engine")) {
                for (const QString &path : paths) {
                    const auto [folder, title] = split(path);
                    std::vector<std::string> titles;
                    if (!folder.empty()) {
                        titles.push_back(folder);
                    }
                    titles.push_back(title);
                    seabass::infrastructure::engine::createEnginePlaylist(
                        (stickRoot + QStringLiteral("/Engine Library")).toStdString(), titles);
                }
                return true;
            }
        } catch (const std::exception &e) {
            qWarning() << "plantPlaylistsInOrder:" << e.what();
        }
        return false;
    }

    // Every rekordbox playlist or folder that a sibling of the same title
    // precedes given a title of its own ("<title> twin", "<title> twin 2"
    // ...), written straight to export.pdb outside any edit session: the
    // anonymized fixture has two top-level "Playlist", and a folder's order
    // is refused where two of one title share it (#384). The count renamed,
    // -1 on failure.
    Q_INVOKABLE int tellRekordboxTwinsApart(const QString &stickRoot)
    {
        try {
            seabass::infrastructure::rekordbox::PdbRowWriter rows(
                (stickRoot + QStringLiteral("/PIONEER/rekordbox/export.pdb")).toStdString());
            const auto tree = rows.playlistTree();
            std::set<std::pair<uint32_t, std::string>> taken;
            for (const auto &n : tree) {
                taken.insert({n.parentId, n.name});
            }
            std::set<std::pair<uint32_t, std::string>> seen;
            int renamed = 0;
            for (const auto &n : tree) {
                if (seen.insert({n.parentId, n.name}).second) {
                    continue;
                }
                std::string to = n.name + " twin";
                for (int i = 2; taken.count({n.parentId, to}); ++i) {
                    to = n.name + " twin " + std::to_string(i);
                }
                if (!rows.renamePlaylist(n.id, to)) {
                    return -1;
                }
                taken.insert({n.parentId, to});
                ++renamed;
            }
            if (renamed > 0 && !rows.commit()) {
                return -1;
            }
            return renamed;
        } catch (const std::exception &e) {
            qWarning() << "tellRekordboxTwinsApart:" << e.what();
            return -1;
        }
    }

    // The OneLibrary playlist tree made unreadable (the column its sibling
    // order is kept in renamed), the tracks left readable: the playlists
    // then come from what the tracks name. False on failure.
    Q_INVOKABLE bool breakOneLibraryPlaylistTree(const QString &stickRoot)
    {
        try {
            namespace ol = seabass::infrastructure::onelibrary;
            const std::string db = ol::OneLibraryCueWriter::dbPathFor((stickRoot + QStringLiteral("/PIONEER")).toStdString());
            ol::SqlCipherLibrary lib;
            ol::SqlCipherDb conn(lib, db, /*readOnly=*/false);
            conn.exec(ol::oneLibraryKeyPragma(db));
            conn.exec("ALTER TABLE playlist RENAME COLUMN sequenceNo TO sequenceNoGone");
            return true;
        } catch (const std::exception &e) {
            qWarning() << "breakOneLibraryPlaylistTree:" << e.what();
            return false;
        }
    }

    // A folder `name` at the top level of one library of a stick copy
    // ("rekordbox", "onelibrary", or "engine", where a folder is a
    // playlist holding another, "<name>/Inside"), written straight to its
    // file outside any edit session. False on failure.
    Q_INVOKABLE bool plantFolder(const QString &stickRoot, const QString &name, const QString &library)
    {
        const std::string pioneer = (stickRoot + QStringLiteral("/PIONEER")).toStdString();
        try {
            if (library == QStringLiteral("rekordbox")) {
                seabass::infrastructure::rekordbox::PdbRowWriter rows(pioneer + "/rekordbox/export.pdb");
                rows.createPlaylist(0, name.toStdString(), true);
                return rows.commit();
            }
            if (library == QStringLiteral("onelibrary")) {
                seabass::infrastructure::onelibrary::OneLibraryCueWriter(pioneer).createPlaylist("", name.toStdString(), true);
                return true;
            }
            if (library == QStringLiteral("engine")) {
                seabass::infrastructure::engine::createEnginePlaylist(
                    (stickRoot + QStringLiteral("/Engine Library")).toStdString(),
                    std::vector<std::string>{name.toStdString(), "Inside"});
                return true;
            }
        } catch (const std::exception &e) {
            qWarning() << "plantFolder:" << e.what();
        }
        return false;
    }

    // #361: pairs the top-level folder `folder` in export.pdb and OneLibrary
    // with its "<folder> tracks" playlist directly inside it, as Seabass's
    // own add does, for the Engine playlist at path `enginePath`, or `folder`
    // without one (engine id 1: nothing here reads Engine for it). Written straight to the stick's
    // pairing file. False when a side lacks the folder or the playlist.
    // `engineAt`: the Engine playlist whose id the pairing has, by its path
    // now; without it, 1.
    Q_INVOKABLE bool pairTracksChild(const QString &stickRoot, const QString &folder, const QString &enginePath = {},
                                     const QString &engineAt = {})
    {
        std::int64_t engineId = engineAt.isEmpty() ? 1 : 0;
        if (!engineAt.isEmpty()) {
            for (const auto &list : seabass::infrastructure::engine::listEnginePlaylists(
                     (stickRoot + QStringLiteral("/Engine Library")).toStdString())) {
                engineId = list.path == engineAt.toStdString() ? list.id : engineId;
            }
            if (engineId == 0) {
                return false;
            }
        }
        namespace domain = seabass::domain;
        const std::string pioneer = (stickRoot + QStringLiteral("/PIONEER")).toStdString();
        const std::string name = folder.toStdString();
        const std::string child = domain::playlistTracksChildName(name);
        domain::PlaylistTracksChildren pairs;
        const auto pairIn = [&](const std::string &format, const auto &tree) {
            for (const auto &top : tree) {
                if (top.parentId != 0 || !top.isFolder || top.name != name) {
                    continue;
                }
                for (const auto &inner : tree) {
                    if (inner.parentId == top.id && !inner.isFolder && inner.name == child) {
                        pairs.push_back({format, static_cast<std::int64_t>(top.id),
                                         static_cast<std::int64_t>(inner.id), engineId,
                                         enginePath.isEmpty() ? name : enginePath.toStdString()});
                        return true;
                    }
                }
            }
            return false;
        };
        try {
            seabass::infrastructure::rekordbox::PdbRowWriter rows(pioneer + "/rekordbox/export.pdb");
            if (!pairIn("rekordbox", rows.playlistTree())
                || !pairIn("onelibrary", seabass::infrastructure::onelibrary::OneLibraryCueWriter(pioneer).playlistTree())) {
                return false;
            }
        } catch (const std::exception &e) {
            qWarning() << "pairTracksChild:" << e.what();
            return false;
        }
        std::string error;
        if (!seabass::infrastructure::local::writePlaylistTracksChildren(
                seabass::pathFromUtf8(stickRoot.toStdString()), pairs,
                [](const std::string &) {}, &error)) {
            qWarning() << "pairTracksChild:" << QString::fromStdString(error);
            return false;
        }
        return true;
    }

    // Two Engine playlists spelling "<folder>/<inner>" on a stick copy: one
    // at the top level with a "/" in its name, and `inner` inside a
    // top-level `folder`. A path Browse cannot tell apart. False on failure.
    // withTracks: the one in the folder holds the library's first two tracks,
    // the other its third.
    Q_INVOKABLE bool plantEngineSlashTwin(const QString &stickRoot, const QString &folder, const QString &inner,
                                          bool withTracks = false)
    {
        try {
            auto db = djinterop::engine::load_database((stickRoot + QStringLiteral("/Engine Library")).toStdString());
            auto top = db.create_root_playlist((folder + QLatin1Char('/') + inner).toStdString());
            auto inside = db.create_root_playlist(folder.toStdString()).create_sub_playlist(inner.toStdString());
            if (withTracks) {
                const auto tracks = db.tracks();
                if (tracks.size() < 3) {
                    qWarning() << "plantEngineSlashTwin: the stick has" << tracks.size() << "tracks, not three";
                    return false;
                }
                inside.add_track_back(tracks.at(0));
                inside.add_track_back(tracks.at(1));
                top.add_track_back(tracks.at(2));
            }
            return true;
        } catch (const std::exception &e) {
            qWarning() << "plantEngineSlashTwin:" << e.what();
        }
        return false;
    }

    // Engine's playlist of these titles deleted, as Engine DJ or another
    // computer would between two runs of Seabass. False on failure.
    Q_INVOKABLE bool deleteEnginePlaylistByTitles(const QString &stickRoot, const QStringList &titles)
    {
        namespace engine = seabass::infrastructure::engine;
        std::vector<std::string> wanted;
        for (const QString &title : titles) {
            wanted.push_back(title.toStdString());
        }
        try {
            const std::string library = (stickRoot + QStringLiteral("/Engine Library")).toStdString();
            return engine::deleteEnginePlaylistById(library, engine::resolveEnginePlaylistId(library, wanted)) > 0;
        } catch (const std::exception &e) {
            qWarning() << "deleteEnginePlaylistByTitles:" << e.what();
        }
        return false;
    }

    // A playlist_content row for `file` under OneLibrary's node at `name`,
    // folder or not, written straight to the file: what released builds
    // left against a folder of a playlist's name (#151), and what makes
    // the folder show up as a playlist with members. False on failure.
    Q_INVOKABLE bool addOneLibraryRow(const QString &stickRoot, const QString &name, const QString &file)
    {
        try {
            // Written as rows, not through the writer: a released build put
            // rows against a folder, which the writer refuses now (#361).
            namespace ol = seabass::infrastructure::onelibrary;
            const std::string pioneer = (stickRoot + QStringLiteral("/PIONEER")).toStdString();
            const std::vector<int64_t> rows = ol::OneLibraryCueWriter(pioneer).contentIdsForFile(file.toStdString());
            if (rows.empty()) {
                return false;
            }
            const std::string db = ol::OneLibraryCueWriter::dbPathFor(pioneer);
            ol::SqlCipherLibrary lib;
            ol::SqlCipherDb conn(lib, db, /*readOnly=*/false);
            conn.exec(ol::oneLibraryKeyPragma(db));
            ol::SqlCipherStatement list(conn, "SELECT playlist_id FROM playlist WHERE name = ? AND "
                                              "coalesce(playlist_id_parent, 0) = 0");
            list.bindText(1, name.toStdString());
            if (!list.step()) {
                return false;
            }
            const std::string playlist = std::to_string(list.columnInt64(0));
            conn.exec("INSERT INTO playlist_content (content_id, playlist_id, sequenceNo) SELECT "
                      + std::to_string(rows.front()) + ", " + playlist
                      + ", coalesce(max(sequenceNo), 0) + 1 FROM playlist_content WHERE playlist_id = " + playlist);
            return true;
        } catch (const std::exception &e) {
            qWarning() << "addOneLibraryRow:" << e.what();
        }
        return false;
    }

    // Two files whose names differ only in how the accent is written, each
    // a track of export.pdb: their paths. Empty where the disk takes both
    // names for one.
    Q_INVOKABLE QStringList plantTwinTracks(const QString &stickRoot)
    {
        namespace testing = seabass::testing;
        testing::EngineChangeStick stick;
        stick.root = seabass::gui::pathFromQString(stickRoot);
        stick.pioneer = stick.root / "PIONEER";
        QStringList files;
        if (const auto twins = testing::makeTwinFiles(stick.root, "twin")) {
            for (const std::string &relative : {twins->composed, twins->decomposed}) {
                testing::plantRekordboxRow(stick, relative, "Twin");
                files << seabass::gui::pathToQString(stick.root / seabass::pathFromUtf8(relative));
            }
        }
        return files;
    }

    // A playlist entry for `file` in export.pdb's playlist `name` alone,
    // made through the save loop as Browse would: export.pdb then lists a
    // track OneLibrary does not (#338). False on failure.
    Q_INVOKABLE bool addRekordboxRow(const QString &stickRoot, const QString &name, const QString &file)
    {
        namespace gui = seabass::gui;
        const QString pioneer = stickRoot + QStringLiteral("/PIONEER");
        const QString engine = stickRoot + QStringLiteral("/Engine Library");
        std::vector<std::shared_ptr<gui::PendingChange>> changes;
        changes.push_back(std::make_shared<gui::AddToPlaylistChange>(pioneer, engine, name.toStdString(), file.toStdString(),
                                                                     file, QStringList{QStringLiteral("rekordbox")}));
        seabass::application::CancellationToken token;
        gui::SaveContext ctx(token, seabass::application::NullProgressReporter::instance(), nullptr, {}, engine);
        const gui::SaveLoopResult result = gui::runSaveLoop(changes, ctx);
        if (!result.error.isEmpty() || !result.skippedIds.isEmpty()) {
            qWarning() << "addRekordboxRow:" << result.error << result.skippedIds;
            return false;
        }
        return true;
    }

    // A second export.pdb track row for the file of `file`, and playlist
    // `name`'s entry of it moved onto that second row, as a catalog with
    // two rows of one file lists it (#338): the playlist names the row
    // that is not the first. False on failure.
    Q_INVOKABLE bool duplicateRekordboxRowInPlaylist(const QString &stickRoot, const QString &name, const QString &file)
    {
        namespace rb = seabass::infrastructure::rekordbox;
        try {
            rb::PdbRowWriter rows((stickRoot + QStringLiteral("/PIONEER/rekordbox/export.pdb")).toStdString());
            // The file as export.pdb spells it, from the stick's root. The
            // reader hands native separators ("\\" on Windows), the root
            // comes with "/".
            const QString filePath = QDir::fromNativeSeparators(file);
            const QString root = QDir::fromNativeSeparators(stickRoot);
            const std::string path = filePath.startsWith(root) ? filePath.mid(root.size()).toStdString()
                                                               : filePath.toStdString();
            uint32_t first = 0;
            for (const auto &row : rows.trackPathRows()) {
                if (row.filePath == path) {
                    first = row.id;
                    break;
                }
            }
            uint32_t playlist = 0;
            for (const auto &node : rows.playlistTree()) {
                if (!node.isFolder && node.name == name.toStdString()) {
                    playlist = node.id;
                }
            }
            const size_t dot = path.rfind('.');
            if (first == 0 || playlist == 0 || dot == std::string::npos || dot < 2) {
                qWarning() << "duplicateRekordboxRowInPlaylist: no row" << first << "or playlist" << playlist << "for" << file;
                return false;
            }
            // Another spelling of the same length, as addTrack() refuses
            // a path a row names already; the path is then set back.
            rb::PdbRowWriter::NewTrack track;
            track.pathOnStick = path;
            track.pathOnStick[dot - 1] = path[dot - 1] == 'Z' ? 'Y' : 'Z';
            track.title = "Second row";
            track.date = "2026-12-12";
            const uint32_t second = rows.addTrack(track);
            std::string refusal;
            if (!rows.setTrackFilePath(second, path.substr(path.rfind('/') + 1), path, &refusal)) {
                qWarning() << "duplicateRekordboxRowInPlaylist:" << QString::fromStdString(refusal);
                return false;
            }
            if (!rows.repointPlaylistEntry(playlist, first, second)) {
                qWarning() << "duplicateRekordboxRowInPlaylist: no entry to repoint";
                return false;
            }
            return rows.commit();
        } catch (const std::exception &e) {
            qWarning() << "duplicateRekordboxRowInPlaylist:" << e.what();
        }
        return false;
    }

    // A OneLibrary row of its own for a file export.pdb has no row for:
    // a copy of the row of `file` under the stored path `path`
    // ("/Contents/..."), put first in OneLibrary's playlist `name`, as
    // rekordbox left a fresh copy of a track whose export.pdb row it
    // deleted (#338). The new row's content id, or empty on failure.
    Q_INVOKABLE QString addOneLibraryOnlyRow(const QString &stickRoot, const QString &name, const QString &file,
                                             const QString &path)
    {
        namespace ol = seabass::infrastructure::onelibrary;
        try {
            const std::string pioneer = (stickRoot + QStringLiteral("/PIONEER")).toStdString();
            const std::vector<int64_t> rows = ol::OneLibraryCueWriter(pioneer).contentIdsForFile(file.toStdString());
            if (rows.empty()) {
                return {};
            }
            const std::string db = ol::OneLibraryCueWriter::dbPathFor(pioneer);
            ol::SqlCipherLibrary lib;
            ol::SqlCipherDb conn(lib, db, /*readOnly=*/false);
            conn.exec(ol::oneLibraryKeyPragma(db));
            const std::string copy = seabass::testing::copyOneLibraryRow(conn, std::to_string(rows.front()));
            ol::SqlCipherStatement setPath(conn, "UPDATE content SET path = ? WHERE content_id = ?");
            setPath.bindText(1, path.toStdString());
            setPath.bindInt64(2, std::stoll(copy));
            setPath.step();
            ol::SqlCipherStatement list(conn, "SELECT playlist_id FROM playlist WHERE name = ?");
            list.bindText(1, name.toStdString());
            if (!list.step()) {
                return {};
            }
            const std::string playlist = std::to_string(list.columnInt64(0));
            conn.exec("UPDATE playlist_content SET sequenceNo = sequenceNo + 1 WHERE playlist_id = " + playlist);
            conn.exec("INSERT INTO playlist_content (content_id, playlist_id, sequenceNo) VALUES (" + copy + ", " + playlist
                      + ", 1)");
            return QString::fromStdString(copy);
        } catch (const std::exception &e) {
            qWarning() << "addOneLibraryOnlyRow:" << e.what();
        }
        return {};
    }

    // `count` of the Engine library's own tracks (by id) put into its
    // playlist `name` on a stick copy, the playlist made first when it is
    // missing; written straight to the file. How many went in.
    Q_INVOKABLE int fillEnginePlaylist(const QString &stickRoot, const QString &name, int count)
    {
        namespace engine = seabass::infrastructure::engine;
        const std::string library = (stickRoot + QStringLiteral("/Engine Library")).toStdString();
        std::vector<std::int64_t> ids;
        sqlite3 *db = nullptr;
        const std::string file = library + "/Database2/m.db";
        if (sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
            sqlite3_stmt *stmt = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT id FROM Track ORDER BY id LIMIT ?;", -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_int(stmt, 1, count);
                while (sqlite3_step(stmt) == SQLITE_ROW) {
                    ids.push_back(sqlite3_column_int64(stmt, 0));
                }
            }
            sqlite3_finalize(stmt);
        }
        sqlite3_close(db);
        int added = 0;
        try {
            const std::int64_t list = engine::enginePlaylistCountAtPath(library, name.toStdString()) == 0
                                          ? engine::createEnginePlaylist(library, std::vector<std::string>{name.toStdString()})
                                          : engine::resolveEnginePlaylistId(library, std::vector<std::string>{name.toStdString()});
            for (const std::int64_t id : ids) {
                added += engine::insertIntoEnginePlaylistById(library, list, id, std::nullopt) ? 1 : 0;
            }
        } catch (const std::exception &e) {
            qWarning() << "fillEnginePlaylist:" << e.what();
        }
        return added;
    }

    // An Engine playlist named by its titles, top level first (a title may
    // hold a "/"), holding one track no other library and no other
    // playlist has: a small file at Contents/Planted/`file` on the stick
    // copy and its row. The file's path, or "" on failure.
    Q_INVOKABLE QString plantEnginePlaylistWithItsOwnTrack(const QString &stickRoot, const QStringList &titles,
                                                           const QString &file)
    {
        namespace engine = seabass::infrastructure::engine;
        const std::filesystem::path library = seabass::gui::pathFromQString(stickRoot + QStringLiteral("/Engine Library"));
        const std::filesystem::path audio =
            seabass::gui::pathFromQString(stickRoot + QStringLiteral("/Contents/Planted/") + file);
        try {
            std::filesystem::create_directories(audio.parent_path());
            std::ofstream(audio, std::ios::binary) << "not really audio";
            std::int64_t track = 0;
            {
                auto db = djinterop::engine::load_database(seabass::pathToUtf8(library));
                djinterop::track_snapshot s;
                s.relative_path = seabass::pathToGenericUtf8(audio.lexically_relative(library));
                s.title = file.toStdString();
                track = db.create_track(s).id();
            }
            std::vector<std::string> spelled;
            for (const QString &title : titles) {
                spelled.push_back(title.toStdString());
            }
            const std::int64_t list = engine::createEnginePlaylist(seabass::pathToUtf8(library), spelled);
            if (engine::addToEnginePlaylistById(seabass::pathToUtf8(library), list, track)) {
                return QString::fromStdString(seabass::pathToGenericUtf8(audio));
            }
        } catch (const std::exception &e) {
            qWarning() << "plantEnginePlaylistWithItsOwnTrack:" << e.what();
        }
        return {};
    }

    // An Engine playlist named by its titles, top level first, holding
    // `files` (absolute, on the stick) in that order, each with a Track row
    // made for it; `alsoRows` get a row and stay out. False on failure.
    Q_INVOKABLE bool plantEnginePlaylistOf(const QString &stickRoot, const QStringList &titles, const QStringList &files,
                                           const QStringList &alsoRows)
    {
        namespace engine = seabass::infrastructure::engine;
        const std::string library = (stickRoot + QStringLiteral("/Engine Library")).toStdString();
        const QVariantList ids = shareWithEngine(stickRoot, files + alsoRows);
        if (ids.size() != files.size() + alsoRows.size()) {
            return false;
        }
        try {
            std::vector<std::string> spelled;
            for (const QString &title : titles) {
                spelled.push_back(title.toStdString());
            }
            const std::int64_t list = engine::createEnginePlaylist(library, spelled);
            for (qsizetype i = 0; i < files.size(); ++i) {
                if (!engine::addToEnginePlaylistById(library, list, ids.at(i).toLongLong())) {
                    return false;
                }
            }
            return true;
        } catch (const std::exception &e) {
            qWarning() << "plantEnginePlaylistOf:" << e.what();
        }
        return false;
    }

    // A Track row in the Engine library of a stick copy for each of
    // `files` (absolute, on the stick), in no playlist: the fixture's
    // Engine was anonymized apart from the other two libraries, so this is
    // how a playlist of theirs can be followed into Engine. The new rows'
    // ids in the order of `files`, or nothing on failure. A file that has
    // a row already keeps it.
    Q_INVOKABLE QVariantList shareWithEngine(const QString &stickRoot, const QStringList &files)
    {
        const std::filesystem::path library = seabass::gui::pathFromQString(stickRoot + QStringLiteral("/Engine Library"));
        QVariantList ids;
        try {
            auto db = djinterop::engine::load_database(seabass::pathToUtf8(library));
            for (const QString &file : files) {
                djinterop::track_snapshot s;
                s.relative_path =
                    seabass::pathToGenericUtf8(seabass::gui::pathFromQString(file).lexically_relative(library));
                const auto there = db.tracks_by_relative_path(*s.relative_path);
                ids << QVariant::fromValue(
                    static_cast<qint64>(there.empty() ? db.create_track(s).id() : there.front().id()));
            }
        } catch (const std::exception &e) {
            qWarning() << "shareWithEngine:" << e.what();
            return {};
        }
        return ids;
    }

    // Every playlist and folder of the Engine library of a stick copy as
    // its node titles, top level first (EnginePlaylistInfo::titles), read
    // from the file; nothing when it cannot be read.
    Q_INVOKABLE QVariantList engineNodeTitles(const QString &stickRoot) const
    {
        QVariantList out;
        try {
            for (const auto &info : seabass::infrastructure::engine::listEnginePlaylists(
                     (stickRoot + QStringLiteral("/Engine Library")).toStdString())) {
                QStringList titles;
                for (const auto &t : info.titles) {
                    titles << QString::fromStdString(t);
                }
                out << titles;
            }
        } catch (const std::exception &e) {
            qWarning() << "engineNodeTitles:" << e.what();
        }
        return out;
    }

    // The track ids of the Engine playlist at `path` on a stick copy, in
    // its order; nothing when no one playlist spells it.
    Q_INVOKABLE QVariantList enginePlaylistTrackIds(const QString &stickRoot, const QString &path) const
    {
        QVariantList out;
        try {
            namespace engine = seabass::infrastructure::engine;
            const std::string library = (stickRoot + QStringLiteral("/Engine Library")).toStdString();
            const std::vector<std::int64_t> spelledBy = engine::enginePlaylistIdsAtPath(library, path.toStdString());
            if (spelledBy.size() != 1) {
                return out;
            }
            for (const std::int64_t id : engine::engineTrackIdsInPlaylistById(library, spelledBy.front())) {
                out << QVariant::fromValue(static_cast<qint64>(id));
            }
        } catch (const std::exception &e) {
            qWarning() << "enginePlaylistTrackIds:" << e.what();
        }
        return out;
    }

    // The folders at the top level of export.pdb ("rekordbox") or
    // OneLibrary ("onelibrary") on a stick copy, by name, read from the
    // file; nothing when it cannot be read.
    Q_INVOKABLE QStringList topLevelFoldersIn(const QString &stickRoot, const QString &library) const
    {
        const std::string pioneer = (stickRoot + QStringLiteral("/PIONEER")).toStdString();
        QStringList out;
        try {
            if (library == QStringLiteral("rekordbox")) {
                const seabass::infrastructure::rekordbox::PdbRowWriter rows(pioneer + "/rekordbox/export.pdb");
                for (const auto &node : rows.playlistTree()) {
                    if (node.parentId == 0 && node.isFolder) {
                        out << QString::fromStdString(node.name);
                    }
                }
            } else if (library == QStringLiteral("onelibrary")) {
                seabass::infrastructure::onelibrary::OneLibraryCueWriter writer(pioneer);
                for (const auto &node : writer.playlistTree()) {
                    if (node.parentId == 0 && node.isFolder) {
                        out << QString::fromStdString(node.name);
                    }
                }
            }
        } catch (const std::exception &e) {
            qWarning() << "topLevelFoldersIn:" << e.what();
        }
        return out;
    }

    // The playlists one library of a stick copy holds, by full path, read
    // from the files (playlistPathsIn): "rekordbox", "onelibrary", "engine".
    Q_INVOKABLE QStringList playlistsIn(const QString &stickRoot, const QString &library) const
    {
        const QString at = library == QStringLiteral("engine") ? stickRoot + QStringLiteral("/Engine Library")
                                                               : stickRoot + QStringLiteral("/PIONEER");
        QStringList out;
        const seabass::gui::PlaylistPathsRead read = seabass::gui::playlistPathsIn(library.toStdString(), at.toStdString());
        for (const auto &path : read.paths) {
            out << QString::fromStdString(path);
        }
        if (!read.error.empty()) {
            qWarning() << "playlistsIn:" << QString::fromStdString(read.error);
        }
        return out;
    }

    // The marks Seabass made as folders in its side store on a stick copy
    // (<stick>/Seabass/engine-folders), across every Engine library there,
    // without the store's format header line; nothing when there is no store
    // or it cannot be read.
    Q_INVOKABLE QStringList engineFolderMarks(const QString &stickRoot) const
    {
        namespace fs = std::filesystem;
        QStringList out;
        try {
            const fs::path dir = seabass::infrastructure::paths::stickEngineFolderMarksDir(
                seabass::pathFromUtf8(stickRoot.toStdString()));
            std::error_code ec;
            if (!fs::is_directory(dir, ec) || ec) {
                return out;
            }
            for (const auto &entry : fs::directory_iterator(dir, ec)) {
                if (ec || !entry.is_regular_file()) {
                    continue;
                }
                std::ifstream in(entry.path(), std::ios::binary);
                if (!in) {
                    continue;
                }
                const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                std::size_t at = 0;
                bool first = true;
                while (at <= text.size()) {
                    const std::size_t nl = text.find('\n', at);
                    const std::string line = text.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
                    if (!line.empty() && !(first && line.rfind("seabass-engine-folder-marks", 0) == 0)) {
                        out << QString::fromStdString(line);
                    }
                    first = false;
                    if (nl == std::string::npos) {
                        break;
                    }
                    at = nl + 1;
                }
            }
        } catch (const std::exception &e) {
            qWarning() << "engineFolderMarks:" << e.what();
        }
        return out;
    }

    // How many tracks the playlist at `path` (its titles joined by "/")
    // holds in export.pdb ("rekordbox") or OneLibrary ("onelibrary") on a
    // stick copy, read from the files; -1 when no playlist (a folder is
    // none) has that path there, or the file cannot be read.
    Q_INVOKABLE int playlistTrackCountIn(const QString &stickRoot, const QString &library, const QString &path) const
    {
        const std::string pioneer = (stickRoot + QStringLiteral("/PIONEER")).toStdString();
        const std::string wanted = path.toStdString();
        try {
            if (library == QStringLiteral("rekordbox")) {
                const seabass::infrastructure::rekordbox::PdbRowWriter rows(pioneer + "/rekordbox/export.pdb");
                for (const auto &p : seabass::infrastructure::rekordbox::rekordboxPlaylistTree(pioneer)) {
                    std::string joined;
                    for (const auto &t : p.titles) {
                        joined += (joined.empty() ? "" : "/") + t;
                    }
                    if (!p.folder && (p.titles.empty() ? p.path : joined) == wanted) {
                        return static_cast<int>(rows.playlistTrackIds(p.id).size());
                    }
                }
            } else if (library == QStringLiteral("onelibrary")) {
                const auto tree = seabass::infrastructure::onelibrary::oneLibraryPlaylistTree(pioneer);
                std::map<std::int64_t, const seabass::infrastructure::onelibrary::OneLibraryCueWriter::PlaylistNode *> byId;
                for (const auto &n : tree) {
                    byId[n.id] = &n;
                }
                seabass::infrastructure::onelibrary::OneLibraryCueWriter writer(pioneer);
                for (const auto &n : tree) {
                    std::string joined;
                    std::int64_t id = n.id;
                    for (size_t steps = 0; id != 0 && steps <= tree.size() && byId.count(id) == 1; ++steps) {
                        joined = byId[id]->name + (joined.empty() ? "" : "/" + joined);
                        id = byId[id]->parentId;
                    }
                    if (!n.isFolder && joined == wanted) {
                        return static_cast<int>(writer.playlistContentById(n.id).size());
                    }
                }
            }
        } catch (const std::exception &e) {
            qWarning() << "playlistTrackCountIn:" << e.what();
        }
        return -1;
    }

private:
    // giveOneLibraryItsOwnAnalysis() and addOneLibraryRowWithItsOwnAnalysis():
    // seabass::testing::giveOneLibraryItsOwnAnalysis() as {shared, own}.
    QVariantMap ownAnalysisFor(const QString &stickRoot, const QString &rekordboxId, bool addRow)
    {
        try {
            const auto rows = seabass::testing::giveOneLibraryItsOwnAnalysis(stickRoot.toStdString(), rekordboxId.toStdString(), addRow);
            if (!rows) {
                return {};
            }
            return {{QStringLiteral("shared"), QString::fromStdString(rows->shared)},
                    {QStringLiteral("own"), QString::fromStdString(rows->own)}};
        } catch (const std::exception &e) {
            qWarning() << "ownAnalysisFor:" << e.what();
            return {};
        }
    }

    static std::optional<seabass::domain::Track> oneLibraryRowWithCues(const QString &stickRoot, const QString &contentId)
    {
        return seabass::testing::oneLibraryRowWithCues(stickRoot.toStdString(), contentId.toStdString());
    }

    // fillLargeExportSyncRows' proposal: per section, in Section's order,
    // 100 conflicts, 60 playlist creates, 400 adds, 200 removals, 600
    // memberships, 150 ratings to Engine, 150 cue rows, 100 ratings back
    // onto rekordbox, 1000 of Engine's own, 100 playlists only Engine has
    // and 200 refused adds.
    static seabass::domain::EngineUpdateProposal largeExportSyncProposal()
    {
        namespace d = seabass::domain;
        int n = 0;
        // Every seventh reason runs to two lines, every third has none.
        const auto header = [&n](const std::string &key) {
            d::EngineUpdateItemHeader h;
            h.key = key;
            h.checkedByDefault = true;
            ++n;
            if (n % 7 == 0) {
                h.reasonText = "hand-built at scale, with a reason long enough to wrap onto a second line of the row "
                               "at the width the test gives the page, so this row is taller than its neighbours";
            } else if (n % 3 != 0) {
                h.reasonText = "hand-built at scale";
            }
            return h;
        };
        const auto track = [](const std::string &name) {
            d::Track t;
            t.title = name;
            t.artist = "Artist";
            t.filename = name + ".mp3";
            t.filePath = "/stick/Contents/" + name + ".mp3";
            return t;
        };
        const auto name = [](const char *prefix, int i) { return std::string(prefix) + std::to_string(i); };
        d::EngineUpdateProposal p;
        for (int i = 0; i < 100; ++i) {
            d::TrackToRemove gone;
            gone.header = header("track|contents/" + name("gone", i) + ".mp3");
            gone.engine = track(name("gone", i));
            gone.pathKey = "contents/" + name("gone", i) + ".mp3";
            d::EngineUpdateConflict conflict;
            conflict.header = gone.header;
            conflict.header.checkedByDefault = false;
            conflict.header.conflict = true;
            conflict.rekordboxSide = "Remove this track from Engine";
            conflict.engineSide = "Keep it in Engine";
            conflict.rekordboxChoice = {gone};
            p.conflicts.push_back(conflict);
        }
        for (int i = 0; i < 60; ++i) {
            d::PlaylistCreate create;
            create.header = header("playlist|" + std::to_string(100 + i));
            create.pdbId = static_cast<std::uint32_t>(100 + i);
            create.path = name("New ", i);
            p.playlistsToCreate.push_back(create);
        }
        for (int i = 0; i < 400; ++i) {
            d::TrackToAdd add;
            add.header = header("track|contents/" + name("add", i) + ".mp3");
            add.rekordbox = track(name("add", i));
            add.stickRelativePath = "Contents/" + name("add", i) + ".mp3";
            add.pathKey = "contents/" + name("add", i) + ".mp3";
            p.tracksToAdd.push_back(add);
        }
        for (int i = 0; i < 200; ++i) {
            d::TrackToRemove removal;
            removal.header = header("track|contents/" + name("remove", i) + ".mp3");
            removal.engine = track(name("remove", i));
            removal.pathKey = "contents/" + name("remove", i) + ".mp3";
            p.tracksToRemove.push_back(removal);
        }
        for (int i = 0; i < 600; ++i) {
            d::MembershipEdit m;
            m.header = header("member|100|contents/" + name("member", i) + ".mp3");
            m.pdbId = 100;
            m.playlistPath = "New 0";
            m.pathKey = "contents/" + name("member", i) + ".mp3";
            m.track = track(name("member", i));
            p.membership.push_back(m);
        }
        for (int i = 0; i < 250; ++i) {
            d::MetadataEdit rating;
            const bool toEngine = i < 150;
            rating.header = header("rating|contents/" + name("rated", i) + ".mp3");
            rating.direction = toEngine ? d::MetadataEdit::Direction::ToEngine : d::MetadataEdit::Direction::ToRekordbox;
            rating.rekordbox = track(name("rated", i));
            rating.engine = track(name("rated", i));
            rating.pathKey = "contents/" + name("rated", i) + ".mp3";
            rating.rating = 3;
            (toEngine ? p.metadataToEngine : p.restoresToRekordbox).push_back(rating);
        }
        for (int i = 0; i < 150; ++i) {
            d::CueEdit cues;
            cues.header = header("cue|contents/" + name("cued", i) + ".mp3|pad1");
            cues.plan.direction = d::SyncPlan::Direction::ToB;
            cues.plan.match.trackA = track(name("cued", i));
            cues.plan.match.trackB = track(name("cued", i));
            cues.pathKey = "contents/" + name("cued", i) + ".mp3";
            p.cuesToEngine.push_back(cues);
        }
        for (int i = 0; i < 1000; ++i) {
            d::EngineOwnItem kept;
            kept.header = header("track|contents/" + name("own", i) + ".mp3");
            kept.header.checkedByDefault = false;
            kept.engine = track(name("own", i));
            p.engineOwnKept.push_back(kept);
        }
        for (int i = 0; i < 100; ++i) {
            d::EngineOwnItem only;
            only.header = header("playlist|engine|" + name("Engine only ", i));
            only.header.checkedByDefault = false;
            only.playlistPath = name("Engine only ", i);
            only.engineOnlyPlaylist = true;
            only.trackCount = i;
            p.engineOwnKept.push_back(only);
        }
        for (int i = 0; i < 200; ++i) {
            d::TrackToAdd refused;
            refused.header = header("track|contents/" + name("missing", i) + ".mp3");
            refused.header.checkedByDefault = false;
            refused.rekordbox = track(name("missing", i));
            refused.stickRelativePath = "Contents/" + name("missing", i) + ".mp3";
            refused.pathKey = "contents/" + name("missing", i) + ".mp3";
            p.notAdded.push_back(refused);
        }
        return p;
    }

    static constexpr std::int64_t MeasureTheDisk = -1;
    static constexpr std::int64_t CannotBeMeasured = -2;
    static inline std::atomic<std::int64_t> s_bytesFree{MeasureTheDisk};
    static inline bool s_meterSet = false;
    static inline std::atomic<bool> s_rowReadsHeld{false};
    static inline std::atomic<int> s_rowReadsWaiting{0};
    QStringList m_roots;
    struct Held
    {
        QString id;
        seabass::gui::LibraryEditSession *session = nullptr;
        std::unique_ptr<std::atomic<bool>> release;
        std::unique_ptr<std::atomic<bool>> fail;
    };
    std::map<QString, Held> m_held;
    std::map<QString, seabass::application::PrefetchRegistry::Ticket> m_readsBeforeSave;
    int m_readOwner = 0;

public:
    // A background read of the stick that a real save waits for before it
    // writes anything (#229), until letTheSaveStart(): a page's own save
    // that runs while the test leaves the page (#371).
    Q_INVOKABLE bool holdTheSaveAtItsStart(const QString &stickRoot)
    {
        auto ticket = seabass::application::PrefetchRegistry::instance().begin(
            (stickRoot + QStringLiteral("/PIONEER")).toStdString(), seabass::application::CancellationToken(),
            &m_readOwner, "qml-test-hold", nullptr);
        if (!ticket.admitted()) {
            return false;
        }
        m_readsBeforeSave.insert_or_assign(stickRoot, std::move(ticket));
        return true;
    }
    Q_INVOKABLE void letTheSaveStart(const QString &stickRoot)
    {
        if (const auto it = m_readsBeforeSave.find(stickRoot); it != m_readsBeforeSave.end()) {
            it->second.release();
            m_readsBeforeSave.erase(it);
        }
    }
};

// Browse's two phases without a stick. While held, every ScanController
// scans through a cache of its own: a rekordbox catalog of made-up tracks
// whose cue pass waits for releaseCues() (or a cancel), and an Engine
// catalog of the same songs whose art is named but missing, beside a
// rekordbox catalog whose art for them is a real image. The caches live
// until the fixture does, because a cancelled scan can still be finishing
// in one after its test is over.
class BrowseFixture : public QObject
{
    Q_OBJECT

    struct Gate
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool released = false;
        std::atomic<int> cuePasses{0};
        std::atomic<int> waiting{0};
    };

    std::shared_ptr<Gate> m_gate;
    std::vector<std::unique_ptr<seabass::gui::LibraryCatalogCache>> m_caches;
    QTemporaryDir m_artDir;
    QString m_browsedBackupArtwork;
    std::shared_ptr<std::atomic<bool>> m_deletesReleased;
    std::shared_ptr<std::atomic<int>> m_deletesWaiting;
    std::shared_ptr<std::atomic<bool>> m_keepsReleased;
    std::shared_ptr<std::atomic<int>> m_keepsWaiting;

public:
    using QObject::QObject;
    ~BrowseFixture() override
    {
        restore();
        // Browse's scans run on threads of their own (runRead()).
        QThreadPool::globalInstance()->waitForDone();
        seabass::gui::AsyncWorkers::instance().waitForAll(std::chrono::seconds(30));
    }

    // A real cover on disk, for the fallback to find.
    Q_INVOKABLE QString presentArtwork()
    {
        const QString file = m_artDir.filePath(QStringLiteral("cover.png"));
        if (!QFile::exists(file)) {
            QImage image(8, 8, QImage::Format_RGB32);
            image.fill(QColor(200, 40, 40));
            image.save(file);
        }
        return file;
    }

    Q_INVOKABLE QString missingArtwork() const { return m_artDir.filePath(QStringLiteral("not-there.jpg")); }

    // Track i's own cover for holdCues(.., "distinct"), as a real stick
    // has them: a JPEG, in a folder of its own, a flat colour from
    // distinctArtworkColour(i).
    Q_INVOKABLE QString distinctArtwork(int i)
    {
        const QString folder = m_artDir.filePath(QStringLiteral("Artwork/%1").arg(i, 5, 10, QLatin1Char('0')));
        QDir().mkpath(folder);
        const QString file = folder + QStringLiteral("/a%1.jpg").arg(i);
        if (!QFile::exists(file)) {
            QImage image(80, 80, QImage::Format_RGB32);
            image.fill(QColor(distinctArtworkColour(i)));
            image.save(file, "JPG", 95);
        }
        return file;
    }
    Q_INVOKABLE QString distinctArtworkColour(int i) const
    {
        static const char *const colours[] = {"#d02020", "#20a040", "#2050d0", "#e0c020", "#a020c0", "#20c0c0"};
        return QString::fromLatin1(colours[i % 6]);
    }

    // A cover in one flat colour ("#rrggbb"), as a file:// URL: tells the
    // tiles of a playlist's cover mosaic apart in a grab.
    Q_INVOKABLE QString colouredArtworkUrl(const QString &colour)
    {
        const QString file = m_artDir.filePath(QStringLiteral("cover-%1.png").arg(QString(colour).remove('#')));
        if (!QFile::exists(file)) {
            QImage image(64, 64, QImage::Format_RGB32);
            image.fill(QColor(colour));
            image.save(file);
        }
        return QUrl::fromLocalFile(file).toString();
    }

    // The same two as the file:// URLs an Image takes, spelled the way the
    // app spells them (gui/local_file_url.hpp). "file://" + path is only
    // right for a path that starts with "/": on Windows it gives
    // file://C:/..., which Qt reads as host "c", and every cover test
    // there failed on an image that could not be opened.
    Q_INVOKABLE QString presentArtworkUrl() { return QUrl::fromLocalFile(presentArtwork()).toString(); }
    Q_INVOKABLE QString missingArtworkUrl() const { return QUrl::fromLocalFile(missingArtwork()).toString(); }

    // A browsed stick backup's artwork: a cache directory whose marker
    // names a small archive holding one real cover at the path a rekordbox
    // catalog names it by (PIONEER/Artwork/00001/a16.jpg), stored
    // uncompressed as a full backup stores a stick's files. Returns the
    // file:// URL of the artwork path inside the cache -- the artworkPath
    // a track loaded from the browsed backup carries (#226).
    Q_INVOKABLE QString browsedBackupArtworkUrl()
    {
        if (!m_browsedBackupArtwork.isEmpty()) {
            return m_browsedBackupArtwork;
        }
        namespace fs = std::filesystem;
        namespace backup = seabass::infrastructure::stick_backup;
        const fs::path base = seabass::gui::pathFromQString(m_artDir.filePath(QStringLiteral("browsed-backup")));
        const fs::path cache = base / "cache";
        const fs::path archive = base / "backup.zip";
        std::error_code ec;
        fs::create_directories(cache / "PIONEER" / "Artwork" / "00001", ec);
        if (ec) {
            return {};
        }
        QImage image(24, 24, QImage::Format_RGB32);
        image.fill(QColor(0x30, 0x60, 0x90));
        QByteArray bytes;
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::WriteOnly);
        if (!image.save(&buffer, "PNG")) {
            return {};
        }
        backup::PosixArchiveFile file(archive, backup::PosixArchiveFile::OpenMode::ReadWrite);
        backup::Zip64Writer writer(file, {});
        backup::Zip64Writer::EntrySink sink =
            writer.beginFile("PIONEER/Artwork/00001/a16.jpg", 1, backup::Compression::Store);
        sink.write(backup::zip::bytesOf(std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size()))));
        sink.finish();
        backup::BackupManifest manifest;
        manifest.stickIdentifier = "uuid-qml-browse-test";
        manifest.stickLabel = "QMLTEST";
        manifest.status = backup::BackupStatus::Complete;
        manifest.createdAtUnix = 1'757'000'000;
        writer.finish(manifest.serialize(), std::string(backup::ManifestEntryName), 1);
        if (!seabass::infrastructure::local::writeBrowsedBackupMarker(cache, archive, cache)) {
            return {};
        }
        const fs::path artwork = cache / "PIONEER" / "Artwork" / "00001" / "a16.jpg";
        m_browsedBackupArtwork = QUrl::fromLocalFile(QString::fromStdString(seabass::pathToUtf8(artwork))).toString();
        return m_browsedBackupArtwork;
    }

    // reversedPlaylist adds a second playlist, "Held Reversed", holding
    // every track in the opposite order, so a playlist's own order can be
    // told apart from the scan order and from a sort by title. withFiles
    // gives each track a file (one that is not there), which dragging a
    // track to a playlist needs; without, they are file-less rows.
    // artwork: the cover every rekordbox track names, presentArtwork()
    // when empty, none at all for "none", a cover of its own for each
    // track for "distinct" (distinctArtwork(i)); another one is a stick
    // whose covers changed. extraPlaylist: one more playlist of that
    // name, holding every track in scan order ("A|B": one each; "A@2-4"
    // holds tracks 2 to 4 only, "A@4-2" those in the opposite order).
    // The own titles of playlists the held scan lists, {path: title}: what
    // the stick's tree would say, for a stick that is not there (#328).
    Q_INVOKABLE void setPlaylistOwnNames(const QVariantMap &names)
    {
        seabass::gui::ScanController::setPlaylistOwnNamesForTesting(names);
    }

    // The tree nodes the held scan lists, [{path, ownName, depth, folder}]
    // in the players' order: folders for a stick that is not there.
    Q_INVOKABLE void setPlaylistNodes(const QVariantList &nodes)
    {
        seabass::gui::ScanController::setPlaylistNodesForTesting(nodes);
    }

    // The next holdCues() gives its tracks these artists, for a library of
    // 20000: 5000 by "Big Artist" (the last as " BIG ARTIST "), 5000 by
    // "Various Artists", one name in two cases, the same with "ss", one
    // of letters beyond the BMP in two cases, ten with none, and one
    // track each by "Artist <i>".
    bool m_manyArtists = false;
    Q_INVOKABLE void holdManyArtists() { m_manyArtists = true; }
    // The next held catalog spells the Techno rows' genre in three ways
    // ("Techno", "techno", " TECHNO ") and gives each another artist.
    bool m_genreVariants = false;
    Q_INVOKABLE void holdGenreVariants() { m_genreVariants = true; }
    // The next holdCues: its first track is titled `title` and by `artist`
    // as given, markup and all (#533).
    QString m_firstTitle, m_firstArtist;
    Q_INVOKABLE void holdFirstNamed(const QString &title, const QString &artist)
    {
        m_firstTitle = title;
        m_firstArtist = artist;
    }
    // The next holdCues: its rekordbox libraries have My Tags (#369), the
    // category Genre with Zulu, Alpha and Never, then Mood with Peak: Zulu on
    // every other track from the first, Alpha on every third, Peak on the
    // second, Never on none. "partly": the third track's did not all read, and
    // of the sixth's none did; "unread": nothing of them did.
    QString m_myTags;
    Q_INVOKABLE void holdMyTags(const QString &how = QStringLiteral("read")) { m_myTags = how; }
    // And "fewer": Alpha is no tag any more. "five": other tags, Tag 0 to
    // Tag 39 in Genre, five on every track: its number's rest by eight, and
    // every eighth after that.
    static seabass::domain::MyTags myTagsOf(int i, const QString &how)
    {
        using seabass::domain::MyTag;
        static const auto vocabulary = [] {
            auto made = std::make_shared<seabass::domain::MyTagVocabulary>();
            made->categories = {{1, "Genre"}, {4, "Mood"}};
            made->tags = {MyTag{30, 1, "Genre", "Zulu"}, MyTag{20, 1, "Genre", "Alpha"},
                          MyTag{10, 1, "Genre", "Never"}, MyTag{40, 4, "Mood", "Peak"}};
            return std::shared_ptr<const seabass::domain::MyTagVocabulary>(std::move(made));
        }();
        static const auto fewer = [] {
            auto made = std::make_shared<seabass::domain::MyTagVocabulary>(*vocabulary);
            made->tags.erase(made->tags.begin() + 1);
            return made;
        }();
        static const auto forty = [] {
            auto made = std::make_shared<seabass::domain::MyTagVocabulary>();
            made->categories = {{1, "Genre"}};
            for (std::uint32_t n = 0; n < 40; ++n) {
                made->tags.push_back(MyTag{n + 1, 1, "Genre", "Tag " + std::to_string(n)});
            }
            return made;
        }();
        seabass::domain::MyTags tags;
        if (how == QLatin1String("five")) {
            tags.state = seabass::domain::MyTags::State::Read;
            tags.vocabulary = forty;
            for (std::size_t n = 0; n < 5; ++n) {
                tags.tags.push_back(forty->tags[n * 8 + static_cast<std::size_t>(i % 8)]);
            }
            return tags;
        }
        const bool noAlpha = how == QLatin1String("fewer");
        if (how == QLatin1String("unread")) {
            tags.state = seabass::domain::MyTags::State::Unread;
            return tags;
        }
        const bool partly = how == QLatin1String("partly") && (i == 2 || i == 5);
        tags.state = partly ? seabass::domain::MyTags::State::Unread : seabass::domain::MyTags::State::Read;
        tags.vocabulary = noAlpha ? fewer : vocabulary;
        const auto &all = vocabulary->tags;
        if (i % 2 == 0) {
            tags.tags.push_back(all[0]);
        }
        if (i % 3 == 0 && !noAlpha) {
            tags.tags.push_back(all[1]);
        }
        if (i == 1) {
            tags.tags.push_back(all[3]);
        }
        return tags;
    }
    // The next holdCues: its first n rows name an artist, album or key
    // export.pdb could not read (Track::namesUnread, #506).
    int m_namesUnread = 0;
    // The next holdCues: Engine's rows link to covers on another stick
    // (Track::artworkElsewhere, #644).
    bool m_coversElsewhere = false;
    Q_INVOKABLE void holdCoversElsewhere() { m_coversElsewhere = true; }
    Q_INVOKABLE void holdNamesUnread(int n) { m_namesUnread = n; }
    // The next holdCues: its catalog read had to leave out `leftOut`
    // track entries of a damaged export.pdb, and its playlists when
    // `playlistsUnread` (domain::CatalogDamage, #508). A `leftOut` below
    // zero: nobody knows how many (#568).
    seabass::domain::CatalogDamage m_damage;
    Q_INVOKABLE void holdDamagedEntries(int leftOut, bool playlistsUnread)
    {
        m_damage.tracksLeftOut = static_cast<std::size_t>(std::max(leftOut, 0));
        m_damage.tracksUncounted = leftOut < 0;
        m_damage.playlistsUnread = playlistsUnread ? "a damaged row" : "";
    }
    static std::string manyArtistsOf(int i)
    {
        if (i < 5000) {
            return i == 4999 ? " BIG ARTIST " : "Big Artist";
        }
        if (i < 10000) {
            return "Various Artists";
        }
        static const char *const named[] = {"Strau\xC3\x9F", "STRAUSS", "strau\xC3\x9F", "\xF0\x90\x90\x80", "\xF0\x90\x90\xA8"};
        if (i < 10005) {
            return named[i - 10000];
        }
        return i < 10015 ? std::string() : "Artist " + std::to_string(i);
    }

    // `filesRoot` (with withFiles): the folder the tracks' files are said
    // to be in, "held-1000.mp3" and so on; a test that makes them there
    // has tracks the player takes.
    Q_INVOKABLE void holdCues(int trackCount, bool reversedPlaylist = false, bool withFiles = false,
                              const QString &artwork = QString(), const QString &extraPlaylist = QString(),
                              const QString &filesRoot = QString())
    {
        restore();
        auto gate = std::make_shared<Gate>();
        const bool manyArtists = std::exchange(m_manyArtists, false);
        const bool genreVariants = std::exchange(m_genreVariants, false);
        const int namesUnread = std::exchange(m_namesUnread, 0);
        const bool coversElsewhere = std::exchange(m_coversElsewhere, false);
        const QString myTags = std::exchange(m_myTags, QString());
        const std::string firstTitle = std::exchange(m_firstTitle, QString()).toStdString();
        const std::string firstArtist = std::exchange(m_firstArtist, QString()).toStdString();
        const seabass::domain::CatalogDamage damage = std::exchange(m_damage, {});
        const std::string present = artwork == QLatin1String("none")
            ? std::string() : (artwork.isEmpty() ? presentArtwork() : artwork).toStdString();
        const std::string missing = missingArtwork().toStdString();
        std::vector<std::string> distinct;
        if (artwork == QLatin1String("distinct")) {
            for (int i = 0; i < trackCount; ++i) {
                distinct.push_back(distinctArtwork(i).toStdString());
            }
        }
        const std::string extra = extraPlaylist.toStdString();
        const std::string files = filesRoot.isEmpty() ? std::string("/nonexistent/HELD/Contents")
                                                      : filesRoot.toStdString();
        auto stage = [gate, trackCount, reversedPlaylist, withFiles, manyArtists, genreVariants, namesUnread, coversElsewhere, myTags, firstTitle, firstArtist, damage, present, missing, distinct, extra, files](seabass::gui::LibraryCatalogCache::Detail detail,
                                                          const std::string &format, const std::string &,
                                                          std::vector<seabass::domain::Track> &tracks,
                                                          seabass::gui::LibraryCatalogCache::StageNotes &notes,
                                                          seabass::application::ProgressReporter &,
                                                          seabass::application::CancellationToken cancel) {
            using Detail = seabass::gui::LibraryCatalogCache::Detail;
            if (detail == Detail::Tracks) {
                tracks.clear();
                notes.damage = format == "rekordbox" ? damage : seabass::domain::CatalogDamage{};
                for (int i = 0; i < trackCount; ++i) {
                    seabass::domain::Track track;
                    track.format = format;
                    track.sourceId = std::to_string(i + 1);
                    track.title = "Held Track " + std::to_string(1000 + i);
                    track.artist = manyArtists ? manyArtistsOf(i) : "Held Artist";
                    // Two albums, so a search by album narrows the list
                    // without narrowing it to one row.
                    track.album = i % 2 == 0 ? "Even Side" : "Odd Side";
                    // Genre (#368): rows 0, 3, 6.. Techno, 1, 4, 7.. a
                    // non-ASCII one, 2, 5, 8.. none.
                    track.genre = i % 3 == 0 ? "Techno" : i % 3 == 1 ? "Düster Hüpfer" : "";
                    if (genreVariants && i % 3 == 0) {
                        static const char *const spelled[] = {"Techno", "techno", " TECHNO "};
                        static const char *const by[] = {"Zed", "Abe", "Mia"};
                        track.genre = spelled[(i / 3) % 3];
                        track.artist = by[(i / 3) % 3];
                    }
                    if (i == 0 && !firstTitle.empty()) {
                        track.title = firstTitle;
                        track.artist = firstArtist;
                    }
                    if (i < namesUnread) {
                        track.artist.clear();
                        track.namesUnread = true;
                    }
                    if (!myTags.isEmpty() && format != "engine") {
                        track.myTags = myTagsOf(i, myTags);
                    }
                    track.durationSeconds = 200 + i;
                    // Every third row is rated three stars.
                    if (i % 3 == 0) {
                        track.rating = 3;
                    }
                    if (withFiles) {
                        track.filePath = files + "/held-" + std::to_string(1000 + i) + ".mp3";
                    }
                    if (damage.playlistsUnread.empty()) {
                        track.playlists.push_back({"Held Playlist", i});
                    }
                    if (reversedPlaylist) {
                        track.playlists.push_back({"Held Reversed", trackCount - 1 - i});
                    }
                    // "A|B": one more playlist each.
                    // "Name@a-b": only the tracks a to b (the other way
                    // round when a is the larger), in that order.
                    for (const QString &spec : QString::fromStdString(extra).split(QLatin1Char('|'), Qt::SkipEmptyParts)) {
                        const qsizetype at = spec.indexOf(QLatin1Char('@'));
                        if (at < 0) {
                            track.playlists.push_back({spec.toStdString(), i});
                            continue;
                        }
                        const QStringList range = spec.mid(at + 1).split(QLatin1Char('-'));
                        const int from = range.value(0).toInt();
                        const int to = range.value(1).toInt();
                        if (i >= std::min(from, to) && i <= std::max(from, to)) {
                            track.playlists.push_back({spec.left(at).toStdString(), std::abs(i - from)});
                        }
                    }
                    // Engine names art that is not on the stick; the
                    // rekordbox copy of the same song has a real one.
                    track.artworkPath = format == "engine" ? missing
                        : distinct.empty() ? present : distinct[static_cast<size_t>(i)];
                    if (format == "engine" && coversElsewhere) {
                        track.artworkPath.clear();
                        track.artworkElsewhere = true;
                    }
                    if (format == "engine") {
                        // Engine keeps its cues in the catalog.
                        seabass::domain::CuePoint cue;
                        cue.kind = seabass::domain::CuePoint::Kind::Hot;
                        cue.hotCueNumber = 1;
                        track.cues.push_back(cue);
                    }
                    tracks.push_back(std::move(track));
                }
                return;
            }
            // Both rekordbox catalogs read their cues from the analysis
            // files in a pass of their own (OneLibrary since #59).
            if (detail == Detail::Cues && format != "engine") {
                ++gate->cuePasses;
                ++gate->waiting;
                {
                    std::unique_lock<std::mutex> lock(gate->mutex);
                    while (!gate->released && !cancel.cancelled()) {
                        gate->cv.wait_for(lock, std::chrono::milliseconds(5));
                    }
                }
                --gate->waiting;
                cancel.throwIfCancelled();
                // Track i gets i % 5 hot cues: sorting by cues reorders.
                for (size_t i = 0; i < tracks.size(); ++i) {
                    for (size_t n = 0; n < i % 5; ++n) {
                        seabass::domain::CuePoint cue;
                        cue.kind = seabass::domain::CuePoint::Kind::Hot;
                        cue.hotCueNumber = static_cast<int>(n) + 1;
                        cue.positionMs = 1000.0 * static_cast<double>(n);
                        tracks[i].cues.push_back(cue);
                    }
                }
            }
        };
        auto mtime = [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; };
        m_caches.push_back(std::make_unique<seabass::gui::LibraryCatalogCache>(stage, mtime));
        m_gate = gate;
        seabass::gui::ScanController::setCatalogCacheForTesting(m_caches.back().get());
    }

    // A recording as a player leaves it: a 16-bit mono WAV at 44100 Hz (a rate the players record at) of
    // `seconds` of silence, dated `modifiedUnix`. Unfinished, its header
    // declares no size, as a recording the player never closed.
    Q_INVOKABLE bool writeRecording(const QString &file, double seconds, bool unfinished, qint64 modifiedUnix)
    {
        const auto frames = static_cast<std::uint32_t>(seconds * 44100);
        std::vector<char> out;
        auto put = [&out](std::uint32_t value, int bytes) {
            for (int i = 0; i < bytes; ++i) {
                out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
            }
        };
        out.insert(out.end(), {'R', 'I', 'F', 'F'});
        put(unfinished ? 0 : 36 + frames * 2, 4);
        out.insert(out.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
        put(16, 4);
        put(1, 2);
        put(1, 2);
        put(44100, 4);
        put(88200, 4);
        put(2, 2);
        put(16, 2);
        out.insert(out.end(), {'d', 'a', 't', 'a'});
        put(unfinished ? 0 : frames * 2, 4);
        out.resize(out.size() + static_cast<std::size_t>(frames) * 2, 0);
        const std::filesystem::path path = seabass::gui::pathFromQString(file);
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        {
            std::ofstream stream(path, std::ios::binary);
            stream.write(out.data(), static_cast<std::streamsize>(out.size()));
            if (!stream) {
                return false;
            }
        }
        QFile written(file);
        return written.open(QIODevice::ReadWrite)
            && written.setFileTime(QDateTime::fromSecsSinceEpoch(modifiedUnix), QFileDevice::FileModificationTime);
    }

    // Every delete of a recording (RecordingsController) waits right
    // before its first file until releaseRecordingDeletes().
    Q_INVOKABLE void holdRecordingDeletes()
    {
        auto released = std::make_shared<std::atomic<bool>>(false);
        auto waiting = std::make_shared<std::atomic<int>>(0);
        m_deletesReleased = released;
        m_deletesWaiting = waiting;
        seabass::application::RecordingDeleteHooks hooks;
        hooks.beforeDelete = [released, waiting](const std::filesystem::path &) {
            ++*waiting;
            seabass::tests::holdUntil("a delete of a recording, at its first file", [&] { return released->load(); }, QmlHold);
            --*waiting;
        };
        seabass::gui::RecordingsController::setDeleteHooksForTesting(hooks);
    }
    // How many deletes wait at their file right now.
    Q_INVOKABLE int recordingDeletesWaiting() const { return m_deletesWaiting ? m_deletesWaiting->load() : 0; }
    Q_INVOKABLE void releaseRecordingDeletes()
    {
        if (m_deletesReleased) {
            *m_deletesReleased = true;
            m_deletesReleased.reset();
        }
        seabass::gui::RecordingsController::setDeleteHooksForTesting({});
    }

    // Every job of a KeepRecordingController waits before its first step
    // until releaseKeeps(), and then fails: it has no encoder. Every part
    // is there, each one failing, as a build without the encoder has them.
    Q_INVOKABLE void holdKeeps()
    {
        struct NoCovers : seabass::application::CoverArtPreparer {
            seabass::application::CoverArtResult prepare(const std::string &) override
            {
                return {std::nullopt, "held for a test"};
            }
        };
        struct NoTags : seabass::application::RecordingTagWriter {
            seabass::application::RecordingTagWriteResult tagInPlace(const seabass::application::VerifiedFlac &,
                                                                     const seabass::application::RecordingTags &) override
            {
                return {false, "held for a test", {}};
            }
        };
        auto released = std::make_shared<std::atomic<bool>>(false);
        auto waiting = std::make_shared<std::atomic<int>>(0);
        m_keepsReleased = released;
        m_keepsWaiting = waiting;
        seabass::gui::KeepRecordingController::setPartsForTesting([released, waiting]() {
            ++*waiting;
            seabass::tests::holdUntil("the save of a recording as FLAC, before its first step",
                                      [&] { return released->load(); }, QmlHold);
            --*waiting;
            seabass::gui::KeepRecordingParts parts;
            parts.files = std::make_unique<seabass::infrastructure::LocalKeepRecordingFiles>();
            parts.encoder = std::make_unique<seabass::application::NullRecordingEncoder>();
            parts.covers = std::make_unique<NoCovers>();
            parts.tags = std::make_unique<NoTags>();
            return parts;
        });
    }
    Q_INVOKABLE int keepsWaiting() const { return m_keepsWaiting ? m_keepsWaiting->load() : 0; }
    Q_INVOKABLE void releaseKeeps()
    {
        if (m_keepsReleased) {
            *m_keepsReleased = true;
        }
    }
    // The real parts again, once no job is inside the stand-in.
    Q_INVOKABLE void restoreKeeps()
    {
        releaseKeeps();
        if (m_keepsReleased) {
            QThreadPool::globalInstance()->waitForDone();
            seabass::gui::KeepRecordingController::setPartsForTesting({});
            m_keepsReleased.reset();
        }
    }

    Q_INVOKABLE bool removeFile(const QString &file)
    {
        std::error_code ec;
        return std::filesystem::remove(seabass::gui::pathFromQString(file), ec) && !ec;
    }

    Q_INVOKABLE void releaseCues()
    {
        if (!m_gate) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_gate->mutex);
            m_gate->released = true;
        }
        m_gate->cv.notify_all();
    }

    // How many cue passes the held cache has started, and whether one is
    // waiting at the gate right now.
    Q_INVOKABLE int cuePasses() const { return m_gate ? m_gate->cuePasses.load() : 0; }
    Q_INVOKABLE bool cuePassWaiting() const { return m_gate && m_gate->waiting.load() > 0; }

    // Every scan task has returned, and so has everything it reported
    // (delivery still needs the event loop to run).
    Q_INVOKABLE bool waitForScans()
    {
        // A page's read runs on a thread of its own (AsyncWorkers), the
        // rest on the global pool.
        const bool global = QThreadPool::globalInstance()->waitForDone(QmlWaitMs);
        return seabass::gui::AsyncWorkers::instance().waitForAll(std::chrono::milliseconds(QmlWaitMs)) && global;
    }

    // Files dragged in from the computer, as the window system hands them to
    // the window: held at the middle of `over`, or at `y` of it. QML's own
    // Drag carries no URLs inside a window.
    Q_INVOKABLE bool holdFiles(QQuickItem *over, const QStringList &files, qreal y = -1)
    {
        if (over == nullptr || over->window() == nullptr) {
            return false;
        }
        const QPointF at = over->mapToScene(QPointF(over->width() / 2, y < 0 ? over->height() / 2 : y));
        if (m_filesOver.isNull()) {
            m_filesOver = over->window();
            m_files = std::make_unique<QMimeData>();
            QList<QUrl> urls;
            for (const QString &file : files) {
                urls << QUrl(file);
            }
            m_files->setUrls(urls);
            QDragEnterEvent enter(at.toPoint(), Qt::CopyAction, m_files.get(), Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(m_filesOver, &enter);
        }
        m_filesAt = at;
        QDragMoveEvent move(at.toPoint(), Qt::CopyAction, m_files.get(), Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(m_filesOver, &move);
        return move.isAccepted();
    }
    // Let go where they are held: whether anything took them.
    Q_INVOKABLE bool letGoOfFiles()
    {
        if (m_filesOver.isNull()) {
            return false;
        }
        QDropEvent drop(m_filesAt, Qt::CopyAction, m_files.get(), Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(m_filesOver, &drop);
        m_filesOver.clear();
        return drop.isAccepted();
    }
    Q_INVOKABLE void takeFilesAway()
    {
        if (!m_filesOver.isNull()) {
            QDragLeaveEvent leave;
            QCoreApplication::sendEvent(m_filesOver, &leave);
            m_filesOver.clear();
        }
    }

    Q_INVOKABLE void restore()
    {
        takeFilesAway();
        releaseCues();
        releaseRecordingDeletes();
        restoreKeeps();
        m_gate.reset();
        seabass::gui::ScanController::setCatalogCacheForTesting(nullptr);
        seabass::gui::ScanController::setPlaylistOwnNamesForTesting({});
        seabass::gui::ScanController::setPlaylistNodesForTesting({});
        if (!m_refusedPdb.empty()) {
            std::error_code ec;
            std::filesystem::permissions(seabass::pathFromUtf8(m_refusedPdb),
                                         std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                         std::filesystem::perm_options::replace, ec);
            m_refusedPdb.clear();
        }
    }

    // A rekordbox catalog whose read fails the way a real one does,
    // "could not open .../export.pdb", with the file really there. refuse
    // takes every permission off it, so the scan's check finds what macOS
    // does for an app not allowed onto removable volumes. Returns the
    // PIONEER folder to browse, or "" when the file could not be made
    // unreadable (root reads it anyway; Windows has no chmod 000).
    Q_INVOKABLE QString failReading(bool refuse)
    {
        restore();
        const std::filesystem::path pioneer = seabass::pathFromUtf8(m_artDir.filePath(QStringLiteral("refused/PIONEER")).toStdString());
        const std::filesystem::path pdb = pioneer / "rekordbox" / "export.pdb";
        std::filesystem::create_directories(pdb.parent_path());
        { std::ofstream(pdb, std::ios::binary) << "a catalog"; }
        if (refuse) {
            std::filesystem::permissions(pdb, std::filesystem::perms::none, std::filesystem::perm_options::replace);
            m_refusedPdb = seabass::pathToUtf8(pdb);
            if (seabass::infrastructure::probeReadAccess(pdb) != seabass::infrastructure::ReadAccess::Denied) {
                restore();
                return {};
            }
        }
        const std::string message = "could not open " + seabass::pathToUtf8(pdb);
        auto stage = [message](seabass::gui::LibraryCatalogCache::Detail, const std::string &, const std::string &,
                               std::vector<seabass::domain::Track> &, seabass::gui::LibraryCatalogCache::StageNotes &,
                               seabass::application::ProgressReporter &, seabass::application::CancellationToken) {
            throw std::runtime_error(message);
        };
        auto mtime = [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; };
        m_caches.push_back(std::make_unique<seabass::gui::LibraryCatalogCache>(stage, mtime));
        seabass::gui::ScanController::setCatalogCacheForTesting(m_caches.back().get());
        return QString::fromStdString(seabass::pathToUtf8(pioneer));
    }

    // A catalog whose read fails the way libdjinterop's does for a library
    // from newer player software: "Unsupported schema: <version>".
    Q_INVOKABLE QString failReadingUnsupportedSchema(const QString &version)
    {
        restore();
        const std::filesystem::path pioneer = seabass::pathFromUtf8(m_artDir.filePath(QStringLiteral("refused/PIONEER")).toStdString());
        const std::filesystem::path pdb = pioneer / "rekordbox" / "export.pdb";
        std::filesystem::create_directories(pdb.parent_path());
        { std::ofstream(pdb, std::ios::binary) << "a catalog"; }
        const std::string message = "unsupported_database: Unsupported schema: " + version.toStdString();
        auto stage = [message](seabass::gui::LibraryCatalogCache::Detail, const std::string &, const std::string &,
                               std::vector<seabass::domain::Track> &, seabass::gui::LibraryCatalogCache::StageNotes &,
                               seabass::application::ProgressReporter &, seabass::application::CancellationToken) {
            throw std::runtime_error(message);
        };
        auto mtime = [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; };
        m_caches.push_back(std::make_unique<seabass::gui::LibraryCatalogCache>(stage, mtime));
        seabass::gui::ScanController::setCatalogCacheForTesting(m_caches.back().get());
        return QString::fromStdString(seabass::pathToUtf8(pioneer));
    }

private:
    std::string m_refusedPdb;
    QPointer<QQuickWindow> m_filesOver;
    std::unique_ptr<QMimeData> m_files;
    QPointF m_filesAt;
};

// An SDL virtual joystick for tst_GameView, attached from outside the game
// as a stick plugged into the machine would be, and the tests' switch
// (gui/game_controller.hpp) to say what the game may open. Without SDL3
// `available` is false and the rest does nothing.
class VirtualStickFixture : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool available READ available CONSTANT)
#if SEABASS_HAVE_SDL3
    SDL_JoystickID m_id = 0;
    SDL_Joystick *m_joy = nullptr;
    bool m_sdlUp = false;
#endif

public:
    explicit VirtualStickFixture(QObject *parent = nullptr) : QObject(parent) {}
    ~VirtualStickFixture() override
    {
        detach();
#if SEABASS_HAVE_SDL3
        if (m_sdlUp)
            SDL_QuitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD);
#endif
    }
    bool available() const
    {
#if SEABASS_HAVE_SDL3
        return true;
#else
        return false;
#endif
    }
    // "virtual" (main() sets it for the whole run) or "virtual-counts-as-real".
    Q_INVOKABLE void setSwitch(const QString &mode) { qputenv("SEABASS_TEST_JOYSTICKS", mode.toUtf8()); }
    // A two-button raw stick: button 1 fires (in a menu: chooses).
    Q_INVOKABLE bool attach()
    {
#if SEABASS_HAVE_SDL3
        if (!m_sdlUp) {
            SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
            SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
            m_sdlUp = SDL_InitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD);
            if (!m_sdlUp)
                return false;
        }
        detach();
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_UNKNOWN;
        desc.naxes = 2;
        desc.nbuttons = 2;
        desc.name = "Test Stick";
        m_id = SDL_AttachVirtualJoystick(&desc);
        if (m_id)
            m_joy = SDL_OpenJoystick(m_id);
        return m_joy != nullptr;
#else
        return false;
#endif
    }
    Q_INVOKABLE void button(int b, bool down)
    {
#if SEABASS_HAVE_SDL3
        if (m_joy)
            SDL_SetJoystickVirtualButton(m_joy, b, down);
#else
        Q_UNUSED(b)
        Q_UNUSED(down)
#endif
    }
    Q_INVOKABLE void detach()
    {
#if SEABASS_HAVE_SDL3
        if (m_joy)
            SDL_CloseJoystick(m_joy);
        m_joy = nullptr;
        if (m_id)
            SDL_DetachVirtualJoystick(m_id);
        m_id = 0;
#endif
    }
};

// Every page that reads a stick through the catalog cache, run against
// one whose rekordbox read a test holds at a gate: the rule of
// docs/async-requests.md is about what a page does while a read is
// still going, and a real read of the fixture is over before a test can
// do anything in the middle of it. hold() puts the stand-in in place of
// LibraryCatalogCache::instance(); the other formats read as empty at
// once. `honourCancel` false is a read stuck where it cannot look at
// its token (a hung stick, a slow folder): the page must still be able
// to let go. The caches live as long as the fixture, because a worker a
// test let go of can still be finishing in one.
class CatalogGateFixture : public QObject
{
    Q_OBJECT

    struct Gate
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool released = false;
        std::atomic<int> passes{0};
        std::atomic<int> waiting{0};
        // Track counts by catalog path, for a test that needs to tell
        // two sticks' answers apart; the rest get hold()'s count.
        std::map<std::string, int> counts;
        // Track i of this hold is durationBase + i seconds long.
        int durationBase = 0;
    };

    std::shared_ptr<Gate> m_gate;
    std::vector<std::unique_ptr<seabass::gui::LibraryCatalogCache>> m_caches;

public:
    explicit CatalogGateFixture(QObject *parent = nullptr) : QObject(parent)
    {
        connect(&seabass::gui::StickEvents::instance(), &seabass::gui::StickEvents::stickContentsChanged, this,
                [this](const QString &) { ++m_contentsChanged; });
    }
    // How often a write that outlived its page said a stick changed.
    Q_INVOKABLE int contentsChangedCount() const { return m_contentsChanged; }
    ~CatalogGateFixture() override
    {
        restore();
        QThreadPool::globalInstance()->waitForDone();
        seabass::gui::AsyncWorkers::instance().waitForAll(std::chrono::seconds(30));
    }

    Q_INVOKABLE void hold(int trackCount, bool honourCancel)
    {
        restore();
        auto gate = std::make_shared<Gate>();
        // Titles of their own per hold, so a track a test backed up does
        // not make the next test's tracks "already current".
        // Across runs too: the metadata store can outlive one run of the
        // suite.
        const std::string salt = std::to_string(QCoreApplication::applicationPid()) + "."
            + std::to_string(QDateTime::currentMSecsSinceEpoch()) + "." + std::to_string(++m_holds);
        gate->durationBase = 200 + static_cast<int>(std::hash<std::string>{}(salt) % 3000) * 7;
        auto stage = [gate, trackCount, honourCancel, salt](seabass::gui::LibraryCatalogCache::Detail detail,
                                                      const std::string &format, const std::string &path,
                                                      std::vector<seabass::domain::Track> &tracks,
                                                      seabass::gui::LibraryCatalogCache::StageNotes &,
                                                      seabass::application::ProgressReporter &progress,
                                                      seabass::application::CancellationToken cancel) {
            if (detail != seabass::gui::LibraryCatalogCache::Detail::Tracks || format != "rekordbox") {
                return;
            }
            // Some progress before the gate, as a real read reports it,
            // so a test can see whose bar is moving.
            progress.start("Reading the gated catalog", 10);
            progress.tick(1);
            int count = trackCount;
            {
                std::lock_guard<std::mutex> lock(gate->mutex);
                const auto found = gate->counts.find(seabass::pathToGenericUtf8(seabass::pathFromUtf8(path)));
                if (found != gate->counts.end()) {
                    count = found->second;
                }
            }
            ++gate->passes;
            ++gate->waiting;
            {
                std::unique_lock<std::mutex> lock(gate->mutex);
                while (!gate->released && !(honourCancel && cancel.cancelled())) {
                    gate->cv.wait_for(lock, std::chrono::milliseconds(5));
                }
            }
            --gate->waiting;
            cancel.throwIfCancelled();
            tracks.clear();
            for (int i = 0; i < count; ++i) {
                seabass::domain::Track track;
                track.format = format;
                track.sourceId = std::to_string(i + 1);
                track.title = "Gated Track " + salt + "-" + std::to_string(1000 + i);
                // Artist and length of their own as well: the store matches
                // a recording by more than its title.
                track.artist = "Gated Artist " + salt;
                track.filePath = "/Contents/gated/" + salt + "/" + std::to_string(i + 1) + ".mp3";
                track.durationSeconds = gate->durationBase + i;
                seabass::domain::CuePoint cue;
                cue.kind = seabass::domain::CuePoint::Kind::Hot;
                cue.hotCueNumber = 1;
                cue.positionMs = 1000.0;
                track.cues.push_back(cue);
                tracks.push_back(std::move(track));
            }
        };
        auto mtime = [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; };
        m_caches.push_back(std::make_unique<seabass::gui::LibraryCatalogCache>(stage, mtime));
        m_gate = gate;
        seabass::gui::LibraryCatalogCache::setInstanceForTesting(m_caches.back().get());
    }

    // Every catalog read as the real readers read it, and then every track
    // of that format names `rekordboxArt` or `engineArt` as its cover
    // (empty for none): a cover path a fixture without covers cannot
    // give, such as one with a space and a non-ASCII letter in it. The
    // file need not exist; only the path is read. Undone by restore().
    Q_INVOKABLE void artworkOnEveryRead(const QString &rekordboxArt, const QString &engineArt)
    {
        changeOnEveryRead([rekordbox = rekordboxArt.toStdString(), engine = engineArt.toStdString()](
                              const std::string &format, seabass::domain::Track &track) {
            track.artworkPath = format == "rekordbox" ? rekordbox : engine;
        });
    }
    // Every track 128 and Am in rekordbox, 127.5 and Em in Engine.
    Q_INVOKABLE void tempoAndKeyOnEveryRead()
    {
        changeOnEveryRead([](const std::string &format, seabass::domain::Track &track) {
            track.bpm = format == "rekordbox" ? 128.0 : 127.5;
            track.key = format == "rekordbox" ? "Am" : "Em";
        });
    }
    void changeOnEveryRead(const std::function<void(const std::string &, seabass::domain::Track &)> &change)
    {
        restore();
        auto real = seabass::gui::LibraryCatalogCache::realStageForTesting();
        auto stage = [real, change](seabass::gui::LibraryCatalogCache::Detail detail,
                                    const std::string &format, const std::string &path,
                                    std::vector<seabass::domain::Track> &tracks,
                                    seabass::gui::LibraryCatalogCache::StageNotes &notes,
                                    seabass::application::ProgressReporter &progress,
                                    seabass::application::CancellationToken cancel) {
            real(detail, format, path, tracks, notes, progress, cancel);
            if (format != "rekordbox" && format != "engine") {
                return;
            }
            for (auto &track : tracks) {
                change(format, track);
            }
        };
        m_caches.push_back(std::make_unique<seabass::gui::LibraryCatalogCache>(
            stage, seabass::gui::LibraryCatalogCache::realMtimeForTesting()));
        seabass::gui::LibraryCatalogCache::setInstanceForTesting(m_caches.back().get());
    }

    // Rows in the metadata store that are other recordings of the same
    // lengths as this hold's tracks: titles and artists of their own and,
    // like the held tracks, no filename. A store that lives across runs
    // gathers rows like these by itself, one hold's lengths at a time.
    static constexpr const char *SameLengthLabel = "SAME LENGTH";
    static int removeSameLengthRows(seabass::infrastructure::local::MetadataStore &store)
    {
        std::vector<std::int64_t> ids;
        for (const auto &[id, source] : store.stickSourcesByTrackId()) {
            if (source.stickLabel == SameLengthLabel) {
                ids.push_back(id);
            }
        }
        return ids.empty() ? 0 : store.removeTracks(ids);
    }

    Q_INVOKABLE bool storeOtherRecordingsOfTheSameLength(int count)
    {
        if (!m_gate) {
            return false;
        }
        std::vector<seabass::domain::Track> tracks;
        const std::string salt = std::to_string(QDateTime::currentMSecsSinceEpoch()) + "." + std::to_string(++m_holds);
        for (int i = 0; i < count; ++i) {
            seabass::domain::Track track;
            track.format = "rekordbox";
            track.sourceId = "same-length-" + std::to_string(i + 1);
            track.title = "Same Length " + salt + "-" + std::to_string(i);
            track.artist = "Another Artist " + salt;
            track.durationSeconds = m_gate->durationBase + i;
            tracks.push_back(std::move(track));
        }
        try {
            seabass::infrastructure::local::MetadataStore store;
            // An earlier run's rows go first: the lane's store outlives
            // the run, and a case that reads it must not meet them (#63).
            removeSameLengthRows(store);
            seabass::infrastructure::local::MetadataSource source;
            source.stickRoot = "/same-length";
            source.stickLabel = SameLengthLabel;
            store.store(tracks, source, seabass::application::NullProgressReporter::instance(),
                        seabass::application::CancellationToken::none());
        } catch (const std::exception &) {
            return false;
        }
        return true;
    }

    // Takes out every row storeOtherRecordingsOfTheSameLength() put in the
    // store, so no other case reading the store finds them. Returns how
    // many went.
    Q_INVOKABLE int removeOtherRecordingsOfTheSameLength()
    {
        try {
            seabass::infrastructure::local::MetadataStore store;
            return removeSameLengthRows(store);
        } catch (const std::exception &) {
            return -1;
        }
    }

    Q_INVOKABLE void release()
    {
        if (!m_gate) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_gate->mutex);
            m_gate->released = true;
        }
        m_gate->cv.notify_all();
    }

    // The number of tracks the catalog at `catalogPath` reads as.
    Q_INVOKABLE void setTrackCountFor(const QString &catalogPath, int count)
    {
        if (!m_gate) {
            return;
        }
        std::lock_guard<std::mutex> lock(m_gate->mutex);
        m_gate->counts[seabass::pathToGenericUtf8(seabass::gui::pathFromQString(catalogPath))] = count;
    }

    // Reads that reached the gate, and reads standing at it now.
    Q_INVOKABLE int passes() const { return m_gate ? m_gate->passes.load() : 0; }
    Q_INVOKABLE int waiting() const { return m_gate ? m_gate->waiting.load() : 0; }

    // Opens the gate from another thread after `ms`, for a test whose
    // UI thread may itself be what is stuck waiting on the gated read.
    Q_INVOKABLE void releaseAfter(int ms)
    {
        std::thread([gate = m_gate, ms]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            if (gate) {
                {
                    std::lock_guard<std::mutex> lock(gate->mutex);
                    gate->released = true;
                }
                gate->cv.notify_all();
            }
        }).detach();
    }

    // Holds Metadata Backup's save at the start of its worker until
    // releaseStore(); storeWaiting() says one is standing there.
    // fail: once released, the save fails as a store that cannot be
    // written would.
    Q_INVOKABLE void holdStore(bool fail = false)
    {
        auto gate = std::make_shared<Gate>();
        m_storeGate = gate;
        seabass::gui::MetadataBackupController::setStoreGateForTesting([gate, fail]() {
            ++gate->waiting;
            {
                std::unique_lock<std::mutex> lock(gate->mutex);
                while (!gate->released) {
                    gate->cv.wait_for(lock, std::chrono::milliseconds(5));
                }
            }
            --gate->waiting;
            if (fail) {
                throw std::runtime_error("The metadata store could not be written.");
            }
        });
    }
    Q_INVOKABLE void releaseStore()
    {
        if (!m_storeGate) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_storeGate->mutex);
            m_storeGate->released = true;
        }
        m_storeGate->cv.notify_all();
    }
    Q_INVOKABLE bool storeWaiting() const { return m_storeGate && m_storeGate->waiting.load() > 0; }

    // What MediaController says when a stick is pulled.
    Q_INVOKABLE void announceStickGone(const QString &mountPoint)
    {
        seabass::gui::StickEvents::instance().announceStickGone(mountPoint);
    }

    Q_INVOKABLE void restore()
    {
        release();
        releaseStore();
        m_gate.reset();
        m_storeGate.reset();
        seabass::gui::LibraryCatalogCache::setInstanceForTesting(nullptr);
        seabass::gui::MetadataBackupController::setStoreGateForTesting({});
    }

private:
    std::shared_ptr<Gate> m_storeGate;
    int m_contentsChanged = 0;
    int m_holds = 0;
};

// Test seams on controllers whose real work touches hardware: a
// filesystem repair unmounts and checks a drive, a format rewrites one.
// Each Q_INVOKABLE puts a stand-in in place of that work, and each has a
// matching restore; the stand-ins never reach a device.
class ControllerFixture : public QObject
{
    Q_OBJECT
    struct HeldMusicFolder
    {
        std::atomic<int> asked{0};
        std::atomic<bool> answers{false};
    };
    std::shared_ptr<HeldMusicFolder> m_musicFolder;
    int m_stickCounter = 0;
    // Set to let the held repair stand-in end.
    std::shared_ptr<std::atomic<bool>> m_repairMayFinish;
    // A second registry over the same lock folder, standing in for another
    // Seabass instance holding a library (holdLibraryAsAnotherInstance).
    std::unique_ptr<seabass::gui::EditSessionRegistry> m_otherInstance;
    QString m_otherInstanceLibrary;
    // Which stick the identity probe says is at a path (setStickStrongIdAt),
    // by the path with forward slashes, as the product may spell it with
    // backslashes on Windows:
    // a test's stand-in for a filesystem's UUID, so it can mount a different
    // stick at the same path between a scan and a write.
    QHash<QString, QString> m_stickStrongIds;
    // See holdBackupRuns() and holdStickJob().
    std::shared_ptr<std::atomic<bool>> m_backupRunHeld;
    std::map<QString, std::unique_ptr<seabass::gui::DirectWriteHold>> m_stickJobs;
    // See markImportOn().
    std::map<QString, seabass::infrastructure::track_import::StickImportMarks::Scope> m_importMarks;

public:
    using QObject::QObject;
    ~ControllerFixture() override
    {
        releaseOtherInstanceHold();
        finishFilesystemRepair();
        restoreStickIdentityProbe();
        seabass::gui::LibraryConsistencyController::setFilesystemRepairForTesting({});
        seabass::gui::FormatUsbController::setFormatTaskForTesting({});
    }

    // The stick at `path` answers the identity probe with `strongId`, for
    // certain (a filesystem UUID would). Set it again with another id to
    // mount a different stick at the same path; restoreStickIdentityProbe()
    // puts the real probe back.
    Q_INVOKABLE void setStickStrongIdAt(const QString &path, const QString &strongId)
    {
        m_stickStrongIds[QDir::cleanPath(path)] = strongId;
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting(
            [this](const QString &stickRoot) -> seabass::gui::EditSessionRegistry::ProbedIdentity {
                const auto it = m_stickStrongIds.constFind(QDir::cleanPath(stickRoot));
                if (it != m_stickStrongIds.constEnd()) {
                    return {it.value(), true};
                }
                return {};
            });
    }
    Q_INVOKABLE void restoreStickIdentityProbe()
    {
        m_stickStrongIds.clear();
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting({});
    }

    // Another Seabass (a second registry on the same lock folder) takes the
    // library's cookie, so a direct write of it in this process is refused
    // as locked by another instance.
    Q_INVOKABLE void holdLibraryAsAnotherInstance(const QString &libraryId)
    {
        releaseOtherInstanceHold();
        using seabass::infrastructure::local::FileLibraryEditLockStore;
        m_otherInstance = std::make_unique<seabass::gui::EditSessionRegistry>(
            std::make_unique<FileLibraryEditLockStore>(FileLibraryEditLockStore::defaultDirectory()));
        m_otherInstanceLibrary = libraryId;
        m_otherInstance->enterDirectWrite(libraryId, QStringLiteral("TESTSTICK"));
    }
    Q_INVOKABLE void releaseOtherInstanceHold()
    {
        if (m_otherInstance) {
            m_otherInstance->leaveDirectWrite(m_otherInstanceLibrary);
            m_otherInstance.reset();
            m_otherInstanceLibrary.clear();
        }
    }

    // The next filesystem repair succeeds once finishFilesystemRepair() is
    // called: a test starts a scan while it runs and ends it when that
    // scan is where the test wants it. A fixed delay raced the scan's own
    // count of the stick (#58), which on a slow machine outlasted it.
    // A test that never finishes it is ended, with the hold's words.
    Q_INVOKABLE void makeFilesystemRepairSucceedWhenFinished()
    {
        finishFilesystemRepair();
        auto mayFinish = std::make_shared<std::atomic<bool>>(false);
        m_repairMayFinish = mayFinish;
        seabass::gui::LibraryConsistencyController::setFilesystemRepairForTesting(
            [mayFinish](const std::string &) -> seabass::infrastructure::media::FilesystemRepairResult {
                seabass::tests::holdUntil("the repair of the filesystem, until finishFilesystemRepair()",
                                          [&] { return mayFinish->load(); }, QmlHold);
                seabass::infrastructure::media::FilesystemRepairResult result;
                result.repaired = true;
                result.message = "Repaired.";
                return result;
            });
    }
    Q_INVOKABLE void finishFilesystemRepair()
    {
        if (m_repairMayFinish) {
            m_repairMayFinish->store(true);
            m_repairMayFinish.reset();
        }
    }

    // What is said of every stick from now on (#364); restored with
    // restoreStickTrouble().
    Q_INVOKABLE void makeSticksWorn()
    {
        seabass::gui::setStickTroubleForTesting(
            [](const std::string &) { return seabass::domain::StickTrouble::ProbablyWornOut; });
    }
    Q_INVOKABLE void restoreStickTrouble() { seabass::gui::setStickTroubleForTesting({}); }

    // The next filesystem repair throws `message` from its worker thread.
    Q_INVOKABLE void makeFilesystemRepairThrow(const QString &message)
    {
        const std::string text = message.toStdString();
        seabass::gui::LibraryConsistencyController::setFilesystemRepairForTesting(
            [text](const std::string &) -> seabass::infrastructure::media::FilesystemRepairResult {
                throw std::runtime_error(text);
            });
    }
    Q_INVOKABLE void restoreFilesystemRepair()
    {
        finishFilesystemRepair();
        seabass::gui::LibraryConsistencyController::setFilesystemRepairForTesting({});
    }

    // Two moved-file findings on the stick at `stick` whose one candidate
    // is the same file (#103), "Alpha" and "Bravo": what findMovedFiles()
    // gives when one stray file looks like two missing tracks. Each needs
    // confirming, and the file can go to one of them only.
    Q_INVOKABLE void plantTwoMovedFilesSharingAFile(QObject *controller, const QString &stick)
    {
        auto *consistency = qobject_cast<seabass::gui::LibraryConsistencyController *>(controller);
        if (consistency == nullptr) {
            return;
        }
        const std::filesystem::path root = seabass::gui::pathFromQString(stick);
        const std::string shared = seabass::pathToUtf8(root / "Contents" / "New" / "Shared.mp3");
        std::vector<seabass::gui::MovedFileEntry> entries;
        int id = 1;
        for (const std::string title : {"Alpha", "Bravo"}) {
            seabass::domain::Track row;
            row.format = "rekordbox";
            row.sourceId = std::to_string(id++);
            row.title = title;
            row.filePath = seabass::pathToUtf8(root / "Contents" / "Old" / (title + ".mp3"));
            seabass::domain::Track file;
            file.format = "disk";
            file.isUnreferenced = true;
            file.sourceId = shared;
            file.filePath = shared;
            file.filename = "Shared.mp3";
            file.fileSizeBytes = 1000;
            seabass::gui::MovedFileEntry entry;
            entry.finding.expectedPath = row.filePath;
            entry.finding.rows = {row};
            entry.finding.candidates.push_back(
                {file, seabass::domain::MovedFileCandidate::Confidence::NeedsConfirming, "the same tags and length"});
            entries.push_back(std::move(entry));
        }
        consistency->setMovedFilesForTesting(stick + QStringLiteral("/PIONEER"), {}, std::move(entries));
    }

    // One moved-file finding on the stick at `stick` for the rekordbox row
    // of `expectedPath` (titled `title`), with `candidate` as its one sure
    // match: a track the scan lists that Library Health may also list as
    // in no playlist.
    Q_INVOKABLE void plantMovedFile(QObject *controller, const QString &stick, const QString &expectedPath,
                                    const QString &title, const QString &candidate)
    {
        auto *consistency = qobject_cast<seabass::gui::LibraryConsistencyController *>(controller);
        if (consistency == nullptr) {
            return;
        }
        seabass::domain::Track row;
        row.format = "rekordbox";
        row.sourceId = "1";
        row.title = title.toStdString();
        row.filePath = expectedPath.toStdString();
        seabass::domain::Track file;
        file.format = "disk";
        file.isUnreferenced = true;
        file.sourceId = candidate.toStdString();
        file.filePath = candidate.toStdString();
        file.filename = seabass::pathToUtf8(seabass::gui::pathFromQString(candidate).filename());
        file.fileSizeBytes = 1000;
        seabass::gui::MovedFileEntry entry;
        entry.finding.expectedPath = row.filePath;
        entry.finding.rows = {row};
        entry.finding.candidates.push_back(
            {file, seabass::domain::MovedFileCandidate::Confidence::High, "the same tags and length"});
        std::vector<seabass::gui::MovedFileEntry> entries;
        entries.push_back(std::move(entry));
        consistency->setMovedFilesForTesting(stick + QStringLiteral("/PIONEER"), stick + QStringLiteral("/Engine Library"),
                                             std::move(entries));
    }

    // A value put straight into the settings store (the sandbox this
    // binary made), past every setter's validation: what a settings file
    // edited by hand, or written by another build, can hold. An invalid
    // QVariant removes the key. Hands back what was there before.
    // What the workflows that copy rekordbox's analysis obey right now
    // (application::SyncAnalysisPolicy, the experimental gate included):
    // [beat grids, waveforms].
    Q_INVOKABLE QVariantList syncAnalysisInForce() const
    {
        return {seabass::application::SyncAnalysisPolicy::copyBeatGrids(),
                seabass::application::SyncAnalysisPolicy::copyWaveforms()};
    }

    // This computer's music folder is on a drive that does not answer until
    // letMusicFolderAnswer(). How often it was asked for since.
    Q_INVOKABLE void holdMusicFolder()
    {
        m_musicFolder = std::make_shared<HeldMusicFolder>();
        seabass::gui::AppSettingsController::setMusicFolderForTesting([held = m_musicFolder] {
            ++held->asked;
            // Not for ever: asked for on the window's thread it is a red
            // test, not one that hangs.
            for (int i = 0; i < 1000 && !held->answers; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            return QStringLiteral("/nonexistent/Music");
        });
    }
    Q_INVOKABLE int musicFolderAsked() const { return m_musicFolder ? m_musicFolder->asked.load() : 0; }
    Q_INVOKABLE void letMusicFolderAnswer()
    {
        if (m_musicFolder) {
            m_musicFolder->answers = true;
        }
    }
    Q_INVOKABLE void restoreMusicFolder()
    {
        letMusicFolderAnswer();
        m_musicFolder.reset();
        seabass::gui::AppSettingsController::setMusicFolderForTesting({});
    }

    Q_INVOKABLE QVariant storeRawSetting(const QString &key, const QVariant &value)
    {
        QSettings settings = seabass::gui::openSeabassSettings();
        const QVariant before = settings.value(key);
        if (value.isValid()) {
            settings.setValue(key, value);
        } else {
            settings.remove(key);
        }
        settings.sync();
        return before;
    }

    // What an edit session knows about its stick's catalogs after a page
    // named one of them: {rekordbox, engine}. A fresh stick is made under
    // the scratch root with export.pdb and/or Engine's m.db present --
    // catalogPathFor() answers by presence only. See
    // tst_EditSessionCatalogs.qml for why this matters.
    Q_INVOKABLE QVariantMap sessionCatalogsAfter(bool hasRekordbox, bool hasEngine, const QString &openedAs,
                                                 const QString &engineGiven = QString())
    {
        namespace fs = std::filesystem;
        const fs::path stick = seabass::testing::scratchRoot()
            / ("seabass_session_catalogs_" + std::to_string(++m_stickCounter));
        std::error_code ec;
        fs::remove_all(stick, ec);
        auto touch = [](const fs::path &file) {
            fs::create_directories(file.parent_path());
            std::ofstream(file) << "x";
        };
        if (hasRekordbox) {
            touch(stick / "PIONEER" / "rekordbox" / "export.pdb");
        }
        if (hasEngine) {
            touch(stick / "Engine Library" / "Database2" / "m.db");
        }
        const QString root = seabass::gui::pathToQString(stick);
        seabass::gui::LibraryEditSession session(seabass::gui::EditSessionRegistry::instance(),
                                                 QStringLiteral("session-catalogs-%1").arg(m_stickCounter),
                                                 QStringLiteral("TEST"), root);
        if (openedAs == QLatin1String("engine")) {
            session.setLibraryPaths(QString(), root + QStringLiteral("/Engine Library"));
        } else {
            session.setLibraryPaths(root + QStringLiteral("/PIONEER"), engineGiven);
        }
        QVariantMap result;
        result[QStringLiteral("root")] = root;
        result[QStringLiteral("rekordbox")] = session.rekordboxPath();
        result[QStringLiteral("engine")] = session.enginePath();
        return result;
    }

    // A stick a save was pulled from (#48): a backup record the save
    // finished making, and the note naming it that the save leaves before
    // writing. `note` is "complete" (the note names that record), "missing"
    // (it names one the save never finished) or "none". Returns what a
    // session opened on the stick afterwards offers: {canUndo, interruptedSave}.
    Q_INVOKABLE QVariantMap sessionAfterInterruptedSave(const QString &note)
    {
        namespace fs = std::filesystem;
        namespace backup = seabass::infrastructure::backup;
        const fs::path stick = seabass::testing::scratchRoot()
            / ("seabass_interrupted_save_" + std::to_string(++m_stickCounter));
        std::error_code ec;
        fs::remove_all(stick, ec);
        fs::create_directories(stick / "PIONEER" / "rekordbox");
        std::ofstream(stick / "PIONEER" / "rekordbox" / "export.pdb") << "pdb";
        std::ofstream(stick / "PIONEER" / "rekordbox" / "exportLibrary.db") << "onelibrary";
        const std::string backupDir = backup::backupDirForStickRoot(seabass::pathToUtf8(stick));
        backup::FilesystemBackupStore store(backupDir);
        const auto record =
            store.backup({seabass::pathToUtf8(stick / "PIONEER" / "rekordbox" / "exportLibrary.db")}, "sync");
        if (note == QLatin1String("complete")) {
            backup::noteSaveInProgress(backupDir, {record.id});
        } else if (note == QLatin1String("missing")) {
            backup::noteSaveInProgress(backupDir, {"20260924T195039-sync"});
        }
        seabass::gui::LibraryEditSession session(seabass::gui::EditSessionRegistry::instance(),
                                                 QStringLiteral("interrupted-save-%1").arg(m_stickCounter),
                                                 QStringLiteral("PULLED"), seabass::gui::pathToQString(stick));
        QVariantMap result;
        result[QStringLiteral("canUndo")] = session.canUndo();
        result[QStringLiteral("interruptedSave")] = session.interruptedSave();
        return result;
    }

    // A backup folder that takes a while to list: `count` files named
    // *.zip that are not archives. Each is opened and refused, which is
    // the same walk a folder of real backups gets, only cheaper to make;
    // 20000 of them list in about half a second here. Recreated on every
    // call, so a count from an earlier run never lingers.
    Q_INVOKABLE QString slowBackupFolder(int count)
    {
        namespace fs = std::filesystem;
        const fs::path folder = seabass::testing::scratchRoot() / "seabass_slow_backup_folder";
        std::error_code ec;
        fs::remove_all(folder, ec);
        fs::create_directories(folder, ec);
        if (ec) {
            return {};
        }
        for (int i = 0; i < count; ++i) {
            std::ofstream(folder / ("backup-" + std::to_string(i) + ".zip")) << "x";
        }
        return seabass::gui::pathToQString(folder);
    }

    // A folder with one first backup, cancelled before its export.pdb was
    // read, and kept.
    Q_INVOKABLE QString cutFirstBackupFolder()
    {
        namespace fs = std::filesystem;
        using namespace seabass::application;
        const fs::path root = seabass::testing::scratchRoot() / "seabass_cut_first_backup";
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root / "stick" / "Contents", ec);
        fs::create_directories(root / "stick" / "PIONEER" / "rekordbox", ec);
        std::ofstream(root / "stick" / "Contents" / "a.mp3") << "a";
        std::ofstream(root / "stick" / "PIONEER" / "rekordbox" / "export.pdb") << "p";
        BackupStickOptions options;
        options.stickRoot = root / "stick";
        options.archivePath = root / "backups" / "STICK.zip";
        options.stickIdentifier = "uuid";
        options.stickLabel = "STICK";
        CancellationToken cancel;
        options.cancel = cancel;
        options.onProgress = [&cancel](const BackupProgress &progress) {
            if (progress.filesDone == 1) {
                cancel.cancel();
            }
        };
        BackupStickOutcome outcome = BackupStick::execute(options);
        if (!outcome.pending || outcome.pending->keep().status != BackupOutcomeStatus::KeptPartial) {
            return {};
        }
        return seabass::gui::pathToQString(root / "backups");
    }

    // A small stick for a full stick backup (#342): one track and a
    // rekordbox catalog in a folder of its own under scratch, named
    // `label`. Its root, or empty when it could not be made.
    Q_INVOKABLE QString jobStick(const QString &label)
    {
        namespace fs = std::filesystem;
        const fs::path stick = seabass::testing::scratchRoot()
            / ("seabass_job_stick_" + std::to_string(++m_stickCounter)) / label.toStdString();
        std::error_code ec;
        fs::remove_all(stick, ec);
        fs::create_directories(stick / "Contents", ec);
        fs::create_directories(stick / "PIONEER" / "rekordbox", ec);
        std::ofstream(stick / "Contents" / "a.mp3", std::ios::binary) << std::string(300'000, 'a');
        std::ofstream(stick / "PIONEER" / "rekordbox" / "export.pdb", std::ios::binary) << std::string(4096, 'p');
        return fs::is_regular_file(stick / "Contents" / "a.mp3", ec) ? seabass::gui::pathToQString(stick) : QString();
    }
    // Full Stick Backup's runs wait at their first read until
    // holdBackupRuns(false), or until cancelled: a backup that runs as
    // long as the test needs (StickBackupController's progress hook).
    // Only runs started after the call wait. With `afterFiles`, a run
    // waits once that many files are in (something to keep when cancelled).
    Q_INVOKABLE void holdBackupRuns(bool hold, int afterFiles = 0)
    {
        static std::shared_ptr<std::atomic<bool>> release;
        if (release) {
            release->store(true);
        }
        if (!hold) {
            release.reset();
            seabass::gui::StickBackupController::setBackupProgressHookForTesting({});
            return;
        }
        release = std::make_shared<std::atomic<bool>>(false);
        m_backupRunHeld = std::make_shared<std::atomic<bool>>(false);
        seabass::gui::StickBackupController::setBackupProgressHookForTesting(
            [release = release, held = m_backupRunHeld, afterFiles = std::size_t(std::max(afterFiles, 0))](
                const seabass::application::BackupProgress &progress, seabass::application::CancellationToken &cancel) {
                if (progress.phase != seabass::application::BackupProgress::Phase::Reading
                    || progress.filesDone < afterFiles) {
                    return;
                }
                held->store(true);
                while (!release->load() && !cancel.cancelled()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            });
    }
    // Whether a run has reached its first read and waits there.
    Q_INVOKABLE bool backupRunHeld() const { return m_backupRunHeld && m_backupRunHeld->load(); }
    // Verify Backup waits before it reads the backup until
    // holdVerifyRuns(false), or until cancelled. Only runs started after
    // the call wait.
    Q_INVOKABLE void holdVerifyRuns(bool hold)
    {
        static std::shared_ptr<std::atomic<bool>> release;
        if (release) {
            release->store(true);
            release.reset();
        }
        if (!hold) {
            seabass::gui::StickBackupController::setVerifyHookForTesting({});
            return;
        }
        release = std::make_shared<std::atomic<bool>>(false);
        seabass::gui::StickBackupController::setVerifyHookForTesting(
            [release = release](const std::filesystem::path &, seabass::application::CancellationToken &cancel) {
                while (!release->load() && !cancel.cancelled()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            });
    }
    // The backup at `archive` is one Verify Backup finds damaged.
    Q_INVOKABLE bool breakBackupChecksum(const QString &archive) const
    {
        return seabass::testing::breakOneChecksum(seabass::gui::pathFromQString(archive));
    }
    // A backup's or a restore's hold on the stick at `root` (`purpose`
    // "backup" or "restore"), as the controllers take it, without a run:
    // for what must or must not wait for one. An empty purpose is a direct
    // write that is no backup or restore (a repair, a copy). False when
    // refused.
    Q_INVOKABLE bool holdStickJob(const QString &root, const QString &purpose)
    {
        auto hold = std::make_unique<seabass::gui::DirectWriteHold>();
        const QString id = QStringLiteral("stick-job-") + purpose + QStringLiteral("-") + root;
        const auto kind = purpose == QLatin1String("backup") ? seabass::gui::DirectWriteHold::Kind::ExclusiveOfWrites
                                                             : seabass::gui::DirectWriteHold::Kind::Exclusive;
        if (hold->acquire({id}, QStringLiteral("JOBSTICK"), {}, {}, {}, kind, {}, purpose, root)) {
            return false;
        }
        m_stickJobs[root] = std::move(hold);
        return true;
    }
    Q_INVOKABLE void releaseStickJob(const QString &root) { m_stickJobs.erase(root); }
    // A hold on the stick at `root` that is no backup or restore (#371),
    // as a clone, a speed test or a recording being kept takes it:
    // `activity` (DirectWriteHold::setActivity), shared when `shared` (a
    // recording being kept), with the stick's root as the write path.
    // Until releaseStickJob(root). False when refused.
    Q_INVOKABLE bool holdStickFor(const QString &root, const QString &activity, bool shared)
    {
        auto hold = std::make_unique<seabass::gui::DirectWriteHold>();
        hold->setActivity(activity);
        const QString id = QStringLiteral("stick-hold-") + activity + QStringLiteral("-") + root;
        const auto kind = shared ? seabass::gui::DirectWriteHold::Kind::Shared
                                 : seabass::gui::DirectWriteHold::Kind::Exclusive;
        if (hold->acquire({id}, QStringLiteral("HOLDSTICK"), {}, {root}, {QString()}, kind)) {
            return false;
        }
        m_stickJobs[root] = std::move(hold);
        return true;
    }
    // A copy of another stick's library onto the stick at `root` (#623), as
    // CloneStickController::start() holds its two sticks: `source` is read,
    // `root` replaced. Until releaseStickJob(root). False when refused.
    Q_INVOKABLE bool holdCopyOnto(const QString &source, const QString &root)
    {
        auto hold = std::make_unique<seabass::gui::DirectWriteHold>();
        hold->setActivity(QStringLiteral("clone"), {}, {QStringLiteral("COPYFROM"), QStringLiteral("COPYONTO")});
        const QString sourceId = QStringLiteral("stick-copy-") + source;
        const QString targetId = QStringLiteral("stick-copy-") + root;
        if (hold->acquire({sourceId, targetId}, QStringLiteral("COPYFROM"), {}, {source, root}, {QString(), QString()},
                          seabass::gui::DirectWriteHold::Kind::Exclusive, {sourceId})) {
            return false;
        }
        hold->refuseReadsForCopyOnto(root);
        m_stickJobs[root] = std::move(hold);
        return true;
    }
    // The mark an import's copy holds on the stick at `root` while it has
    // the stick's .write.lock (#342), without an import: for a backup or a
    // restore that must not start meanwhile. Until unmarkImportOn(root).
    Q_INVOKABLE void markImportOn(const QString &root)
    {
        m_importMarks[root] =
            seabass::infrastructure::track_import::StickImportMarks::instance().mark(seabass::gui::pathFromQString(root));
        seabass::gui::EditSessionRegistry::instance()->announceStickJobChange();
    }
    Q_INVOKABLE void unmarkImportOn(const QString &root)
    {
        m_importMarks.erase(root);
        seabass::gui::EditSessionRegistry::instance()->announceStickJobChange();
    }

    // Ends a StickBackupController's backup with an outcome, without
    // running one, as a run that ended so would (#342): `kind` "failed"
    // (the archive could not be written), "removed" (the stick went, what
    // was copied is kept), "removedUnchanged" (it went, the backup is as
    // it was), "unread" (finished, 3 files not read this time), "filesUnread"
    // (finished, a first backup with a file not read) or
    // "partNotRead" (finished, part of the stick not read). False for
    // anything else.
    Q_INVOKABLE bool finishBackupWith(QObject *controller, const QString &kind)
    {
        auto *backup = qobject_cast<seabass::gui::StickBackupController *>(controller);
        if (backup == nullptr) {
            return false;
        }
        seabass::application::BackupStickOutcome outcome;
        if (kind == QLatin1String("failed")) {
            outcome.status = seabass::application::BackupOutcomeStatus::Failed;
            outcome.message = "The backup file could not be written: the disk is full.";
        } else if (kind == QLatin1String("removed")) {
            outcome.status = seabass::application::BackupOutcomeStatus::KeptPartial;
            outcome.stickGone = true;
            outcome.message = "The stick could not be read to the end.";
        } else if (kind == QLatin1String("unread")) {
            outcome.status = seabass::application::BackupOutcomeStatus::Complete;
            outcome.keptOld = 3;
            outcome.filesNotRead = true;
            outcome.notAllRead = true;
        } else if (kind == QLatin1String("filesUnread")) {
            outcome.status = seabass::application::BackupOutcomeStatus::Complete;
            outcome.filesNotRead = true;
            outcome.notAllRead = true;
        } else if (kind == QLatin1String("partNotRead")) {
            outcome.status = seabass::application::BackupOutcomeStatus::Complete;
            outcome.partOfStickNotRead = true;
            outcome.notAllRead = true;
        } else if (kind == QLatin1String("removedUnchanged")) {
            outcome.status = seabass::application::BackupOutcomeStatus::Failed;
            outcome.stickGone = true;
            outcome.updatedBackup = true;
            outcome.message = "The stick could not be read.";
        } else {
            return false;
        }
        backup->finishBackupForTesting(QStringLiteral("backup"), outcome);
        return true;
    }

    // The pulled stick is back: the same signal the rerun of a pulled task
    // gives (#232), which makes the controller back the stick up again.
    Q_INVOKABLE bool rerunBackup(QObject *controller)
    {
        auto *backup = qobject_cast<seabass::gui::StickBackupController *>(controller);
        if (backup == nullptr) {
            return false;
        }
        Q_EMIT backup->rerunForTesting().rerunNow();
        return true;
    }

    // Hands a RestoreStickBackupController the summary of a restore that
    // just finished, without running one: `kind` is "missingTracksOnly"
    // ("oneFileMissingTracksOnly" for a single file written,
    // "someUpToDateMissingTracksOnly" for 12 written beside 7 unchanged),
    // "repaired" (3 written, 2 of them over files that only looked up to date,
    // 1 over a file that could not be read), "partialAndRepaired" (the same
    // with a file the backup holds only part of),
    // (everything written, the database check found rows whose file is
    // not on the drive), "writeErrorAndMissingTracks" (the same, plus a
    // file that could not be written), "driveRemoved" (the stick pulled
    // after 12 files), "driveRemovedBeforeWriting" (pulled while
    // comparing), "driveRemovedDuringFirstFile" (pulled while the first
    // file was written), "cancelled" (cancelled, flushed), "cancelledUnflushed"
    // (cancelled, its flush failed) or "cancelledComparing". False for
    // anything else.
    Q_INVOKABLE bool finishRestoreWith(QObject *controller, const QString &kind)
    {
        auto *restore = qobject_cast<seabass::gui::RestoreStickBackupController *>(controller);
        if (restore == nullptr) {
            return false;
        }
        seabass::application::RestoreSummary s;
        s.status = seabass::application::RestoreSummary::Status::RestoredWithProblems;
        s.filesWritten = 15402;
        s.missingTrackPaths = std::vector<std::string>{"Engine Library/Music/10_Too Little Too Late.mp3"};
        if (kind == QLatin1String("writeErrorAndMissingTracks")) {
            s.writeErrors.push_back("Contents/a.mp3: write failed");
        } else if (kind == QLatin1String("driveRemoved")) {
            s.status = seabass::application::RestoreSummary::Status::Failed;
            s.driveRemoved = true;
            s.filesWritten = 12;
            s.missingTrackPaths.reset();
            s.writeErrors.push_back("Contents/a.mp3: write failed");
            s.message = "12 files were restored before the drive went; those are complete. Reconnect it and "
                        "restore again to continue where this left off.";
        } else if (kind == QLatin1String("driveRemovedBeforeWriting")) {
            s.status = seabass::application::RestoreSummary::Status::Failed;
            s.driveRemoved = true;
            s.filesWritten = 0;
            s.stickUntouched = true;
            s.missingTrackPaths.reset();
            s.message = "The drive went before anything was written. Reconnect it and restore again.";
        } else if (kind == QLatin1String("driveRemovedDuringFirstFile")) {
            s.status = seabass::application::RestoreSummary::Status::Failed;
            s.driveRemoved = true;
            s.filesWritten = 0;
            s.missingTrackPaths.reset();
            s.writeErrors.push_back("Contents/a.mp3: write failed");
            s.message = "0 files were restored before the drive went; those are complete. Reconnect it and restore "
                        "again to continue where this left off.";
        } else if (kind == QLatin1String("cancelled")) {
            s.status = seabass::application::RestoreSummary::Status::Cancelled;
            s.filesWritten = 2;
            s.missingTrackPaths.reset();
            s.message = "cancelled; files already restored are complete, nothing half-written was left behind";
        } else if (kind == QLatin1String("cancelledUnflushed")) {
            s.status = seabass::application::RestoreSummary::Status::Cancelled;
            s.filesWritten = 2;
            s.missingTrackPaths.reset();
            s.writeErrors.push_back("Contents/a.mp3: could not be written out to the drive");
            s.message = "cancelled; the files already restored could not all be written out to the drive";
        } else if (kind == QLatin1String("cancelledComparing")) {
            s.status = seabass::application::RestoreSummary::Status::Cancelled;
            s.stickUntouched = true;
            s.missingTrackPaths.reset();
            s.message = "cancelled; nothing was changed";
        } else if (kind == QLatin1String("oneFileMissingTracksOnly")) {
            s.filesWritten = 1;
        } else if (kind == QLatin1String("someUpToDateMissingTracksOnly")) {
            s.filesWritten = 12;
            s.filesUnchanged = 7;
        } else if (kind == QLatin1String("repaired") || kind == QLatin1String("partialAndRepaired")) {
            if (kind == QLatin1String("repaired")) {
                s.status = seabass::application::RestoreSummary::Status::Restored;
            } else {
                s.partial.push_back({"Contents/b.mp3", 4, 9, true});
            }
            s.filesWritten = 3;
            s.filesUnchanged = 7;
            s.filesRepaired = 2;
            s.filesUnreadable = 1;
            s.missingTrackPaths.reset();
        } else if (kind != QLatin1String("missingTracksOnly")) {
            return false;
        }
        restore->applySummary(s);
        return true;
    }

    Q_INVOKABLE void removeSlowBackupFolder()
    {
        std::error_code ec;
        std::filesystem::remove_all(seabass::testing::scratchRoot() / "seabass_slow_backup_folder", ec);
    }

    // Whether the scratch folder's disk holds no links at all (FAT32 and
    // exFAT on Windows), so a case that needs one is left out there.
    Q_INVOKABLE bool diskHoldsNoLinks() const
    {
        return seabass::testing::diskHoldsNoLinks(seabass::testing::scratchRoot());
    }
    // A backup folder whose one entry, LINKED.zip, is a link: a symlink
    // to "<folder>-target.zip", or, where Windows refuses that (and when
    // `refuseFileLink` asks the test seam to act as refused, on every
    // platform), a junction (a folder symlink off Windows) to the folder
    // "<folder>-target", which holds a TARGET.zip. A map: folder, the
    // linked file's path (`target`), `kind` of link made, and `error`.
    Q_INVOKABLE QVariantMap linkedBackupFolder(bool refuseFileLink)
    {
        namespace fs = std::filesystem;
        const fs::path folder = seabass::testing::scratchRoot() / "seabass_linked_backup_folder";
        const fs::path targetFile = seabass::testing::scratchRoot() / "seabass_linked_backup_folder-target.zip";
        const fs::path targetFolder = seabass::testing::scratchRoot() / "seabass_linked_backup_folder-target";
        std::error_code ec;
        QVariantMap result;
        // A link from an earlier run goes as a link, never through it; one
        // that would not go leaves the folder alone, and says why.
        const QString leftOver = removeLink(seabass::gui::pathToQString(folder / "LINKED.zip"));
        if (!leftOver.isEmpty()) {
            result["error"] = leftOver;
            return result;
        }
        fs::remove_all(folder, ec);
        fs::remove_all(targetFolder, ec);
        fs::remove(targetFile, ec);
        fs::create_directories(folder, ec);
        fs::create_directories(targetFolder, ec);
        std::ofstream(targetFile) << "x";
        std::ofstream(targetFolder / "TARGET.zip") << "x";
        const seabass::testing::MadeLink made =
            seabass::testing::linkFileOrFolder(targetFile, targetFolder, folder / "LINKED.zip", refuseFileLink);
        result["folder"] = seabass::gui::pathToQString(folder);
        result["kind"] = QString::fromStdString(made.kind);
        result["fileLinkRefused"] = QString::fromStdString(made.fileLinkRefused);
        result["error"] = QString::fromStdString(made.error);
        result["target"] = seabass::gui::pathToQString(made.kind == "file symlink" ? targetFile : targetFolder / "TARGET.zip");
        return result;
    }
    // A folder holding REAL.zip, a real backup of a small stick with dead
    // space to reclaim, and a link to it named so that it lists first or
    // second as the folder happens to: a map of folder, real, link, kind, error.
    Q_INVOKABLE QVariantMap backupBesideALinkToIt()
    {
        namespace fs = std::filesystem;
        const fs::path root = seabass::testing::scratchRoot() / "seabass_backup_beside_link";
        const fs::path folder = root / "Backups";
        const fs::path link = folder / "LINK.zip";
        QVariantMap result;
        const QString leftOver = removeLink(seabass::gui::pathToQString(link));
        if (!leftOver.isEmpty()) {
            result["error"] = leftOver;
            return result;
        }
        std::error_code ec;
        fs::remove_all(root, ec);
        seabass::application::BackupStickOptions options;
        options.stickRoot = root / "stick";
        options.archivePath = folder / "REAL.zip";
        options.stickIdentifier = "uuid-real";
        options.stickLabel = "REAL";
        fs::create_directories(options.stickRoot / "Contents");
        for (const int size : {20'000, 30'000}) {
            std::ofstream(options.stickRoot / "Contents" / "a.mp3", std::ios::binary) << std::string(size, 'a');
            const auto outcome = seabass::application::BackupStick::execute(options);
            if (outcome.status != seabass::application::BackupOutcomeStatus::Complete) {
                result["error"] = QString::fromStdString("no backup: " + outcome.message);
                return result;
            }
        }
        result["folder"] = seabass::gui::pathToQString(folder);
        result["real"] = seabass::gui::pathToQString(options.archivePath);
        result["link"] = seabass::gui::pathToQString(link);
        // Where Windows refuses a file link, the fallback is a junction,
        // which is a folder and so no second row.
        fs::create_directories(root / "junction target");
        const auto made = seabass::testing::linkFileOrFolder(options.archivePath, root / "junction target", link);
        result["kind"] = QString::fromStdString(made.kind);
        result["error"] = QString::fromStdString(made.error);
        return result;
    }
    // Takes away the link at `path` itself, never what it points at: a
    // junction or folder link as the empty folder it is (unlinkFolder), a
    // file link with fs::remove. Empty once nothing is there, else why.
    Q_INVOKABLE QString removeLink(const QString &path) const
    {
        namespace fs = std::filesystem;
        const fs::path link = seabass::gui::pathFromQString(path);
        std::error_code ec;
        if (!seabass::infrastructure::isSymlinkOrJunction(link, ec)) {
            return ec ? QString::fromStdString("could not tell whether it is a link: " + ec.message()) : QString();
        }
        // A junction or folder link goes as a folder; a file link, which
        // RemoveDirectoryW refuses, then with fs::remove. Dangling or not.
        const std::string asFolder = seabass::testing::unlinkFolder(link);
        if (seabass::infrastructure::isSymlinkOrJunction(link, ec)) {
            fs::remove(link, ec);
        }
        if (seabass::infrastructure::isSymlinkOrJunction(link, ec)) {
            return QString::fromStdString("the link " + seabass::pathToUtf8(link) + " is still there: "
                                          + (asFolder.empty() ? ec.message() : asFolder));
        }
        return {};
    }
    Q_INVOKABLE bool isLink(const QString &path) const
    {
        std::error_code ec;
        return seabass::infrastructure::isSymlinkOrJunction(seabass::gui::pathFromQString(path), ec);
    }
    Q_INVOKABLE QString fileText(const QString &path) const
    {
        std::ifstream in(seabass::gui::pathFromQString(path), std::ios::binary);
        return QString::fromStdString(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
    }

    // Scans a stick copy with a real LibraryConsistencyController and stops
    // it once per entry of `offsetsMs`: that long after the `format` leg
    // has started (the Engine leg's catalog read, then its audits), either
    // with cancelScan() or by destroying the controller, which is what
    // leaving the page does. Timed in C++ because QML's destroy() is
    // deferred to the event loop, and what Back costs is the `delete`.
    //
    // One map per stop: {offsetMs, stopMs, wasRunning, formatAtStop,
    // tasksAfter, outlivedMs}. stopMs is how long the stop took to be over (cancel:
    // until busy went false; destroy: the delete itself). tasksAfter is how
    // many scan tasks were still running once it was: a destroy must leave
    // none. wasRunning says the scan had not finished on its own before the
    // stop, without which the sample measures nothing. outlivedMs is how
    // long a task went on once the controller was gone.
    Q_INVOKABLE QVariantList stopScanAt(const QString &stickRoot, const QString &format, const QVariantList &offsetsMs,
                                        bool destroy)
    {
        QVariantList samples;
        for (const QVariant &offset : offsetsMs) {
            // Every sample reads the stick, not the catalog cache the one
            // before it filled: a cached leg is over before a stop lands.
            seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(stickRoot.toStdString());
            auto controller = std::make_unique<seabass::gui::LibraryConsistencyController>();
            controller->scan(stickRoot + QStringLiteral("/PIONEER"), stickRoot + QStringLiteral("/Engine Library"));
            QElapsedTimer clock;
            clock.start();
            // "engine:audits" is the Engine leg once its catalog has been
            // read, which is where the audits run: the step under the bar
            // is one of theirs. (The count no longer says it: one bar
            // covers the whole scan, #58.)
            const bool afterRead = format.endsWith(QStringLiteral(":audits"));
            const QString leg = afterRead ? format.section(QLatin1Char(':'), 0, 0) : format;
            static const QStringList auditSteps{
                QStringLiteral("Reading cover images"), QStringLiteral("Checking cover art"),
                QStringLiteral("Counting tracks the player will analyse"), QStringLiteral("Checking sample rates")};
            const auto reached = [&]() {
                return controller->scanningFormat() == leg
                    && (!afterRead || auditSteps.contains(controller->scanPhase()));
            };
            while (controller->busy() && !reached() && clock.elapsed() < 120000) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
            }
            clock.restart();
            while (controller->busy() && clock.elapsed() < offset.toInt()) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            }
            QVariantMap sample;
            sample[QStringLiteral("offsetMs")] = offset.toInt();
            sample[QStringLiteral("wasRunning")] = controller->busy();
            sample[QStringLiteral("formatAtStop")] = controller->scanningFormat();
            clock.restart();
            if (destroy) {
                controller.reset();
            } else {
                // Until the worker has stopped, not until busy drops: a
                // cancel ends the request for the page at once
                // (docs/async-requests.md), so busy says nothing about
                // whether the read took the cancel. The task count does.
                controller->cancelScan();
                while (seabass::gui::LibraryConsistencyController::runningScanTasksForTesting() > 0
                       && clock.elapsed() < 120000) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
                }
            }
            sample[QStringLiteral("stopMs")] = static_cast<double>(clock.nsecsElapsed()) / 1e6;
            sample[QStringLiteral("tasksAfter")] = seabass::gui::LibraryConsistencyController::runningScanTasksForTesting();
            controller.reset();
            // Whatever a stop left running must not be counted against the
            // next sample; how long it went on is outlivedMs.
            clock.restart();
            while (seabass::gui::LibraryConsistencyController::runningScanTasksForTesting() > 0
                   && clock.elapsed() < 120000) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
            }
            sample[QStringLiteral("outlivedMs")] = static_cast<double>(clock.nsecsElapsed()) / 1e6;
            samples << sample;
        }
        return samples;
    }

    // Library Health scans the stick while a save writes it, where the two
    // wait for each other (#271: Windows; switched on here). {waiting}
    // reads wait for the save; {afterChange} of them still do once the
    // page has gone to another stick; leaving the page during such a wait
    // takes {leaveMs}, with {waitingAtLeave} reads waiting. The save writes
    // until all that is done. The one hold that counts on the clock:
    // leaving a page that waits for the save (the bug) stands still in this
    // very thread, so the save ends 10 s after the page began to go, and
    // {leaveMs} tells.
    Q_INVOKABLE QVariantMap leaveHealthDuringASave(const QString &stickRoot)
    {
        using seabass::application::CancellationToken;
        using seabass::application::PrefetchRegistry;
        std::atomic<int> waiting{0};
        std::atomic<bool> writing{false};
        std::atomic<bool> leaving{false};
        std::atomic<bool> over{false};
        const bool before = PrefetchRegistry::readsHoldUpWrites();
        PrefetchRegistry::setReadsHoldUpWritesForTesting(true);
        // As main.cpp sets it.
        seabass::infrastructure::stickReadHold() = [&waiting](const std::string &database,
                                                              const seabass::application::CancellationToken &stop) {
            struct Counted
            {
                std::atomic<int> &count;
                explicit Counted(std::atomic<int> &c) : count(c) { ++count; }
                ~Counted() { --count; }
            } counted(waiting);
            return std::make_shared<PrefetchRegistry::Ticket>(PrefetchRegistry::instance().beginRead(
                database, stop, CancellationToken(), QThread::currentThread() != qApp->thread()));
        };
        std::thread save([&] {
            const auto scope = PrefetchRegistry::instance().beginWrite(stickRoot.toStdString());
            writing = true;
            seabass::tests::holdUntil("the save Library Health waits for", [&] { return leaving || over; }, QmlHold);
            for (int i = 0; i < 1000 && !over; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });
        seabass::tests::waitUntil([&] { return writing.load(); }, QmlWaitMs);
        const QString rekordbox = stickRoot + QStringLiteral("/PIONEER");
        const QString engine = stickRoot + QStringLiteral("/Engine Library");
        auto controller = std::make_unique<seabass::gui::LibraryConsistencyController>();
        QVariantMap result;
        controller->scan(rekordbox, engine);
        seabass::tests::waitUntil([&] { return waiting > 0; }, QmlWaitMs);
        result[QStringLiteral("waiting")] = waiting.load();
        controller->scan(QString(), QString());
        seabass::tests::waitUntil([&] { return waiting == 0; }, QmlWaitMs);
        result[QStringLiteral("afterChange")] = waiting.load();
        controller->scan(rekordbox, engine);
        // Without a read waiting, leaving at once would prove nothing.
        seabass::tests::waitUntil([&] { return waiting > 0; }, QmlWaitMs);
        result[QStringLiteral("waitingAtLeave")] = waiting.load();
        QElapsedTimer clock;
        clock.start();
        leaving = true;
        controller.reset();
        result[QStringLiteral("leaveMs")] = clock.elapsed();
        over = true;
        save.join();
        seabass::tests::waitUntil(
            [&] { return waiting == 0 && seabass::gui::LibraryConsistencyController::runningScanTasksForTesting() == 0; },
            QmlWaitMs);
        seabass::infrastructure::stickReadHold() = nullptr;
        PrefetchRegistry::setReadsHoldUpWritesForTesting(before);
        return result;
    }

    // How long opening this stick's OneLibrary takes to its first row:
    // SQLCipher derives the key there, inside one library call that no
    // token can interrupt. A stop landing just before it waits it out, so
    // the lifetime tests judge a stop against this, measured at the time.
    Q_INVOKABLE double oneLibraryOpenMs(const QString &stickRoot)
    {
        namespace onelibrary = seabass::infrastructure::onelibrary;
        const std::string pioneer = (stickRoot + QStringLiteral("/PIONEER")).toStdString();
        QElapsedTimer clock;
        clock.start();
        try {
            onelibrary::SqlCipherLibrary lib;
            onelibrary::SqlCipherDb db(lib, onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), /*readOnly=*/true);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(onelibrary::OneLibraryCueWriter::dbPathFor(pioneer)));
            onelibrary::SqlCipherStatement first(db, "SELECT count(*) FROM playlist");
            first.step();
        } catch (const std::exception &) {
            return -1.0;
        }
        return static_cast<double>(clock.nsecsElapsed()) / 1e6;
    }

    // Which catalogs an operation counts while it plans its one bar
    // (#58), and how often, with a stop landing during the first count
    // when `stopDuringFirstCount`. A count can open OneLibrary, whose key
    // derivation no token interrupts, so each catalog is counted once
    // (the cache remembers the count) and the token is looked at before
    // each count: a stop waits for one count at most.
    //
    // `operation`: "health" (a Library Health scan), "sync" (Sync's
    // analysis), "createEngine" (Create Engine Library), "duplicates"
    // (the Duplicates page on OneLibrary), "cleanup" (Clean Up's scan of
    // rekordbox, which plans every catalog on the stick). `runs` runs it
    // that many times in a row on one cache, as a rescan of an unchanged
    // stick does.
    //
    // {counts: {format: calls} over every run, runs: [{format: calls}]
    // per run, tasksAfter (health) or busyAfter}. The counts are the real
    // readers' (a plain cache answers them); the cache the operation
    // reads through is a fresh one, so nothing is served from before.
    Q_INVOKABLE QVariantMap countsDuring(const QString &operation, const QString &stickRoot,
                                         bool stopDuringFirstCount, int runs)
    {
        using seabass::gui::LibraryCatalogCache;
        struct Held
        {
            std::mutex mutex;
            std::map<std::string, int> calls;
            std::atomic<bool> holdFirst{false};
            std::atomic<bool> inFirst{false};
            std::atomic<bool> release{false};
        };
        auto held = std::make_shared<Held>();
        held->holdFirst = stopDuringFirstCount;
        auto plain = std::make_shared<LibraryCatalogCache>(LibraryCatalogCache::realStageForTesting(),
                                                           LibraryCatalogCache::realMtimeForTesting());
        auto counting = std::make_unique<LibraryCatalogCache>(LibraryCatalogCache::realStageForTesting(),
                                                              LibraryCatalogCache::realMtimeForTesting());
        counting->setCountFnForTesting([held, plain](const std::string &format, const std::string &path) {
            bool first = false;
            {
                std::lock_guard<std::mutex> lock(held->mutex);
                first = held->calls.empty();
                ++held->calls[format];
            }
            if (first && held->holdFirst) {
                held->inFirst = true;
                seabass::tests::holdUntil("the first count of a catalog, until the stop", [&] { return held->release.load(); },
                                          QmlHold);
            }
            return plain->countTracks(format, path);
        });
        const auto snapshot = [held] {
            QVariantMap counts;
            std::lock_guard<std::mutex> lock(held->mutex);
            for (const auto &[format, calls] : held->calls) {
                counts[QString::fromStdString(format)] = calls;
            }
            return counts;
        };
        const QString pioneer = stickRoot + QStringLiteral("/PIONEER");
        const QString engine = stickRoot + QStringLiteral("/Engine Library");
        LibraryCatalogCache::setInstanceForTesting(counting.get());
        QVariantMap answer;
        QVariantList perRun;
        bool known = true;
        // Starts the operation on `controller`, then either lets it run to
        // its end or stops it while the first count is held.
        const auto drive = [&](auto &controller, const auto &start, const auto &stop) {
            start();
            QElapsedTimer clock;
            clock.start();
            if (stopDuringFirstCount) {
                while (!held->inFirst && clock.elapsed() < QmlWaitMs) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
                }
                stop();
                held->release = true;
                clock.restart();
            }
            while (controller.busy() && clock.elapsed() < 180000) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            }
            seabass::gui::AsyncWorkers::instance().waitForAll(std::chrono::seconds(60));
            QThreadPool::globalInstance()->waitForDone(60000);
            answer[QStringLiteral("busyAfter")] = controller.busy();
        };
        for (int run = 0; run < runs && known; ++run) {
            const QVariantMap before = snapshot();
            if (operation == QStringLiteral("health")) {
                seabass::gui::LibraryConsistencyController controller;
                drive(controller, [&] { controller.scan(pioneer, engine); }, [&] { controller.cancelScan(); });
                answer[QStringLiteral("tasksAfter")] =
                    seabass::gui::LibraryConsistencyController::runningScanTasksForTesting();
            } else if (operation == QStringLiteral("sync")) {
                seabass::gui::SyncController controller;
                drive(controller, [&] { controller.analyze(pioneer, engine); }, [&] { controller.cancelScan(); });
            } else if (operation == QStringLiteral("createEngine")) {
                seabass::gui::EngineLibraryCreatorController controller;
                drive(controller, [&] { controller.create(pioneer, 1); }, [&] { controller.cancelWrite(); });
            } else if (operation == QStringLiteral("duplicates")) {
                seabass::gui::DuplicatesController controller;
                drive(controller, [&] { controller.scan(QStringLiteral("onelibrary"), pioneer); },
                      [&] { controller.cancelScan(); });
            } else if (operation == QStringLiteral("cleanup")) {
                seabass::gui::CleanupController controller;
                drive(controller, [&] { controller.scan(QStringLiteral("rekordbox"), pioneer); },
                      [&] { controller.cancelScan(); });
            } else {
                known = false;
            }
            const QVariantMap after = snapshot();
            QVariantMap thisRun;
            for (auto it = after.begin(); it != after.end(); ++it) {
                const int made = it.value().toInt() - before.value(it.key()).toInt();
                if (made > 0) {
                    thisRun[it.key()] = made;
                }
            }
            perRun.append(thisRun);
        }
        held->release = true;
        seabass::gui::AsyncWorkers::instance().waitForAll(std::chrono::seconds(30));
        QThreadPool::globalInstance()->waitForDone(30000);
        LibraryCatalogCache::setInstanceForTesting(nullptr);
        answer[QStringLiteral("known")] = known;
        answer[QStringLiteral("counts")] = snapshot();
        answer[QStringLiteral("runs")] = perRun;
        return answer;
    }
    Q_INVOKABLE QVariantMap planCounts(const QString &stickRoot, bool stopDuringFirstCount)
    {
        return countsDuring(QStringLiteral("health"), stickRoot, stopDuringFirstCount, 1);
    }

    // How long the whole scan of a stick copy takes, uninterrupted: what a
    // destructor that waited without a stop landing would cost Back.
    Q_INVOKABLE double fullScanMs(const QString &stickRoot)
    {
        seabass::gui::LibraryConsistencyController controller;
        QElapsedTimer clock;
        clock.start();
        controller.scan(stickRoot + QStringLiteral("/PIONEER"), stickRoot + QStringLiteral("/Engine Library"));
        while (controller.busy() && clock.elapsed() < 180000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        }
        return static_cast<double>(clock.nsecsElapsed()) / 1e6;
    }

    // Starts a filesystem repair and destroys the controller while it
    // runs. The repair unmounts and remounts the stick and cannot be
    // stopped, so the destructor must wait for it. The stand-in takes half
    // a second and marks when it is done. Empty when the destructor
    // waited, otherwise what went wrong.
    Q_INVOKABLE QString leaveThePageMidRepair()
    {
        auto finished = std::make_shared<std::atomic<bool>>(false);
        seabass::gui::LibraryConsistencyController::setFilesystemRepairForTesting(
            [finished](const std::string &) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                finished->store(true);
                return seabass::infrastructure::media::FilesystemRepairResult{};
            });
        QString verdict;
        {
            auto controller = std::make_unique<seabass::gui::LibraryConsistencyController>();
            // A stick that is not there: the scan ends at once with an
            // error, and the repair it leaves possible is the stand-in.
            controller->scan(QStringLiteral("/nonexistent/seabass-repair-test/PIONEER"), QString());
            QElapsedTimer clock;
            clock.start();
            while (controller->busy() && clock.elapsed() < QmlWaitMs) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            }
            controller->repairStickFilesystem();
            if (!controller->repairingFilesystem()) {
                verdict = QStringLiteral("the repair never started");
            }
        }
        if (verdict.isEmpty() && !finished->load()) {
            verdict = QStringLiteral("the controller was destroyed while its filesystem repair was still running");
        }
        seabass::gui::LibraryConsistencyController::setFilesystemRepairForTesting({});
        return verdict;
    }

    // What the Format USB page lists for one disk that carries two
    // partitions (a live-ISO stick: a big iso9660 one and a tiny vfat
    // one). The locators answer once per partition, each with the whole
    // disk's capacity; a second, plain stick follows so the list is not
    // trivially one entry. The stand-in sticks never reach a device.
    Q_INVOKABLE QVariantList disksListedForAMultiPartitionStick()
    {
        using seabass::application::DetectedStick;
        DetectedStick big;
        big.devicePath = "/dev/seabass-test-sdx1";
        big.wholeDiskPath = "/dev/seabass-test-sdx";
        big.label = "neon-live";
        big.capacityBytes = 15665000000ULL;
        big.identity.hardwareSerial = "SERIAL-X";
        big.identity.capacityBytes = big.capacityBytes;
        DetectedStick small = big;
        small.devicePath = "/dev/seabass-test-sdx2";
        small.label = "EFIBOOT";
        small.mounted = true;
        small.rootEntries = {"EFI"};
        DetectedStick other;
        other.devicePath = "/dev/seabass-test-sdy1";
        other.wholeDiskPath = "/dev/seabass-test-sdy";
        other.label = "OTHER";
        other.capacityBytes = 8000000000ULL;
        seabass::infrastructure::media::setStandInSticksForTesting(
            [big, small, other] { return std::vector<DetectedStick>{big, small, other}; });
        seabass::gui::FormatUsbController controller;
        controller.refresh();
        // The drives are asked on a thread of their own (#285): the list is there when they have answered.
        QElapsedTimer waited;
        waited.start();
        while (controller.disks().isEmpty() && waited.elapsed() < QmlWaitMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        }
        seabass::infrastructure::media::setStandInSticksForTesting(nullptr);
        return controller.disks();
    }

    // One mounted stick, stood in at a folder of the test's own (never a
    // device): what Main.qml's stickNameFor finds a library path on. The
    // window's MediaController lists it once it has detected again.
    Q_INVOKABLE void standInMountedStick(const QString &mountPoint, const QString &label)
    {
        using seabass::application::DetectedStick;
        DetectedStick stick;
        stick.devicePath = "/dev/seabass-test-sdz1";
        stick.mountPoint = mountPoint.toStdString();
        stick.label = label.toStdString();
        stick.mounted = true;
        seabass::infrastructure::media::setStandInSticksForTesting([stick] { return std::vector<DetectedStick>{stick}; });
        seabass::infrastructure::media::announceMediaChangeForTesting();
    }
    Q_INVOKABLE void dropStandInSticks()
    {
        seabass::infrastructure::media::setStandInSticksForTesting(nullptr);
        seabass::infrastructure::media::announceMediaChangeForTesting();
    }

    // Starts a format and leaves the page while it runs, which destroys
    // the controller mid-format. The controller holds the library's edit
    // lock as a member, so its destructor must wait for the format:
    // returning early releases the lock while the partition is still
    // being rewritten. The stand-in format takes half a second and marks
    // when it is done.
    //
    // Returns an empty string when the destructor waited, otherwise what
    // went wrong. Done in C++ because QML's destroy() is deferred to the
    // event loop, and what matters is the order inside `delete`.
    Q_INVOKABLE QString leaveThePageMidFormat()
    {
        auto finished = std::make_shared<std::atomic<bool>>(false);
        seabass::gui::FormatUsbController::setFormatTaskForTesting([finished]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            finished->store(true);
            return seabass::gui::FormatUsbTaskResult{};
        });
        QString verdict;
        {
            auto controller = std::make_unique<seabass::gui::FormatUsbController>();
            // A path that names no device: the stand-in is what runs, and
            // should it ever not be, the real formatter finds nothing here.
            const QString noDisk = QStringLiteral("/dev/seabass-test-not-a-disk");
            controller->chooseDrive(noDisk);
            controller->format(noDisk, QStringLiteral("exfat"), QStringLiteral("TEST"));
            if (!controller->busy()) {
                verdict = QStringLiteral("the format never started: ") + controller->errorMessage();
            }
        }
        if (verdict.isEmpty() && !finished->load()) {
            verdict = QStringLiteral("the controller was destroyed while its format was still running");
        }
        seabass::gui::FormatUsbController::setFormatTaskForTesting({});
        return verdict;
    }
};

class SyncPageFixture : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;

    // The page with nothing left to sync.
    Q_INVOKABLE bool fillEmpty(QObject *controller)
    {
        auto *sync = qobject_cast<seabass::gui::SyncController *>(controller);
        if (sync == nullptr) {
            return false;
        }
        sync->plansModel()->setAnalysis({}, {});
        return true;
    }

    // An empty stick on disk: a PIONEER and an Engine Library folder under
    // one root, so the page can open an edit session and take its lock,
    // which staging needs. The catalogs are missing, so the page's own
    // analysis fails at once and fill() supplies the plans.
    Q_INVOKABLE QString scratchStick()
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path root = seabass::testing::scratchRoot()
            / ("seabass_qml_sync_" + std::to_string(QCoreApplication::applicationPid()));
        fs::remove_all(root, ec);
        const fs::path stick = root / "TESTSTICK";
        fs::create_directories(stick / "PIONEER", ec);
        fs::create_directories(stick / "Engine Library", ec);
        return ec ? QString() : seabass::gui::pathToQString(stick);
    }

    Q_INVOKABLE bool fill(QObject *controller)
    {
        auto *sync = qobject_cast<seabass::gui::SyncController *>(controller);
        if (sync == nullptr) {
            return false;
        }
        using namespace seabass::domain;
        const auto hot = [](int pad, double seconds, const char *color) {
            CuePoint cue;
            cue.kind = CuePoint::Kind::Hot;
            cue.hotCueNumber = pad;
            cue.positionMs = seconds * 1000.0;
            cue.color = color;
            return cue;
        };
        const auto memory = [](double seconds) {
            CuePoint cue;
            cue.kind = CuePoint::Kind::Memory;
            cue.positionMs = seconds * 1000.0;
            return cue;
        };
        const auto track = [](const char *format, const char *id, const char *title, const char *artist,
                              const char *filename, double seconds, double bpm, const char *key,
                              std::vector<CuePoint> cues) {
            Track t;
            t.format = format;
            t.sourceId = id;
            t.title = title;
            t.artist = artist;
            t.filename = filename;
            // Never read: it only makes Play look the way it does for a
            // real track, which is what the screenshots are for.
            t.filePath = std::string("/nonexistent/TESTSTICK/Contents/") + filename;
            t.durationSeconds = seconds;
            t.bpm = bpm;
            t.key = key;
            t.cues = std::move(cues);
            return t;
        };
        const auto readyPlan = [](Track source, Track target) {
            SyncPlan plan;
            plan.kind = SyncPlan::Kind::AOnly;
            plan.direction = SyncPlan::Direction::ToB;
            plan.cuesToApply = source.cues;
            plan.match.trackA = std::move(source);
            plan.match.trackB = std::move(target);
            return plan;
        };
        const auto decision = [](Track a, Track b, bool junkOnB) {
            CrossSourceSyncConflict conflict;
            conflict.samePair = true;
            // The reason the planner itself gives for this pair.
            const SyncPlan plan = SyncPlanner::plan(SyncMatch{a, b}, {}, {});
            conflict.reason = plan.reason;
            conflict.reasonText = plan.reasonText;
            conflict.target = b;
            conflict.cuesFromA = a.cues;
            conflict.cuesFromB = b.cues;
            conflict.sourceBHasJunkCue = junkOnB;
            conflict.sourceA = std::move(a);
            conflict.sourceB = std::move(b);
            return conflict;
        };

        std::vector<CrossSourceSyncConflict> conflicts;
        conflicts.push_back(decision(
            track("rekordbox", "10", "Flaschenpost", "Kollektiv Turmstrasse",
                  "05_Kollektiv Turmstrasse-Flaschenpost.mp3", 432, 124, "8A",
                  {hot(1, 8, "#e03c3c"), hot(2, 120, "#ff9b1a"), hot(3, 200, "#ffe13b"), hot(4, 260, "#39d353"),
                   hot(5, 330, "#2ec4f0")}),
            track("engine", "110", "Flaschenpost", "Kollektiv Turmstrasse",
                  "05_Kollektiv Turmstrasse-Flaschenpost.mp3", 432, 124, "8A",
                  {hot(1, 8, "#e03c3c"), hot(2, 150, "#ff9b1a"), hot(3, 200, "#ffe13b"), hot(4, 300, "#39d353"),
                   memory(0)}),
            true));
        conflicts.push_back(decision(
            track("engine", "111", "Diary of a Lost Girl", "Roman Fl\u00fcgel",
                  "17_Roman Flugel-Diary of a Lost Girl.mp3", 418, 122, "5A",
                  {hot(1, 16, "#e03c3c"), hot(2, 140, "#ffe13b"), hot(3, 290, "#2ec4f0")}),
            track("rekordbox", "11", "Diary of a Lost Girl", "Roman Fl\u00fcgel",
                  "17_Roman Flugel-Diary of a Lost Girl.mp3", 418, 122, "5A",
                  {hot(1, 16, "#e03c3c"), hot(2, 132, "#ffe13b"), hot(3, 290, "#2ec4f0")}),
            false));

        std::vector<SyncPlan> plans;
        plans.push_back(readyPlan(
            track("engine", "112", "Rej", "\u00c2me", "12_Ame-Rej.mp3", 521, 124, "11B",
                  {hot(1, 20, "#e03c3c"), hot(2, 150, "#ff9b1a"), hot(3, 290, "#39d353"), hot(4, 430, "#2ec4f0")}),
            track("rekordbox", "12", "Rej", "\u00c2me", "12_Ame-Rej.mp3", 521, 124, "11B",
                  {hot(1, 20, "#e03c3c")})));
        plans.push_back(readyPlan(
            track("rekordbox", "13", "Bloom", "Nils Hoffmann", "02_Nils Hoffmann-Bloom.mp3", 389, 120, "3A",
                  {hot(1, 4, "#e03c3c"), hot(2, 64, "#ff9b1a"), hot(3, 128, "#ffe13b"), hot(4, 192, "#39d353"),
                   hot(5, 256, "#2ec4f0"), hot(6, 320, "#7b61ff"), memory(4), memory(256)}),
            track("engine", "113", "Bloom", "Nils Hoffmann", "02_Nils Hoffmann-Bloom.mp3", 389, 120, "3A", {})));
        // As if Engine's pads were full: one memory cue stays off it, which
        // staging the track says.
        plans.back().cuesLeftOut = {memory(256)};
        plans.push_back(readyPlan(
            track("rekordbox", "14", "Loop In Loop", "Sven V\u00e4th", "09_Sven Vath-Loop In Loop.mp3", 468, 127,
                  "6A", {hot(1, 32, "#e03c3c"), hot(2, 180, "#ffe13b"), hot(3, 360, "#2ec4f0")}),
            track("engine", "114", "Loop In Loop", "Sven V\u00e4th", "09_Sven Vath-Loop In Loop.mp3", 468, 127,
                  "6A", {})));
        plans.push_back(readyPlan(
            track("onelibrary", "15", "Sisters", "Recondite", "21_Recondite-Sisters.mp3", 402, 123, "9A",
                  {hot(1, 12, "#e03c3c"), hot(2, 90, "#ff9b1a"), hot(3, 180, "#ffe13b"), hot(4, 270, "#39d353"),
                   hot(5, 350, "#2ec4f0"), memory(12)}),
            track("engine", "115", "Sisters", "Recondite", "21_Recondite-Sisters.mp3", 402, 123, "9A", {})));
        plans.push_back(readyPlan(
            track("rekordbox", "16", "Flaschenpost (Edit)", "Kollektiv Turmstrasse",
                  "33_Kollektiv Turmstrasse-Flaschenpost Edit.mp3", 245, 124, "8A",
                  {hot(1, 8, "#e03c3c"), hot(2, 120, "#ff9b1a")}),
            track("engine", "116", "Flaschenpost (Edit)", "Kollektiv Turmstrasse",
                  "33_Kollektiv Turmstrasse-Flaschenpost Edit.mp3", 245, 124, "8A", {})));
        // WHALESHARK2's "Buggy": one memory cue, which Engine holds as pad
        // 1 and as the cue point. The row must still say one memory cue.
        {
            Track buggy = track("rekordbox", "17", "Buggy", "Yotto, Lane 8", "08_Yotto, Lane 8-Buggy.mp3", 300, 123,
                                "Am", {memory(9.904)});
            Track onEngine = track("engine", "117", "Buggy", "Yotto, Lane 8", "08_Yotto, Lane 8-Buggy.mp3", 300,
                                   123, "Am", {});
            SyncPlan plan = readyPlan(buggy, onEngine);
            CuePoint pad = hot(1, 9.904, "");
            plan.cuesToApply = {pad, memory(9.904)};
            plans.push_back(std::move(plan));
        }

        sync->plansModel()->setAnalysis(std::move(plans), std::move(conflicts));
        return true;
    }

    // A whole library to sync: `count` tracks, one hot cue each.
    Q_INVOKABLE bool fillMany(QObject *controller, int count)
    {
        auto *sync = qobject_cast<seabass::gui::SyncController *>(controller);
        if (sync == nullptr) {
            return false;
        }
        std::vector<seabass::domain::SyncPlan> plans;
        for (int i = 0; i < count; ++i) {
            seabass::domain::SyncPlan plan;
            plan.kind = seabass::domain::SyncPlan::Kind::AOnly;
            plan.direction = seabass::domain::SyncPlan::Direction::ToB;
            plan.match.trackA.format = "rekordbox";
            plan.match.trackB.format = "engine";
            plan.match.trackA.sourceId = std::to_string(i + 1);
            plan.match.trackB.sourceId = std::to_string(100000 + i);
            plan.match.trackA.title = plan.match.trackB.title = "Track " + std::to_string(i + 1);
            seabass::domain::CuePoint cue;
            cue.kind = seabass::domain::CuePoint::Kind::Hot;
            cue.hotCueNumber = 1;
            cue.positionMs = 5000.0;
            plan.match.trackA.cues = plan.cuesToApply = {cue};
            plans.push_back(std::move(plan));
        }
        sync->plansModel()->setAnalysis(std::move(plans), {});
        return true;
    }

    // #516: a loop and a hot cue on one pad. A ready row whose Engine
    // loop goes onto another rekordbox pad (SyncPlan::padNote), a choice
    // between Engine's loop and the loop on pad 3 with its own buttons and
    // Keep Both, and the same choice with no free pad ("Keep the Pad 3
    // Loop"). The counted lines are set by the test
    // (setPadCountsForTesting). `withheld` adds a third choice whose
    // rekordbox answer is not offered (round 5).
    Q_INVOKABLE bool fillWithLoopPads(QObject *controller, bool withheld = false)
    {
        auto *sync = qobject_cast<seabass::gui::SyncController *>(controller);
        if (sync == nullptr) {
            return false;
        }
        using namespace seabass::domain;
        const auto hot = [](int pad, double seconds) {
            CuePoint cue;
            cue.kind = CuePoint::Kind::Hot;
            cue.hotCueNumber = pad;
            cue.positionMs = seconds * 1000.0;
            return cue;
        };
        const auto loop = [&hot](int pad, double from, double to) {
            CuePoint cue = hot(pad, from);
            cue.isLoop = true;
            cue.loopEndMs = to * 1000.0;
            return cue;
        };
        const auto track = [](const char *format, const char *id, const char *title, std::vector<CuePoint> cues) {
            Track t;
            t.format = format;
            t.sourceId = id;
            t.title = title;
            t.artist = "Seabass Test";
            t.filename = std::string(title) + ".mp3";
            t.filePath = std::string("/nonexistent/TESTSTICK/Contents/") + title + ".mp3";
            t.durationSeconds = 300.0;
            t.bpm = 128.0;
            t.cues = std::move(cues);
            return t;
        };

        SyncPlan moved;
        moved.kind = SyncPlan::Kind::Conflict;
        moved.direction = SyncPlan::Direction::ToA;
        moved.reason = SyncPlan::Reason::EngineOverEmptyPad;
        moved.match.trackA = track("rekordbox", "51", "Nachtfahrt", {hot(1, 1.0), hot(2, 1.5), hot(5, 9.0)});
        moved.match.trackB = track("engine", "151", "Nachtfahrt", {hot(1, 1.0), hot(2, 1.5), hot(5, 9.0), loop(1, 2.268, 2.721)});
        moved.cuesToApply = {hot(1, 1.0), hot(2, 1.5), loop(3, 2.268, 2.721), hot(5, 9.0)};
        moved.padNote = "Pad 1 loop goes onto pad 3 in rekordbox: pad 1 holds a hot cue there.";

        const auto loopChoice = [&](const char *id, const char *title, std::vector<CuePoint> rekordbox,
                                    std::vector<CuePoint> engine, bool freePad) {
            CrossSourceSyncConflict conflict;
            conflict.samePair = true;
            conflict.reason = SyncPlan::Reason::LoopOnOtherPad;
            conflict.reasonText = freePad
                ? "Engine DJ's loop 1 (0:20.000 to 0:22.000) and the loop on pad 3 in rekordbox (0:05.100 to 0:09."
                  "000) differ. They may be one loop that was changed, or two loops; pad 1 in rekordbox holds a ho"
                  "t cue, so Engine DJ's loop cannot go there"
                : "Engine DJ's loop 1 (0:20.000 to 0:22.000) and the loop on pad 3 in rekordbox (0:05.100 to 0:09."
                  "000) differ. They may be one loop that was changed, or two loops; pad 1 in rekordbox holds a ho"
                  "t cue, so Engine DJ's loop cannot go there, and every other pad holds a cue point, so keeping b"
                  "oth leaves Engine DJ's loop off rekordbox";
            conflict.sourceA = track("rekordbox", id, title, std::move(rekordbox));
            conflict.sourceB = track("engine", (std::string("1") + id).c_str(), title, std::move(engine));
            conflict.target = conflict.sourceA;
            conflict.cuesFromA = conflict.sourceA.cues;
            conflict.cuesFromB = conflict.sourceB.cues;
            conflict.labelA = "Replace Engine DJ's Loop 1";
            conflict.labelB = "Replace the Loop on Pad 3";
            conflict.keepBothLabel = freePad ? "Keep Both" : "Keep the Pad 3 Loop";
            conflict.keepBothDirection = SyncPlan::Direction::ToB;
            conflict.cuesKeepBoth = conflict.sourceB.cues;
            return conflict;
        };
        std::vector<CuePoint> full;
        for (int pad = 1; pad <= 8; ++pad) {
            full.push_back(hot(pad, pad * 30.0));
        }
        std::vector<CuePoint> fullAndLoop = full;
        fullAndLoop.push_back(loop(1, 20.0, 22.0));
        std::vector<CuePoint> fullAndPad3Loop = full;
        fullAndPad3Loop.push_back(loop(3, 5.1, 9.0));
        std::vector<CrossSourceSyncConflict> conflicts;
        conflicts.push_back(loopChoice("52", "Sisters", {hot(1, 1.0), loop(3, 5.1, 9.0)},
                                       {hot(1, 1.0), loop(1, 20.0, 22.0)}, true));
        conflicts.push_back(loopChoice("53", "Bloom", fullAndPad3Loop, fullAndLoop, false));
        if (withheld) {
            // Round 4 of the review, N4: the same choice with rekordbox's
            // answer taken away by the last check.
            CrossSourceSyncConflict one = loopChoice("54", "Halbe Wahl", {hot(1, 1.0), loop(3, 5.1, 9.0)},
                                                     {hot(1, 1.0), loop(1, 20.0, 22.0)}, true);
            one.offersA = false;
            one.cuesFromA.clear();
            one.reasonText += ". rekordbox's cues are not offered here: Engine DJ's loop 1 would move to pad 3. To use "
                              "them, delete or move that loop in Browse Library, then Sync again.";
            conflicts.push_back(std::move(one));
        }
        sync->plansModel()->setAnalysis({moved}, std::move(conflicts));
        return true;
    }

    // #516 round 3: the planner's own words, for the texts that round
    // changed. Choices (Engine's loop compared with rekordbox's pad 3 loop
    // beside another difference; no pad free for the loop beside Engine's
    // hot cue; a question whose Engine answer moves a loop), one ready row
    // whose rekordbox pad 1 is empty, and since round 5: one loop on two
    // rekordbox pads and on two Engine pads (held out), and two questions
    // whose rekordbox answer is not offered (a loop twice; a loop lost
    // with no pad free).
    Q_INVOKABLE bool fillWithLoopTexts(QObject *controller)
    {
        auto *sync = qobject_cast<seabass::gui::SyncController *>(controller);
        if (sync == nullptr) {
            return false;
        }
        using namespace seabass::domain;
        const auto hot = [](int pad, double seconds) {
            CuePoint cue;
            cue.kind = CuePoint::Kind::Hot;
            cue.hotCueNumber = pad;
            cue.positionMs = seconds * 1000.0;
            return cue;
        };
        const auto loop = [&hot](int pad, double from, double to) {
            CuePoint cue = hot(pad, from);
            cue.isLoop = true;
            cue.loopEndMs = to * 1000.0;
            return cue;
        };
        const auto track = [](const char *format, const std::string &id, const std::string &title,
                              std::vector<CuePoint> cues) {
            Track t;
            t.format = format;
            t.sourceId = id;
            t.title = title;
            t.artist = "Seabass Test";
            t.filename = title + ".mp3";
            t.filePath = "/nonexistent/TESTSTICK/Contents/" + title + ".mp3";
            t.durationSeconds = 300.0;
            t.bpm = 128.0;
            t.cues = std::move(cues);
            return t;
        };
        std::vector<CuePoint> full;
        for (int pad = 2; pad <= 8; ++pad) {
            full.push_back(hot(pad, pad * 30.0));
        }
        std::vector<CuePoint> rekordboxFull = full;
        rekordboxFull.push_back(loop(1, 2.268, 2.721));
        std::vector<CuePoint> engineFull = full;
        engineFull.push_back(hot(1, 1.0));
        engineFull.push_back(loop(1, 2.268, 2.721));
        std::vector<CuePoint> noRoomRekordbox{loop(1, 120.0, 122.0)};
        std::vector<CuePoint> noRoomEngine{hot(1, 10.0), loop(1, 150.0, 152.0), loop(2, 120.0, 122.0)};
        for (int pad = 3; pad <= 8; ++pad) {
            noRoomRekordbox.push_back(hot(pad, pad * 10.0));
            noRoomEngine.push_back(hot(pad, pad * 10.0));
        }
        struct Shape
        {
            std::string title;
            std::vector<CuePoint> rekordbox;
            std::vector<CuePoint> engine;
        };
        const std::vector<Shape> shapes{
            {"Zwei Schleifen", {hot(1, 1.0), loop(3, 2.268, 2.721), loop(6, 2.268, 2.721), hot(2, 60.0)},
             {hot(1, 1.0), loop(1, 2.268, 2.721), hot(2, 61.0)}},
            {"Verglichen", {hot(1, 1.0), loop(3, 5.1, 9.0), hot(2, 60.0)},
             {hot(1, 1.0), loop(1, 20.0, 22.0), hot(2, 61.0)}},
            {"Kein Platz", rekordboxFull, engineFull},
            {"Verschoben", {loop(1, 120.0, 122.0)}, {hot(1, 10.0), loop(1, 150.0, 152.0)}},
            {"Leeres Pad", {hot(2, 5.0)}, {hot(1, 1.0), loop(1, 2.268, 2.721), hot(2, 5.0)}},
            // Round 5: an answer not offered says why (a loop twice; a
            // loop lost with no pad free), and one loop on two Engine pads
            // is held out before planning.
            {"Doppelt", {hot(1, 0.4), loop(2, 120.0, 122.0)}, {loop(1, 120.0, 122.0)}},
            {"Kein Platz frei", noRoomRekordbox, noRoomEngine},
            {"Zweimal auf Engine", {loop(2, 120.0, 122.0), hot(5, 200.0)},
             {hot(1, 10.0), loop(1, 120.0, 122.0), loop(4, 120.0, 122.0)}},
            // #516 round 6: loops of half and a quarter beat from one start.
            {"Zu nah", {hot(1, 10.0), loop(5, 150.0, 152.0), hot(2, 60.0)},
             {hot(1, 10.0), loop(2, 120.0, 120.234375), loop(3, 120.0, 120.1171875)}},
        };
        std::vector<SyncPlan> plans;
        int id = 61;
        for (const Shape &shape : shapes) {
            plans.push_back(SyncPlanner::plan(SyncMatch{track("rekordbox", std::to_string(id), shape.title, shape.rekordbox),
                                                        track("engine", std::to_string(100 + id), shape.title, shape.engine)},
                                              {}, {}));
            ++id;
        }
        std::vector<CrossSourceSyncConflict> conflicts =
            CrossSourceConflictDetector::takeHotCueChoices(plans, [](const std::string &path) { return path; });
        sync->plansModel()->setAnalysis(std::move(plans), std::move(conflicts));
        return true;
    }

    // #234: fill() plus `count` ready plans whose reason is
    // StartCueOverEngine, the way SyncPlanner gives them for a 0:00 hot cue
    // on a pad where Engine holds a real one: the page's inline note above
    // the list counts them through the controller.
    Q_INVOKABLE bool fillWithStartCuesOverEngine(QObject *controller, int count)
    {
        auto *sync = qobject_cast<seabass::gui::SyncController *>(controller);
        if (sync == nullptr || count < 0) {
            return false;
        }
        if (!fill(controller)) {
            return false;
        }
        using namespace seabass::domain;
        for (int i = 0; i < count; ++i) {
            const std::string id = std::to_string(900 + i);
            const auto hot = [](int pad, double seconds) {
                CuePoint cue;
                cue.kind = CuePoint::Kind::Hot;
                cue.hotCueNumber = pad;
                cue.positionMs = seconds * 1000.0;
                return cue;
            };
            const auto track = [](const char *format, const std::string &id, const char *title,
                                  std::vector<CuePoint> cues) {
                Track t;
                t.format = format;
                t.sourceId = id;
                t.title = title;
                t.artist = "Seabass Test";
                t.filename = std::string(title) + ".mp3";
                t.filePath = std::string("/nonexistent/TESTSTICK/Contents/") + title + ".mp3";
                t.durationSeconds = 300.0;
                t.bpm = 124.0;
                t.cues = std::move(cues);
                return t;
            };
            SyncPlan plan;
            plan.kind = SyncPlan::Kind::Conflict;
            plan.direction = SyncPlan::Direction::ToB;
            plan.reason = SyncPlan::Reason::StartCueOverEngine;
            plan.reasonText =
                "rekordbox's export put a cue at 0:00 on pad 3 over the cue Engine has at 1:07.751; Engine's goes "
                "back";
            const std::string title = "Start Cue " + id;
            plan.match.trackA = track("engine", "e" + id, title.c_str(), {hot(1, 10.0), hot(3, 67.751)});
            plan.match.trackB = track("rekordbox", "r" + id, title.c_str(), {hot(1, 10.0), hot(3, 0.0)});
            plan.cuesToApply = plan.match.trackA.cues;
            sync->plansModel()->addPlan(std::move(plan));
        }
        return true;
    }
};

// Fills Restore Metadata's own controller without a stick or a store,
// through the one door a finished scan uses (applyScanResult), so
// tst_MetadataRestorePage.qml can drive the stick and playlist pickers,
// open rows, and photograph them.
//
// fill() is a handful of hand-made proposals from two sticks that share
// the label NO NAME and one called RV2, in three playlists: enough to
// show that the pickers narrow by stick identity and by playlist.
//
// prepareFromLibrary() + applyPrepared() is the real-scale case: every
// track of a stick-shaped copy of tests/fixtures/anonymized_library, as
// the store would offer them back to a stick that lost its cues. Split in
// two so a test can time the list opening without timing the catalog
// read in front of it.
class MetadataRestoreFixture : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;

    ~MetadataRestoreFixture() override
    {
        std::error_code ec;
        if (!m_root.empty()) {
            std::filesystem::remove_all(m_root, ec);
        }
    }

    Q_INVOKABLE bool fill(QObject *controller) { return fillWith(controller, false, false); }

    // fill(), plus a sixth proposal from a stick the store recorded
    // neither an id nor a label for.
    Q_INVOKABLE bool fillWithAnUnnamedStick(QObject *controller) { return fillWith(controller, true, false); }

    // fill(), with Rej (the second NO NAME) and Sisters (RV2) each a
    // conflict the stick's own cues won: offered for their rating, their
    // cues left alone.
    Q_INVOKABLE bool fillWithConflictsLeftAlone(QObject *controller) { return fillWith(controller, false, true); }

    // fill(), plus two rows from backups taken before the store recorded
    // a stick's id: one labelled RV2, which only one recorded stick is
    // called, and one labelled NO NAME, which two are.
    Q_INVOKABLE bool fillWithUnstampedRows(QObject *controller) { return fillWith(controller, false, false, true); }

    // fill(), with the first track's pad 1 elsewhere in Engine.
    Q_INVOKABLE bool fillWithAPadQuestion(QObject *controller) { return fillWith(controller, false, false, false, true); }

    // fill(), where the first track has a pad 1 elsewhere, 2 stars and a
    // comment of its own, and the second is offered only a rating over its 3
    // stars.
    Q_INVOKABLE bool fillWithReplacedValues(QObject *controller) { return fillWith(controller, false, false, false, false, true); }

    bool fillWith(QObject *controller, bool unnamedStick, bool conflictsLeftAlone, bool unstampedRows = false,
                  bool padQuestion = false, bool replacedValues = false)
    {
        auto *restore = qobject_cast<seabass::gui::MetadataRestoreController *>(controller);
        if (restore == nullptr) {
            return false;
        }
        using namespace seabass::domain;
        const auto hot = [](int pad, double seconds, const char *color) {
            CuePoint cue;
            cue.kind = CuePoint::Kind::Hot;
            cue.hotCueNumber = pad;
            cue.positionMs = seconds * 1000.0;
            cue.color = color;
            return cue;
        };
        int nextId = 500;
        const auto proposal = [&nextId](const char *title, const char *artist, double seconds, const char *libraryId,
                                        const char *label, std::vector<std::string> playlists,
                                        std::vector<CuePoint> cues) {
            MetadataRestoreProposal p;
            p.stickTrack.format = "rekordbox";
            p.stickTrack.sourceId = std::to_string(nextId);
            p.stickTrack.title = title;
            p.stickTrack.artist = artist;
            p.stickTrack.filename = std::string(title) + ".mp3";
            p.stickTrack.filePath = std::string("/nonexistent/TESTSTICK/Contents/") + title + ".mp3";
            p.stickTrack.durationSeconds = seconds;
            CatalogRowRef row;
            row.format = "rekordbox";
            row.sourceId = std::to_string(nextId++);
            p.stickTrack.catalogRows.push_back(row);
            p.storedId = std::to_string(nextId);
            p.storedFrom = label;
            p.storedFromLibraryId = libraryId;
            p.storedPlaylists = std::move(playlists);
            p.cues = std::move(cues);
            p.cuesOffered = true;
            p.cuesFillAGap = true;
            return p;
        };
        seabass::gui::MetadataRestoreTaskResult result;
        result.libraryPath = QStringLiteral("/nonexistent/TESTSTICK/PIONEER");
        result.proposals.push_back(proposal("Flaschenpost", "Kollektiv Turmstrasse", 432, "uuid-one", "NO NAME",
                                            {"Warm Up"},
                                            {hot(1, 8, "#e03c3c"), hot(2, 120, "#ff9b1a"), hot(3, 200, "#ffe13b")}));
        result.proposals.push_back(proposal("Diary of a Lost Girl", "Roman Fl\u00fcgel", 418, "uuid-one", "NO NAME",
                                            {"Warm Up", "Closing"}, {hot(1, 16, "#e03c3c"), hot(2, 290, "#2ec4f0")}));
        result.proposals.push_back(proposal("Rej", "\u00c2me", 521, "uuid-two", "NO NAME", {"Peak Time"},
                                            {hot(1, 20, "#e03c3c"), hot(2, 150, "#ff9b1a"), hot(4, 430, "#2ec4f0")}));
        result.proposals.push_back(proposal("Bloom", "Nils Hoffmann", 389, "uuid-rv2", "RV2", {"Warm Up"},
                                            {hot(1, 4, "#e03c3c"), hot(2, 64, "#ff9b1a"), hot(3, 128, "#ffe13b"),
                                             hot(4, 192, "#39d353")}));
        result.proposals.push_back(proposal("Sisters", "Recondite", 402, "uuid-rv2", "RV2", {"Closing"},
                                            {hot(1, 12, "#e03c3c")}));
        if (conflictsLeftAlone) {
            for (const std::size_t index : {std::size_t{2}, std::size_t{4}}) {
                auto &p = result.proposals[index];
                p.cuesConflict = true;
                p.cuesOffered = false;
                p.cuesFillAGap = false;
                p.ratingOffered = true;
                p.rating = 4;
            }
        }
        if (padQuestion) {
            CatalogRowRef engine;
            engine.format = "engine";
            engine.sourceId = "900";
            result.proposals[0].stickTrack.catalogRows.push_back(engine);
            result.proposals[0].engineCues = {hot(1, 90, "")};
        }
        if (replacedValues) {
            const auto rate = [](MetadataRestoreProposal &p, int now) {
                p.ratingOffered = p.ratingConflict = true;
                p.rating = 5;
                p.stickTrack.rating = p.stickTrack.catalogRows[0].annotation.rating = now;
            };
            auto &all = result.proposals[0];
            rate(all, 2);
            all.stickTrack.catalogRows[0].format = "onelibrary";
            all.stickTrack.cues = all.stickTrack.catalogRows[0].cues = {hot(1, 60, "#e03c3c")};
            all.cuesToleranceMs = 60.0;
            all.storedAt = 2000;
            all.stickModifiedAt = 1000;
            all.cuesConflict = true;
            all.cuesFillAGap = false;
            all.commentOffered = all.commentConflict = true;
            all.comment = "from the backup";
            all.stickTrack.comment = all.stickTrack.catalogRows[0].annotation.comment = "drop at 1:04";
            auto &rated = result.proposals[1];
            rate(rated, 3);
            rated.cues.clear();
            rated.cuesOffered = rated.cuesFillAGap = false;
        }
        if (unnamedStick) {
            result.proposals.push_back(proposal("Nameless", "Nobody", 300, "", "", {"Warm Up"},
                                                {hot(1, 10, "#e03c3c")}));
        }
        if (unstampedRows) {
            result.proposals.push_back(proposal("Older RV2 Row", "Somebody", 300, "", "RV2", {"Closing"},
                                                {hot(1, 10, "#e03c3c")}));
            result.proposals.push_back(proposal("Older NO NAME Row", "Somebody", 300, "", "NO NAME", {"Closing"},
                                                {hot(1, 10, "#e03c3c")}));
        }
        result.recordedIdsByLabel = {{"NO NAME", {"uuid-one", "uuid-two"}}, {"RV2", {"uuid-rv2"}}};
        result.stickTrackCount = static_cast<int>(result.proposals.size());
        result.storedTrackCount = static_cast<int>(result.proposals.size());
        restore->applyScanResult(std::move(result));
        return true;
    }

    // Marks the proposal at `index` staged without an edit session, the
    // way a real stage leaves it, so a test can watch a scope change take
    // it off again. The change id names nothing a session holds.
    Q_INVOKABLE void markStaged(QObject *controller, int index)
    {
        auto *restore = qobject_cast<seabass::gui::MetadataRestoreController *>(controller);
        if (restore == nullptr) {
            return;
        }
        restore->proposals()->setStagedChanges(index, {QStringLiteral("fixture:%1").arg(index)});
        emit restore->analysisChanged();
    }

    // What choosing beat grids and waveforms finds (#149): the first
    // proposal has another grid on the stick, the second's cannot go back,
    // and one more track has nothing but its beat grid to offer, one
    // Seabass made.
    Q_INVOKABLE bool offerAnalyses(QObject *controller)
    {
        auto *restore = qobject_cast<seabass::gui::MetadataRestoreController *>(controller);
        if (restore == nullptr || restore->proposals()->totalCount() < 2) {
            return false;
        }
        using Kind = seabass::domain::RestoreAnalysisOffer::Kind;
        seabass::gui::MetadataRestoreAnalysisResult result;
        result.proposals = {restore->proposals()->proposals()[0], restore->proposals()->proposals()[1],
                            restore->proposals()->proposals()[0]};
        result.proposals[0].analysis.kind = Kind::Replaces;
        result.proposals[1].analysis.kind = Kind::Refused;
        result.proposals[1].analysis.refusal = "its audio file is not on the stick";
        auto &alone = result.proposals[2];
        alone.storedId = "9000";
        alone.stickTrack.title = "Only A Grid";
        alone.stickTrack.filePath = "/nonexistent/TESTSTICK/Contents/Only A Grid.mp3";
        alone.analysis.kind = Kind::Replaces;
        alone.analysis.seabassGrid = true;
        result.sticks = {{"uuid-rv2", "RV2", "2026-12-07T08:00:00Z"}, {"uuid-old", "RV2", "2026-11-01T08:00:00Z"}};
        restore->applyAnalysisResult(std::move(result));
        return true;
    }

    // The planner's finding for the offer of list row `row` (#453):
    // "OffTheBeat" with `count` cue points off the beat, or "CannotTell". A
    // row with no offer gets one that replaces; a refused one is refused.
    Q_INVOKABLE bool setGridOverCues(QObject *controller, int row, const QString &finding, int count)
    {
        return setGridOverCuesWithCues(controller, row, finding, count, finding, count);
    }
    // The same, with the finding against the cue points the same save
    // restores apart (S1 of #453): "GoesIn" there means the restored cues
    // sit on the backup's grid.
    Q_INVOKABLE bool setGridOverCuesWithCues(QObject *controller, int row, const QString &finding, int count,
                                             const QString &withCues, int withCuesCount)
    {
        auto *restore = qobject_cast<seabass::gui::MetadataRestoreController *>(controller);
        if (restore == nullptr) {
            return false;
        }
        const int index = restore->proposals()->sourceIndexOfRow(row);
        if (index < 0) {
            return false;
        }
        using OverCues = seabass::domain::RestoreAnalysisOffer::OverCues;
        seabass::gui::MetadataRestoreAnalysisResult result;
        result.proposals = restore->proposals()->proposals();
        auto &offer = result.proposals[static_cast<std::size_t>(index)].analysis;
        if (offer.kind == seabass::domain::RestoreAnalysisOffer::Kind::Refused
            || (finding != QLatin1String("OffTheBeat") && finding != QLatin1String("CannotTell"))) {
            return false;
        }
        // A row offerAnalyses() gave nothing gets a grid that replaces.
        if (!offer.offered()) {
            offer.kind = seabass::domain::RestoreAnalysisOffer::Kind::Replaces;
        }
        // What staging it needs (the change is made, never applied): where
        // the file is on the stick, and one library's record to put back.
        const auto &file = result.proposals[static_cast<std::size_t>(index)].stickTrack.filePath;
        const auto contents = file.find("/Contents/");
        if (contents == std::string::npos) {
            return false;
        }
        offer.stickPath = file.substr(contents);
        if (offer.parts.empty()) {
            offer.parts.push_back({"rekordbox", 1, "fixture", "/PIONEER/USBANLZ/P000/00000001/ANLZ0000.DAT", true});
        }
        offer.gridOverCues = finding == QLatin1String("OffTheBeat") ? OverCues::OffTheBeat : OverCues::CannotTell;
        offer.cuesOffBeat = count;
        offer.gridOverCuesWithCues = withCues == QLatin1String("OffTheBeat") ? OverCues::OffTheBeat
                                     : withCues == QLatin1String("CannotTell") ? OverCues::CannotTell
                                                                               : OverCues::GoesIn;
        offer.cuesOffBeatWithCues = withCuesCount;
        result.sticks = {{"uuid-rv2", "RV2", "2026-12-07T08:00:00Z"}, {"uuid-old", "RV2", "2026-11-01T08:00:00Z"}};
        restore->applyAnalysisResult(std::move(result));
        return true;
    }
    // What the save is told of "Restore the grid anyway" for list row
    // `row` (#453): {staged, answered, upTo}; staged false where the row's
    // grid is not staged.
    Q_INVOKABLE QVariantMap stagedAnyway(QObject *controller, int row)
    {
        auto *restore = qobject_cast<seabass::gui::MetadataRestoreController *>(controller);
        QVariantMap out{{QStringLiteral("staged"), false}};
        if (restore == nullptr) {
            return out;
        }
        const int index = restore->proposals()->sourceIndexOfRow(row);
        if (index < 0) {
            return out;
        }
        for (const QString &id : restore->proposals()->stagedChanges(index)) {
            if (!seabass::gui::RestoreProposalListModel::isAnalysisChange(id)) {
                continue;
            }
            const auto change = std::dynamic_pointer_cast<seabass::gui::RestoreBackedUpAnalysisChange>(
                restore->stagedChangeForTesting(id));
            if (change) {
                out[QStringLiteral("staged")] = true;
                out[QStringLiteral("answered")] = change->gridOverCuesAnswered();
                out[QStringLiteral("upTo")] = change->gridOverCuesUpTo();
            }
        }
        return out;
    }
    // Grids measured again after a pad answer (S1 of #453) find `finding`
    // ("GoesIn", "OffTheBeat", "CannotTell") with `count` under the cue
    // points the save leaves, in place of the stick and the backup.
    Q_INVOKABLE bool measureGridsAgainAs(QObject *controller, const QString &finding, int count)
    {
        auto *restore = qobject_cast<seabass::gui::MetadataRestoreController *>(controller);
        if (restore == nullptr) {
            return false;
        }
        using OverCues = seabass::domain::RestoreAnalysisOffer::OverCues;
        const OverCues over = finding == QLatin1String("OffTheBeat")   ? OverCues::OffTheBeat
                              : finding == QLatin1String("CannotTell") ? OverCues::CannotTell
                                                                       : OverCues::GoesIn;
        restore->setGridMeasurerForTesting([over, count](std::vector<seabass::domain::MetadataRestoreProposal> proposals,
                                                         seabass::application::CancellationToken) {
            seabass::gui::MetadataRestoreGridMeasure measured;
            for (const auto &proposal : proposals) {
                measured.rows.push_back({proposal.storedId, proposal.stickTrack.filePath, proposal.answer, over, count});
            }
            return measured;
        });
        return true;
    }
    Q_INVOKABLE bool measuringGridsAgain(QObject *controller)
    {
        auto *restore = qobject_cast<seabass::gui::MetadataRestoreController *>(controller);
        return restore != nullptr && restore->measuringGridsAgain();
    }

    // The second track: only rekordbox lists it, and its .EXT is gone.
    Q_INVOKABLE bool loseACueFile(QObject *controller)
    {
        auto *restore = qobject_cast<seabass::gui::MetadataRestoreController *>(controller);
        if (restore == nullptr || restore->proposals()->totalCount() < 2) {
            return false;
        }
        seabass::gui::MetadataRestoreTaskResult result;
        result.proposals = restore->proposals()->proposals();
        result.stickTrackCount = result.storedTrackCount = static_cast<int>(result.proposals.size());
        auto &lost = result.proposals[1];
        seabass::domain::CatalogRowRef row;
        row.format = "rekordbox";
        row.sourceId = "9001";
        lost.stickTrack.catalogRows = {row};
        lost.cueFileGone = {"rekordbox:9001"};
        lost.ratingOffered = lost.commentOffered = false;
        lost.cuesOffered = true;
        restore->applyScanResult(std::move(result));
        return true;
    }

    // The proposal count, or -1 when the copy or the read failed.
    Q_INVOKABLE int prepareFromLibrary(const QString &fixtureRoot)
    {
        namespace fs = std::filesystem;
        using namespace seabass;
        std::error_code ec;
        m_root = testing::scratchRoot()
            / ("seabass_qml_metadata_restore_" + std::to_string(QCoreApplication::applicationPid()));
        fs::remove_all(m_root, ec);
        const fs::path stick = m_root / "FIXTURE";
        const fs::path from = gui::pathFromQString(fixtureRoot);
        fs::create_directories(stick, ec);
        // A copy, never the fixture itself: nothing here writes, but the
        // readers are handed a stick, and a stick is somewhere a later
        // change could decide to put a lock file.
        seabass::testing::copyPioneerFixture(from / "rekordbox", stick / "PIONEER", ec);
        if (ec) {
            return -1;
        }
        fs::copy(from / "engine", stick / "Engine Library", fs::copy_options::recursive, ec);
        if (ec) {
            return -1;
        }
        testing::giveRowsASampleRate(stick / "Engine Library", true);  // as stickCopyWithSampleRates()
        const std::string pioneer = pathToUtf8(stick / "PIONEER");
        const auto read = gui::readAllStickCatalogs(pioneer, application::NullProgressReporter::instance(),
                                                     application::CancellationToken::none());
        std::vector<domain::Track> rows;
        for (const auto *catalog : {&read.catalogs.rekordbox, &read.catalogs.oneLibrary, &read.catalogs.engine}) {
            if (*catalog) {
                rows.insert(rows.end(), (*catalog)->begin(), (*catalog)->end());
            }
        }
        std::vector<domain::Track> stickTracks = application::collapseCatalogRows(rows);
        // The store's side: every track as it was, cues and all, with at
        // least one cue so a track the stick holds without cues has
        // something to offer back, which is the case this page exists for.
        // The stick's side stays as the copy really is: a save reads each
        // track again and leaves alone one whose cues are not what the
        // page read (#424), so a stick side that says "no cues" over a
        // copy that has them would be a track changed on the stick.
        std::vector<domain::Track> stored;
        stored.reserve(stickTracks.size());
        for (std::size_t i = 0; i < stickTracks.size(); ++i) {
            domain::Track copy = stickTracks[i];
            copy.format = "metadata-store";
            copy.sourceId = std::to_string(i + 1);
            copy.filePath.clear();
            copy.catalogRows.clear();
            // The fixture ships without its cover images; a path to one
            // would only fill the log with failed image loads.
            copy.artworkPath.clear();
            copy.metadataModifiedAt = 1'800'000'000;
            if (copy.cues.empty()) {
                domain::CuePoint cue;
                cue.kind = domain::CuePoint::Kind::Hot;
                cue.hotCueNumber = 1;
                cue.positionMs = 30'000.0;
                copy.cues.push_back(cue);
            }
            stored.push_back(std::move(copy));
        }
        m_prepared = gui::MetadataRestoreTaskResult();
        m_prepared.proposals = domain::planMetadataRestore(stickTracks, stored, 1'700'000'000);
        for (std::size_t i = 0; i < m_prepared.proposals.size(); ++i) {
            m_prepared.proposals[i].storedFrom = i % 2 == 0 ? "RV2" : "A4";
            m_prepared.proposals[i].storedFromLibraryId = i % 2 == 0 ? "uuid-rv2" : "uuid-a4";
        }
        m_prepared.recordedIdsByLabel = {{"RV2", {"uuid-rv2"}}, {"A4", {"uuid-a4"}}};
        m_prepared.libraryPath = QString::fromStdString(pioneer);
        m_prepared.stickTrackCount = static_cast<int>(stickTracks.size());
        m_preparedStickTracks = m_prepared.stickTrackCount;
        m_prepared.storedTrackCount = static_cast<int>(stored.size());
        return static_cast<int>(m_prepared.proposals.size());
    }

    // How many tracks the stick side of the last prepare had, after the
    // catalogs were folded into files.
    Q_INVOKABLE int preparedStickTrackCount() const { return m_preparedStickTracks; }

    // Metadata Backup's list (`model`, its proposalList's) with one track
    // whose rating fills a blank, one, without cues, whose rating and
    // comment go over another stick's in the backup, and one whose rating
    // goes over its own (#460).
    Q_INVOKABLE bool fillBackupList(QObject *model)
    {
        auto *list = qobject_cast<seabass::gui::BackupProposalListModel *>(model);
        if (list == nullptr) {
            return false;
        }
        const auto offered = [](const char *title) {
            seabass::domain::MetadataBackupProposal p;
            p.stickTrack.title = title;
            p.stickTrack.artist = "Kalte Nacht";
            p.stickTrack.filePath = std::string("/Contents/") + title + ".mp3";
            p.stickTrack.durationSeconds = 361.0;
            p.stickTrack.rating = 3;
            p.storedId = title;
            p.ratingOffered = true;
            return p;
        };
        auto fills = offered("Fills");
        seabass::domain::CuePoint cue;
        cue.kind = seabass::domain::CuePoint::Kind::Hot;
        cue.hotCueNumber = 1;
        cue.positionMs = 1000.0;
        fills.stickTrack.cues = {cue};
        auto replaces = offered("Replaces");
        replaces.ratingConflict = replaces.commentOffered = replaces.commentConflict = true;
        replaces.stickTrack.comment = "opener";
        replaces.replaced.rating = 4;
        replaces.replaced.comment = "peak time";
        replaces.replaced.conflict = true;
        auto updates = offered("Updates");
        updates.ratingConflict = true;
        updates.replaced.rating = 5;
        list->setProposals({fills, replaces, updates});
        return true;
    }

    // The stick-shaped copy prepareFromLibrary() made, for a page that
    // scans a stick itself (Metadata Backup). Empty before it ran.
    Q_INVOKABLE QString stickRoot() const
    {
        return m_root.empty() ? QString() : seabass::gui::pathToQString(m_root / "FIXTURE");
    }

    Q_INVOKABLE bool applyPrepared(QObject *controller)
    {
        auto *restore = qobject_cast<seabass::gui::MetadataRestoreController *>(controller);
        if (restore == nullptr) {
            return false;
        }
        restore->applyScanResult(std::move(m_prepared));
        m_prepared = {};
        return true;
    }

private:
    std::filesystem::path m_root;
    seabass::gui::MetadataRestoreTaskResult m_prepared;
    int m_preparedStickTracks = 0;
};

#if SEABASS_HAVE_QUICK_PRIVATE
// Reads a ListView's own bookkeeping of the delegates it holds without
// having asked for them (QQuickItemViewPrivate::unrequestedItems). Both
// Browse crashes of 2026-10-17 (02:12 and 16:57) read y() of an entry there
// whose delegate was gone; this says whether such an entry exists, without
// touching it: each delegate the view's model makes is watched through a
// QPointer from the moment it is initialised.
class ItemViewFixture : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool available READ available CONSTANT)
public:
    using QObject::QObject;
    bool available() const { return true; }

    Q_INVOKABLE bool watch(QQuickItem *view)
    {
        auto *itemView = qobject_cast<QQuickItemView *>(view);
        if (!itemView) {
            return false;
        }
        QQmlInstanceModel *model = QQuickItemViewPrivate::get(itemView)->model;
        if (!model) {
            return false;
        }
        connect(model, &QQmlInstanceModel::initItem, this, [this](int, QObject *object) {
            if (auto *item = qobject_cast<QQuickItem *>(object)) {
                m_made.insert(item, QPointer<QQuickItem>(item));
            }
        });
        connect(model, &QQmlInstanceModel::createdItem, this, [this](int, QObject *object) {
            if (auto *item = qobject_cast<QQuickItem *>(object)) {
                m_made.insert(item, QPointer<QQuickItem>(item));
            }
        });
        // A Menu's list holds its MenuItems through an ObjectModel, which
        // makes nothing: its children are watched as they are put in.
        if (auto *objects = qobject_cast<QQmlObjectModel *>(model)) {
            const auto watchChildren = [this, objects]() {
                for (int i = 0; i < objects->count(); ++i) {
                    if (auto *item = qobject_cast<QQuickItem *>(objects->get(i))) {
                        m_made.insert(item, QPointer<QQuickItem>(item));
                    }
                }
            };
            watchChildren();
            connect(objects, &QQmlObjectModel::childrenChanged, this, watchChildren);
        }
        return true;
    }
    Q_INVOKABLE int unrequestedCount(QQuickItem *view) const
    {
        auto *itemView = qobject_cast<QQuickItemView *>(view);
        return itemView ? static_cast<int>(QQuickItemViewPrivate::get(itemView)->unrequestedItems.size()) : -1;
    }
    // Entries whose delegate has been destroyed and that still carry a row
    // (an index of 0 or more): the next refill calls y() on each of them.
    Q_INVOKABLE int deadUnrequested(QQuickItem *view) const
    {
        auto *itemView = qobject_cast<QQuickItemView *>(view);
        if (!itemView) {
            return -1;
        }
        int dead = 0;
        const auto &unrequested = QQuickItemViewPrivate::get(itemView)->unrequestedItems;
        for (auto it = unrequested.cbegin(); it != unrequested.cend(); ++it) {
            const auto made = m_made.constFind(it.key());
            if (made != m_made.cend() && made->isNull() && it.value() >= 0) {
                ++dead;
            }
        }
        return dead;
    }

private:
    QHash<QQuickItem *, QPointer<QQuickItem>> m_made;
};
#endif

// Real backup records on a stick copy, for the pages that read them: the
// Free Up Space page's old backups, Library Statistics' slice.
// Made by FilesystemBackupStore itself, so they are what a save leaves.
class BackupFixture : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;

    // Makes automaticCount automatic records, then userCount user-requested
    // ones, each a backup of one small file on the stick. Answers
    // {automatic: [ids], user: [ids]}, each newest first.
    Q_INVOKABLE QVariantMap plantRecords(const QString &stickRoot, int automaticCount, int userCount)
    {
        namespace fs = std::filesystem;
        using seabass::application::BackupOrigin;
        const fs::path root = seabass::pathFromUtf8(stickRoot.toStdString());
        const fs::path file = root / "backup-fixture.dat";
        {
            std::ofstream out(file, std::ios::binary);
            out << std::string(4096, 'b');
        }
        seabass::infrastructure::backup::FilesystemBackupStore store(
            seabass::pathToUtf8(root / "Seabass" / "backups"));
        QStringList automatic;
        QStringList user;
        for (int i = 0; i < automaticCount; ++i) {
            automatic << QString::fromStdString(store.backup({seabass::pathToUtf8(file)}, "sync").id);
        }
        for (int i = 0; i < userCount; ++i) {
            user << QString::fromStdString(
                store.backup({seabass::pathToUtf8(file)}, "fixture-mine", BackupOrigin::UserRequested).id);
        }
        // Ids sort by when they were made, so newest first is descending.
        std::sort(automatic.begin(), automatic.end(), std::greater<QString>());
        std::sort(user.begin(), user.end(), std::greater<QString>());
        return QVariantMap{{QStringLiteral("automatic"), automatic}, {QStringLiteral("user"), user}};
    }

    // The note an interrupted save leaves, naming these records.
    Q_INVOKABLE bool noteInProgress(const QString &stickRoot, const QStringList &ids)
    {
        std::vector<std::string> list;
        for (const QString &id : ids) {
            list.push_back(id.toStdString());
        }
        const auto dir = seabass::pathFromUtf8(stickRoot.toStdString()) / "Seabass" / "backups";
        return seabass::infrastructure::backup::noteSaveInProgress(seabass::pathToUtf8(dir), list);
    }

    // An entry in the stick's pending-deletions manifest, as a cleanup of
    // `format` leaves one: a file under stickRoot it orphaned. The file is
    // made so the page has a size to show.
    Q_INVOKABLE bool orphanFile(const QString &stickRoot, const QString &format, const QString &relativePath,
                                const QString &title, const QString &artist)
    {
        namespace fs = std::filesystem;
        const fs::path root = seabass::pathFromUtf8(stickRoot.toStdString());
        const fs::path file = root / seabass::pathFromUtf8(relativePath.toStdString());
        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
        {
            std::ofstream out(file, std::ios::binary);
            out << std::string(2048, 'o');
        }
        seabass::infrastructure::cleanup::PendingDeletionManifest manifest(
            seabass::pathToUtf8(seabass::infrastructure::paths::stickPendingDeletions(root)));
        seabass::infrastructure::cleanup::PendingDeletion entry;
        entry.format = format.toStdString();
        entry.filePath = seabass::pathToUtf8(file);
        entry.title = title.toStdString();
        entry.artist = artist.toStdString();
        manifest.append(entry);
        return fs::is_regular_file(file, ec);
    }

    Q_INVOKABLE bool recordExists(const QString &stickRoot, const QString &id) const
    {
        std::error_code ec;
        return std::filesystem::is_directory(
            seabass::pathFromUtf8(stickRoot.toStdString()) / "Seabass" / "backups" / seabass::pathFromUtf8(id.toStdString()),
            ec);
    }
};

// Runs an action on an item the way a screen reader does: through the
// item's QAccessible interface, so Qt's own dispatch decides what happens.
// Emitting Accessible.toggleAction() from QML would skip that dispatch,
// and the dispatch is where Qt before 6.12 ticked a check box without
// telling anyone.
class AccessibilityFixture : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
    // False when the item has no accessible interface or does not offer
    // the action, so a test cannot pass on an action that never ran.
    Q_INVOKABLE bool doAction(QQuickItem *item, const QString &action)
    {
        // As with a screen reader running. Without it Qt makes no
        // interface for an item that never asked for one, and the test
        // would fail on that instead of on the box. setActive is Qt's
        // internal API. It is put back as it was when the action is done,
        // so isActive() and every event gated on it stay as they were
        // for the tests that follow.
        const bool wasActive = QAccessible::isActive();
        QAccessible::setActive(true);
        const auto restore = qScopeGuard([wasActive] { QAccessible::setActive(wasActive); });
        QAccessibleInterface *iface = item ? QAccessible::queryAccessibleInterface(item) : nullptr;
        QAccessibleActionInterface *actions = iface ? iface->actionInterface() : nullptr;
        const QString name = action == QStringLiteral("toggle") ? QAccessibleActionInterface::toggleAction()
                                                                : QAccessibleActionInterface::pressAction();
        if (!actions || !actions->actionNames().contains(name)) {
            return false;
        }
        actions->doAction(name);
        return true;
    }
};

// What the QML tests of the row waveform strips (RowWaveformStrip.qml, the
// extra large row) reach into the provider through: a waveform served for a
// source id with no analysis file, a delay before a strip is drawn, and how
// many were drawn.
struct seabass::gui::PlaybackTestAccess
{
    static void setCurrentTrack(seabass::gui::PlaybackController *c, const QString &format, const QString &sourceId)
    {
        c->setCurrentTrackForTest(format, sourceId);
    }
    // A new analysis revision: no strip URL of an earlier test matches.
    static void forgetAnalyses(seabass::gui::PlaybackController *c) { c->forgetAnalyses(); }
};

// Makes a row the current track without playing anything ("" and "" clear).
class PlaybackHooks : public QObject
{
    Q_OBJECT
public:
    Q_INVOKABLE void setCurrentTrack(QObject *controller, const QString &format, const QString &sourceId)
    {
        auto *c = qobject_cast<seabass::gui::PlaybackController *>(controller);
        if (c != nullptr) {
            seabass::gui::PlaybackTestAccess::setCurrentTrack(c, format, sourceId);
        }
    }
};

// What an edit session measures of its stick's free space (see
// setStickSpaceMeasureForTesting() below): too little for a backup on it.
class StickSpaceHooks : public QObject
{
    Q_OBJECT
public:
    Q_INVOKABLE void setNoRoom(bool noRoom) { s_noRoom = noRoom; }
    static bool noRoom() { return s_noRoom; }

private:
    static inline std::atomic<bool> s_noRoom{false};
};

class RowStripHooks : public QObject
{
    Q_OBJECT
public:
    explicit RowStripHooks(std::shared_ptr<seabass::gui::RowWaveformService> service) : m_service(std::move(service)) {}

    // `columns`: [{low, mid, high}, ...].
    Q_INVOKABLE void inject(const QString &sourceId, const QVariantList &columns, const QString &look)
    {
        std::vector<seabass::domain::WaveformColumn> out;
        for (const QVariant &c : columns) {
            const QVariantMap m = c.toMap();
            out.push_back({m.value("low").toDouble(), m.value("mid").toDouble(), m.value("high").toDouble()});
        }
        m_service->injectAnalysis(sourceId, std::move(out), look);
    }
    Q_INVOKABLE void clear() { m_service->clearInjected(); }
    // Back to a cold start: nothing injected, no delay, no strip kept.
    // `playback` (optional) also gets a new analysis revision, so that no
    // image the QML engine kept from an earlier test is asked for again.
    Q_INVOKABLE void reset() { reset(nullptr); }
    Q_INVOKABLE void reset(QObject *playback)
    {
        m_service->release();
        if (auto *c = qobject_cast<seabass::gui::PlaybackController *>(playback)) {
            seabass::gui::PlaybackTestAccess::forgetAnalyses(c);
        }
        m_service->clearInjected();
        m_service->setRenderDelayMs(0);
        m_service->cache()->forgetKeysWithPrefix(QString::fromLatin1(seabass::gui::RowWaveformService::KeyPrefix));
    }
    Q_INVOKABLE void setDelay(int ms) { m_service->setRenderDelayMs(ms); }
    // No strip is drawn until release() (or reset(), or the end of the run).
    Q_INVOKABLE void hold() { m_service->hold(); }
    Q_INVOKABLE void release() { m_service->release(); }
    Q_INVOKABLE int renderCount() const { return m_service->renderCount(); }
    // For measuring: "stores memoryHits diskHits storedBytes persistent".
    Q_INVOKABLE QString cacheInfo() const
    {
        const auto c = m_service->cache()->counters();
        return QString("stores %1 memoryHits %2 diskHits %3 storedBytes %4 persistent %5 reads %6")
            .arg(c.stores).arg(c.memoryHits).arg(c.diskHits).arg(m_service->cache()->storedBytes())
            .arg(m_service->cache()->persistent()).arg(m_service->readCount());
    }

private:
    std::shared_ptr<seabass::gui::RowWaveformService> m_service;
};

class Setup : public QObject
{
    Q_OBJECT
public slots:
    // Screenshot mode only: the app runs under the desktop's own Qt Quick
    // style with Material's dark palette exported for popups (see
    // gui/main.cpp); offscreen there is no desktop, so without this the
    // pages render in the light Basic style over Theme.qml's dark palette
    // and every contrast judgement is wrong. Material Dark is the closest
    // stand-in that needs no platform theme. The plain test run (no
    // screenshot dir) is left exactly as it was.

// Two rows in the metadata store, so the page that lists them has
// something to list.
//
// Four cases skipped without this -- three about leaving the page with
// staged work, and one screenshot -- on "no stored tracks in this run's
// metadata store". A skip proves nothing, and these are the cases that
// cover walking away from work you cannot see, which is the whole
// reason the page grew a guard.
//
// Seeded here rather than in the test, because the page reads the
// DEFAULT store and there is no way to hand it another path from QML.
// SEABASS_HOME is already sandboxed per test binary by the time this
// runs, so the rows land in the run's own directory and nothing
// reaches a real store.
//
// Only when the store is empty. A store with rows in it is a store some
// other setup meant to arrange, and overwriting it would replace a
// deliberate fixture with this one.
void seedMetadataStoreForTests()
{
    using namespace seabass;
    try {
        infrastructure::local::MetadataStore store;
        if (!store.readAll().empty()) {
            return;
        }
        // From the stick's own catalog when there is a stick, because
        // the Restore page MATCHES stored tracks against what is on the
        // stick. Invented rows match nothing, so the page produces no
        // proposals and its screenshot case fails on "the scan must
        // produce proposals against this stick" -- which is the seed
        // being wrong, not the page.
        std::vector<domain::Track> tracks;
        infrastructure::local::MetadataSource source;
        const QByteArray liveStick = qgetenv("SEABASS_LIVE_STICK");
        if (!liveStick.isEmpty()) {
            const std::filesystem::path root = seabass::gui::pathFromQString(liveStick);
            const std::filesystem::path pioneer = root / "PIONEER";
            if (std::filesystem::exists(pioneer / "rekordbox" / "export.pdb")) {
                infrastructure::rekordbox::KaitaiRekordboxReader reader(seabass::pathToUtf8(pioneer));
                std::vector<domain::Track> read = application::ScanLibrary(reader).execute();
                // A handful, not the library: this runs before every
                // test in the binary and a full store costs seconds.
                if (read.size() > 5) {
                    read.resize(5);
                }
                // With a cue the stick does not have, so there is
                // something to RESTORE. Seeding the stick's tracks
                // unchanged stores rows identical to what is already
                // there, the Restore page has nothing to propose, and
                // its screenshot case fails on "the scan must produce
                // proposals against this stick" -- which is true, and is
                // the seed's fault rather than the page's. It passed
                // when the stick happened to differ from the store and
                // failed as soon as a round restored the stick to its
                // reference first.
                for (domain::Track &track : read) {
                    domain::CuePoint cue;
                    cue.kind = domain::CuePoint::Kind::Hot;
                    cue.hotCueNumber = 7;
                    cue.positionMs = 99000.0;
                    track.cues.push_back(cue);
                }
                tracks = std::move(read);
            }
            source.stickRoot = root;
            source.libraryId = "harness-seed";
            source.stickLabel = "SEEDED";
            source.catalogModifiedAt = 0;
        }
        if (tracks.empty()) {
            for (int i = 0; i < 2; ++i) {
                domain::Track track;
                track.sourceId = "seed-" + std::to_string(i);
                track.format = "rekordbox";
                track.title = "Seeded Track " + std::to_string(i + 1);
                track.artist = "Harness";
                track.durationSeconds = 180.0 + i;
                track.filePath = "/seeded/Contents/seed-" + std::to_string(i) + ".mp3";
                domain::CuePoint cue;
                cue.kind = domain::CuePoint::Kind::Hot;
                cue.hotCueNumber = 0;
                cue.positionMs = 1000.0 * (i + 1);
                track.cues.push_back(cue);
                tracks.push_back(track);
            }
            source.stickRoot = "/seeded";
            source.libraryId = "harness-seed";
            source.stickLabel = "SEEDED";
            source.catalogModifiedAt = 0;
        }
        store.store(tracks, source, application::NullProgressReporter::instance(),
                    application::CancellationToken::none());
    } catch (const std::exception &) {
        // Not fatal: the four cases go back to skipping and say so,
        // which is what they did before this existed.
    }
}

    void applicationAvailable()
    {
        // The same text renderer the app picks in gui/main.cpp, for the
        // same reason, and set here as well so a screenshot taken from
        // this binary is of the text Seabass actually draws. A harness
        // that renders glyphs differently from the app is a harness that
        // cannot be used to judge how they look.
#ifdef Q_OS_LINUX
        QQuickWindow::setTextRenderType(QQuickWindow::NativeTextRendering);
#endif
        // A save that never reports back on Tumbleweed (#144): under
        // GitLab CI every save says its stages, so a failing test's output
        // shows where it stopped. Locally only when asked for.
        if (qEnvironmentVariableIsSet("GITLAB_CI")) {
            QLoggingCategory::setFilterRules(QStringLiteral("seabass.save.info=true"));
        }

        // The same interface font the app names for itself in
        // gui/main.cpp, and for the same reason: a harness whose labels
        // resolve to a different font from the app's is a harness that
        // cannot be used to judge them. This is also where the fault was
        // first visible -- the Windows rig's labels asked for the
        // generic "Sans Serif" and were handed the bundled symbol
        // subset, which has no Latin coverage.
        // The same style the app picks, for the same reason it picks
        // it. ctest pins QT_QUICK_CONTROLS_STYLE on Linux and that still
        // wins; where nothing is pinned, this is what ships.
        seabass::gui::applyDefaultControlsStyle();

        seedMetadataStoreForTests();

        // Every scratch stick is a folder on this computer's disk, so its
        // free space is the disk's: on a developer's nearly full disk the
        // low-space notice opened over every page under test and took
        // their clicks. The stick is measured as it is, its free space then
        // at least what the largest backup takes and more. The notice itself
        // is tst_MessageDialog's.
        seabass::gui::LibraryEditSession::setStickSpaceMeasureForTesting([](const std::filesystem::path &root) {
            auto space = seabass::infrastructure::backup::measureStickSpace(root);
            if (StickSpaceHooks::noRoom()) {
                space.capacityBytes = std::uint64_t{32} << 30;
                space.freeBytes = std::uint64_t{1} << 20;
                space.worstCaseBackupBytes = std::uint64_t{64} << 20;
                return space;
            }
            if (space.capacityBytes == 0) {
                return space;  // not measured: nothing is asked anyway
            }
            space.freeBytes = std::max(space.freeBytes, space.worstCaseBackupBytes + space.headroomBytes());
            space.capacityBytes = std::max(space.capacityBytes, space.freeBytes);
            return space;
        });

        QGuiApplication::setFont(seabass::gui::interfaceFont());

        // AppSettingsController, main.cpp's exportMaterialPalette() and
        // media_controller.cpp's opened-folders store all construct their
        // QSettings the same way -- QSettings("seabass", "seabass"),
        // i.e. QSettings::defaultFormat() at QSettings::UserScope -- and
        // several QML tests build the real controller rather than a fake
        // one (see tst_AppSettingsPage.qml's own comment). CMakeLists.txt
        // sets XDG_CONFIG_HOME to a build-local directory specifically so
        // those tests read and write there instead of the developer's
        // real settings, but that redirection is a Linux/XDG convention:
        // QSettings::NativeFormat (the default) ignores XDG_CONFIG_HOME
        // entirely on Windows and always resolves to the registry
        // (HKCU\Software\seabass\seabass) regardless of it. On Windows
        // this comment's whole reason for existing silently did nothing
        // -- every run of this binary wrote real test fixture values
        // (a fake stickBackupDirectory among them) straight into the
        // real registry, which the real app then read back as if a user
        // had set them. Forcing IniFormat and pointing UserScope at the
        // same XDG_CONFIG_HOME directory makes the redirect actually
        // apply, identically, on every platform -- the registry (or
        // equivalent) is never touched by a test run again.
        //
        // Unconditional, and it trusts nothing it was handed. The
        // redirect used to happen only when XDG_CONFIG_HOME was ALREADY
        // set -- true under ctest, which sets it, and false for the
        // command docs/testing.md tells you to run:
        //
        //     SEABASS_SCREENSHOT_DIR=<dir> QT_QPA_PLATFORM=offscreen \
        //         build/seabass_qml_tests -input tests/qml
        //
        // Plasma does not export XDG_CONFIG_HOME (it is a default, not a
        // setting), so on a normal KDE desktop that guard fell straight
        // through and every direct run wrote the suite's own fixtures
        // into the real ~/.config/seabass/seabass.conf -- including
        // tst_AppSettingsPage's fake "/home/somebody/Music/..." backup
        // directory, which the app then read back and showed as the
        // user's own choice.
        //
        // Honouring the variable when it IS set would leave the same
        // hole open from the other side: plenty of setups export
        // XDG_CONFIG_HOME="$HOME/.config" from a dotfile or an
        // environment.d drop-in, and then the "sandbox" is the real
        // store and every check below passes while the fixtures land in
        // it. So this makes its own directory every run and points the
        // platform's own variables at it -- via the same helpers the C++
        // tests use, which also covers APPDATA for Windows, where the
        // native store is the registry and no XDG variable is read.
        //
        // SEABASS_HOME too: sandboxSeabassHome() leaves an inherited one
        // alone (ctest sets one per test), but on a direct run there is
        // none, and AppSettingsController would otherwise point the
        // local root at the developer's real ~/Seabass -- which is what
        // tst_StickListPage's home-backup probes would then be reading.
        static QTemporaryDir sandbox;
        if (!sandbox.isValid()) {
            qCritical("seabass_qml_tests: could not create a settings sandbox (%s), refusing "
                      "to run rather than fall back to the real store.",
                      qPrintable(sandbox.errorString()));
            std::abort();
        }
        const std::filesystem::path sandboxRoot = seabass::gui::pathFromQString(sandbox.path());
        // Named "Seabass" rather than "home": SEABASS_HOME stands in for
        // the real ~/Seabass, and pages that show the user where they
        // write show this path. tst_MetadataBackupPage asserts the label
        // names a Seabass location, which under ctest passed only
        // because the build directory happens to sit under ~/Seabass --
        // an accident this would otherwise have turned into a failure.
        seabass::testing::sandboxSeabassHome(sandboxRoot / "Seabass");
        seabass::testing::sandboxSettings(sandboxRoot / "config");
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                           seabass::gui::pathToQString(sandboxRoot / "config"));

        // The colour scheme the app hands KDE's style (gui/main.cpp), for
        // the reason the style and the font are matched above: without it
        // the desktop-style lane draws unstyled Labels in whatever scheme
        // the machine has, which is not the ink the app ships. Written
        // into the sandbox, never the real cache.
        seabass::gui::applyAppColorScheme(false, seabass::gui::pathToQString(sandboxRoot / "color-schemes"));

        // And proof -- against the real store, computed independently,
        // rather than against the string just handed to setPath(), which
        // would agree with itself whatever it pointed at. What has to be
        // true is that nothing lands under the user's own config
        // directory; the sandbox lives in the temp tree, so it cannot.
        //
        // Probed via openSeabassSettings(), the same call production
        // code makes: a bare QSettings("seabass","seabass") here would
        // check a different, uninteresting thing on Windows, where that
        // two-argument constructor keeps resolving to NativeFormat (the
        // registry) regardless of the setDefaultFormat()/setPath() calls
        // above -- confirmed directly, not merely suspected -- so the
        // probe would find nothing wrong while AppSettingsController's
        // real four-argument-constructed QSettings still opened the
        // registry underneath it.
        //
        // Under SEABASS_HOME the settings are an INI file there
        // (gui/seabass_settings.hpp, #201), which is where ctest's per-test
        // home puts them: that is the other place they may land, and it
        // is not the real store either.
        {
            QSettings probe = seabass::gui::openSeabassSettings();
            const QString realConfigRoot = QDir::homePath() + QStringLiteral("/.config");
            const QString seabassHome = qEnvironmentVariable("SEABASS_HOME");
            const bool underSeabassHome = !seabassHome.isEmpty() && probe.fileName().startsWith(seabassHome);
            if (probe.fileName().startsWith(realConfigRoot)
                || !(probe.fileName().startsWith(sandbox.path()) || underSeabassHome)) {
                qCritical("seabass_qml_tests: settings would be written to %s, outside the "
                          "sandbox at %s, refusing to run rather than touch the real store.",
                          qPrintable(probe.fileName()), qPrintable(sandbox.path()));
                std::abort();
            }
        }

        const char *dir = std::getenv("SEABASS_SCREENSHOT_DIR");
        if (dir == nullptr || *dir == '\0') {
            return;
        }
        if (!qEnvironmentVariableIsSet("QT_QUICK_CONTROLS_STYLE")) {
            qputenv("QT_QUICK_CONTROLS_STYLE", "Material");
        }
        qputenv("QT_QUICK_CONTROLS_MATERIAL_THEME", "Dark");
        qputenv("QT_QUICK_CONTROLS_MATERIAL_ACCENT", "#3daee9");
        qputenv("QT_QUICK_CONTROLS_MATERIAL_PRIMARY", "#123a52");
    }

    void qmlEngineAvailable(QQmlEngine *engine)
    {
        // As the app does: ArtworkImage loads every local cover through
        // it. Its file lands under the sandboxed SEABASS_HOME.
        seabass::gui::registerCoverImageProvider(engine);
        // The row waveform strips, over a cache of their own in the tests'
        // scratch folder, never the real one.
        static QTemporaryDir rowStripDir(
            QString::fromStdString(seabass::pathToUtf8(seabass::testing::scratchRoot() / "seabass_rowwave_XXXXXX")));
        static const auto rowStripService = std::make_shared<seabass::gui::RowWaveformService>(
            rowStripDir.filePath(QStringLiteral("row-waveforms.db")));
        seabass::gui::registerRowWaveformImageProvider(engine, rowStripService);
        static RowStripHooks rowStripHooks(rowStripService);
        engine->rootContext()->setContextProperty(QStringLiteral("rowStripHooks"), &rowStripHooks);
        static StickSpaceHooks stickSpaceHooks;
        engine->rootContext()->setContextProperty(QStringLiteral("stickSpaceHooks"), &stickSpaceHooks);
        static PlaybackHooks playbackHooks;
        engine->rootContext()->setContextProperty(QStringLiteral("playbackHooks"), &playbackHooks);
        engine->rootContext()->setContextProperty(QStringLiteral("screenshotDir"),
                                                  qEnvironmentVariable("SEABASS_SCREENSHOT_DIR"));
        // Whether this run ended up under a Qt Quick Controls style other
        // than "Basic", the one the pixel-measuring tests are calibrated
        // against: the screenshot mode forces Material, a run under the
        // desktop's own style forces that, and -- the case an env-var
        // check alone missed -- a plain ctest run on Windows still lands
        // on "Windows" with nothing forced at all, because that style is
        // this platform's native default rather than something QML asks
        // for. Comparing the resolved name instead of the env var catches
        // every one of those the same way.
        engine->rootContext()->setContextProperty(QStringLiteral("controlsStyleForced"),
                                                  QQuickStyle::name() != QStringLiteral("Basic"));
        // Whether unstyled text takes its ink from KDE's colour scheme
        // (KDE_COLOR_SCHEME_PATH, gui/app_color_scheme.hpp) rather than
        // from the platform palette: true only under KDE's own style.
        engine->rootContext()->setContextProperty(QStringLiteral("kdeDesktopStyle"),
                                                  QQuickStyle::name() == QStringLiteral("org.kde.desktop"));
        // Whether this is the Breeze lane (SEABASS_BREEZE_LANE=1, only set
        // where the style is installed), and the style it really got:
        // tst_BreezeLane compares the two.
        engine->rootContext()->setContextProperty(QStringLiteral("breezeLaneRequested"),
                                                  qEnvironmentVariable("SEABASS_BREEZE_LANE") == QStringLiteral("1"));
        engine->rootContext()->setContextProperty(QStringLiteral("controlsStyleName"), QQuickStyle::name());
        // Whether unstyled text takes its ink from Material's theme, the
        // style macOS runs (gui/controls_style.hpp): the ink then follows
        // whichever Material.theme the nearest item up the tree sets.
        engine->rootContext()->setContextProperty(QStringLiteral("materialStyle"),
                                                  QQuickStyle::name() == QStringLiteral("Material"));
        // Whether this run is entitled to a working shader. The suite is
        // registered on a real display with Qt6 ShaderTools present, and
        // sets SEABASS_SHADER_EXPECTED=1 to say so; a test that asks the
        // platform "can you draw?" and accepts no for an answer would
        // otherwise pass on a build where the shader never got compiled
        // in, which is the whole ring going untested under a green run.
        // Where it is unset -- somebody running the binary by hand, or a
        // platform without a display -- the tests still cover both paths.
        engine->rootContext()->setContextProperty(
            QStringLiteral("shaderExpected"),
            qEnvironmentVariable("SEABASS_SHADER_EXPECTED") == QStringLiteral("1"));
        // A writable directory a QML test may point a controller at: the
        // same per-pid scratch tree the C++ fixtures use, already created.
        // Without it a live test that needs a folder of its own has to
        // invent an absolute path, which means either the developer's real
        // ~/Seabass or a path that does not exist.
        engine->rootContext()->setContextProperty(
            QStringLiteral("testScratchDir"), seabass::gui::pathToQString(seabass::testing::scratchRoot()));
        // tests/qml-live/: the mount point of a real (scratch) stick to
        // drive the real pages and controllers against. Empty under
        // ctest, and every live test skips itself then.
        engine->rootContext()->setContextProperty(QStringLiteral("liveStickRoot"),
                                                  qEnvironmentVariable("SEABASS_LIVE_STICK"));
        // Which of the orchestrated live scenarios this run is (see
        // tests/qml-live/run-live.sh); each file skips itself otherwise.
        engine->rootContext()->setContextProperty(QStringLiteral("liveLockPlanted"),
                                                  qEnvironmentVariableIsSet("SEABASS_LIVE_LOCKED"));
        engine->rootContext()->setContextProperty(QStringLiteral("liveGuardRun"),
                                                  qEnvironmentVariableIsSet("SEABASS_LIVE_GUARD"));
        // A mounted disk image standing in for a stick (docs/testing.md):
        // it has no hardware serial, so checks that assert how a stick was
        // re-identified have to expect one step less.
        engine->rootContext()->setContextProperty(QStringLiteral("liveStickIsDiskImage"),
                                                  qgetenv("SEABASS_ACCEPT_DISK_IMAGES") == "1");
        engine->rootContext()->setContextProperty(QStringLiteral("liveStickPullRun"),
                                                  qEnvironmentVariableIsSet("SEABASS_LIVE_STICK_PULL"));
        // tools/rig-interrupted-save.sh, F6: where tst_LiveInterruptedSave
        // writes its marker once a save is under way (the script kills the
        // process when it appears). Empty: that file skips itself.
        engine->rootContext()->setContextProperty(QStringLiteral("liveKillMarker"),
                                                  qEnvironmentVariable("SEABASS_LIVE_KILL_MARKER"));
        // Which process scan the DJ-software guard got in this run, read
        // back from the detector rather than from main()'s decision:
        // "stubbed" (tests/nothing_else_running.hpp) or "real". Only this
        // harness sets it; tst_HarnessProcessScan expects "stubbed" and
        // tests/qml-live's LiveGuard expects "real".
        engine->rootContext()->setContextProperty(
            QStringLiteral("harnessProcessScan"),
            seabass::infrastructure::system::processScanIsOverriddenForTesting() ? QStringLiteral("stubbed")
                                                                                 : QStringLiteral("real"));
        // tools/rig-clones.sh: where tst_LiveEditMode::test_11_rigKeepCue
        // adds a memory cue it keeps, in ms (0: the test skips itself).
        engine->rootContext()->setContextProperty(QStringLiteral("liveRigKeepCueMs"),
                                                  qEnvironmentVariableIntValue("SEABASS_RIG_KEEP_CUE_MS"));
        // tools/rig-edits.sh, after tools/rig_plant_repairable planted an
        // issue: test_10 must find something to repair. A skip exits 0, so
        // without this a plant Library Health did not see still read PASS.
        engine->rootContext()->setContextProperty(QStringLiteral("liveRigRequireRepairable"),
                                                  qEnvironmentVariableIsSet("SEABASS_RIG_REQUIRE_REPAIRABLE"));
        // tools/rig-shakedown.sh, W8: the delete-orphaned-files check
        // removes audio files for good and leaves the stick changed, so it
        // only runs where the runner restores the stick afterwards.
        engine->rootContext()->setContextProperty(QStringLiteral("liveRigDeleteOrphans"),
                                                  qEnvironmentVariableIsSet("SEABASS_RIG_DELETE_ORPHANS"));
        // tests/qml-live/tst_LivePages.qml, R5: the folder whose entries
        // link to the reference backups, so Manage Backups can be pointed
        // at them without naming a path in the test.
        engine->rootContext()->setContextProperty(QStringLiteral("liveRigReferenceDir"),
                                                  qEnvironmentVariable("SEABASS_RIG_REFERENCE_DIR"));
        // tests/qml-live/tst_LiveFullStick.qml, F4: the runner has filled
        // the stick to within a few MB of full and will delete the filler
        // afterwards. Without this the check skips, because a save that
        // fits proves nothing about a stick that is out of room.
        engine->rootContext()->setContextProperty(QStringLiteral("liveRigFullStick"),
                                                  qEnvironmentVariableIsSet("SEABASS_RIG_FULL_STICK"));
        // A second (scratch) stick, for the flows that read one stick and
        // write another -- metadata backed up from it, restored onto
        // liveStickRoot. Empty: those tests skip themselves.
        engine->rootContext()->setContextProperty(QStringLiteral("liveSecondStickRoot"),
                                                  qEnvironmentVariable("SEABASS_LIVE_SECOND_STICK"));
        // The Breeze icons compiled into this binary, by name, read from
        // the resources rather than listed: tst_SeabassIcon loads each one
        // through Theme.iconUrl(), so a file registered under a different
        // path than the one QML asks for fails there.
        QStringList bundledIcons;
        for (const QString &file : QDir(QStringLiteral(":/qt/qml/SeabassGui/qml/icons/breeze"))
                                       .entryList({QStringLiteral("*.svg")}, QDir::Files)) {
            bundledIcons.append(file.chopped(4));
        }
        engine->rootContext()->setContextProperty(QStringLiteral("bundledIcons"), bundledIcons);
        engine->rootContext()->setContextProperty(QStringLiteral("stormFixture"), new StormFixture(engine));
#if SEABASS_HAVE_QUICK_PRIVATE
        engine->rootContext()->setContextProperty(QStringLiteral("itemViewFixture"), new ItemViewFixture(engine));
#else
        engine->rootContext()->setContextProperty(QStringLiteral("itemViewFixture"), QVariant());
#endif
        if (s_stormQuitLeg) {
            // The storm's quit leg is the app's ending on trial: fixtures
            // whose teardown waits for the workers would stand in for it.
            return;
        }
        engine->rootContext()->setContextProperty(QStringLiteral("syncPageFixture"), new SyncPageFixture(engine));
        engine->rootContext()->setContextProperty(QStringLiteral("metadataRestoreFixture"),
                                                  new MetadataRestoreFixture(engine));
        engine->rootContext()->setContextProperty(QStringLiteral("artworkFixture"), new ArtworkFixture(engine));
        engine->rootContext()->setContextProperty(QStringLiteral("stickFixture"), new StickFixture(engine));
        engine->rootContext()->setContextProperty(QStringLiteral("backupFixture"), new BackupFixture(engine));
        engine->rootContext()->setContextProperty(QStringLiteral("accessibilityFixture"),
                                                  new AccessibilityFixture(engine));
        engine->rootContext()->setContextProperty(QStringLiteral("controllerFixture"), new ControllerFixture(engine));
        engine->rootContext()->setContextProperty(QStringLiteral("browseFixture"), new BrowseFixture(engine));
        engine->rootContext()->setContextProperty(QStringLiteral("engineGridFixture"), new EngineGridFixture(engine));
        engine->rootContext()->setContextProperty(QStringLiteral("catalogGate"), new CatalogGateFixture(engine));
        engine->rootContext()->setContextProperty(QStringLiteral("virtualStick"), new VirtualStickFixture(engine));
    }

public:
    static inline bool s_stormQuitLeg = false;
};

// The storm's quit leg (tests/qml-storm/StormQuitDriver.qml): this binary
// run as the app is, a QML file in place of Main.qml, and main()'s own
// ending after the event loop -- the pages torn down, then endProcess() --
// so the parent can see the process end by itself, as async_request_exit_test
// does for the helper alone.
int runStormQuitLeg(int argc, char **argv, const char *driver)
{
    QGuiApplication app(argc, argv);
    Setup::s_stormQuitLeg = true;
    Setup setup;
    setup.applicationAvailable();
    auto engine = std::make_unique<QQmlApplicationEngine>();
    setup.qmlEngineAvailable(engine.get());
    QObject::connect(
        engine.get(), &QQmlApplicationEngine::objectCreationFailed, &app, []() { QCoreApplication::exit(-1); },
        Qt::QueuedConnection);
    engine->load(QUrl(QString::fromUtf8(driver)));
    const int result = app.exec();
    seabass::gui::AsyncWorkers::instance().beginShutdown();
    engine.reset();
    return seabass::gui::endProcess(result);
}

// Whether this run is one of tests/qml-live/'s, which test the DJ-software
// guard against the rig's fake rekordbox and must see the real process
// list; every other lane (tests/qml, qml-shader, qml-storm, and a run with
// no -input, which is tests/qml) must not depend on what else runs on the
// machine. Live if either says so: SEABASS_LIVE_LANE=1, which run-live.sh
// and every rig script that starts this binary on tests/qml-live set, or
// -input naming that directory (or a file in it). The variable only ever
// keeps the real scan; nothing in the environment installs the stub.
bool runsLiveTests(int argc, char **argv)
{
    if (qgetenv("SEABASS_LIVE_LANE") == "1") {
        return true;
    }
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "-input") != 0) {
            continue;
        }
        std::error_code ec;
        std::filesystem::path input = std::filesystem::weakly_canonical(seabass::pathFromUtf8(argv[i + 1]), ec);
        if (ec) {
            input = seabass::pathFromUtf8(argv[i + 1]);
        }
        for (const std::filesystem::path &part : input) {
            if (part == "qml-live") {
                return true;
            }
        }
    }
    return false;
}

int main(int argc, char **argv)
{
    // The game opens no stick plugged into the machine running the suite,
    // so someone playing on it cannot move a test (gui/game_controller.hpp).
    qputenv("SEABASS_TEST_JOYSTICKS", "virtual");
    if (!runsLiveTests(argc, argv)) {
        seabass::tests::assumeNothingElseRunning();
        seabass::tests::AnalysisReadHold::instance();
    }
    if (argc >= 3 && std::strcmp(argv[1], "--storm-quit") == 0) {
        return runStormQuitLeg(1, argv, argv[2]);
    }
    // The same collector mode the app runs with (gui/qt_workarounds.hpp):
    // the suite tests the product as shipped, not a Qt the product avoids.
    seabass::gui::keepJsCollectorInOneStep();
    // As the app's main() does: before any import runs its analysis lowered.
    seabass::infrastructure::startDeferredCloses();
    QTEST_SET_MAIN_SOURCE_PATH
    Setup setup;
    const int result = quick_test_main_with_setup(argc, argv, "SeabassGuiQmlTests", nullptr, &setup);
    // And ended as the app is: a cover the last page asked for may still be
    // in the making (PooledImageResponse).
    return seabass::gui::endProcess(result);
}

#include "qml_test_main.moc"
