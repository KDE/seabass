// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/stick_trouble_notes.hpp"

#include <QDateTime>
#include <QLoggingCategory>

#include <exception>
#include <mutex>
#include <utility>
#include <vector>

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

}  // namespace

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
