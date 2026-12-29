// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/file_holders.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string_view>
#include <system_error>

#include "application/path_key.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/unreadable_for_testing.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace seabass::infrastructure
{

namespace
{

std::atomic<std::uint64_t> opensShared{0};
thread_local HeldOpenQuestion *question = nullptr;

std::string lowered(std::string_view text)
{
    std::string low(text);
    std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return low;
}

bool isRegularFile(const std::string &path)
{
    std::error_code ec;
    return std::filesystem::is_regular_file(longPathSafe(pathFromUtf8(path)), ec) && !ec;
}

// A folder, or a file that is not there, nobody can have open; for the rest
// an answer of "can't tell" counts as held.
bool heldAsTold(const FileHolders &holders, const std::string &path)
{
    switch (holders.answer) {
    case FileHolders::Answer::Nobody:
        return false;
    case FileHolders::Answer::Others:
    case FileHolders::Answer::OnlyUs:
        return true;
    case FileHolders::Answer::CannotTell:
        break;
    }
    return isRegularFile(path);
}

#if defined(_WIN32)

// FILE_INFORMATION_CLASS FileProcessIdsUsingFileInformation, and what it
// gives, defined here: not every MinGW has them.
constexpr int FileProcessIdsUsingFileInformation = 47;
struct IoStatusBlock {
    union {
        LONG Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
};
struct ProcessIdsUsingFile {
    ULONG NumberOfProcessIdsInList;
    ULONG_PTR ProcessIdList[1];
};
using NtQueryInformationFileCall = LONG(NTAPI *)(HANDLE, IoStatusBlock *, PVOID, ULONG, int);
constexpr LONG StatusInfoLengthMismatch = static_cast<LONG>(0xC0000004UL);

// Closes a handle on every way out, also when memory runs out while it is
// open.
struct HandleCloser {
    void operator()(HANDLE handle) const { CloseHandle(handle); }
};
using OwnedHandle = std::unique_ptr<void, HandleCloser>;

NtQueryInformationFileCall ntQueryInformationFile()
{
    static const NtQueryInformationFileCall call = [] {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll ? reinterpret_cast<NtQueryInformationFileCall>(reinterpret_cast<void *>(GetProcAddress(ntdll, "NtQueryInformationFile")))
                     : nullptr;
    }();
    return call;
}

// The processes with `path` open, by id; nothing where Windows can't say.
std::optional<std::vector<DWORD>> processesWithOpen(const std::wstring &path)
{
    const NtQueryInformationFileCall query = ntQueryInformationFile();
    if (!query) {
        return std::nullopt;
    }
    // For its attributes only, and shared with everybody: this open is in
    // nobody's way, also while another program has the file with no sharing.
    std::vector<ULONG_PTR> buffer(64);
    const HANDLE opened = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (opened == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    OwnedHandle file(opened);
    LONG status = StatusInfoLengthMismatch;
    for (int grown = 0; grown < 8 && status == StatusInfoLengthMismatch; ++grown) {
        IoStatusBlock io{};
        status = query(file.get(), &io, buffer.data(), static_cast<ULONG>(buffer.size() * sizeof(ULONG_PTR)),
                       FileProcessIdsUsingFileInformation);
        if (status == StatusInfoLengthMismatch) {
            buffer.resize(buffer.size() * 4);
        }
    }
    file.reset();
    if (status < 0) {
        return std::nullopt;  // not supported here, refused, or still too small
    }
    const auto *list = reinterpret_cast<const ProcessIdsUsingFile *>(buffer.data());
    const std::size_t room = (buffer.size() * sizeof(ULONG_PTR) - offsetof(ProcessIdsUsingFile, ProcessIdList)) / sizeof(ULONG_PTR);
    std::vector<DWORD> ids;
    for (std::size_t i = 0; i < std::min<std::size_t>(list->NumberOfProcessIdsInList, room); ++i) {
        ids.push_back(static_cast<DWORD>(list->ProcessIdList[i]));
    }
    return ids;
}

// Whether the question's own open is in its answer: then that Seabass has
// the file open as well can't be told from it. Asked once, of a file
// nobody else has.
bool questionSeesItself()
{
    static const bool sees = [] {
        wchar_t folder[MAX_PATH + 1];
        wchar_t file[MAX_PATH + 1];
        if (GetTempPathW(MAX_PATH + 1, folder) == 0 || GetTempFileNameW(folder, L"sbh", 0, file) == 0) {
            return true;
        }
        const auto ids = processesWithOpen(file);
        DeleteFileW(file);
        return !ids || std::find(ids->begin(), ids->end(), GetCurrentProcessId()) != ids->end();
    }();
    return sees;
}

std::string imageOf(DWORD pid)
{
    std::wstring image(32768, L'\0');
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) {
        return {};
    }
    DWORD size = static_cast<DWORD>(image.size());
    const bool named = QueryFullProcessImageNameW(process, 0, image.data(), &size) != 0;
    CloseHandle(process);
    if (!named) {
        return {};
    }
    image.resize(size);
    return pathToUtf8(std::filesystem::path(image));
}

FileHolders askTheSystem(const std::string &path)
{
    FileHolders holders;
    const auto ids = processesWithOpen(longPathSafe(pathFromUtf8(path)).wstring());
    if (!ids) {
        return holders;  // CannotTell
    }
    const DWORD self = GetCurrentProcessId();
    bool ours = false;
    for (const DWORD id : *ids) {
        if (id == self) {
            ours = true;
        } else {
            holders.others.emplace_back(static_cast<std::uint32_t>(id), programNameOfImage(imageOf(id)));
        }
    }
    holders.answer = !holders.others.empty()              ? FileHolders::Answer::Others
                     : ours && !questionSeesItself() ? FileHolders::Answer::OnlyUs
                                                          : FileHolders::Answer::Nobody;
    return holders;
}

#else

FileHolders askTheSystem(const std::string &)
{
    return {FileHolders::Answer::Nobody, {}};
}

#endif

std::optional<HeldOpenQuestion::Look> lookedInQuestion(const std::string &key)
{
    for (const HeldOpenQuestion *at = question; at; at = at->outer()) {
        if (const auto found = at->looked().find(key); found != at->looked().end()) {
            return found->second;
        }
    }
    return std::nullopt;
}

}  // namespace

FileHolders whoHasOpen(const std::string &path)
{
    FileHolders holders;
    std::optional<FileHolders> told;
    if (const auto &hook = whoHasOpenForTesting()) {
        told = hook(path);
    }
    holders = told ? std::move(*told) : askTheSystem(path);
    if (holders.answer == FileHolders::Answer::CannotTell && question) {
        if (const auto look = lookedInQuestion(application::normalizedPathKey(path))) {
            // Somebody, unnamed: the open shared with nobody tells no more.
            holders.answer = look->held ? FileHolders::Answer::Others : FileHolders::Answer::Nobody;
            holders.byOneLook = true;
            holders.others.clear();
            if (look->held) {
                holders.others.emplace_back(0, std::string());
            }
        }
    }
    return holders;
}

bool asksWhoHasOpen(const std::string &path)
{
    // In any case: FAT keeps the case it was given, and Windows finds the
    // file by either.
    const std::string low = lowered(path);
    return low.ends_with(".db") || low.ends_with(".pdb") || low.ends_with(".db-wal") || low.ends_with(".db-journal");
}

std::string holderName(const FileHolders &holders)
{
    static const std::string Unnamed = "another program";
    if (holders.answer != FileHolders::Answer::Others || holders.others.empty()) {
        return Unnamed;
    }
    const std::string &first = holders.others.front().second;
    const bool one = std::all_of(holders.others.begin(), holders.others.end(), [&first](const auto &other) { return other.second == first; });
    return one && !first.empty() ? first : Unnamed;
}

std::string programNameOfImage(const std::string &image)
{
    const std::size_t slash = image.find_last_of("/\\");
    std::string name = slash == std::string::npos ? image : image.substr(slash + 1);
    if (lowered(name).ends_with(".exe")) {
        name.resize(name.size() - 4);
    }
    const std::string low = lowered(name);
    if (low.starts_with("rekordbox")) {
        return "rekordbox";
    }
    if (low == "engine dj") {
        return "Engine DJ";
    }
    if (low == "mixxx") {
        return "Mixxx";
    }
    return name;
}

bool mayTrustTimeOf(const std::string &path)
{
    if (!asksWhoHasOpen(path)) {
        return true;
    }
    return timeCountsBy(whoHasOpen(path));
}

bool fileIsHeldOpenByAnswer(const std::string &path, std::optional<FileHolders> *told)
{
    FileHolders holders = whoHasOpen(path);
    const bool held = heldAsTold(holders, path);
    if (told != nullptr) {
        *told = std::move(holders);
    }
    return held;
}

bool fileIsHeldOpenForAPerson(const std::string &path, std::optional<FileHolders> *told)
{
    if (const auto &hook = fileIsOpenForTesting(); hook && hook(path)) {
        return true;
    }
    if (!asksWhoHasOpen(path)) {
        return openWithoutSharingRefused(path);
    }
    const FileHolders holders = whoHasOpen(path);
    if (told != nullptr) {
        *told = holders;
    }
    if (holders.byOneLook || (holders.answer == FileHolders::Answer::CannotTell && question && isRegularFile(path))) {
        const std::string key = application::normalizedPathKey(path);
        const auto now = std::chrono::steady_clock::now();
        // Free stays for the rest of the question: that open, made in the
        // instant a program opens the library, can leave the program with it
        // read-only. A file found held is looked at again after a while,
        // where that open is refused and holds nothing, so the save goes on
        // once the program lets go.
        if (const auto look = lookedInQuestion(key); look && (!look->held || now - look->at < HeldOpenQuestion::LookAgainAfter)) {
            return look->held;
        }
        const bool held = openWithoutSharingRefused(path);
        question->m_looked[key] = {held, now};
        return held;
    }
    return heldAsTold(holders, path);
}

HeldOpenQuestion::HeldOpenQuestion() : m_outer(question)
{
    question = this;
}

HeldOpenQuestion::~HeldOpenQuestion()
{
    question = m_outer;
}

bool openWithoutSharingRefused(const std::string &path)
{
    return openWithoutSharing(path) == OpenAlone::Refused;
}

std::function<std::uint32_t(const std::string &path)> &openWithoutSharingErrorForTesting()
{
    static std::function<std::uint32_t(const std::string &path)> hook;
    return hook;
}

// By number, so that the tests can ask off Windows too.
bool isDamageError(std::uint32_t windowsError)
{
    switch (windowsError) {
    case 23:  // ERROR_CRC
    case 27:  // ERROR_SECTOR_NOT_FOUND
    case 30:  // ERROR_READ_FAULT
    case 1117:  // ERROR_IO_DEVICE
    case 1392:  // ERROR_FILE_CORRUPT
    case 1393:  // ERROR_DISK_CORRUPT
        return true;
    default:
        return false;
    }
}

namespace
{
OpenAlone openAloneByError(std::uint32_t windowsError)
{
    switch (windowsError) {
    case 32:  // ERROR_SHARING_VIOLATION
    case 33:  // ERROR_LOCK_VIOLATION
        return OpenAlone::Refused;
    case 2:  // ERROR_FILE_NOT_FOUND
    case 3:  // ERROR_PATH_NOT_FOUND
        return OpenAlone::Free;
    default:
        return isDamageError(windowsError) ? OpenAlone::Free : OpenAlone::CannotTell;
    }
}
}  // namespace

OpenAlone openWithoutSharing(const std::string &path)
{
    if (asksWhoHasOpen(path)) {
        ++opensShared;
    }
    if (const auto &hook = openWithoutSharingForTesting()) {
        if (const std::optional<bool> refused = hook(path)) {
            return *refused ? OpenAlone::Refused : OpenAlone::Free;
        }
    }
    if (const auto &hook = openWithoutSharingErrorForTesting()) {
        if (const std::uint32_t error = hook(path)) {
            return openAloneByError(error);
        }
    }
#if defined(_WIN32)
    // Shared with nobody, so refused while anybody has it open. A folder, a
    // file this user may not read and one that is not there give another
    // error.
    HANDLE h = CreateFileW(longPathSafe(pathFromUtf8(path)).c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return openAloneByError(GetLastError());
    }
    CloseHandle(h);
#else
    (void)path;
#endif
    return OpenAlone::Free;
}

bool readRefusedForSharing(const std::string &path)
{
    if (unreadableForTesting(path)) {
        return true;
    }
#if defined(_WIN32)
    HANDLE h = CreateFileW(longPathSafe(pathFromUtf8(path)).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return GetLastError() == ERROR_SHARING_VIOLATION;
    }
    CloseHandle(h);
#endif
    // It opens now. A program that shares it has it: the read failed for
    // something else. Nobody has it, or that can't be told: one that had it
    // with no sharing may have written it and let go since the read, and
    // the log beside it is not of what it holds now.
    return whoHasOpen(path).answer != FileHolders::Answer::Others;
}

std::uint64_t opensWithoutSharing()
{
    return opensShared;
}

std::function<std::optional<FileHolders>(const std::string &path)> &whoHasOpenForTesting()
{
    static std::function<std::optional<FileHolders>(const std::string &)> hook;
    return hook;
}

std::function<std::optional<bool>(const std::string &path)> &openWithoutSharingForTesting()
{
    static std::function<std::optional<bool>(const std::string &)> hook;
    return hook;
}

}  // namespace seabass::infrastructure
