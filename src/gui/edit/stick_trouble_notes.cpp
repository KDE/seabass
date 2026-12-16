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

std::function<bool(const std::string &)> &stillWritableForTesting()
{
    static std::function<bool(const std::string &)> answer;
    return answer;
}

// A pulled stick fails its writes a moment before the system takes its
// device away.
constexpr std::chrono::seconds PulledStickIsGoneAfter{3};

bool stillThereAndWritable(const std::string &stickRoot, const std::string &stickLabel, const StickWriteKey &stick)
{
    std::function<bool(const std::string &)> answer;
    {
        const std::lock_guard<std::mutex> lock(answerMutex());
        answer = stillWritableForTesting();
    }
    if (answer) {
        return answer(stickRoot);
    }
    std::this_thread::sleep_for(PulledStickIsGoneAfter);
    // deviceReadOnly() has no answer for a device that is gone, though its
    // mount is still listed.
    if (infrastructure::media::deviceReadOnly(stickRoot) != false
        || infrastructure::media::mountedReadOnly(stickRoot) != false) {
        return false;
    }
    const auto now = stickWriteKeyFor(stickRoot, stickLabel);
    return now && now->stickIdentifier == stick.stickIdentifier;
}

}  // namespace

const char *const StickGaveWriteErrors =
    "The stick gave errors while it was written to, so it is probably worn out. Don't take it to a gig: back it up now "
    "and copy your music to a new stick.";

void setStickStillWritableForTesting(std::function<bool(const std::string &stickRoot)> answer)
{
    const std::lock_guard<std::mutex> lock(answerMutex());
    stillWritableForTesting() = std::move(answer);
}

bool noteWriteErrorsOfSave(const std::string &stickRoot, const std::string &stickLabel,
                           const std::optional<StickWriteKey> &stick)
{
    if (infrastructure::takeDeviceWriteErrorsUnder(stickRoot) == 0 || !stick) {
        return false;
    }
    try {
        if (!stillThereAndWritable(stickRoot, stickLabel, *stick)) {
            qCInfo(lcStickTrouble) << "write errors, but the stick went or turned read-only: not held against it";
            return false;
        }
    } catch (const std::exception &e) {
        qCWarning(lcStickTrouble) << "write errors, and the stick could not be asked:" << e.what();
        return false;
    }
    noteStickTrouble(stick, domain::StickTroubleNote::Event::WriteError);
    return true;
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
    return domain::stickTroubleFor(state, notes, QDateTime::currentSecsSinceEpoch());
}

void noteStickTrouble(const std::optional<StickWriteKey> &stick, domain::StickTroubleNote::Event event)
{
    if (!stick) {
        return;
    }
    try {
        infrastructure::local::StickTroubleHistory().append(stick->stickIdentifier,
                                                            {QDateTime::currentSecsSinceEpoch(), event});
    } catch (const std::exception &e) {
        qCWarning(lcStickTrouble) << "could not note what went wrong with the stick:" << e.what();
    }
}

}  // namespace seabass::gui
