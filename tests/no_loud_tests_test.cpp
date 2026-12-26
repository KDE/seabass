// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// No test is heard. The tests ran the real player on the machine's own
// speakers at full volume. Now whatever makes a sound output asks
// soundSilenced() (src/infrastructure/audio/silent_sound.hpp), and the test
// programs have tests/silent_sound.cpp, which says yes.
//
// Read in src/ and tests/, comments and strings left out:
//
//   - a C++ file that names QAudioOutput, QAudioSink or QSoundEffect other
//     than in a forward declaration is in the list below. One that makes an
//     output calls soundSilenced();
//   - an AudioOutput or SoundEffect in QML has "muted:" with soundSilenced;
//   - silenceSoundForTesting() is called by tests/silent_sound.cpp alone:
//     the application is never the one that is silent.
//
// Not read: tools/ (programs started by hand, to be heard).

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>

#include "../src/infrastructure/paths/utf8_path.hpp"

namespace fs = std::filesystem;

namespace
{

enum class Output {
    Asks,       // makes one, and asks soundSilenced()
    MakesNone,  // is handed one
    OwnServer,  // makes one on a sound server of its own
};

const std::map<std::string, Output> &known()
{
    static const std::map<std::string, Output> files = {
        {"src/gui/playback_controller.cpp", Output::Asks},
        {"src/gui/chiptune.cpp", Output::Asks},
        {"src/infrastructure/audio/default_output_follower.cpp", Output::MakesNone},
        // default_output_follower_test.sh starts a PipeWire for it.
        {"tests/default_output_follower_test.cpp", Output::OwnServer},
    };
    return files;
}

const char *const Header = "src/infrastructure/audio/silent_sound.hpp";
const char *const Setter = "tests/silent_sound.cpp";

bool isIdentifierChar(char c)
{
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

// `text` with every comment and every string and character literal turned
// into spaces, line breaks kept, so that a line number in the result is
// the line number in the file. Raw strings (R"delim(...)delim", with any
// prefix) are read as such; a ' between digits is a digit separator.
std::string codeOnly(const std::string &text)
{
    std::string out = text;
    const std::size_t n = text.size();
    const auto blank = [&out](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to && i < out.size(); ++i) {
            if (out[i] != '\n') {
                out[i] = ' ';
            }
        }
    };
    std::size_t i = 0;
    while (i < n) {
        const char c = text[i];
        const char next = i + 1 < n ? text[i + 1] : '\0';
        if (c == '/' && next == '/') {
            std::size_t end = text.find('\n', i);
            // A backslash at the end continues the comment on the next line.
            while (end != std::string::npos && end > 0 && text[end - 1] == '\\') {
                end = text.find('\n', end + 1);
            }
            end = end == std::string::npos ? n : end;
            blank(i, end);
            i = end;
        } else if (c == '/' && next == '*') {
            const std::size_t close = text.find("*/", i + 2);
            const std::size_t end = close == std::string::npos ? n : close + 2;
            blank(i, end);
            i = end;
        } else if (c == '"' && i > 0 && text[i - 1] == 'R' && (i < 2 || !isIdentifierChar(text[i - 2])
                                                                 || text.compare(i - 2, 1, "u") == 0
                                                                 || text.compare(i - 2, 1, "U") == 0
                                                                 || text.compare(i - 2, 1, "L") == 0
                                                                 || text.compare(i - 2, 1, "8") == 0)) {
            const std::size_t open = text.find('(', i + 1);
            if (open == std::string::npos) {
                blank(i, n);
                break;
            }
            const std::string closing = ")" + text.substr(i + 1, open - i - 1) + "\"";
            const std::size_t close = text.find(closing, open + 1);
            const std::size_t end = close == std::string::npos ? n : close + closing.size();
            blank(i, end);
            i = end;
        } else if (c == '"' || (c == '\'' && !(i > 0 && std::isxdigit(static_cast<unsigned char>(text[i - 1])) != 0
                                               && i + 1 < n
                                               && std::isxdigit(static_cast<unsigned char>(text[i + 1])) != 0))) {
            std::size_t j = i + 1;
            while (j < n && text[j] != c && text[j] != '\n') {
                j += text[j] == '\\' ? 2 : 1;
            }
            const std::size_t end = j < n ? j + 1 : n;
            blank(i, end);
            i = end;
        } else {
            ++i;
        }
    }
    return out;
}

// Where `word` stands in `code` as a whole identifier, from `from` on;
// npos for nowhere.
std::size_t findWord(const std::string &code, const std::string &word, std::size_t from = 0)
{
    for (std::size_t at = code.find(word, from); at != std::string::npos; at = code.find(word, at + 1)) {
        const bool startOk = at == 0 || !isIdentifierChar(code[at - 1]);
        const std::size_t after = at + word.size();
        const bool endOk = after >= code.size() || !isIdentifierChar(code[after]);
        if (startOk && endOk) {
            return at;
        }
    }
    return std::string::npos;
}

// Whether `code` names one of the outputs, but for "class QAudioOutput;" and
// a pointer to one, which make none.
bool namesOutput(const std::string &code)
{
    for (const std::string word : {"QAudioOutput", "QAudioSink", "QSoundEffect"}) {
        for (std::size_t at = findWord(code, word); at != std::string::npos; at = findWord(code, word, at + 1)) {
            const std::size_t after = code.find_first_not_of(" \t", at + word.size());
            const bool declared = at >= 6 && code.compare(at - 6, 6, "class ") == 0 && after != std::string::npos
                && code[after] == ';';
            const bool pointer = after != std::string::npos && code[after] == '*';
            if (!declared && !pointer) {
                return true;
            }
        }
    }
    return false;
}

// Whether each AudioOutput and SoundEffect of a QML file is muted by
// soundSilenced.
bool qmlOutputsAsk(const std::string &code)
{
    for (const std::string word : {"AudioOutput", "SoundEffect"}) {
        for (std::size_t at = findWord(code, word); at != std::string::npos; at = findWord(code, word, at + 1)) {
            const std::size_t open = code.find_first_not_of(" \t\n", at + word.size());
            if (open == std::string::npos || code[open] != '{') {
                continue;
            }
            int depth = 0;
            std::size_t end = open;
            for (; end < code.size(); ++end) {
                depth += code[end] == '{' ? 1 : code[end] == '}' ? -1 : 0;
                if (depth == 0) {
                    break;
                }
            }
            const std::string body = code.substr(open, end - open);
            const std::size_t muted = findWord(body, "muted");
            if (muted == std::string::npos
                || findWord(body.substr(muted, body.find('\n', muted) - muted), "soundSilenced") == std::string::npos) {
                return false;
            }
        }
    }
    return true;
}

int failures = 0;

void expect(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

void plantedCases()
{
    const auto names = [](const std::string &text) { return namesOutput(codeOnly(text)); };
    expect(names("QAudioOutput output;\n"), "planted: an output on the stack is seen");
    expect(names("m_out = new QAudioOutput(this);\n"), "planted: one made with new is seen");
    expect(names("auto s = std::make_unique<QAudioSink>(d, f);\n"), "planted: a sink made with make_unique is seen");
    expect(names("QAudioOutput *o = new QAudioOutput;\n"), "planted: one made beside a pointer is seen");
    expect(names("#include <QSoundEffect>\n"), "planted: an include is seen");
    expect(!names("class QAudioOutput;\nQAudioOutput *m_output;\n"), "planted: a pointer makes none");
    expect(!names("// QAudioOutput o;\nauto s = \"QAudioOutput\";\n"), "planted: comments and strings are passed over");
    const auto ask = [](const std::string &text) { return qmlOutputsAsk(codeOnly(text)); };
    expect(!ask("audioOutput: AudioOutput { device: d }\n"), "planted: a loud QML output is seen");
    expect(!ask("AudioOutput {\n // muted: track.soundSilenced\n}\n"), "planted: muted in a comment is not muted");
    expect(!ask("AudioOutput { muted: false }\nItem { x: soundSilenced }\n"), "planted: soundSilenced elsewhere is not enough");
    expect(ask("AudioOutput {\n device: d\n muted: track.soundSilenced\n}\n"), "planted: a muted one is right");
}

std::string readAll(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

}  // namespace

int main()
{
    plantedCases();
    const fs::path root = seabass::pathFromUtf8(SEABASS_SOURCE_DIR);
    std::map<std::string, bool> seen;
    std::size_t cpp = 0;
    std::size_t qml = 0;
    for (const char *const top : {"src", "tests"}) {
        for (const auto &entry : fs::recursive_directory_iterator(root / top)) {
            const std::string ext = seabass::pathToUtf8(entry.path().extension());
            const bool isQml = ext == ".qml" || ext == ".js";
            if (!entry.is_regular_file() || (!isQml && ext != ".cpp" && ext != ".hpp" && ext != ".h" && ext != ".mm")) {
                continue;
            }
            const std::string file = seabass::pathToGenericUtf8(fs::relative(entry.path(), root));
            const std::string code = codeOnly(readAll(entry.path()));
            if (isQml) {
                ++qml;
                expect(qmlOutputsAsk(code), file + ": an AudioOutput or SoundEffect without \"muted: ...soundSilenced\"");
                continue;
            }
            ++cpp;
            if (file != Header && file != Setter) {
                expect(findWord(code, "silenceSoundForTesting") == std::string::npos,
                       file + " calls silenceSoundForTesting(): only " + Setter + " does");
            }
            if (!namesOutput(code)) {
                continue;
            }
            const auto entryOf = known().find(file);
            if (entryOf == known().end()) {
                expect(false, file + " names a sound output: mute it by soundSilenced() (" + Header
                                  + ") and put the file in this test's list");
                continue;
            }
            seen[file] = true;
            expect(entryOf->second != Output::Asks || findWord(code, "soundSilenced") != std::string::npos,
                   file + " makes a sound output and does not ask soundSilenced()");
        }
    }
    expect(cpp > 0 && qml > 0, "no C++ or no QML files were read, so nothing was checked");
    for (const auto &[file, how] : known()) {
        expect(seen.count(file) != 0, file + " names no sound output any more: take it off this test's list");
    }
    if (failures == 0) {
        std::cout << "every sound output in " << cpp << " C++ and " << qml << " QML files is muted in tests\n";
    }
    return failures == 0 ? 0 : 1;
}
