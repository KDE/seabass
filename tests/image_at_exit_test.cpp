// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The end of the process with a cover still being made (docs/async-requests.md,
// "The end of the process"). The QML engine going does not always take its
// image providers along: Qt lets a running response hold on to its provider,
// so the destructor that waits for the jobs may never run. A job then went on
// painting while the exit handlers took Qt's libraries down, and the process
// crashed after all was done.
//
// The parent runs a child for each case. The child ends as main() does, with a
// static whose destructor aborts if a job is still at work:
//   engine  a page's Image is being made when its engine goes
//   pool    a job at work and one queued behind it, with nobody to wait for
//           them; the queued one must not start its work any more, and
//           neither may count against the reads

#include <QEventLoop>
#include <QGuiApplication>
#include <QProcess>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickAsyncImageProvider>
#include <QThreadPool>
#include <QUrl>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "gui/async_request.hpp"
#include "gui/pooled_image_response.hpp"
#include "gui/process_end.hpp"
#include "hang_limit.hpp"

using seabass::gui::AsyncWorkers;
using seabass::gui::PooledImageResponse;

namespace
{

std::atomic<int> s_started{0};
std::atomic<int> s_atWork{0};

// Destroyed with the other statics, after main() returns.
struct StandsInForQtsLibraries
{
    ~StandsInForQtsLibraries()
    {
        if (s_atWork.load() > 0) {
            std::cerr << "a static was destroyed under a job at work\n";
            std::abort();
        }
    }
};
StandsInForQtsLibraries s_libraries;

QImage slowImage(const std::atomic<bool> &, QString &)
{
    ++s_atWork;
    ++s_started;
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    --s_atWork;
    return QImage(8, 8, QImage::Format_ARGB32_Premultiplied);
}

class SlowProvider : public QQuickAsyncImageProvider
{
public:
    ~SlowProvider() override
    {
        m_pool.clear();
        m_pool.waitForDone();
    }
    QQuickImageResponse *requestImageResponse(const QString &, const QSize &) override
    {
        return PooledImageResponse::start(m_pool, slowImage);
    }

private:
    QThreadPool m_pool;
};

void waitForTheFirstJob()
{
    while (s_started.load() == 0) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

int engineChild(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    auto engine = std::make_unique<QQmlEngine>();
    engine->addImageProvider(QStringLiteral("slow"), new SlowProvider);
    QQmlComponent component(engine.get());
    component.setData("import QtQuick\nImage { asynchronous: true; source: \"image://slow/one\" }", QUrl());
    std::unique_ptr<QObject> image(component.create());
    if (!image) {
        std::cerr << component.errorString().toStdString();
        return 2;
    }
    waitForTheFirstJob();
    AsyncWorkers::instance().beginShutdown();
    image.reset();
    engine.reset();
    std::cout << "jobs at work once the engine was gone: " << s_atWork.load() << std::endl;
    return seabass::gui::endProcess(0);
}

int poolChild(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    // Never destroyed, like the pool of a provider Qt keeps.
    auto *pool = new QThreadPool;
    pool->setMaxThreadCount(1);
    PooledImageResponse::start(*pool, slowImage);
    PooledImageResponse::start(*pool, slowImage);
    waitForTheFirstJob();
    AsyncWorkers::instance().setCeilingForTesting(1);
    try {
        seabass::gui::runRead([]() { return 1; }).waitForFinished();
    } catch (const std::exception &e) {
        std::cerr << "a read was refused because of the images: " << e.what() << "\n";
        return 3;
    }
    const int result = seabass::gui::endProcess(0);
    std::cout << "jobs that worked: " << s_started.load() << std::endl;
    return result;
}

bool endsWell(const QString &which, const QString &expected)
{
    QProcess process;
    process.start(QCoreApplication::applicationFilePath(), {which});
    if (!process.waitForFinished(seabass::tests::HangLimitMs)) {
        std::cerr << "FAIL " << which.toStdString() << ": the child did not end\n";
        process.kill();
        process.waitForFinished();
        return false;
    }
    QString out = QString::fromUtf8(process.readAllStandardOutput());
    // Windows ends the child's lines with "\r\n".
    out.remove(QLatin1Char('\r'));
    std::cout << which.toStdString() << ": " << out.toStdString();
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        std::cerr << "FAIL " << which.toStdString() << ": the child ended badly (status " << process.exitStatus()
                  << ", code " << process.exitCode() << "): " << process.readAllStandardError().toStdString() << "\n";
        return false;
    }
    if (!out.contains(expected)) {
        std::cerr << "FAIL " << which.toStdString() << ": expected \"" << expected.toStdString() << "\"\n";
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    if (argc > 1 && std::string(argv[1]) == "engine") {
        return engineChild(argc, argv);
    }
    if (argc > 1 && std::string(argv[1]) == "pool") {
        return poolChild(argc, argv);
    }
    QCoreApplication app(argc, argv);
    const bool engine = endsWell(QStringLiteral("engine"), QStringLiteral("once the engine was gone"));
    const bool pool = endsWell(QStringLiteral("pool"), QStringLiteral("jobs that worked: 1\n"));
    if (!engine || !pool) {
        return 1;
    }
    std::cout << "image_at_exit_test: no image is being made any more when the statics go\n";
    return 0;
}
