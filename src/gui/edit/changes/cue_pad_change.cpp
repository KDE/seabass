// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/cue_pad_change.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <set>
#include <stdexcept>
#include <tuple>
#include <utility>

#include "application/path_key.hpp"
#include "domain/engine_pad_colours.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/stick_full.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/engine/engine_cue_timeline.hpp"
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

std::string enginePadColour(int pad)
{
    const domain::PadColour colour = domain::engineDefaultPadColour(pad);
    char hex[8];
    std::snprintf(hex, sizeof(hex), "#%02X%02X%02X", colour.r, colour.g, colour.b);
    return hex;
}

QString redo()
{
    return QStringLiteral("Look at the track again, then make the change anew.");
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
        throw std::runtime_error("its analysis files could not be opened. Check the stick is still there, then try again.");
    }
    if (state == rb::CueFileState::Damaged) {
        return QStringLiteral("the analysis file %1 keeps its cue points in is damaged or empty. Analyse again repairs "
                              "the file; then make the change again.")
            .arg(formatLabel(format));
    }
    return {};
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
    if (const std::string why = rows.refusal(); !why.empty()) {
        return QString::fromStdString(why) + QStringLiteral(". ") + redo();
    }
    if (edit.pad < 1 || edit.pad > Pads) {
        return QStringLiteral("a player has hot cues 1 to %1, and this is %2. Choose one of them.").arg(Pads).arg(edit.pad);
    }
    for (const auto &[format, row] : {std::pair<const char *, const CatalogRows *>{"rekordbox", &rows.rekordbox},
                                      std::pair<const char *, const CatalogRows *>{"onelibrary", &rows.oneLibrary},
                                      std::pair<const char *, const CatalogRows *>{"engine", &rows.engine}}) {
        // OneLibrary's are written together, if they name one analysis file.
        if (row->state == State::Listed && row->ids.size() != 1 && row != &rows.oneLibrary) {
            return QStringLiteral("%1 lists its file %2 times, and Seabass cannot tell which of them the player uses. "
                                  "Leave it in that library once, then make the change again.")
                .arg(formatLabel(format))
                .arg(row->ids.size());
        }
    }
    if (edit.kind != PadEdit::Kind::Clear) {
        CuePoint cue;
        cue.kind = CuePoint::Kind::Hot;
        cue.hotCueNumber = edit.pad;
        cue.positionMs = edit.positionMs;
        if (!std::isfinite(edit.positionMs) || edit.positionMs < 0.0 || rb::cuesWithNoPlace({cue}).total() != 0) {
            return QStringLiteral("the place chosen is not on the track. Choose another place.");
        }
    }
    for (const auto &[format, on] : {std::pair<const char *, const std::optional<CuePoint> *>{"rekordbox", &held.rekordbox},
                                     std::pair<const char *, const std::optional<CuePoint> *>{"onelibrary", &held.oneLibrary}}) {
        if (*on && (*on)->isLoop) {
            return QStringLiteral("pad %1 holds a loop in %2, and Seabass does not change loops here yet. "
                                  "Choose another pad.")
                .arg(edit.pad)
                .arg(formatLabel(format));
        }
    }
    if (edit.kind != PadEdit::Kind::Set && !held.rekordbox && !held.oneLibrary && !held.engine) {
        return QStringLiteral("no library holds a cue point on pad %1. Choose a pad that has one.").arg(edit.pad);
    }
    return {};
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
    // OneLibrary naming DeviceLibrary's analysis files: one cue list.
    bool sharesDeviceLibrarys = false;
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
};

CuePadChange::CuePadChange(QString pioneerRoot, QString enginePath, std::string filePath, std::string title, PadEdit edit,
                           TrackRows rows, PadHeld held)
    : m_pioneerRoot(std::move(pioneerRoot)),
      m_enginePath(std::move(enginePath)),
      m_filePath(std::move(filePath)),
      m_title(std::move(title)),
      m_edit(std::move(edit)),
      m_rows(std::move(rows)),
      m_held(std::move(held))
{
}

