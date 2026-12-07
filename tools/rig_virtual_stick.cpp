// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "rig_virtual_stick.hpp"

#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"

using namespace seabass::infrastructure::onelibrary;

namespace rig
{

void setCueTable(const VirtualStick &stick, const StickTrack &track, const std::vector<DjCue> &cues)
{
    SqlCipherLibrary lib;
    SqlCipherDb db(lib, seabass::pathToUtf8(stick.oneLibrary()), false);
    db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
    SqlCipherStatement find(db, "SELECT content_id FROM content WHERE path = ?");
    find.bindText(1, "/" + track.path);
    if (!find.step()) {
        throw std::runtime_error(track.name + " has no row in exportLibrary.db");
    }
    const std::int64_t id = find.columnInt64(0);
    for (const DjCue &cue : cues) {
        SqlCipherStatement add(db, "INSERT INTO cue (content_id, kind, colorTableIndex, cueComment, isActiveLoop, inUsec, "
                                   "outUsec) VALUES (?, ?, ?, ?, ?, ?, ?)");
        add.bindInt64(1, id);
        add.bindInt64(2, cue.pad);
        add.bindInt64(3, 10 + cue.pad);
        if (cue.nameUtf8.empty()) {
            add.bindNull(4);
        } else {
            add.bindText(4, cue.nameUtf8);
        }
        const std::int64_t in = std::llround(cue.ms * 1000.0);
        add.bindInt64(5, cue.endMs ? 1 : 0);
        add.bindInt64(6, in);
        add.bindInt64(7, cue.endMs ? std::int64_t{cue.endMs} * 1000 : in);
        add.run();
    }
}

void writePlainOneLibrary(const VirtualStick &stick, const fs::path &plain)
{
    SqlCipherLibrary lib;
    SqlCipherDb db(lib, seabass::pathToUtf8(stick.oneLibrary()), false);
    db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
    db.exec("ATTACH DATABASE '" + seabass::pathToUtf8(plain) + "' AS plain KEY '';");
    db.exec("SELECT sqlcipher_export('plain');");
    db.exec("DETACH DATABASE plain;");
}

}  // namespace rig
