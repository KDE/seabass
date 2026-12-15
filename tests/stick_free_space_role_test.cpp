// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// DetectedStickListModel's freeBytes and totalBytes roles, the stick
// card's free-space line. The rows are made up and stand on a scratch
// folder, never on a stick.
//
// What it pins: the roles carry what the space reader says; a mounted
// row on a real folder gets the filesystem's own answer; an unmounted
// row and a folder get none; free space that moved between two refreshes
// tells the view of those two roles only, because the whole row's signal
// is what "this stick changed" means to everything else; and the numbers
// stay with their row when another row goes.
//
// And that the reading is made off the GUI thread: with a stick that
// does not answer (a reader held on a latch) the model answers at once,
// says "unknown" for that row and never "nothing free", fills in the
// other rows, keeps one reading out for the stuck stick however often it
// is asked, fills the row in once the stick answers, and gives nothing
// to a row that was pulled or mounted elsewhere meanwhile.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "gui/media_controller.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using seabass::gui::DetectedStickListModel;

namespace {

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

seabass::application::DetectedStick stickAt(const std::string &device, const std::string &mountPoint)
{
    seabass::application::DetectedStick stick;
    stick.devicePath = device;
    stick.mountPoint = mountPoint;
    stick.label = "TEST";
    stick.mounted = true;
    return stick;
}

qulonglong role(const DetectedStickListModel &model, int row, int which)
{
    return model.data(model.index(row), which).toULongLong();
}

// Lets the readings land: they come back through the event loop.
bool waitFor(const std::function<bool()> &done)
{
    QElapsedTimer clock;
    clock.start();
    while (!done()) {
        if (clock.elapsed() > 20000) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(1);
    }
    return true;
}

bool settle(const DetectedStickListModel &model)
{
    return waitFor([&model] { return !model.spaceReadsPending(); });
}

// A stick that does not answer until it is opened.
struct Latch {
    std::mutex mutex;
    std::condition_variable moved;
    bool isOpen = false;
    void wait()
    {
        std::unique_lock<std::mutex> lock(mutex);
        moved.wait(lock, [this] { return isOpen; });
    }
    void open()
    {
        {
            const std::lock_guard<std::mutex> lock(mutex);
            isOpen = true;
        }
        moved.notify_all();
    }
};

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const fs::path scratch = seabass::testing::scratchRoot() / "stick-free-space-role-test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    fs::create_directories(scratch / "a");
    fs::create_directories(scratch / "b");
    const std::string a = seabass::pathToUtf8(scratch / "a");
    const std::string b = seabass::pathToUtf8(scratch / "b");

    // The filesystem's own answer, with no reader set.
    {
        DetectedStickListModel model;
        auto folder = stickAt("", b);
        folder.isFolder = true;
        auto unmounted = stickAt("/dev/test-c", "");
        unmounted.mounted = false;
        model.setSticks({stickAt("/dev/test-a", a), folder, unmounted});
        check(model.rowCount() == 3, "three rows");
        check(role(model, 0, DetectedStickListModel::TotalBytesRole) == 0, "before its reading lands a row is unknown");
        check(settle(model), "the readings land");
        const qulonglong total = role(model, 0, DetectedStickListModel::TotalBytesRole);
        const qulonglong free = role(model, 0, DetectedStickListModel::FreeBytesRole);
        check(total > 0, "a mounted row on a real folder knows its size");
        check(free <= total, "and no more is free than there is");
        check(role(model, 1, DetectedStickListModel::TotalBytesRole) == 0, "a folder has no line");
        check(role(model, 2, DetectedStickListModel::TotalBytesRole) == 0, "an unmounted stick has no line");
        const QHash<int, QByteArray> names = model.roleNames();
        check(names.value(DetectedStickListModel::FreeBytesRole) == "freeBytes", "the role is named freeBytes");
        check(names.value(DetectedStickListModel::TotalBytesRole) == "totalBytes", "the role is named totalBytes");
    }

    // Moved free space is not a changed stick.
    {
        DetectedStickListModel model;
        std::atomic<qulonglong> freeNow{250};
        model.setSpaceReader([&freeNow](const seabass::application::DetectedStick &stick) {
            return std::pair<qulonglong, qulonglong>{1000, stick.devicePath == "/dev/test-a" ? freeNow.load() : 700};
        });
        const std::vector<seabass::application::DetectedStick> sticks{stickAt("/dev/test-a", a), stickAt("/dev/test-b", b)};
        model.setSticks(sticks);
        check(settle(model), "the readings land");
        check(role(model, 0, DetectedStickListModel::TotalBytesRole) == 1000, "the total is the reader's");
        check(role(model, 0, DetectedStickListModel::FreeBytesRole) == 250, "the free space is the reader's");

        std::vector<QList<int>> changes;
        std::vector<int> rows;
        QObject::connect(&model, &QAbstractItemModel::dataChanged, &model,
                         [&](const QModelIndex &from, const QModelIndex &, const QList<int> &roles) {
                             rows.push_back(from.row());
                             changes.push_back(roles);
                         });
        const QList<int> spaceRoles{DetectedStickListModel::FreeBytesRole, DetectedStickListModel::TotalBytesRole};

        model.setSticks(sticks);
        check(settle(model), "the readings land");
        check(changes.empty(), "nothing moved: no row says it changed");

        freeNow = 200;
        model.setSticks(sticks);
        check(settle(model), "the readings land");
        check(role(model, 0, DetectedStickListModel::FreeBytesRole) == 200, "a refresh picks up the moved free space");
        check(changes.size() == 1 && rows[0] == 0, "only the row whose space moved says so");
        check(changes.size() == 1 && changes[0] == spaceRoles,
              "and for its two space roles only, not as a changed stick");

        changes.clear();
        rows.clear();
        freeNow = 100;
        model.refreshFreeSpace();
        check(settle(model), "the readings land");
        check(role(model, 0, DetectedStickListModel::FreeBytesRole) == 100, "after a save the free space is asked again");
        check(changes.size() == 1 && rows[0] == 0 && changes[0] == spaceRoles, "and the row says so for the two roles");

        // The first row goes: the second keeps its own numbers.
        model.setSticks({sticks[1]});
        check(settle(model), "the readings land");
        check(model.rowCount() == 1, "one row left");
        check(role(model, 0, DetectedStickListModel::FreeBytesRole) == 700, "the row left has its own free space");
    }

