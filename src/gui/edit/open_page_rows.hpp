// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QPointer>
#include <QString>

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "gui/latest_answer.hpp"
#include "infrastructure/stick_catalog_stamps.hpp"

namespace seabass::gui
{

// Whether what an open page shows was read before its stick was changed
// elsewhere: pulled, played on a player or exported to by rekordbox, and back
// with the page still open (#628). The page goes on with what it has, its
// ticks and its place included, and says so (OldRowsLine.qml).
//
// The stick's databases are stamped when a page is noted and after each write
// of Seabass's own, and compared once the stick is back in its place. A page
// that shows what the page under it read is as old as that one. With
// those the same, the analysis files the page's cues were read from are
// looked at too, where the catalog cache has them listed (a player writes a
// memory cue into them without touching a database). All of it on a thread of
// its own, giving way to every write and to an eject.
//
// Where the stick went before it was stamped, or Seabass wrote to it before
// it was compared, nobody can tell any more what else changed: the page may be
// old, and that is said. Nothing is said of a stick that came back at another
// place.
class OpenPageRows : public QObject
{
    Q_OBJECT
public:
    struct Page
    {
        QObject *page = nullptr;
        QString root;       // the stick's mount point
        QString libraryId;  // the stick's, as the media controller says it
        bool showsReadBelow = false;  // what the page listed before it read
    };

    explicit OpenPageRows(QObject *parent = nullptr);
    ~OpenPageRows() override;

    // The pages open now, each once per stick it names.
    void note(const std::vector<Page> &pages);
    void stickGone(const QString &libraryId);
    void stickBack(const QString &libraryId, const QString &mountPoint);
    // Seabass wrote to it: the pages show or read again what it wrote.
    void written(const QString &libraryId);
    // The page reads its stick from here on.
    void readAgain(const QObject *page);

    bool isOld(const QObject *page) const;
    bool mayBeOld(const QObject *page) const;
    // Whether nothing is or waits to be stamped or compared, for tests.
    bool idle() const;

signals:
    void changed();

private:
    enum class Wanted
    {
        Nothing,
        Stamp,
        Compare,
    };
    enum class Age
    {
        Fresh,
        MayBeOld,
        Old,
    };
    struct Rows
    {
        QPointer<QObject> page;
        QString root;
        QString libraryId;
        std::uint64_t turn = 0;  // of what is wanted: an answer to an earlier wish is dropped
        Wanted wanted = Wanted::Nothing;
        std::optional<infrastructure::StickCatalogStamps> readAs;  // none: not known, or not yet
        application::CancellationToken gone;  // set by a pull
        bool away = false;
        bool readsAtReturn = false;  // began to read again before the return was heard of
        Age age = Age::Fresh;
    };
    struct Answer
    {
        std::uint64_t turn = 0;
        bool done = false;  // or stopped: asked again
        std::optional<infrastructure::StickCatalogStamps> stamps;  // for Stamp; none: could not be taken
        bool isChanged = false;                                    // for Compare
    };

    void want(Rows &rows, Wanted wanted);
    static bool grow(Rows &rows, Age age);
    Age ageOf(const QObject *page) const;
    void ask();
    void onAnswers(std::vector<Answer> &&answers);

    std::vector<Rows> m_rows;
    std::uint64_t m_turn = 0;
    std::shared_ptr<OpenPageRows *> m_there = std::make_shared<OpenPageRows *>(this);
    LatestAnswer<std::vector<Answer>> m_ask{this, AskKind::OpenPages,
                                            [this](std::vector<Answer> &&answers) { onAnswers(std::move(answers)); }};
};

}  // namespace seabass::gui
