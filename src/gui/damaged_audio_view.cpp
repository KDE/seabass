// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/damaged_audio_view.hpp"

#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <utility>

#include "application/path_key.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "gui/edit/damaged_audio.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{

namespace fs = std::filesystem;

// What the ledger says of one track with something said: the field, and
// which libraries hold Seabass's grid of that decode.
struct Said
{
    std::string field;
    bool inRekordbox = false;
    bool inEngine = false;
};

// One stick's ledger as last read: its file's size and time then, and
// each track with something said.
struct ReadLedger
{
    std::uintmax_t size = 0;
    fs::file_time_type written{};
    std::map<std::string, Said> said;
};

std::mutex &cacheMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::map<std::string, ReadLedger> &cache()
{
    static std::map<std::string, ReadLedger> ledgers;
    return ledgers;
}

}  // namespace

std::string damagedAudioRemarkOf(const std::string &format, const std::string &libraryPath,
                                 const std::string &filePath)
{
    try {
        if (libraryPath.empty() || filePath.empty()) {
            return {};
        }
        const std::string root = infrastructure::paths::normalStickRootForCatalogPath(libraryPath);
        const std::string relative = application::stickRelativePathOf(filePath, root);
        if (root.empty() || relative.empty()) {
            return {};
        }
        const std::string key = application::normalizedPathKey(relative);
        const fs::path file = infrastructure::paths::stickAnalysisLedger(pathFromUtf8(root));
        std::error_code ec;
        const std::uintmax_t size = fs::file_size(file, ec);
        if (ec) {
            return {};
        }
        const fs::file_time_type written = fs::last_write_time(file, ec);
        if (ec) {
            return {};
        }
        // The cache is asked and filled under its lock; the ledger is read
        // without it, so a stick that stops answering holds up its own
        // look-up only, never one of another stick. Two look-ups of the same
        // changed ledger at once both read it, and the second's copy takes
        // the first's place: the same file, the same answer.
        const auto lookUp = [&key, &format](const ReadLedger &ledger) -> std::optional<std::string> {
            const auto found = ledger.said.find(key);
            if (found == ledger.said.end()) {
                return std::nullopt;
            }
            // rekordbox's two libraries share the analysis files, so the
            // grid recorded for rekordbox; any other format, or none, is
            // not one the ledger says anything of.
            const bool held = format == "engine"                               ? found->second.inEngine
                              : format == "rekordbox" || format == "onelibrary" ? found->second.inRekordbox
                                                                                : false;
            return held ? std::optional<std::string>(found->second.field) : std::nullopt;
        };
        std::optional<std::string> field;
        bool known = false;
        {
            std::lock_guard<std::mutex> lock(cacheMutex());
            const auto cached = cache().find(root);
            if (cached != cache().end() && cached->second.size == size && cached->second.written == written) {
                known = true;
                field = lookUp(cached->second);
            }
        }
        if (!known) {
            ReadLedger read;
            read.size = size;
            read.written = written;
            std::string error;
            for (const auto &[path, entry] : infrastructure::local::readAnalysisLedger(pathFromUtf8(root), &error)) {
                if (entry.damagedAudio != "-" && entry.damagedAudio != "?") {
                    read.said.emplace(path, Said{entry.damagedAudio, !entry.rekordboxGrid.empty(), !entry.engineGrid.empty()});
                }
            }
            field = lookUp(read);
            std::lock_guard<std::mutex> lock(cacheMutex());
            cache().insert_or_assign(root, std::move(read));
        }
        if (!field) {
            return {};
        }
        const std::optional<DamagedAudio> damaged = damagedAudioFromLedgerField(*field);
        return damaged ? damagedAudioSentence(*damaged) : std::string();
    } catch (const std::exception &) {
        return {};
    }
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

}  // namespace seabass::gui
