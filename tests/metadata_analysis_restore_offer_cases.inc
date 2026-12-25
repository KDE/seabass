// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #453, plan test 5: what Restore Metadata's planner says of a Replaces offer
// whose grid would go under today's cue points, before anything is ticked
// (AnalysisRestorePlanner::offerFor(), plan section 3.3). Included by
// metadata_analysis_backup_test.cpp in an SEABASS_HAS_RESTORE_OVER_CUES
// block, with that file's helpers. It runs on the cue-offsets stick (--detailed),
// which has the audio a Replaces offer needs.
//
// a. Analyse again's grid on the stick, a hot cue on one of its beats far
//    off the backup's grid: Replaces, OffTheBeat, one cue point.
// b. The same hot cue moved onto a beat of the backup's grid (an old copy
//    stranded it): Replaces, GoesIn, none.
// c. The .EXT, where rekordbox's cues go, replaced by a folder: the cues
//    cannot be read, CannotTell.
// The offer is never ticked by itself: the page test checks that
// (tst_MetadataRestorePage.qml, test_aGridOverCuesSaysWhyAndIsNeverTickedByItself).
// (metadata_analysis_backup_test.cpp includes rekordbox_cue_writer.hpp.)

void restoreOverCuesOfferCases(const Stick &s, const TwoRows &pick)
{
    using namespace ::seabass::testing::restore453;
    using ::seabass::application::GridOverCues;
    using Kind = domain::RestoreAnalysisOffer::Kind;
    domain::Track track = pick.track;
    track.catalogRows = {{local::AnalysisLibraryRekordbox, track.sourceId, {}, pick.track.analysisFile, 120.0}};
    application::NullProgressReporter progress;
    application::CancellationToken cancel;
    const StoredRow row = storeTrack(s, track, "restore-over-cues");
    local::MetadataStore store(row.databasePath);
    const auto summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, local::AnalysisBackupOptions{}, progress, cancel);
    if (!require(summary.analysesAdded == 1, "over cues: the analysis is kept")) {
        return;
    }
    const std::string analyzePath = pick.track.analysisFile;
    std::map<std::string, std::string> before;
    for (const char *extension : AnlzExtensions) {
        if (fs::exists(anlzFile(s, analyzePath, extension))) {
            before[extension] = readFile(anlzFile(s, analyzePath, extension));
        }
    }
    const std::vector<domain::Beat> backupBeats = anlzStateOnStick(s, analyzePath).beats;
    replaceAnlzAnalysis(s, analyzePath, pick.other.analysisFile);
    // The fixture's two grids are 4 ms apart: today's moved 100 ms later,
    // a fifth of a beat at 120 BPM, as another analysis would.
    {
        const fs::path dat = anlzFile(s, analyzePath, "DAT");
        AnlzFile file = AnlzFile::readRaw(pathToUtf8(dat));
        for (auto &section : file.sections) {
            if (section.fourcc != 0x5051545Au) {  // "PQTZ"
                continue;
            }
            auto &raw = section.rawBytes;
            const auto readBE = [&](std::size_t at) {
                std::uint32_t v = 0;
                for (std::size_t i = 0; i < 4; ++i) {
                    v = (v << 8) | static_cast<std::uint8_t>(raw.at(at + i));
                }
                return v;
            };
            const std::uint32_t header = readBE(4);
            const std::uint32_t count = readBE(20);
            for (std::uint32_t beat = 0; beat < count; ++beat) {
                const std::size_t at = header + beat * 8 + 4;
                const std::uint32_t ms = readBE(at) + 100;
                for (std::size_t i = 0; i < 4; ++i) {
                    raw.at(at + i) = static_cast<char>((ms >> (24 - 8 * i)) & 0xff);
                }
            }
        }
        file.writeRaw(pathToUtf8(dat));
    }
    const std::vector<domain::Beat> todaysBeats = anlzStateOnStick(s, analyzePath).beats;
    const auto offer = [&]() { return local::AnalysisRestorePlanner(store, {track}, s.root).offerFor(track, row.id); };
    const auto nearestBackupBeat = [&](double ms) {
        double best = 1e9;
        for (const auto &beat : backupBeats) {
            best = std::min(best, std::abs(beat.timeMs - ms));
        }
        return best;
    };
    // A beat of today's grid at least a sixteenth note off every beat of
    // the backup's.
    std::optional<double> onToday;
    for (const auto &beat : todaysBeats) {
        if (beat.timeMs > 5000.0 && nearestBackupBeat(beat.timeMs) > 30.0) {
            onToday = beat.timeMs;
            break;
        }
    }
    if (!require(onToday.has_value() && backupBeats.size() > 20, "over cues: Analyse again's grid moves the beats")) {
        return;
    }
    const auto hotCue = [&](double ms) {
        domain::CuePoint cue;
        cue.kind = domain::CuePoint::Kind::Hot;
        cue.hotCueNumber = 1;
        cue.positionMs = ms;
        cue.color = "#FF0000";
        infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(s.pioneer)).writeHotCues(track.sourceId, {cue});
    };

    // a.
    hotCue(*onToday);
    {
        const auto now = offer();
        check(now.kind == Kind::Replaces && gridOverCuesOf(now) == GridOverCues::OffTheBeat && offerCuesOffBeatOf(now) == 1,
              "over cues a: a hot cue on today's beat: Replaces, off the beat, one cue point");
    }
    // b.
    hotCue(backupBeats[20].timeMs);
    {
        const auto now = offer();
        check(now.kind == Kind::Replaces && gridOverCuesOf(now) == GridOverCues::GoesIn && offerCuesOffBeatOf(now) == 0,
              "over cues b: a hot cue on the backup's beat: Replaces, goes in");
    }
    // c.
    {
        const fs::path ext = anlzFile(s, analyzePath, "EXT");
        fs::remove(ext);
        fs::create_directories(ext);
        const auto now = offer();
        check(gridOverCuesOf(now) == GridOverCues::CannotTell, "over cues c: cues that cannot be read: cannot tell");
        fs::remove_all(ext);
    }
    for (const auto &[extension, bytes] : before) {
        replaceFile(anlzFile(s, analyzePath, extension), bytes);
    }
}
