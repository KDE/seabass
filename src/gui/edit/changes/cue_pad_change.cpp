// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/cue_pad_change.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <tuple>
#include <utility>

#include "application/path_key.hpp"
#include "domain/local_restore.hpp"
#include "domain/onelibrary_cue_table.hpp"
#include "gui/edit/changes/add_cue_change.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/stick_full.hpp"
#include "gui/library_catalog_cache.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/engine/engine_cue_label.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"

namespace seabass::gui
{

namespace rb = infrastructure::rekordbox;

namespace
{

constexpr const char *Label = "cue-pad";
constexpr int Pads = 8;
// How a library keeps a position (whole milliseconds, samples) is no change.
constexpr double AsStagedWithinMs = 1.0;

using domain::CuePoint;

bool isHotOn(const CuePoint &cue, int pad)
{
    return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == pad;
}

// Engine's hot loop on the pad (#516), which is not the pad's cue there.
std::optional<CuePoint> loopOnPad(const std::vector<CuePoint> &cues, int pad)
{
    for (const CuePoint &cue : cues) {
        if (isHotOn(cue, pad) && cue.isLoop) {
            return cue;
        }
    }
    return std::nullopt;
}

infrastructure::rekordbox::RekordboxCueWriter::PadSplit splitOf(PadEdit::Kind kind)
{
    using Split = infrastructure::rekordbox::RekordboxCueWriter::PadSplit;
    return kind == PadEdit::Kind::MoveLoop ? Split::MoveLoop : kind == PadEdit::Kind::KeepHot ? Split::KeepHot : Split::KeepLoop;
}

// Whether the pad still holds what it held when the edit was made. Its
// colour never decides: a pad only recoloured since is the same cue.
bool padSinceStaged(const std::optional<CuePoint> &staged, const std::optional<CuePoint> &now)
{
    if (!staged || !now) {
        return !staged && !now;
    }
    return staged->isLoop == now->isLoop && std::abs(staged->positionMs - now->positionMs) <= AsStagedWithinMs
        && (!now->isLoop || std::abs(staged->loopEndMs - now->loopEndMs) <= AsStagedWithinMs)
        && domain::withoutTrailingNuls(staged->comment) == domain::withoutTrailingNuls(now->comment);
}

QString redo()
{
    return QStringLiteral("Open Browse Library again, look at the track, then make the change again.");
}

QString changedSince(int pad, const QString &library)
{
    return QStringLiteral("hot cue %1 in %2 is not what it was when you made this change. ").arg(pad).arg(library) + redo();
}

// The pad a loop was to go to is not free any more (#516).
QString padTakenSince(int pad, const QString &library)
{
    return QStringLiteral("%1 has a cue point on pad %2 now, where the loop was to go. Open Browse Library again, look at the "
                          "track, then choose again.")
        .arg(library)
        .arg(pad);
}

// Leaving a track once in a library that lists it several times.
QString onceIn(const std::string &format)
{
    return format == "engine"
        ? QStringLiteral("Remove all but one of them in Engine DJ, open Browse Library again, then make the change again.")
        : QStringLiteral("In rekordbox, remove the track from the stick and export it again. Open Browse Library "
                         "again, then make the change again.");
}

QString engine1xRefusal()
{
    return QStringLiteral("the stick has an Engine 1.x library, which Seabass does not write, and the libraries would "
                          "disagree. Let Engine DJ update the library, open Browse Library again, then make the change "
                          "again.");
}

// Why the libraries' rows cannot be edited, with a next step of its own for
// each: looking again changes none of these.
QString rowsRefusal(const TrackRows &rows)
{
    using State = CatalogRows::State;
    for (const auto &[format, row] : {std::pair<const char *, const CatalogRows *>{"rekordbox", &rows.rekordbox},
                                      std::pair<const char *, const CatalogRows *>{"onelibrary", &rows.oneLibrary},
                                      std::pair<const char *, const CatalogRows *>{"engine", &rows.engine}}) {
        if (row->state == State::Unwritable) {
            return engine1xRefusal();
        }
        if (row->state == State::Ambiguous) {
            return QStringLiteral("%1 lists its file more than once, with its path spelled in different ways, and Seabass "
                                  "cannot tell which of them the player uses. ")
                    .arg(formatLabel(format))
                + onceIn(format);
        }
    }
    std::set<std::string> notTold;
    for (const auto &[format, row] : {std::pair<const char *, const CatalogRows *>{"rekordbox", &rows.rekordbox},
                                      std::pair<const char *, const CatalogRows *>{"onelibrary", &rows.oneLibrary},
                                      std::pair<const char *, const CatalogRows *>{"engine", &rows.engine}}) {
        if (row->state == State::NotTold) {
            notTold.insert(format);
        }
    }
    if (!notTold.empty()) {
        return rowNotToldWhy(notTold) + QStringLiteral(". ") + rowNotToldAdvice(QStringLiteral("make the change again"));
    }
    if (!rows.listedAnywhere()) {
        return QStringLiteral("no library on the stick lists its file. Add it to the stick with rekordbox or Engine DJ and "
                              "open Browse Library again, then make the change again.");
    }
    for (const auto &[format, row] : {std::pair<const char *, const CatalogRows *>{"rekordbox", &rows.rekordbox},
                                      std::pair<const char *, const CatalogRows *>{"onelibrary", &rows.oneLibrary},
                                      std::pair<const char *, const CatalogRows *>{"engine", &rows.engine}}) {
        // OneLibrary's are written together, if they name one analysis file.
        if (row->state == State::Listed && row->ids.size() != 1 && row != &rows.oneLibrary) {
            return QStringLiteral("%1 lists its file %2 times, and Seabass cannot tell which of them the player uses. ")
                    .arg(formatLabel(format))
                    .arg(row->ids.size())
                + onceIn(format);
        }
    }
    return {};
}

// "1:02.5".
QString tenthsText(double ms)
{
    const long long tenths = std::llround(ms / 100.0);
    return QStringLiteral("%1:%2").arg(tenths / 600).arg(static_cast<double>(tenths % 600) / 10.0, 4, 'f', 1, QLatin1Char('0'));
}

// "a hot cue at 1:02.5".
QString cueWords(const CuePoint &cue)
{
    return QStringLiteral("%1 at %2").arg(cue.isLoop ? QStringLiteral("a loop") : QStringLiteral("a hot cue"),
                                          tenthsText(cue.positionMs));
}

// "a loop from 0:05.1 to 0:09.0", or cueWords() for a cue: where two loops
// start alike, their ends tell them apart.
QString placeWords(const CuePoint &cue)
{
    return cue.isLoop ? QStringLiteral("a loop from %1 to %2").arg(tenthsText(cue.positionMs), tenthsText(cue.loopEndMs))
                      : cueWords(cue);
}

// One cue in two libraries: as far apart as the reader takes for one cue, a
// loop's end too. Its name and colour never decide.
bool sameCueOnPad(const CuePoint &a, const CuePoint &b)
{
    constexpr double Within = domain::LocalRestorePlanner::PositionToleranceMs;
    return a.isLoop == b.isLoop && std::abs(a.positionMs - b.positionMs) <= Within
        && (!a.isLoop || std::abs(a.loopEndMs - b.loopEndMs) <= Within);
}

// Why a choice for a pair (#516) would lose what Engine has on the pad: what
// it moves or takes away there must be the one named, and a "Keep Only" must
// find the one it keeps where Engine has anything on the pad. Nothing when
// it would not.
QString engineSplitRefusal(const PadEdit &edit, const PadHeld &held, const CueAndLoop &both)
{
    const QString engine = formatLabel("engine");
    const auto other = [&](const CuePoint &cue) {
        return QStringLiteral("%1 has %2 on pad %3, another one than DeviceLibrary and OneLibrary have. Sync the track "
                              "first, then choose again.")
            .arg(engine, placeWords(cue), QString::number(edit.pad));
    };
    const std::optional<CuePoint> &hot = held.engine;
    const std::optional<CuePoint> &loop = held.engineLoop;
    // The loop moved or taken away there, and a hot cue taken away or kept.
    const bool loopTouched = edit.kind != PadEdit::Kind::KeepLoop || hot;
    if (loop && loopTouched && !sameCueOnPad(*loop, both.loop)) {
        return other(*loop);
    }
    if (edit.kind != PadEdit::Kind::MoveLoop && hot && !sameCueOnPad(*hot, both.hot)) {
        return other(*hot);
    }
    if (edit.kind == PadEdit::Kind::KeepLoop && hot && !loop) {
        return QStringLiteral("%1 has only the hot cue on pad %2, at %3, and no loop: keeping only the loop would leave pad %2 "
                              "empty there. Move the loop instead, or Sync the track first.")
            .arg(engine, QString::number(edit.pad), tenthsText(hot->positionMs));
    }
    if (edit.kind == PadEdit::Kind::KeepHot && loop && !hot) {
        return QStringLiteral("%1 has only the loop on pad %2, %3, and no hot cue: keeping only the hot cue would leave pad %2 "
                              "empty there. Move the loop instead, or Sync the track first.")
            .arg(engine, QString::number(edit.pad), placeWords(*loop));
    }
    return {};
}

}  // namespace

QString pairWords(int pad, const CueAndLoop &both)
{
    return QStringLiteral("pad %1 holds %2 and %3, and a player shows only one of them.")
        .arg(QString::number(pad), cueWords(both.hot), cueWords(both.loop));
}

namespace
{

// Why the pad of a rekordbox library cannot be edited, by what its two lists
// have there.
QString listsRefusal(int pad, const QString &library, const rb::PadInLists &held)
{
    if (held.cueAndLoop() && !held.newer) {
        return QStringLiteral("%1 has a hot cue and a loop on pad %2 only in the list older players read, and Seabass cannot "
                              "separate them there. Export the track again from rekordbox, then make the change again.")
            .arg(library)
            .arg(pad);
    }
    if (held.twice && !held.twiceOfAKind) {
        return QStringLiteral("%1 has a hot cue and a loop on pad %2, and the other libraries do not have the same two there. "
                              "Export the track again from rekordbox, then make the change again.")
            .arg(library)
            .arg(pad);
    }
    if (held.twice) {
        return QStringLiteral("%1 has more than one hot cue %2 for it, and Seabass cannot tell which one a player shows. "
                              "Export the track again from rekordbox, then make the change again.")
            .arg(library)
            .arg(pad);
    }
    // As far apart as the reader takes for one cue: rekordbox itself keeps
    // one some 50 ms apart in the two.
    if (held.newer && held.older
        && (held.newer->isLoop != held.older->isLoop
            || std::abs(held.newer->positionMs - held.older->positionMs)
                > domain::LocalRestorePlanner::PositionToleranceMs)) {
        return QStringLiteral("%1 has two different cue points on pad %2: newer players show %3, older ones %4. Seabass "
                              "cannot tell which one you mean. Export the track again from rekordbox, then make the "
                              "change again.")
            .arg(library, QString::number(pad), cueWords(*held.newer), cueWords(*held.older));
    }
    if ((held.newer && held.newer->isLoop) || (held.older && held.older->isLoop)) {
        return QStringLiteral("pad %1 holds a loop in %2, and Seabass does not change loops here yet. Choose another pad.")
            .arg(pad)
            .arg(library);
    }
    return {};
}

// Why OneLibrary's cue table does not let a pair (#516) be split as asked:
// two hot cues or two loops on the pad, the row that goes or moves at
// another place than the one named, or a row on the pad the loop goes to.
QString cueTableRefusal(const std::vector<domain::CueTableEntry> &table, const PadEdit &edit, const CueAndLoop &named)
{
    const QString again = QStringLiteral("Export the track again from rekordbox, then make the change again.");
    std::vector<CuePoint> hot;
    std::vector<CuePoint> loops;
    for (const domain::CueTableEntry &entry : table) {
        if (edit.kind == PadEdit::Kind::MoveLoop && entry.kind == edit.toPad) {
            return padTakenSince(edit.toPad, formatLabel("onelibrary"));
        }
        if (entry.kind == edit.pad && entry.understood()) {
            (entry.cue.isLoop ? loops : hot).push_back(entry.cue);
        }
    }
    if (hot.size() > 1 || loops.size() > 1) {
        return QStringLiteral("OneLibrary's cue table has two %1 on pad %2, and Seabass cannot tell which one goes. ")
                   .arg(hot.size() > 1 ? QStringLiteral("hot cues") : QStringLiteral("loops"))
                   .arg(edit.pad)
            + again;
    }
    const bool loopGoes = edit.kind != PadEdit::Kind::KeepLoop;
    const std::vector<CuePoint> &goes = loopGoes ? loops : hot;
    const CuePoint &meant = loopGoes ? named.loop : named.hot;
    if (!goes.empty() && !sameCueOnPad(goes.front(), meant)) {
        return QStringLiteral("OneLibrary's cue table has %1 on pad %2, where its analysis file has %3. ")
                   .arg(placeWords(goes.front()), QString::number(edit.pad), placeWords(meant))
            + again;
    }
    return {};
}

QString severalWithTheirOwnCues(std::size_t rows)
{
    return QStringLiteral("OneLibrary lists its file %1 times, each time with cue points of its own, and Seabass "
                          "cannot tell which of them the player shows. In rekordbox, remove the track from the "
                          "stick and export it again; it then has the cue points rekordbox has for it. After that, "
                          "make the change again.")
        .arg(rows);
}

QString damagedLists(const std::string &format)
{
    return QStringLiteral("its cue points in %1 cannot all be read. Analyse again repairs the file; then make the "
                          "change again.")
        .arg(formatLabel(format));
}

// What there is to say of an Engine row whose cues do not read; nothing for
// any other trouble.
QString engineRowRefusal(const std::exception &e)
{
    if (const auto *rate = dynamic_cast<const infrastructure::engine::UnknownEngineRateError *>(&e)) {
        return QString::fromStdString(rate->explanation());
    }
    if (dynamic_cast<const infrastructure::engine::DamagedEngineRowError *>(&e)) {
        return QStringLiteral("its cue points in Engine are damaged and cannot be read. Check them in Engine DJ, then make "
                              "the change again.");
    }
    return {};
}

// Why the files a library keeps the track's cues in cannot be written.
QString cueFilesRefusal(const std::string &format, const std::vector<std::string> &files)
{
    // The .EXT and the .DAT: without either, cues it held are not known.
    if (files.size() < 2 || !std::all_of(files.begin(), files.end(), isFile)) {
        return QStringLiteral("an analysis file %1 keeps its cue points in is not on the stick. Export the track again "
                              "from rekordbox, then make the change again.")
            .arg(formatLabel(format));
    }
    const rb::CueFileState state = rb::cueFilesState(files);
    if (state == rb::CueFileState::Unreadable) {
        throw std::runtime_error("its analysis files could not be opened");
    }
    if (state == rb::CueFileState::Damaged) {
        return QStringLiteral("the analysis file %1 keeps its cue points in is damaged or empty. Analyse again repairs "
                              "the file; then make the change again.")
            .arg(formatLabel(format));
    }
    return {};
}

// The label as the library reads once it is written.
domain::CueLabel asRead(domain::CueLabel label, const std::string &format)
{
    if (label.name && format == "engine") {
        label.name = infrastructure::engine::engineCueLabel(*label.name);
    }
    if (label.color) {
        std::transform(label.color->begin(), label.color->end(), label.color->begin(),
                       [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; });
    }
    return label;
}

}  // namespace

std::optional<CuePoint> cueOnPad(const std::vector<CuePoint> &cues, int pad, const std::string &format)
{
    for (const CuePoint &cue : cues) {
        if (isHotOn(cue, pad) && !(cue.isLoop && format == "engine")) {
            return cue;
        }
    }
    return std::nullopt;
}

QString padEditRefusal(const PadEdit &edit, const PadHeld &held, const TrackRows &rows)
{
    using State = CatalogRows::State;
    if (const QString why = rowsRefusal(rows); !why.isEmpty()) {
        return why;
    }
    if (edit.pad < 1 || edit.pad > Pads) {
        return QStringLiteral("a player has hot cues 1 to %1, and this is %2. Choose one of them.").arg(Pads).arg(edit.pad);
    }
    if (edit.kind == PadEdit::Kind::Label && !edit.name && !edit.color) {
        return QStringLiteral("neither a name nor a colour was chosen for hot cue %1. Choose one, then make the change again.")
            .arg(edit.pad);
    }
    if (mp3TimingChangedSince(held, rows)) {
        if (edit.kind == PadEdit::Kind::Clear || edit.kind == PadEdit::Kind::Label || splitsPad(edit.kind)) {
            return QStringLiteral("the setting \"Correct MP3 cue timing between rekordbox and Engine\" was changed in "
                                  "Preferences after this change was made, and Seabass now reads Engine's cue points at other "
                                  "places. Look at the track in Browse Library, then make the change again.");
        }
        return QStringLiteral("the setting \"Correct MP3 cue timing between rekordbox and Engine\" was changed in "
                              "Preferences after this change was made, and the cue would be at another place in Engine than "
                              "the one chosen. Look at the track in Browse Library, then make the change again.");
    }
    const std::optional<CueAndLoop> both = cueAndLoopOn(held);
    if (splitsPad(edit.kind)) {
        if (!both) {
            return QStringLiteral("pad %1 does not hold a hot cue and a loop any more. Open Browse Library again, look at the "
                                  "track, then choose again.")
                .arg(edit.pad);
        }
        if (edit.kind == PadEdit::Kind::MoveLoop && (edit.toPad < 1 || edit.toPad > Pads || edit.toPad == edit.pad)) {
            return QStringLiteral("the loop can only go to another of the pads 1 to %1. Choose one of them.").arg(Pads);
        }
        if (rows.engine.state == State::Listed) {
            return engineSplitRefusal(edit, held, *both);
        }
        return {};
    }
    if (both) {
        return pairWords(edit.pad, *both)
            + QStringLiteral(" Move the loop to a free pad or keep only one of the two, then make the change again.");
    }
    if (edit.kind == PadEdit::Kind::Set || edit.kind == PadEdit::Kind::Move) {
        CuePoint cue;
        cue.kind = CuePoint::Kind::Hot;
        cue.hotCueNumber = edit.pad;
        cue.positionMs = edit.positionMs;
        if (!std::isfinite(edit.positionMs) || edit.positionMs < 0.0 || rb::cuesWithNoPlace({cue}).total() != 0) {
            return QStringLiteral("the place chosen is not on the track. Choose another place.");
        }
    }
    for (const auto &[format, lists] : {std::pair<const char *, const rb::PadInLists *>{"rekordbox", &held.rekordbox},
                                        std::pair<const char *, const rb::PadInLists *>{"onelibrary", &held.oneLibrary}}) {
        if (const QString why = listsRefusal(edit.pad, formatLabel(format), *lists); !why.isEmpty()) {
            return why;
        }
        if (edit.kind != PadEdit::Kind::Set && edit.kind != PadEdit::Kind::Clear && (edit.name || edit.color) && lists->older
            && !lists->newer) {
            return QStringLiteral("%1 has hot cue %2 only in the list older players read, which holds no names and no colours. "
                                  "Set the hot cue again where it is, with the name and colour you want.")
                .arg(formatLabel(format))
                .arg(edit.pad);
        }
    }
    if (edit.kind != PadEdit::Kind::Set && !held.any()) {
        return QStringLiteral("no library holds a cue point on pad %1. Choose a pad that has one.").arg(edit.pad);
    }
    return {};
}

TrackPads readTrackPads(const QString &pioneerRoot, const QString &enginePath, const TrackRows &rows)
{
    using State = CatalogRows::State;
    TrackPads out;
    if (out.why = rowsRefusal(rows); !out.why.isEmpty()) {
        return out;
    }
    const std::string pioneer = pioneerRoot.toStdString();
    const std::string engine = enginePath.toStdString();
    std::array<PadHeld, Pads> held;
    // What was read, by the analysis file.
    std::map<std::string, rb::PadsInLists> read;
    const auto lists = [&](const std::string &format, const std::string &analyzePath, rb::PadInLists PadHeld::*library) {
        const std::string key = application::normalizedPathKey(analyzePath);
        auto at = read.find(key);
        if (at == read.end()) {
            // As at the save, but the files are read there twice: here the
            // state of one is asked only when it does not read.
            const std::vector<std::string> files =
                analyzePath.empty() ? std::vector<std::string>() : rb::rekordboxCueFilesFor(pioneer, analyzePath);
            std::optional<rb::PadsInLists> pads;
            if (files.size() >= 2 && std::all_of(files.begin(), files.end(), isFile)) {
                try {
                    pads = rb::hotCuePadsOf(pioneer, analyzePath);
                } catch (const std::exception &e) {
                    out.detail = e.what();
                }
            }
            if (!pads) {
                out.why = cueFilesRefusal(format, files);
                if (out.why.isEmpty() && !out.detail.empty()) {
                    throw std::runtime_error(out.detail);  // it reads now, and did not then
                }
                if (out.why.isEmpty()) {
                    out.why = damagedLists(format);
                }
                return false;
            }
            at = read.emplace(key, *pads).first;
        }
        for (std::size_t i = 0; i < held.size(); ++i) {
            held[i].*library = at->second[i];
        }
        return true;
    };
    try {
        if (rows.rekordbox.state == State::Listed) {
            const auto id = static_cast<std::uint32_t>(rows.rekordbox.ids.front());
            if (!lists("rekordbox", rb::findAnlzPathForTrackId(pioneer, id).value_or(std::string()), &PadHeld::rekordbox)) {
                return out;
            }
        }
        if (rows.oneLibrary.state == State::Listed) {
            const auto writer = infrastructure::onelibrary::OneLibraryCueWriter::lookingAt(pioneer);
            const std::string analysis = writer->analysisPathOf(rows.oneLibrary.ids.front()).value_or(std::string());
            for (const std::int64_t id : rows.oneLibrary.ids) {
                if (application::normalizedPathKey(writer->analysisPathOf(id).value_or(std::string()))
                    != application::normalizedPathKey(analysis)) {
                    out.why = severalWithTheirOwnCues(rows.oneLibrary.ids.size());
                    return out;
                }
            }
            if (!lists("onelibrary", analysis, &PadHeld::oneLibrary)) {
                return out;
            }
            // A pad its cue table has a row on is not free (#516), whatever
            // the analysis file holds.
            for (const std::int64_t id : rows.oneLibrary.ids) {
                for (const domain::CueTableEntry &entry : writer->cueTableOf(id)) {
                    if (entry.kind >= 1 && entry.kind <= Pads) {
                        held[static_cast<std::size_t>(entry.kind - 1)].inOneLibraryTable = true;
                    }
                }
            }
        }
        if (rows.engine.state == State::Listed) {
            const auto database = infrastructure::StickDatabaseRead::engine(engine);
            infrastructure::engine::LibdjinteropEngineCueWriter writer(database.rootUtf8());
            // The copy holds the database, not the audio.
            writer.setAudioRoot(engine);
            const std::string id = std::to_string(rows.engine.ids.front());
            const auto cues = writer.storedCues(id);
            if (!cues) {
                throw std::runtime_error("no Engine track with id=" + id);
            }
            // Where nothing is placed no lead-in is needed, nor its file.
            const double shiftMs = cues->empty() ? 0.0 : writer.storedCuesShiftMs(id);
            for (std::size_t i = 0; i < held.size(); ++i) {
                held[i].engine = cueOnPad(*cues, static_cast<int>(i) + 1, "engine");
                if (held[i].engine) {
                    held[i].engine->positionMs += shiftMs;
                }
                held[i].engineLoop = loopOnPad(*cues, static_cast<int>(i) + 1);
                if (held[i].engineLoop) {
                    held[i].engineLoop->positionMs += shiftMs;
                    held[i].engineLoop->loopEndMs += shiftMs;
                }
            }
        }
    } catch (const std::exception &e) {
        out.detail = e.what();
        out.why = engineRowRefusal(e);
        if (out.why.isEmpty()) {
            out.why = QStringLiteral("its cue points could not be read from the stick. Check that the stick is plugged in, "
                                     "open Browse Library again, then make the change again.");
        }
        return out;
    }
    out.held = std::move(held);
    return out;
}

// One library's part of the edit.
struct CuePadChange::Library
{
    domain::Track row;  // format, id and analysis file
    std::string root;
    // Its cue list on rekordbox's timeline; for a position an Engine row
    // stores, `shiftMs` less.
    std::vector<CuePoint> now{};
    std::vector<CuePoint> after{};
    double shiftMs = 0.0;
    std::vector<std::string> files{};
    // Its pad is not what the edit asks for yet.
    bool changes = false;
};

struct CuePadChange::Plan
{
    std::optional<Library> rekordbox;
    std::optional<Library> oneLibrary;
    std::optional<Library> engine;
    infrastructure::onelibrary::OneLibraryCueWriter *oneLibraryWriter = nullptr;
    FormatWriteSession *engineSession = nullptr;
    std::unique_ptr<infrastructure::engine::LibdjinteropEngineCueWriter> engineWriter;
    QStringList without;  // libraries on the stick that do not list the track
    std::set<std::string> besideNotTold;  // TrackRows::besideNotTold()
};

CuePadChange::CuePadChange(QString pioneerRoot, QString enginePath, std::string filePath, std::string title, PadEdit edit,
                           TrackRows rows, PadHeld held)
    : m_pioneerRoot(std::move(pioneerRoot)),
      m_enginePath(std::move(enginePath)),
      m_filePath(std::move(filePath)),
      m_title(std::move(title)),
      m_edit(asWritten(std::move(edit))),
      m_rows(std::move(rows)),
      m_held(std::move(held))
{
}

QString CuePadChange::idFor(int pad, const std::string &filePath)
{
    return QStringLiteral("addcue:cue-pad:%1:").arg(pad) + QString::fromStdString(editedFileKey(filePath));
}

QString CuePadChange::id() const
{
    return idFor(m_edit.pad, m_filePath);
}

QString CuePadChange::owner() const
{
    return QStringLiteral("addcue");
}

QString CuePadChange::subject() const
{
    return QString::fromStdString(m_title.empty() ? pathToUtf8(pathFromUtf8(m_filePath).filename()) : m_title);
}

QString CuePadChange::description() const
{
    const QString pad = QString::number(m_edit.pad);
    const QString label = m_edit.name && m_edit.color ? QStringLiteral("name and colour")
        : m_edit.name                                 ? QStringLiteral("name")
                                                      : QStringLiteral("colour");
    switch (m_edit.kind) {
    case PadEdit::Kind::Set:
        return QStringLiteral("Set hot cue %1 of \"%2\"").arg(pad, subject());
    case PadEdit::Kind::Move:
        return m_edit.name || m_edit.color
            ? QStringLiteral("Move hot cue %1 of \"%2\" and change its %3").arg(pad, subject(), label)
            : QStringLiteral("Move hot cue %1 of \"%2\"").arg(pad, subject());
    case PadEdit::Kind::Label:
        return QStringLiteral("Change the %3 of hot cue %1 of \"%2\"").arg(pad, subject(), label);
    case PadEdit::Kind::MoveLoop:
        return QStringLiteral("Move the loop on pad %1 of \"%2\" to pad %3").arg(pad, subject(), QString::number(m_edit.toPad));
    case PadEdit::Kind::KeepHot:
        return QStringLiteral("Keep only the hot cue on pad %1 of \"%2\"").arg(pad, subject());
    case PadEdit::Kind::KeepLoop:
        return QStringLiteral("Keep only the loop on pad %1 of \"%2\"").arg(pad, subject());
    case PadEdit::Kind::Clear:
        break;
    }
    return QStringLiteral("Clear hot cue %1 of \"%2\"").arg(pad, subject());
}

QString CuePadChange::unit() const
{
    return QStringLiteral("hot cues");
}

QString CuePadChange::verb() const
{
    return m_edit.kind == PadEdit::Kind::Set     ? QStringLiteral("set")
           : m_edit.kind == PadEdit::Kind::Move  ? QStringLiteral("moved")
           : m_edit.kind == PadEdit::Kind::Label ? QStringLiteral("changed")
           : splitsPad(m_edit.kind)              ? QStringLiteral("separated")
                                                 : QStringLiteral("cleared");
}

QStringList CuePadChange::formatsTouched() const
{
    using State = CatalogRows::State;
    QStringList formats;
    if (m_rows.rekordbox.state == State::Listed) {
        formats << QStringLiteral("rekordbox");
    }
    if (m_rows.oneLibrary.state == State::Listed) {
        formats << QStringLiteral("onelibrary");
    }
    if (m_rows.engine.state == State::Listed) {
        formats << QStringLiteral("engine");
    }
    return formats;
}

bool CuePadChange::writesPadOf(const QString &format, const QString &libraryPath, const QString &sourceId, int pad) const
{
    const bool engine = format == QLatin1String("engine");
    const CatalogRows &rows = engine ? m_rows.engine : format == QLatin1String("onelibrary") ? m_rows.oneLibrary : m_rows.rekordbox;
    return (pad == m_edit.pad || (m_edit.kind == PadEdit::Kind::MoveLoop && pad == m_edit.toPad))
        && application::samePath(libraryPath.toStdString(), (engine ? m_enginePath : m_pioneerRoot).toStdString())
        && std::any_of(rows.ids.begin(), rows.ids.end(), [&](std::int64_t id) { return QString::number(id) == sourceId; });
}

domain::Track CuePadChange::rowOf(const std::string &format, const CatalogRows &rows) const
{
    domain::Track row;
    row.format = format;
    row.sourceId = rows.ids.empty() ? std::string() : std::to_string(rows.ids.front());
    row.filePath = m_filePath;
    row.filename = pathToUtf8(pathFromUtf8(m_filePath).filename());
    row.title = m_title;
    return row;
}

// The files of the rows as they were staged. The rows are found again in
// apply(), which backs up what it then writes and is not among these.
std::vector<BackupTarget> CuePadChange::filesToBackup(SaveContext &ctx) const
{
    using State = CatalogRows::State;
    std::vector<BackupTarget> targets;
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string engine = m_enginePath.toStdString();
    if (m_rows.rekordbox.state == State::Listed) {
        for (const std::string &file :
             deviceLibraryCueFiles(ctx, m_pioneerRoot, rowOf("rekordbox", m_rows.rekordbox).sourceId)) {
            targets.push_back({file, Label});
        }
    }
    if (m_rows.oneLibrary.state == State::Listed && hasOneLibrary(pioneer)) {
        targets.push_back({infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label});
        for (const std::int64_t row : m_rows.oneLibrary.ids) {
            for (const std::string &file : oneLibraryCueFiles(ctx, pioneer, std::to_string(row))) {
                targets.push_back({file, Label});
            }
        }
    }
    if (m_rows.engine.state == State::Listed && !engine.empty() && mayBeThere(engineDbOf(engine))) {
        targets.push_back({engineDbOf(engine), Label});
    }
    // One record of where a track's cues were first for all its libraries.
    const bool onRekordbox = m_rows.rekordbox.state == State::Listed || m_rows.oneLibrary.state == State::Listed;
    if (auto origins = cueOriginsBackupTarget(onRekordbox ? pioneer : engine, rowOf("rekordbox", {}), Label)) {
        targets.push_back(*origins);
    }
    return targets;
}

std::vector<RekordboxWrite> CuePadChange::rekordboxWrites() const
{
    if (!m_rekordboxCues) {
        return {};
    }
    RekordboxWrite write;
    write.filePath = m_filePath;
    write.cues = m_rekordboxCues;
    write.cuesBefore = m_rekordboxCuesBefore;
    return {std::move(write)};
}

// The name and colour of the edit as the library gets them: Engine the pad's
// own colour for none.
domain::CueLabel CuePadChange::labelFor(const std::string &format) const
{
    domain::CueLabel label{m_edit.name, m_edit.color};
    const bool none = label.color ? label.color->empty() : m_edit.kind == PadEdit::Kind::Set;
    if (format == "engine" && none) {
        label.color = enginePadColour(m_edit.pad);
    }
    return label;
}

void CuePadChange::edit(Library &library) const
{
    const bool engine = library.row.format == "engine";
    library.after = library.now;
    if (splitsPad(m_edit.kind)) {
        // The loop on the pad, or its hot cue: the one the edit moves or
        // takes away. Every other entry stays as it is.
        const bool loop = m_edit.kind != PadEdit::Kind::KeepLoop;
        const auto one = std::find_if(library.after.begin(), library.after.end(),
                                      [&](const CuePoint &cue) { return isHotOn(cue, m_edit.pad) && cue.isLoop == loop; });
        library.changes = one != library.after.end();
        if (!library.changes) {
            return;
        }
        if (m_edit.kind == PadEdit::Kind::MoveLoop) {
            one->hotCueNumber = m_edit.toPad;
        } else {
            library.after.erase(one);
        }
        return;
    }
    const auto at = std::find_if(library.after.begin(), library.after.end(), [&](const CuePoint &cue) {
        return isHotOn(cue, m_edit.pad) && !(engine && cue.isLoop);
    });
    const bool taken = at != library.after.end();
    // A place inside an MP3's lead-in is before Engine's 0 and goes to 0 there,
    // as every Engine write has it: the cue is then up to some 50 ms later
    // than in rekordbox's libraries, and nothing says so.
    const double positionMs = engine ? std::max(m_edit.positionMs, library.shiftMs) : m_edit.positionMs;
    const domain::CueLabel label = labelFor(library.row.format);
    switch (m_edit.kind) {
    case PadEdit::Kind::Clear:
        if (taken) {
            library.after.erase(at);
        }
        library.changes = taken;
        break;
    case PadEdit::Kind::Move:
        if (taken) {
            // Chosen, not read: a guess the old place was read at ends with
            // it.
            at->positionMs = positionMs;
            at->guessedRateOf.reset();
        }
        [[fallthrough]];
    case PadEdit::Kind::Label:
        if (taken) {
            at->comment = label.name.value_or(at->comment);
            at->color = label.color.value_or(at->color);
        }
        library.changes = taken;
        break;
    case PadEdit::Kind::Set: {
        CuePoint cue;
        cue.kind = CuePoint::Kind::Hot;
        cue.hotCueNumber = m_edit.pad;
        cue.positionMs = positionMs;
        cue.comment = label.name.value_or(std::string());
        cue.color = label.color.value_or(std::string());
        if (taken) {
            *at = std::move(cue);
        } else {
            library.after.push_back(std::move(cue));
        }
        library.changes = true;
        break;
    }
    }
}

QString CuePadChange::plan(SaveContext &ctx, Plan &plan) const
{
    using State = CatalogRows::State;
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string engine = m_enginePath.toStdString();
    if (hasEngine1x(pioneer, engine)) {
        return engine1xRefusal();
    }
    if (const QString why = padEditRefusal(m_edit, m_held, m_rows); !why.isEmpty()) {
        return why;
    }

    // The rows as they are now, in every library on the stick.
    TrackRows now;
    std::unique_ptr<rb::PdbRowWriter> pdb;
    if (hasPdb(pioneer)) {
        const FormatWriteSession *existing = existingFormatWriteSession(ctx, "rekordbox", pioneer);
        pdb = std::make_unique<rb::PdbRowWriter>(exportPdbOf(existing ? existing->writeRoot() : pioneer));
        now.rekordbox = pdbRows(*pdb, pioneer, m_filePath, askWhoseRow(ctx).folders);
    }
    if (hasOneLibrary(pioneer)) {
        // Asked as well when it does not list the track: another row of it
        // may name the analysis files written below.
        plan.oneLibraryWriter = &sharedOneLibraryWriter(ctx, pioneer);
        now.oneLibrary = oneLibraryRowsNow(ctx, pioneer, m_filePath, true);
    }
    if (hasEngine(engine)) {
        if (m_rows.engine.state == State::Listed) {
            plan.engineSession = &sharedFormatWriteSession(ctx, "engine", engine, 0, Label);
        }
        now.engine = engineRowsNow(ctx, engine, m_filePath, plan.engineSession);
    }
    for (const auto &[format, then, row] :
         {std::tuple<const char *, const CatalogRows *, const CatalogRows *>{"rekordbox", &m_rows.rekordbox, &now.rekordbox},
          std::tuple<const char *, const CatalogRows *, const CatalogRows *>{"onelibrary", &m_rows.oneLibrary, &now.oneLibrary},
          std::tuple<const char *, const CatalogRows *, const CatalogRows *>{"engine", &m_rows.engine, &now.engine}}) {
        if (row->state == State::NotTold) {
            return rowsRefusal(now);
        }
        const bool wasListed = then->state == State::Listed;
        if (row->state == State::Ambiguous || wasListed != (row->state == State::Listed)
            || (wasListed && (row->spelling != then->spelling || row->ids.size() != then->ids.size()))) {
            return QStringLiteral("%1 does not list it the way it did when you made this change. Open Browse Library "
                                  "again, then make the change again.")
                .arg(formatLabel(format));
        }
        if (row->state == State::NotListed) {
            plan.without << formatLabel(format);
        }
    }

    plan.besideNotTold = now.besideNotTold();

    if (now.rekordbox.state == State::Listed) {
        Library library{rowOf("rekordbox", now.rekordbox), pioneer};
        library.files = deviceLibraryCueFiles(ctx, m_pioneerRoot, library.row.sourceId);
        const auto id = static_cast<std::uint32_t>(now.rekordbox.ids.front());
        const auto *index = sharedAnlzPathIndex(ctx, m_pioneerRoot);
        library.row.analysisFile =
            (index ? index->pathFor(id) : rb::findAnlzPathForTrackId(pioneer, id)).value_or(std::string());
        plan.rekordbox = std::move(library);
    }
    if (now.oneLibrary.state == State::Listed) {
        // write() writes every row naming the first one's analysis file. A
        // row naming another, or none, would keep its old cue points.
        if (plan.oneLibraryWriter->contentIdsWithAnalysisOf(now.oneLibrary.ids.front()).size() != now.oneLibrary.ids.size()) {
            return severalWithTheirOwnCues(now.oneLibrary.ids.size());
        }
        Library library{rowOf("onelibrary", now.oneLibrary), pioneer};
        library.files = plan.oneLibraryWriter->cueFilesForContent(now.oneLibrary.ids.front());
        library.row.analysisFile =
            plan.oneLibraryWriter->analysisPathOf(now.oneLibrary.ids.front()).value_or(std::string());
        plan.oneLibrary = std::move(library);
    }
    for (std::optional<Library> *part : {&plan.rekordbox, &plan.oneLibrary}) {
        if (!*part) {
            continue;
        }
        Library &library = **part;
        if (const QString why = cueFilesRefusal(library.row.format, library.files); !why.isEmpty()) {
            return why;
        }
        const std::vector<std::uint32_t> ownPdb(now.rekordbox.ids.begin(), now.rekordbox.ids.end());
        if (const auto other = rowOfAnotherFileNaming({library.row.analysisFile}, pioneer, m_filePath, pdb.get(), ownPdb,
                                                      plan.oneLibraryWriter, now.oneLibrary.ids)) {
            return QStringLiteral("%1 uses the same analysis file, and its cue points would change too. Export both tracks "
                                  "again from rekordbox, then make the change again.")
                .arg(rowOfAnotherFileWords(*other));
        }
        // Any list of the two files that is damaged: the pad may be in it.
        const auto lists = rb::hotCuePadOf(pioneer, library.row.analysisFile, m_edit.pad);
        const std::optional<std::vector<CuePoint>> cues =
            lists ? cuesOnStickNow(ctx, pioneer, library.row, nullptr) : std::nullopt;
        if (!cues) {
            return damagedLists(library.row.format);
        }
        const rb::PadInLists &held = library.row.format == "rekordbox" ? m_held.rekordbox : m_held.oneLibrary;
        const bool splits = splitsPad(m_edit.kind);
        if ((splits ? lists->twiceOfAKind || lists->cueAndLoop() != held.cueAndLoop() : lists->twice)
            || !padSinceStaged(held.newer, lists->newer) || !padSinceStaged(held.older, lists->older)
            || !padSinceStaged(held.newerLoop, lists->newerLoop) || !padSinceStaged(held.olderLoop, lists->olderLoop)) {
            return changedSince(m_edit.pad, formatLabel(library.row.format));
        }
        if (m_edit.kind == PadEdit::Kind::MoveLoop) {
            const auto there = rb::hotCuePadOf(pioneer, library.row.analysisFile, m_edit.toPad);
            if (!there || there->any() || there->twice) {
                return padTakenSince(m_edit.toPad, formatLabel(library.row.format));
            }
        }
        // OneLibrary's cue table, asked here and not while writing: what it
        // has on the pads leaves this track alone, with its own reason.
        if (splits && library.row.format == "onelibrary") {
            const CueAndLoop named = *cueAndLoopOn(m_held);
            for (const std::int64_t id : plan.oneLibraryWriter->contentIdsWithAnalysisOf(std::stoll(library.row.sourceId))) {
                if (const QString why = cueTableRefusal(plan.oneLibraryWriter->cueTableOf(id), m_edit, named); !why.isEmpty()) {
                    return why;
                }
            }
        }
        library.now = *cues;
        edit(library);
    }
    if (now.engine.state == State::Listed) {
        Library library{rowOf("engine", now.engine), engine};
        plan.engineWriter =
            std::make_unique<infrastructure::engine::LibdjinteropEngineCueWriter>(plan.engineSession->writeRoot());
        // The scratch copy holds the database, not the audio.
        plan.engineWriter->setAudioRoot(plan.engineSession->realRoot());
        useSaveLeadIns(ctx, *plan.engineWriter, plan.engineSession->realRoot());
        // Throws for a pad the page read at a guessed sample rate, as reading
        // the row's cues and requireCueRate() do when nothing says its rate:
        // the track is then left alone (#433).
        if (m_held.engine) {
            requirePlacedCues(ctx, engine, library.row, {*m_held.engine});
        }
        library.now = cuesOnStickNow(ctx, engine, library.row, plan.engineWriter.get()).value();
        library.shiftMs = plan.engineWriter->storedCuesShiftMs(library.row.sourceId);
        if (!padSinceStaged(m_held.engine, cueOnPad(library.now, m_edit.pad, "engine"))
            || (splitsPad(m_edit.kind) && !padSinceStaged(m_held.engineLoop, loopOnPad(library.now, m_edit.pad)))) {
            return changedSince(m_edit.pad, formatLabel("engine"));
        }
        if (m_edit.kind == PadEdit::Kind::MoveLoop
            && std::any_of(library.now.begin(), library.now.end(),
                           [&](const CuePoint &cue) { return isHotOn(cue, m_edit.toPad); })) {
            return padTakenSince(m_edit.toPad, formatLabel("engine"));
        }
        // The write gives Engine's list eight pads: one above would go.
        if (std::any_of(library.now.begin(), library.now.end(), [](const CuePoint &cue) {
                return cue.kind == CuePoint::Kind::Hot && !cue.isLoop && (cue.hotCueNumber < 1 || cue.hotCueNumber > Pads);
            })) {
            return QStringLiteral("%1 has a hot cue for it beyond pad %2, which this change would lose. Remove that one in "
                                  "Engine DJ, open Browse Library again, then make the change again.")
                .arg(formatLabel("engine"))
                .arg(Pads);
        }
        edit(library);
        if (library.changes && (m_edit.kind == PadEdit::Kind::Set || m_edit.kind == PadEdit::Kind::Move)) {
            plan.engineWriter->requireCueRate(library.row.sourceId);
        }
        plan.engine = std::move(library);
    }
    // Here, not in write(): a record that cannot be backed up leaves the
    // track alone. A cue that only has another name is where it was.
    for (const std::optional<Library> *part : {&plan.rekordbox, &plan.oneLibrary, &plan.engine}) {
        if (!*part) {
            continue;
        }
        if (m_edit.kind != PadEdit::Kind::Label) {
            endCueOrigins(ctx, (*part)->root, (*part)->row, m_edit.pad);
            if (m_edit.kind == PadEdit::Kind::MoveLoop) {
                endCueOrigins(ctx, (*part)->root, (*part)->row, m_edit.toPad);
            }
        } else if ((*part)->changes) {
            const std::string &format = (*part)->row.format;
            labelCueOrigins(ctx, (*part)->root, (*part)->row, m_edit.pad, asRead(labelFor(format), format));
        }
    }
    return {};
}

void CuePadChange::write(SaveContext &ctx, Plan &plan, QString &at)
{
    // A cue that moves is the entry it was, at another place.
    const bool moves = m_edit.kind == PadEdit::Kind::Move;
    const bool labels = m_edit.kind == PadEdit::Kind::Label;
    const auto padOf = [&](const Library &library) { return cueOnPad(library.after, m_edit.pad, library.row.format); };
    if (plan.rekordbox && plan.rekordbox->changes) {
        const Library &library = *plan.rekordbox;
        at = formatLabel("rekordbox");
        for (const std::string &file : library.files) {
            ctx.backupOnce(file, Label);
        }
        rb::RekordboxCueWriter writer(library.root);
        const domain::CueLabel label = labelFor(library.row.format);
        if (splitsPad(m_edit.kind)) {
            writer.splitHotCuePad(library.row.analysisFile, m_edit.pad, splitOf(m_edit.kind), m_edit.toPad);
        } else if (labels) {
            writer.labelHotCuePad(library.row.analysisFile, m_edit.pad, label);
        } else {
            writer.writeHotCuePad(library.row.analysisFile, m_edit.pad, padOf(library), moves, label);
        }
        m_rekordboxCues = library.after;
        m_rekordboxCuesBefore = library.now;
    }
    if (plan.oneLibrary && plan.oneLibrary->changes) {
        const Library &library = *plan.oneLibrary;
        at = formatLabel("onelibrary");
        ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(library.root), Label);
        for (const std::string &file : library.files) {
            ctx.backupOnce(file, Label);
        }
        infrastructure::onelibrary::OneLibraryCueWriter &writer = *plan.oneLibraryWriter;
        const std::vector<std::int64_t> rows = writer.contentIdsWithAnalysisOf(std::stoll(library.row.sourceId));
        const domain::CueLabel label = labelFor(library.row.format);
        if (splitsPad(m_edit.kind)) {
            writer.splitHotCuePadForContents(rows, m_edit.pad, splitOf(m_edit.kind), m_edit.toPad);
        } else if (labels) {
            writer.labelHotCuePadForContents(rows, m_edit.pad, label);
        } else {
            writer.writeHotCuePadForContents(rows, m_edit.pad, padOf(library), moves, label);
        }
        if (!plan.rekordbox) {
            m_rekordboxCues = library.after;
            m_rekordboxCuesBefore = library.now;
        }
    }
    if (plan.engine && plan.engine->changes) {
        const Library &library = *plan.engine;
        at = formatLabel("engine");
        std::optional<CuePoint> cue = padOf(library);
        if (cue) {
            cue->positionMs -= library.shiftMs;
        }
        if (m_edit.kind == PadEdit::Kind::MoveLoop) {
            plan.engineWriter->moveEngineLoop(library.row.sourceId, m_edit.pad, m_edit.toPad);
        } else if (m_edit.kind == PadEdit::Kind::KeepHot) {
            plan.engineWriter->moveEngineLoop(library.row.sourceId, m_edit.pad, std::nullopt);
        } else if (m_edit.kind == PadEdit::Kind::KeepLoop) {
            plan.engineWriter->writeEngineStoredHotCue(library.row.sourceId, m_edit.pad, std::nullopt);
        } else if (labels) {
            plan.engineWriter->labelEngineHotCue(library.row.sourceId, m_edit.pad, labelFor(library.row.format));
        } else {
            plan.engineWriter->writeEngineStoredHotCue(library.row.sourceId, m_edit.pad, cue);
        }
        plan.engineSession->noteItemApplied();
    }
}