QString CuePadChange::idFor(int pad, const std::string &filePath)
{
    return QStringLiteral("addcue:cue-pad:%1:").arg(pad) + QString::fromStdString(trackPathKey(filePath));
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
    const char *what = m_edit.kind == PadEdit::Kind::Set    ? "Set hot cue %1 of \"%2\""
                       : m_edit.kind == PadEdit::Kind::Move ? "Move hot cue %1 of \"%2\""
                                                            : "Clear hot cue %1 of \"%2\"";
    return QString::fromLatin1(what).arg(QString::number(m_edit.pad), subject());
}

QString CuePadChange::unit() const
{
    return QStringLiteral("hot cues");
}

QString CuePadChange::verb() const
{
    return m_edit.kind == PadEdit::Kind::Set    ? QStringLiteral("set")
           : m_edit.kind == PadEdit::Kind::Move ? QStringLiteral("moved")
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
// apply(), which backs up what it then writes, OneLibrary's own analysis
// files among it: which they are takes opening the database.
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
    return {std::move(write)};
}

// The edit made in the list `library.now`, or why it cannot be.
QString CuePadChange::planCues(Library &library, const std::optional<CuePoint> &held) const
{
    const QString name = formatLabel(library.row.format);
    const bool engine = library.row.format == "engine";
    std::set<int> pads;
    int hot = 0;
    for (const CuePoint &cue : library.now) {
        if (cue.kind == CuePoint::Kind::Hot && !(engine && cue.isLoop)) {
            ++hot;
            pads.insert(cue.hotCueNumber);
        }
    }
    if (static_cast<int>(pads.size()) != hot || (!pads.empty() && (*pads.begin() < 1 || *pads.rbegin() > Pads))) {
        return QStringLiteral("%1 holds hot cues for it that do not fit on pads 1 to %2, and writing the list would lose "
                              "one. Put its hot cues in order in rekordbox, export it again, then make the change again.")
            .arg(name)
            .arg(Pads);
    }
    const std::optional<CuePoint> on = cueOnPad(library.now, m_edit.pad, library.row.format);
    if (!padSinceStaged(held, on)) {
        return QStringLiteral("hot cue %1 in %2 is not what it was when you made this change. ").arg(m_edit.pad).arg(name)
            + redo();
    }
    library.after = library.now;
    const auto at = std::find_if(library.after.begin(), library.after.end(), [&](const CuePoint &cue) {
        return isHotOn(cue, m_edit.pad) && !(engine && cue.isLoop);
    });
    const bool taken = at != library.after.end();
    // A place inside an MP3's lead-in is before Engine's 0 and goes to 0 there,
    // as every Engine write has it: the cue is then up to some 50 ms later
    // than in rekordbox's libraries, and nothing says so. Done here, so that
    // the record of where cues were first has the place written.
    const double positionMs = engine ? std::max(m_edit.positionMs, library.shiftMs) : m_edit.positionMs;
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
            // it. recordCueWrite() asks for the rate this one is written at.
            at->positionMs = positionMs;
            at->guessedRateOf.reset();
        }
        library.changes = taken;
        break;
    case PadEdit::Kind::Set: {
        CuePoint cue;
        cue.kind = CuePoint::Kind::Hot;
        cue.hotCueNumber = m_edit.pad;
        cue.positionMs = positionMs;
        cue.comment = m_edit.name;
        cue.color = m_edit.color.empty() && engine ? enginePadColour(m_edit.pad) : m_edit.color;
        if (taken) {
            *at = std::move(cue);
        } else {
            library.after.push_back(std::move(cue));
        }
        library.changes = true;
        break;
    }
    }
    return {};
}

