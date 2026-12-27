// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

#include "application/backup_stick_note.hpp"

// The note of a backup stick: <stick>/Seabass/backup-of.tsv.gz
// (paths::stickBackupNote, #348).
//
// Format version 1: gzip around tab-separated text, one row per line, made
// like the rekordbox baseline (rekordbox_baseline_file.hpp):
//
//   seabass-backup-stick-note<TAB>1<TAB>updatedAtUnix<TAB>writer
//   s<TAB>main|backup<TAB>serial<TAB>filesystemUuid<TAB>label<TAB>capacityBytes
//   t<TAB>placeOnBackup<TAB>placeOnMain<TAB>sizeOnBackup<TAB>sizeOnMain   (bytes, 0: not known)
//   r<TAB>format<TAB>rating|-<TAB>comment<TAB>genre<TAB>grid<TAB>waveforms
//   c<TAB>hot|memory<TAB>pad<TAB>positionMs<TAB>loop(0|1)<TAB>loopEndMs<TAB>comment
//   p<TAB>format<TAB>folder(0|1)<TAB>title<TAB>...   (the folders above, then its own)
//   m<TAB>placed(0|1)<TAB>placeOnBackup
//   x<TAB>itemKey<TAB>stateOnMain
//   #sha256<TAB>hex-of-everything-above
//
// An r belongs to the t above it, a c to the r, an m to the p. A cue's
// colour is not kept: it never decides whether two cues are the same. Grid
// and waveforms are digests, not the data.
namespace seabass::infrastructure::local
{

inline constexpr int BackupStickNoteFormatVersion = 1;

// nullopt with `error` empty: the stick has no note. nullopt with `error`
// set, naming the file: it has one that is damaged, half there or of another
// version. To the comparison both are no note. `newer` is set to whether it is
// whole and of a later version, which a save should not replace unasked.
//
// `error` is required; a null pointer throws std::invalid_argument.
std::optional<application::BackupStickNote> readBackupStickNote(const std::filesystem::path &stickRoot, std::string *error,
                                                                bool *newer = nullptr);

// Replaces the note: a reader sees the old file or the new one. `beforeWrite`
// gets the file's path (UTF-8) before anything on the stick changes, so that
// a save can back it up. False with `error` set and the old file untouched
// when the note cannot be written as it is or no stick is there now: nothing
// is ever made at the mount point of one that was pulled. `beforeWrite` and
// `error` are required, as in writeRekordboxBaseline().
bool writeBackupStickNote(const std::filesystem::path &stickRoot, const application::BackupStickNote &note,
                          const std::function<void(const std::string &)> &beforeWrite, std::string *error);

}  // namespace seabass::infrastructure::local
