// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #501: which library rows can be pointed at a file whose name only stores an
// accent another way, and why the others can't. Each rule alone, on a folder
// as the stick. Not on a Mac, which opens a file by either form; what one
// answers for a FAT32 or exFAT stick is played here at the end, and is on real
// ones in relink_stored_names_{exfat,fat32}_test.

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "application/use_cases/find_accent_respellings.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/stored_name.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include "scratch_path.hpp"
#include "unlookable.hpp"

using namespace seabass;
using application::AccentRespelling;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failures += ok ? 0 : 1;
}

const std::string Listed = "Bjo\xcc\x88rk/Jo\xcc\x81ga.mp3";
const std::string Stored = "Bj\xc3\xb6rk/J\xc3\xb3ga.mp3";
const std::string HalfListed = "Bj\xc3\xb6rk/Jo\xcc\x81ga.mp3";

struct Stick
{
    fs::path root;
    application::CatalogTracks catalogs;
    application::FileMetadata tags{.title = "J\xc3\xb3ga", .artist = "Someone"};  // of every file
    bool tagsRead = true;

    explicit Stick(const std::string &name) : root(testing::scratchRoot() / "find_accent_respellings" / name)
    {
        fs::remove_all(root);
        fs::create_directories(root / "Contents");
    }
    std::string at(const std::string &file) const { return pathToUtf8(root) + "/Contents/" + file; }
    void write(const std::string &file, const std::string &bytes = "audio") const
    {
        const fs::path path = pathFromUtf8(at(file));
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << bytes;
    }
    // A row of a library, among those asked about unless not `asked`.
    void row(const std::string &format, const std::string &file, std::uint64_t size = 5, bool asked = true,
             const std::string &title = "Jo\xcc\x81GA", const std::string &artist = "")
    {
        domain::Track track;
        track.format = format;
        track.sourceId = std::to_string(++m_id);
        track.filePath = at(file);
        track.title = title;
        track.artist = artist;
        track.catalogFileBytes = size;
        auto &rows = format == "rekordbox" ? catalogs.rekordbox : format == "engine" ? catalogs.engine : catalogs.oneLibrary;
        if (!rows) {
            rows.emplace();
        }
        rows->push_back(track);
        if (asked) {
            m_asked.push_back(track);
        }
    }
    std::vector<AccentRespelling> find() const
    {
        return application::findAccentRespellings(m_asked, catalogs, pathToUtf8(root), [this](const std::string &) {
            return tagsRead ? std::optional(tags) : std::nullopt;
        });
    }
    // The one there must be, or an empty one.
    AccentRespelling one(const std::string &label) const
    {
        const auto all = find();
        check(all.size() == 1, label + ": one is found, not " + std::to_string(all.size()));
        return all.size() == 1 ? all.front() : AccentRespelling{};
    }

private:
    int m_id = 0;
    std::vector<domain::Track> m_asked;
};

void refused(const Stick &stick, const std::string &label, const std::string &because)
{
    const AccentRespelling one = stick.one(label);
    check(!one.offered() && one.whyNot.find(because) != std::string::npos && one.finding.candidates.empty(),
          label + ": not offered, and why: " + one.whyNot);
    check((one.whyNot + one.whatNext).find("--") == std::string::npos, label + ": no dashes");
    check(one.whatNext.size() > 1 && one.whatNext.back() == '.', label + ": and what to do: " + one.whatNext);
}

}  // namespace