QString CuePadChange::plan(SaveContext &ctx, Plan &plan) const
{
    using State = CatalogRows::State;
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string engine = m_enginePath.toStdString();
    if (hasEngine1x(pioneer, engine)) {
        return QStringLiteral("the stick has an Engine 1.x library, which Seabass does not write, and the libraries would "
                              "disagree. Let Engine DJ update the library, then make the change again.");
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
        now.rekordbox = pdbRows(*pdb, pioneer, m_filePath);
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
        const bool wasListed = then->state == State::Listed;
        if (row->state == State::Ambiguous || wasListed != (row->state == State::Listed)
            || (wasListed && (row->spelling != then->spelling || row->ids.size() != then->ids.size()))) {
            return QStringLiteral("%1 does not list it the way it did when you made this change. ").arg(formatLabel(format))
                + redo();
        }
        if (row->state == State::NotListed) {
            plan.without << formatLabel(format);
        }
    }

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
            return QStringLiteral("OneLibrary lists its file %1 times, each time with cue points of its own, and Seabass "
                                  "cannot tell which of them the player shows. In rekordbox, remove the track from the "
                                  "stick and export it again; it then has the cue points rekordbox has for it. After that, "
                                  "make the change again.")
                .arg(now.oneLibrary.ids.size());
        }
        Library library{rowOf("onelibrary", now.oneLibrary), pioneer};
        library.files = plan.oneLibraryWriter->cueFilesForContent(now.oneLibrary.ids.front());
        library.row.analysisFile =
            plan.oneLibraryWriter->analysisPathOf(now.oneLibrary.ids.front()).value_or(std::string());
        library.sharesDeviceLibrarys = plan.rekordbox && !library.files.empty() && !plan.rekordbox->files.empty()
            && application::normalizedPathKey(library.files.front())
                == application::normalizedPathKey(plan.rekordbox->files.front());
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
        const auto cues = cuesOnStickNow(ctx, pioneer, library.row, nullptr);
        if (!cues) {
            return QStringLiteral("its cue points in %1 cannot all be read. Analyse again repairs the file; then make the "
                                  "change again.")
                .arg(formatLabel(library.row.format));
        }
        library.now = *cues;
        const bool own = library.row.format == "rekordbox";
        if (const QString why = planCues(library, own ? m_held.rekordbox : m_held.oneLibrary); !why.isEmpty()) {
            return why;
        }
    }
    if (now.engine.state == State::Listed) {
        Library library{rowOf("engine", now.engine), engine};
        plan.engineWriter =
            std::make_unique<infrastructure::engine::LibdjinteropEngineCueWriter>(plan.engineSession->writeRoot());
        // The scratch copy holds the database, not the audio.
        plan.engineWriter->setAudioRoot(plan.engineSession->realRoot());
        useSaveLeadIns(ctx, *plan.engineWriter, plan.engineSession->realRoot());
        // Throws for a pad the page read at a guessed sample rate, as reading
        // the row's cues and recordCueWrite() do when nothing says its rate.
        // The save then leaves the track alone and says why (#433).
        if (m_held.engine) {
            requirePlacedCues(ctx, engine, library.row, {*m_held.engine});
        }
        library.now = cuesOnStickNow(ctx, engine, library.row, plan.engineWriter.get()).value();
        library.shiftMs = plan.engineWriter->storedCuesShiftMs(library.row.sourceId);
        if (const QString why = planCues(library, m_held.engine); !why.isEmpty()) {
            return why;
        }
        plan.engine = std::move(library);
    }
    return {};
}

void CuePadChange::write(SaveContext &ctx, Plan &plan, QString &at)
{
    const std::optional<int> fresh = m_edit.kind == PadEdit::Kind::Set ? std::optional<int>(m_edit.pad) : std::nullopt;
    // A cue that moves is the entry it was, at another place.
    const auto moved = [&](const Library &library) {
        return m_edit.kind == PadEdit::Kind::Move ? rb::movedCues(library.now, library.after) : std::vector<rb::MovedCue>{};
    };
    if (plan.rekordbox && plan.rekordbox->changes) {
        const Library &library = *plan.rekordbox;
        at = formatLabel("rekordbox");
        for (const std::string &file : library.files) {
            ctx.backupOnce(file, Label);
        }
        rb::RekordboxCueWriter writer(library.root, sharedAnlzPathIndex(ctx, m_pioneerRoot));
        writer.setFreshPad(fresh);
        writer.writeHotCuesMoved(library.row.sourceId, library.after, moved(library));
        m_rekordboxCues = library.after;
    }
    if (plan.oneLibrary && plan.oneLibrary->changes) {
        const Library &library = *plan.oneLibrary;
        at = formatLabel("onelibrary");
        ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(library.root), Label);
        for (const std::string &file : library.files) {
            ctx.backupOnce(file, Label);
        }
        const infrastructure::onelibrary::FreshPad freshPad(*plan.oneLibraryWriter, fresh);
        writeOneLibraryRow(*plan.oneLibraryWriter, std::stoll(library.row.sourceId), library.after, moved(library));
        if (!plan.rekordbox) {
            m_rekordboxCues = library.after;
        }
    }
    if (plan.engine && plan.engine->changes) {
        const Library &library = *plan.engine;
        at = formatLabel("engine");
        std::optional<CuePoint> cue = cueOnPad(library.after, m_edit.pad, "engine");
        if (cue) {
            cue->positionMs -= library.shiftMs;
        }
        plan.engineWriter->writeEngineStoredHotCue(library.row.sourceId, m_edit.pad, cue);
        plan.engineSession->noteItemApplied();
    }
}