ChangeOutcome CuePadChange::apply(SaveContext &ctx)
{
    m_rekordboxCues.reset();
    m_whyLeftAlone.clear();
    const QString title = subject();
    // The raw text goes to the log, for whoever is asked about it.
    const auto logged = [&](const std::exception &e) {
        ctx.log().record(std::string(Label) + ": \"" + title.toStdString() + "\": " + e.what());
    };
    Plan plan;
    QString why;
    try {
        why = this->plan(ctx, plan);
    } catch (const std::exception &e) {
        if (isStickFull(e)) {
            throw;  // the save has the words for it
        }
        logged(e);
        why = engineRowRefusal(e);
        const auto there = [](const QString &library) {
            std::error_code ec;
            return !library.isEmpty() && std::filesystem::exists(pathFromUtf8(library.toStdString()), ec);
        };
        if (why.isEmpty() && !there(m_pioneerRoot) && !there(m_enginePath)) {
            return ChangeOutcome::failure(QStringLiteral("Hot cue %1 of \"%2\" was not written: the stick is not there any "
                                                         "more. Put it back in, then save again.")
                                              .arg(QString::number(m_edit.pad), title));
        }
        if (why.isEmpty()) {
            why = QStringLiteral("Seabass could not read all it has to know about the track first. Take the stick out and put "
                                 "it back in, then make the change again. The stick's log has the details.");
        }
    }
    if (!why.isEmpty()) {
        m_whyLeftAlone = why;
        ctx.addSummaryNote(QStringLiteral("\"%1\" was left alone in every library: %2").arg(title, why));
        ctx.log().record(std::string(Label) + ": left \"" + title.toStdString() + "\" alone: " + why.toStdString());
        return ChangeOutcome::leaveAlone();
    }

    // Now, not after the save: Add Cue, in the same save, writes a whole list
    // as the catalog cache has it, and the cache's own check can miss a write
    // (2 second times on FAT32). Also after a write that failed: what a page
    // read of it meanwhile goes back.
    const auto dropCachedCatalogs = [&] {
        LibraryCatalogCache &catalogs = LibraryCatalogCache::instance();
        if ((plan.rekordbox && plan.rekordbox->changes) || (plan.oneLibrary && plan.oneLibrary->changes)) {
            catalogs.invalidateWithOneLibraryMirror("rekordbox", m_pioneerRoot.toStdString());
        }
        if (plan.engine && plan.engine->changes) {
            catalogs.invalidate("engine", m_enginePath.toStdString());
        }
    };
    QString at;
    try {
        write(ctx, plan, at);
        dropCachedCatalogs();
    } catch (const std::exception &e) {
        dropCachedCatalogs();
        m_rekordboxCues.reset();
        if (isStickFull(e)) {
            throw;
        }
        logged(e);
        return ChangeOutcome::failure(QStringLiteral("Hot cue %1 of \"%2\" could not be written in %3. The save stops here "
                                                     "and puts back what it wrote, so the libraries stay in agreement. Check "
                                                     "that the stick is in and not write protected, then save again. The "
                                                     "stick's log has the details.")
                                          .arg(QString::number(m_edit.pad), title, at));
    }

    // A pad that was free where the cue of another library moved or went.
    for (const auto &[format, part] : {std::pair<const char *, const std::optional<Library> *>{"rekordbox", &plan.rekordbox},
                                       std::pair<const char *, const std::optional<Library> *>{"onelibrary", &plan.oneLibrary},
                                       std::pair<const char *, const std::optional<Library> *>{"engine", &plan.engine}}) {
        if (*part && !(*part)->changes && splitsPad(m_edit.kind)) {
            const QString name = formatLabel(format);
            ctx.addSummaryInfo(QStringLiteral("\"%1\" has no %2 on pad %3 in %4, so nothing changed there.")
                                   .arg(title, m_edit.kind == PadEdit::Kind::KeepLoop ? QStringLiteral("hot cue")
                                                                                      : QStringLiteral("loop"),
                                        QString::number(m_edit.pad), name),
                               QStringLiteral("nothing to separate on pad %1 in %2").arg(QString::number(m_edit.pad), name));
        } else if (*part && !(*part)->changes) {
            const QString name = formatLabel(format);
            ctx.addSummaryInfo(QStringLiteral("\"%1\" has no hot cue %2 in %3, so nothing changed there.")
                                   .arg(title, QString::number(m_edit.pad), name),
                               QStringLiteral("no hot cue %1 in %2").arg(QString::number(m_edit.pad), name));
        }
    }
    for (const QString &name : plan.without) {
        ctx.addSummaryInfo(QStringLiteral("%1 does not list \"%2\", so hot cue %3 was written in the other libraries only.")
                               .arg(name, title, QString::number(m_edit.pad)),
                           QStringLiteral("%1 does not list the track").arg(name));
    }
    noteRowsNotTold(ctx, title, plan.besideNotTold);
    ctx.log().record(std::string(Label) + ": " + description().toStdString());
    return ChangeOutcome::success();
}

bool addCueStagedOn(const QStringList &stagedIds, int pad, const TrackRows &rows, const QString &pioneerRoot,
                    const QString &enginePath)
{
    const auto stagedIn = [&](const char *format, const CatalogRows &row, const QString &root) {
        return std::any_of(row.ids.begin(), row.ids.end(), [&](std::int64_t id) {
            return stagedIds.contains(AddCueChange::idForPad(QString::fromLatin1(format), root, QString::number(id), pad));
        });
    };
    return stagedIn("rekordbox", rows.rekordbox, pioneerRoot) || stagedIn("onelibrary", rows.oneLibrary, pioneerRoot)
        || stagedIn("engine", rows.engine, enginePath);
}

bool padEditStagedOn(const QStringList &stagedIds, int pad, const std::string &filePath)
{
    const QString id = CuePadChange::idFor(pad, filePath);
    return stagedIds.contains(id)
        || !stagedUnderAnotherSpelling(stagedIds, id, filePath, [&](const std::string &other) {
                return sameTrackFile(filePath, other);
            }).isEmpty();
}

}  // namespace seabass::gui