int main()
{
    {
        Stick stick("plain");
        stick.write(Stored);
        stick.write("plain.mp3");
        stick.row("onelibrary", Listed);
        stick.row("engine", Listed);
        stick.row("rekordbox", Listed);
        stick.row("engine", "plain.mp3");
        stick.row("engine", "gone.mp3");
        const auto one = stick.one("all three libraries");
        check(one.offered() && one.finding.oneClick() && one.finding.rows.size() == 2, "OneLibrary and Engine in one click");
        check(one.finding.only() && one.finding.only()->file.filePath == stick.at(Stored), "at the file as it is stored");
        check(one.staying.size() == 1 && one.staying.front().format == "rekordbox", "export.pdb's row is named as staying");
    }
    {
        Stick stick("folder");
        stick.write("Bj\xc3\xb6rk/plain.mp3");
        stick.row("onelibrary", "Bjo\xcc\x88rk/plain.mp3");
        check(stick.one("the folder's accent alone").finding.oneClick(), "the folder's accent alone: one click");
    }
    {
        // Linux may not open the one as the other.
        Stick stick("capital");
        stick.write(Stored);
        stick.row("onelibrary", "Bj\xc3\xb6rk/J\xc3\x93ga.mp3");
        const auto one = stick.one("a capital");
        check(one.finding.oneClick() && one.finding.only() && one.finding.only()->file.filePath == stick.at(Stored),
              "a capital of an accented letter: one click, at the file as it is stored");
    }
    {
        Stick stick("pdb");
        stick.write(Stored);
        stick.row("rekordbox", Listed);
        refused(stick, "only in DeviceLibrary", "DeviceLibrary");
        check(stick.one("only in DeviceLibrary").onlyDeviceLibrary, "and it is told apart from what is left to do");
        check(stick.one("only in DeviceLibrary").whatNext.find("Another library") == std::string::npos,
              "no other library is said to have it");
        stick.row("engine", Stored, 5, false);
        const auto one = stick.one("Engine has it right");
        check(one.onlyDeviceLibrary && one.whatNext.find("Another library on the stick has the right name") == 0,
              "with Engine right, that is said: " + one.whatNext);
    }
    {
        Stick stick("pdbtwo");
        stick.write(Stored);
        stick.write(HalfListed);
        stick.row("rekordbox", Listed);
        refused(stick, "two files, only in DeviceLibrary", "more than one file");
        check(!stick.one("two files, only in DeviceLibrary").onlyDeviceLibrary, "that is still something to do");
    }
    {
        Stick stick("pdbuntold");
        stick.write(Stored);
        stick.row("rekordbox", Listed);
        if (testing::makeUnlookable(pathFromUtf8(stick.at(HalfListed)))) {
            refused(stick, "a folder not read, only in DeviceLibrary", "could not be read");
            check(!stick.one("a folder not read, only in DeviceLibrary").onlyDeviceLibrary, "and so is that");
        }
    }
    // The size agrees, and may be another song's: only its title settles it.
    const auto asksWithTheSize = [](const std::string &label, const std::string &because, auto &&prepare) {
        Stick stick("tags");
        stick.write(Stored);
        prepare(stick);
        const auto one = stick.one(label);
        check(one.offered() && one.finding.oneToConfirm()
                  && one.finding.only()->reason == "the same name and size, but " + because,
              label + ": a person confirms it: " + (one.finding.only() ? one.finding.only()->reason : "nothing offered"));
    };
    asksWithTheSize("another title", "the file has another title or artist", [](Stick &stick) {
        stick.tags.title = "Hunter";
        stick.row("engine", Listed);
    });
    asksWithTheSize("another title in one library", "the file has another title or artist", [](Stick &stick) {
        stick.row("engine", Listed);
        stick.row("onelibrary", Listed, 5, true, "Hunter");
    });
    asksWithTheSize("another artist", "the file has another title or artist", [](Stick &stick) {
        stick.row("engine", Listed, 5, true, "J\xc3\xb3ga", "Someone Else");
    });
    asksWithTheSize("no title in the file", "the file has no title of its own to compare", [](Stick &stick) {
        stick.tags.title.clear();
        stick.row("engine", Listed);
    });
    asksWithTheSize("tags that can't be read", "the file has no title of its own to compare", [](Stick &stick) {
        stick.tagsRead = false;
        stick.row("engine", Listed);
    });
    asksWithTheSize("no title in the library", "the library has no title to compare", [](Stick &stick) {
        stick.row("engine", Listed, 5, true, "");
    });
    {
        using application::howNamesDiffer;
        check(howNamesDiffer(Listed, Stored) == "The library stores a letter and its accent as two signs, the stick as one.",
              "two signs in the library: " + howNamesDiffer(Listed, Stored));
        check(howNamesDiffer(Stored, Listed) == "The library stores a letter and its accent as one sign, the stick as two.",
              "one in the library: " + howNamesDiffer(Stored, Listed));
        const std::string mixed = howNamesDiffer("Bjo\xcc\x88rk/J\xc3\xb3ga.mp3", HalfListed);
        check(mixed == "The library and the stick store a letter and its accent in different ways.", "both ways: " + mixed);
        const std::string capital = howNamesDiffer("Bj\xc3\xb6rk/J\xc3\x93ga.mp3", Stored);
        check(capital == "A letter is a capital in one name and not in the other.", "a capital: " + capital);
        check(howNamesDiffer("Bjo\xcc\x88rk/JO\xcc\x81ga.mp3", Stored).find("as one. A letter is a capital") != std::string::npos,
              "both at once: " + howNamesDiffer("Bjo\xcc\x88rk/JO\xcc\x81ga.mp3", Stored));
        check(howNamesDiffer(Stored, Stored).empty(), "nothing of the same name");
    }
    {
        // The row is right, whatever else is there.
        Stick stick("both");
        stick.write(Stored);
        stick.write(Listed);
        stick.row("onelibrary", Listed);
        check(stick.find().empty(), "a file under the row's own name: nothing to put right");
    }
    {
        Stick stick("two");
        stick.write(Stored);
        stick.write(HalfListed);
        stick.row("onelibrary", Listed);
        refused(stick, "two files, neither under the row's name", "more than one file");
    }
    {
        Stick stick("second");
        stick.write(Stored);
        stick.row("engine", Listed);
        stick.row("engine", Stored, 5, false);
        refused(stick, "the library has the file already", "another entry");
    }
    {
        Stick stick("elsewhere");
        stick.write(Stored);
        stick.row("engine", Listed);
        stick.row("onelibrary", Stored);
        const auto one = stick.one("another library has it right");
        check(one.finding.oneClick() && one.finding.rows.size() == 1 && one.finding.rows.front().format == "engine",
              "another library has it right: only the wrong one is offered");
    }
    {
        Stick stick("rows");
        stick.write(Stored);
        stick.row("engine", Listed);
        stick.row("engine", HalfListed);
        refused(stick, "two rows of one library, in two forms", "two tracks here");
    }
    {
        Stick stick("size");
        stick.write(Stored);
        stick.row("onelibrary", Listed, 5);
        stick.row("engine", Listed, 6);
        const auto one = stick.one("another size");
        check(one.offered() && one.finding.oneToConfirm() && one.finding.only()->reason.find("another size") != std::string::npos,
              "another size in one library: a person confirms it");
    }
    {
        Stick stick("nosize");
        stick.write(Stored);
        stick.row("onelibrary", Listed, 5);
        stick.row("engine", Listed, 0);
        const auto one = stick.one("no size");
        check(one.finding.oneToConfirm() && one.finding.only()->reason.find("no size") != std::string::npos,
              "no size in one library: a person confirms it");
    }
    {
        Stick stick("unread");
        stick.write(Stored);
        stick.row("engine", Listed);
        domain::Track unread;
        unread.format = "engine";
        unread.pathUnread = true;
        unread.title = "Nobody Knows";
        stick.catalogs.engine->push_back(unread);
        refused(stick, "a row whose path could not be read", "Nobody Knows");
    }
    {
        Stick stick("untold");
        stick.write(Stored);
        stick.row("engine", Listed);
        if (testing::makeUnlookable(pathFromUtf8(stick.at(HalfListed)))) {
            refused(stick, "a second name that cannot be looked at", "could not be read");
        }
    }
    {
        Stick stick("missing");
        stick.write("Bj\xc3\xb6rk/Joga.mp3");
        stick.row("engine", Listed);
        check(stick.find().empty(), "a file without the accent is another file");
    }

    // As on a Mac: the stick stores the name composed, the folder lists it
    // decomposed, and either opens the file. Here the disk has it as listed.
    const auto sameAsStored = [](const fs::path &, const fs::path &) { return true; };
    const auto otherFile = [](const fs::path &, const fs::path &) { return false; };
    {
        Stick stick("mac");
        stick.write(Listed);
        stick.row("onelibrary", Listed);
        stick.row("engine", Listed);
        check(stick.find().empty(), "not on a Mac: a row whose name opens its file is right");
        infrastructure::sameEntryForTesting = sameAsStored;
        const auto one = stick.one("on a Mac, the listed name in the library");
        check(one.offered() && one.finding.oneClick() && one.finding.rows.size() == 2
                  && one.finding.only()->file.filePath == stick.at(Stored),
              "on a Mac: offered, at the name the stick stores");
        check(infrastructure::paths::opensByOtherAccentForm(stick.at(Listed), stick.at(Stored), pathToUtf8(stick.root)),
              "the save sees one file in the two names");
        check(!infrastructure::paths::opensByOtherAccentForm(stick.at(Listed), stick.at("Bj\xc3\xb6rk/Joga.mp3"),
                                                             pathToUtf8(stick.root)),
              "but not in a name without the accent");
        infrastructure::doubtAboutNameForTesting = [](const fs::path &) {
            return std::make_error_code(std::errc::file_exists);
        };
        check(stick.find().empty(), "two entries that can't be told apart: nothing offered");
        check(!infrastructure::paths::opensByOtherAccentForm(stick.at(Listed), stick.at(Stored), pathToUtf8(stick.root)),
              "nor does the save take them for one");
        infrastructure::doubtAboutNameForTesting = {};
        infrastructure::sameEntryForTesting = otherFile;
        check(stick.find().empty(), "a name really stored decomposed is right");
        check(!infrastructure::paths::opensByOtherAccentForm(stick.at(Listed), stick.at(Stored), pathToUtf8(stick.root)),
              "another file is not the same one, whatever its size");
        infrastructure::sameEntryForTesting = {};
        check(!infrastructure::paths::opensByOtherAccentForm(stick.at(Listed), stick.at(Stored), pathToUtf8(stick.root)),
              "off a Mac two names are two files");
    }
    {
        Stick stick("mactwins");
        stick.write(Listed);
        stick.write(HalfListed);
        stick.write("Bjo\xcc\x88rk/J\xc3\xb3ga.mp3");
        stick.row("engine", Listed);
        infrastructure::sameEntryForTesting = sameAsStored;
        check(stick.find().empty(), "on a Mac, two entries of the name: nothing offered");
        infrastructure::sameEntryForTesting = {};
    }
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