    // A stick that does not answer does not hold the model.
    {
        DetectedStickListModel model;
        Latch latch;
        std::atomic<int> asked{0};
        std::atomic<bool> onGuiThread{false};
        QThread *const gui = QThread::currentThread();
        model.setSpaceReader([&](const seabass::application::DetectedStick &stick) {
            if (QThread::currentThread() == gui) {
                onGuiThread = true;
            }
            if (stick.devicePath == "/dev/test-a") {
                ++asked;
                latch.wait();
                return std::pair<qulonglong, qulonglong>{1000, 250};
            }
            return std::pair<qulonglong, qulonglong>{1000, 700};
        });
        const std::vector<seabass::application::DetectedStick> sticks{stickAt("/dev/test-a", a), stickAt("/dev/test-b", b)};
        // With the reading made in setSticks this never returns: the
        // latch opens further down, on this same thread.
        model.setSticks(sticks);
        check(model.rowCount() == 2, "the rows are there while the stick does not answer");
        check(role(model, 0, DetectedStickListModel::TotalBytesRole) == 0
                  && role(model, 0, DetectedStickListModel::FreeBytesRole) == 0,
              "the stick that does not answer is unknown, not full");
        check(waitFor([&] { return role(model, 1, DetectedStickListModel::FreeBytesRole) == 700; }),
              "the other stick's line fills in meanwhile");
        check(role(model, 0, DetectedStickListModel::TotalBytesRole) == 0, "the stuck stick is still unknown");

        check(waitFor([&] { return asked == 1; }), "the stuck stick was asked");
        model.refreshFreeSpace();
        model.setSticks(sticks);
        model.refreshFreeSpace();
        check(waitFor([&] { return role(model, 1, DetectedStickListModel::FreeBytesRole) == 700 && asked >= 1; })
                  && asked == 1,
              "asked again and again, the stuck stick still has one reading out");
        check(model.spaceReadsPending(), "and that one is still out");

        latch.open();
        check(settle(model), "the stick answers and the readings land");
        check(role(model, 0, DetectedStickListModel::TotalBytesRole) == 1000
                  && role(model, 0, DetectedStickListModel::FreeBytesRole) == 250,
              "the row fills in once the stick answers");
        check(asked == 2, "and it was asked once more, for what moved while it was stuck");
        check(!onGuiThread, "no reading was made on the GUI thread");
    }

    // Pulled, or mounted elsewhere, while its reading was out.
    {
        DetectedStickListModel model;
        Latch latch;
        model.setSpaceReader([&](const seabass::application::DetectedStick &stick) {
            if (stick.mountPoint == a) {
                latch.wait();
                return std::pair<qulonglong, qulonglong>{1000, 250};
            }
            return std::pair<qulonglong, qulonglong>{2000, stick.devicePath == "/dev/test-a" ? 900 : 700};
        });
        std::vector<int> rows;
        QObject::connect(&model, &QAbstractItemModel::dataChanged, &model,
                         [&](const QModelIndex &from, const QModelIndex &, const QList<int> &) { rows.push_back(from.row()); });
        model.setSticks({stickAt("/dev/test-a", a), stickAt("/dev/test-b", b)});
        check(waitFor([&] { return role(model, 1, DetectedStickListModel::FreeBytesRole) == 700; }), "the second row fills in");
        model.setSticks({stickAt("/dev/test-b", b)});
        rows.clear();
        latch.open();
        check(settle(model), "the late reading lands");
        check(model.rowCount() == 1 && role(model, 0, DetectedStickListModel::TotalBytesRole) == 2000
                  && role(model, 0, DetectedStickListModel::FreeBytesRole) == 700,
              "a reading for a stick that was pulled goes to no row");
        check(rows.empty(), "and no row says it changed");
    }
    {
        DetectedStickListModel model;
        Latch latch;
        const std::string c = seabass::pathToUtf8(scratch / "c");
        fs::create_directories(scratch / "c");
        model.setSpaceReader([&](const seabass::application::DetectedStick &stick) {
            if (stick.mountPoint == a) {
                latch.wait();
                return std::pair<qulonglong, qulonglong>{1000, 250};
            }
            return std::pair<qulonglong, qulonglong>{2000, 900};
        });
        model.setSticks({stickAt("/dev/test-a", a)});
        model.setSticks({stickAt("/dev/test-a", c)});  // the same stick, mounted elsewhere
        check(role(model, 0, DetectedStickListModel::TotalBytesRole) == 0, "mounted elsewhere: unknown until read there");
        latch.open();
        check(settle(model), "the readings land");
        check(role(model, 0, DetectedStickListModel::TotalBytesRole) == 2000
                  && role(model, 0, DetectedStickListModel::FreeBytesRole) == 900,
              "the row shows the reading of where it is mounted now, not the late one");
    }

    fs::remove_all(scratch);
    if (failures == 0) {
        std::cout << "stick_free_space_role_test: ok\n";
    }
    return failures == 0 ? 0 : 1;
}
