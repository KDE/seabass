// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/stick_trouble_notes.hpp"

#include <QDateTime>
#include <QLoggingCategory>

#include <chrono>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/local/stick_trouble_history.hpp"
#include "infrastructure/media/filesystem_health.hpp"

Q_LOGGING_CATEGORY(lcStickTrouble, "seabass.stick.trouble")

namespace seabass::gui
{

namespace
{

std::mutex &answerMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::function<domain::StickTrouble(const std::string &)> &answerForTesting()
{
    static std::function<domain::StickTrouble(const std::string &)> answer;
    return answer;
}

std::function<std::int64_t()> &clockForTesting()
{
    static std::function<std::int64_t()> clock;
    return clock;
}

std::int64_t nowUnix()
{
    const std::lock_guard<std::mutex> lock(answerMutex());
    return clockForTesting() ? clockForTesting()() : QDateTime::currentSecsSinceEpoch();
}

using infrastructure::media::MountedDevice;

std::function<std::optional<MountedDevice>(const std::string &)> &deviceForTesting()
{
    static std::function<std::optional<MountedDevice>(const std::string &)> answer;
    return answer;
}

// `afterwards`: the save is over, and the system gets its moment to notice
// that the stick is gone.
std::optional<MountedDevice> deviceAt(const std::string &stickRoot, bool afterwards)
{
    constexpr std::chrono::seconds PulledStickIsGoneAfter{3};
    std::function<std::optional<MountedDevice>(const std::string &)> answer;
    {
        const std::lock_guard<std::mutex> lock(answerMutex());
        answer = deviceForTesting();
    }
    if (answer) {
        return answer(stickRoot);
    }
    if (afterwards) {
        std::this_thread::sleep_for(PulledStickIsGoneAfter);
    }
    return infrastructure::media::mountedDevice(stickRoot);
}

// On other file systems an I/O error can be damage that leaves the stick
// writable (NTFS, HFS+), which is not the stick's.
bool errorsTellOfTheDevice(const MountedDevice &device)
{
    return !device.mountedReadOnly && !device.deviceReadOnly
        && (device.filesystem == "vfat" || device.filesystem == "exfat" || device.filesystem == "msdos");
}

}  // namespace

const char *const StickGaveAWriteError =
    "The stick gave an error while it was written to. A loose plug or a USB hub can do that, and so can a stick that is "
    "wearing out. Back it up, plug it straight into the computer and save again. If it happens again, don't take this "
    "stick to a gig.";
const char *const StickGaveWriteErrors =
    "The stick keeps giving errors when it is written to, so it is probably worn out. Don't take it to a gig: back it "
    "up now and copy your music to a new stick.";

void setMountedDeviceForTesting(std::function<std::optional<MountedDevice>(const std::string &stickRoot)> answer)
{
    const std::lock_guard<std::mutex> lock(answerMutex());
    deviceForTesting() = std::move(answer);
}

SaveStickWatch::SaveStickWatch(std::string stickRoot, std::optional<StickWriteKey> stick)
    : m_stickRoot(std::move(stickRoot)), m_stick(std::move(stick)), m_before(deviceAt(m_stickRoot, false)),
      m_errors(m_stickRoot)
{
}

std::string SaveStickWatch::failed()
{
    if (m_errors.count() == 0 || !m_stick || !m_before || !errorsTellOfTheDevice(*m_before)) {
        return {};
    }
    try {
        if (deviceAt(m_stickRoot, true) != m_before) {
            qCInfo(lcStickTrouble) << "write errors, but the stick went, was replaced or turned read-only: not held "
                                      "against it";
            return {};
        }
        noteStickTrouble(m_stick, domain::StickTroubleNote::Event::WriteError);
        // As it stands now, for a stick that takes writes: by its notes.
        const auto notes = infrastructure::local::StickTroubleHistory().forStick(m_stick->stickIdentifier);
        return domain::stickTroubleFor({}, notes, nowUnix())
                == domain::StickTrouble::ProbablyWornOut
            ? StickGaveWriteErrors
            : StickGaveAWriteError;
    } catch (const std::exception &e) {
        qCWarning(lcStickTrouble) << "write errors, and the stick could not be asked:" << e.what();
        return {};
    }
}

void SaveStickWatch::landed()
{
    if (!m_stick || m_errors.count() > 0 || m_errors.landed() == 0) {
        return;
    }
    try {
        const auto notes = infrastructure::local::StickTroubleHistory().forStick(m_stick->stickIdentifier);
        if (domain::standingWriteErrors(notes, nowUnix()) > 0) {
            noteStickTrouble(m_stick, domain::StickTroubleNote::Event::CleanSave);
        }
    } catch (const std::exception &e) {
        qCWarning(lcStickTrouble) << "could not read what went wrong with the stick before:" << e.what();
    }
}

void setStickTroubleClockForTesting(std::function<std::int64_t()> clock)
{
    const std::lock_guard<std::mutex> lock(answerMutex());
    clockForTesting() = std::move(clock);
}

void setStickTroubleForTesting(std::function<domain::StickTrouble(const std::string &stickRoot)> answer)
{
    const std::lock_guard<std::mutex> lock(answerMutex());
    answerForTesting() = std::move(answer);
}

domain::StickTrouble stickTroubleNow(const std::string &stickRoot, const std::string &stickLabel, bool isSdCard)
{
    {
        const std::lock_guard<std::mutex> lock(answerMutex());
        if (answerForTesting()) {
            return answerForTesting()(stickRoot);
        }
    }
    domain::StickWriteState state;
    state.mountedReadOnly = infrastructure::media::isMountedReadOnly(stickRoot);
    state.deviceReadOnly = infrastructure::media::deviceReadOnly(stickRoot);
    state.isSdCard = isSdCard;
    std::vector<domain::StickTroubleNote> notes;
    try {
        if (const auto key = stickWriteKeyFor(stickRoot, stickLabel)) {
            notes = infrastructure::local::StickTroubleHistory().forStick(key->stickIdentifier);
        }
    } catch (const std::exception &e) {
        qCWarning(lcStickTrouble) << "could not read what went wrong with the stick before:" << e.what();
    }
    return domain::stickTroubleFor(state, notes, nowUnix());
}

bool readErrorsNoted(const std::optional<StickWriteKey> &stick)
{
    if (!stick) {
        return false;
    }
    try {
        const std::int64_t since = nowUnix() - domain::NotesCountSeconds;
        for (const auto &note : infrastructure::local::StickTroubleHistory().forStick(stick->stickIdentifier)) {
            if (note.event == domain::StickTroubleNote::Event::ReadError && note.atUnix >= since) {
                return true;
            }
        }
    } catch (const std::exception &e) {
        qCWarning(lcStickTrouble) << "could not read what went wrong with the stick before:" << e.what();
    }
    return false;
}

void noteStickTrouble(const std::optional<StickWriteKey> &stick, domain::StickTroubleNote::Event event)
{
    if (!stick) {
        return;
    }
    try {
        infrastructure::local::StickTroubleHistory().append(stick->stickIdentifier,
                                                            {nowUnix(), event});
    } catch (const std::exception &e) {
        qCWarning(lcStickTrouble) << "could not note what went wrong with the stick:" << e.what();
    }
}

}  // namespace seabass::gui