ChangeOutcome CuePadChange::apply(SaveContext &ctx)
{
    m_rekordboxCues.reset();
    const QString title = subject();
    const auto failed = [&](const QString &where, const QString &why) {
        return ChangeOutcome::failure(QStringLiteral("Could not write hot cue %1 of \"%2\"%3: %4")
                                          .arg(QString::number(m_edit.pad), title,
                                               where.isEmpty() ? QString() : QStringLiteral(" in ") + where, why));
    };
    Plan plan;
    try {
        if (const QString why = this->plan(ctx, plan); !why.isEmpty()) {
            ctx.addSummaryNote(QStringLiteral("\"%1\" was left alone in every library: %2").arg(title, why));
            ctx.log().record(std::string(Label) + ": left \"" + title.toStdString() + "\" alone: " + why.toStdString());
            return ChangeOutcome::leaveAlone();
        }
    } catch (const infrastructure::engine::DamagedEngineRowError &) {
        throw;  // the save says it and goes on
    } catch (const std::exception &e) {
        if (isStickFull(e)) {
            throw;  // the save has the words for it
        }
        return failed({}, QString::fromUtf8(e.what()));
    }

    // Where each cue was first, in every library, before a cue moves in any.
    // One that cannot be recorded leaves no lines of the others either: the
    // save keeps a change's records only once the change is done.
    for (std::optional<Library> *part : {&plan.rekordbox, &plan.oneLibrary, &plan.engine}) {
        if (!*part || !(*part)->changes || (*part)->sharesDeviceLibrarys) {
            continue;
        }
        const Library &library = **part;
        try {
            std::vector<CuePoint> after = library.after;
            infrastructure::engine::shiftCuePositions(after, -library.shiftMs);
            recordCueWrite(ctx, library.root, library.row, std::move(after), Label, plan.engineWriter.get(),
                           CueListTimeline::AsStored);
        } catch (const infrastructure::engine::DamagedEngineRowError &) {
            throw;
        } catch (const std::exception &e) {
            sayOriginsNotRecorded(ctx, Label, library.row, e);
            return ChangeOutcome::leaveAlone();
        }
    }

    QString at;
    try {
        write(ctx, plan, at);
    } catch (const infrastructure::engine::DamagedEngineRowError &) {
        m_rekordboxCues.reset();
        throw;
    } catch (const std::exception &e) {
        m_rekordboxCues.reset();
        if (isStickFull(e)) {
            throw;
        }
        return failed(at, QString::fromUtf8(e.what())
                              + QStringLiteral(". The save stops here and puts back what it wrote, so the libraries stay "
                                               "in agreement."));
    }

    // A pad that was free where the cue of another library moved or went.
    for (const auto &[format, part] : {std::pair<const char *, const std::optional<Library> *>{"rekordbox", &plan.rekordbox},
                                       std::pair<const char *, const std::optional<Library> *>{"onelibrary", &plan.oneLibrary},
                                       std::pair<const char *, const std::optional<Library> *>{"engine", &plan.engine}}) {
        if (*part && !(*part)->changes) {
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
    ctx.log().record(std::string(Label) + ": " + description().toStdString());
    return ChangeOutcome::success();
}

}  // namespace seabass::gui
