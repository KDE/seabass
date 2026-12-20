// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/stick_write_costs.hpp"

#include <QDateTime>
#include <QLoggingCategory>

#include <exception>
#include <mutex>

#include "infrastructure/local/stick_performance_history.hpp"
#include "infrastructure/local/stick_write_speed_history.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"

Q_LOGGING_CATEGORY(lcWriteSpeed, "seabass.save.writespeed")

namespace seabass::gui
{

namespace
{

std::mutex &lookupMutex()
{
    static std::mutex m;
    return m;
}

std::function<std::optional<StickWriteKey>(const std::string &)> &lookupForTesting()
{
    static std::function<std::optional<StickWriteKey>(const std::string &)> lookup;
    return lookup;
}

std::string nowUtc()
{
    return QDateTime::currentDateTimeUtc().toString(Qt::ISODate).toStdString();
}

}  // namespace

void setStickWriteKeyLookupForTesting(std::function<std::optional<StickWriteKey>(const std::string &)> lookup)
{
    const std::lock_guard<std::mutex> lock(lookupMutex());
    lookupForTesting() = std::move(lookup);
}

std::optional<StickWriteKey> stickWriteKeyFor(const std::string &stickRoot, const std::string &stickLabel)
{
    {
        const std::lock_guard<std::mutex> lock(lookupMutex());
        if (lookupForTesting()) {
            return lookupForTesting()(stickRoot);
        }
    }
    const auto info = infrastructure::system::readStickHardwareInfo(stickRoot, stickLabel);
    if (info.identifierIsFallback || info.stickIdentifier.empty()) {
        return std::nullopt;
    }
    return StickWriteKey{info.stickIdentifier, domain::StickPort{info.usbPort, info.usbSpeedMbps}, info.usbGeneration,
                         info.computerHasFasterPort};
}

SaveContext::StickWriteCosts loadStickWriteCosts(const StickWriteKey &key)
{
    SaveContext::StickWriteCosts costs;
    try {
        const auto samples = infrastructure::local::StickWriteSpeedHistory().forStick(key.stickIdentifier);
        costs.measured = domain::measuredWriteCostsFor(samples, key.where);
        // The Performance page's newest read speed, at this link speed
        // when it measured one there.
        const auto runs = infrastructure::local::StickPerformanceHistory().forStick(key.stickIdentifier);
        std::optional<double> anyLink;
        for (auto it = runs.rbegin(); it != runs.rend(); ++it) {
            if (it->streamingBytesPerSecond <= 0.0) {
                continue;
            }
            if (it->usbSpeedMbps == key.where.usbSpeedMbps) {
                costs.readBytesPerSec = it->streamingBytesPerSecond;
                break;
            }
            if (!anyLink) {
                anyLink = it->streamingBytesPerSecond;
            }
        }
        if (!costs.readBytesPerSec) {
            costs.readBytesPerSec = anyLink;
        }
    } catch (const std::exception &e) {
        qCWarning(lcWriteSpeed) << "could not read the write speed history:" << e.what();
    }
    return costs;
}

void recordStickWriteMeasurements(const StickWriteKey &key, const SaveContext::WriteMeasurements &m)
{
    const std::string now = nowUtc();
    std::vector<domain::WriteSpeedSample> samples;
    const auto add = [&](const char *kind, double value) {
        samples.push_back({now, key.where.port, key.where.usbSpeedMbps, kind, value});
    };
    if (m.writeBytes > 0 && m.writeSeconds > 0.0) {
        add(domain::WriteSpeedSample::kWrite, static_cast<double>(m.writeBytes) / m.writeSeconds);
    }
    if (m.engineEdits > 0 && m.engineEditSeconds > 0.0) {
        add(domain::WriteSpeedSample::kEngineEdit, m.engineEditSeconds / m.engineEdits);
    }
    if (m.oneLibraryEdits > 0 && m.oneLibraryEditSeconds > 0.0) {
        add(domain::WriteSpeedSample::kOneLibraryEdit, m.oneLibraryEditSeconds / m.oneLibraryEdits);
    }
    if (m.folds > 0 && m.foldSeconds > 0.0) {
        add(domain::WriteSpeedSample::kFold, m.foldSeconds / m.folds);
    }
    if (samples.empty()) {
        return;
    }
    try {
        infrastructure::local::StickWriteSpeedHistory history;
        history.append(key.stickIdentifier, samples);
        if (const auto baseline = domain::nextBaseline(history.forStick(key.stickIdentifier), key.where, now)) {
            history.append(key.stickIdentifier, {*baseline});
        }
    } catch (const std::exception &e) {
        qCWarning(lcWriteSpeed) << "could not keep the save's write speed:" << e.what();
    }
}

std::optional<domain::SlowWriteWarning> slowWriteWarningFor(const StickWriteKey &key)
{
    try {
        return domain::slowWriteWarningFor(infrastructure::local::StickWriteSpeedHistory().forStick(key.stickIdentifier),
                                           key.where, nowUtc());
    } catch (const std::exception &e) {
        qCWarning(lcWriteSpeed) << "could not read the write speed history:" << e.what();
        return std::nullopt;
    }
}

domain::StickSpeedAnswer stickSpeedAnswerFor(const StickWriteKey &key)
{
    domain::StickSpeedAnswer answer;
    try {
        const auto samples = infrastructure::local::StickWriteSpeedHistory().forStick(key.stickIdentifier);
        answer.warning = domain::slowWriteWarningFor(samples, key.where, nowUtc());
        domain::StickSpeedFacts facts;
        facts.linkMbps = key.where.usbSpeedMbps;
        facts.stick = key.generation;
        facts.computerHasFasterPort = key.computerHasFasterPort;
        facts.slowerThanItWas = answer.warning.has_value();
        int saves = 0;
        facts.medianBytesPerSec = domain::recentMedian(samples, key.where, domain::WriteSpeedSample::kWrite,
                                                       domain::kWriteSpeedMedianOf, &saves);
        facts.saves = saves;
        answer.advice = domain::stickSpeedAdviceFor(facts);
        answer.medianBytesPerSec = facts.medianBytesPerSec.value_or(0.0);
    } catch (const std::exception &e) {
        qCWarning(lcWriteSpeed) << "could not read the write speed history:" << e.what();
    }
    return answer;
}

}  // namespace seabass::gui
