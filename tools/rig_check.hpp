// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// How the rig's checks on a virtual stick say what they found: one
// "RIG RESULT: A1 <what>: PASS|FAIL" line for each thing asked, all named
// up front, so that one that was not reached is a FAIL.

#include <QElapsedTimer>
#include <QEventLoop>
#include <QTimer>

#include <algorithm>
#include <functional>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace rig
{

class Check
{
public:
    Check(std::string id, std::vector<std::string> names) : m_id(std::move(id)), m_names(std::move(names)) {}

    bool is(const std::string &name, bool ok)
    {
        if (std::find(m_names.begin(), m_names.end(), name) == m_names.end()) {
            throw std::logic_error("\"" + name + "\" was not named up front");
        }
        std::cout << "RIG RESULT: " << m_id << " " << name << ": " << (ok ? "PASS" : "FAIL") << std::endl;
        m_seen.insert(name);
        m_ok = m_ok && ok;
        return ok;
    }
    // `problems` said first; none is a PASS.
    bool none(const std::string &name, const std::vector<std::string> &problems)
    {
        constexpr std::size_t Said = 12;
        for (std::size_t i = 0; i < std::min(problems.size(), Said); ++i) {
            std::cout << "  " << problems[i] << "\n";
        }
        if (problems.size() > Said) {
            std::cout << "  and " << problems.size() - Said << " more\n";
        }
        return is(name, problems.empty());
    }
    bool finish()
    {
        for (const std::string &name : m_names) {
            if (!m_seen.count(name)) {
                std::cout << "RIG RESULT: " << m_id << " " << name << ": FAIL (it never ran)\n";
                m_ok = false;
            }
        }
        return m_ok;
    }

private:
    std::string m_id;
    std::vector<std::string> m_names;
    std::set<std::string> m_seen;
    bool m_ok = true;
};

using Problems = std::vector<std::string>;

inline void add(Problems &to, const Problems &more)
{
    to.insert(to.end(), more.begin(), more.end());
}

inline void need(bool ok, const std::string &what)
{
    if (!ok) {
        throw std::runtime_error(what);
    }
}

inline bool waitUntil(const std::function<bool()> &done, int seconds = 300)
{
    QElapsedTimer clock;
    clock.start();
    while (!done() && clock.elapsed() < seconds * 1000LL) {
        QEventLoop loop;
        QTimer::singleShot(5, &loop, &QEventLoop::quit);
        loop.exec();
    }
    return done();
}

// Runs `body`, which gives its results to the Check; the process's exit code.
inline int runCheck(const std::string &id, const std::vector<std::string> &names, const std::function<void(Check &)> &body)
{
    QElapsedTimer clock;
    clock.start();
    Check check(id, names);
    try {
        body(check);
    } catch (const std::exception &e) {
        std::cout << "  stopped: " << e.what() << std::endl;
    }
    const bool ok = check.finish();
    std::cout << id << " took " << clock.elapsed() / 1000.0 << " s\nRIG RESULT: " << (ok ? "PASS" : "FAIL") << std::endl;
    return ok ? 0 : 1;
}

}  // namespace rig
