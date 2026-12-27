// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/track_import/copy_ahead.hpp"

#include <algorithm>
#include <iterator>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/track_import/verified_file_copy.hpp"
#include "storageprobe/disk_space.hpp"

namespace seabass::infrastructure::track_import
{

namespace fs = std::filesystem;

fs::path waitingNameFor(const fs::path &destination)
{
    fs::path waiting = destination;
    waiting += ImportVerifiedSuffix;
    return waiting;
}

bool pathInside(const fs::path &root, const fs::path &path, bool foldCase)
{
    const auto spelled = [foldCase](const fs::path &p) {
        const fs::path normal = p.lexically_normal();
        return foldCase ? pathFromUtf8(application::foldedText(pathToUtf8(normal))) : normal;
    };
    const fs::path relative = spelled(path).lexically_relative(spelled(root));
    return !relative.empty() && !relative.is_absolute() && *relative.begin() != ".." && *relative.begin() != ".";
}

bool roomForWaitingName(const fs::path &destination)
{
    // UTF-16 code units, as FAT32 and exFAT count a name: one for each
    // code point, two for one beyond the basic plane (four UTF-8 bytes).
    std::size_t units = 0;
    for (const unsigned char byte : pathToUtf8(destination.filename())) {
        if ((byte & 0xC0) != 0x80) {
            units += byte >= 0xF0 ? 2 : 1;
        }
    }
    return units + std::char_traits<char>::length(ImportVerifiedSuffix)
        + std::char_traits<char>::length(ImportTempSuffix)
        <= MaxStickNameUnits;
}

namespace
{

std::string megabytes(std::uint64_t bytes)
{
    return std::to_string((bytes + (std::uint64_t{1} << 20) - 1) >> 20) + " MB";
}

// Whether `path` is inside `root` on this system: on Windows by their
// spelling with case folded, as its filesystems name files.
bool inside(const fs::path &root, const fs::path &path)
{
#if defined(_WIN32)
    return pathInside(root, path, true);
#else
    return pathInside(root, path, false);
#endif
}

}  // namespace

struct CopyAhead::State {
    explicit State(fs::path root) : stickRoot(std::move(root)), closes(pathToUtf8(stickRoot)) {}

    fs::path stickRoot;
    LateCloses closes;  // of the copies made here
    std::vector<CopyAheadFile> files;
    Options options;
    application::CancellationToken cancel;
    std::thread worker;
    bool started = false;

    mutable std::mutex lock;
    std::vector<std::optional<CopiedAhead>> copied;
    std::vector<std::string> errors;
    // The indices whose waiting name this copy holds
    // (holdImportWaitingFile()), released by removeCopied().
    std::vector<bool> held;
    // The indices this copy started a copy for: only their temporary
    // files can be its own.
    std::vector<bool> tried;
    std::string stopped;
    bool cancelled = false;
    // The folders this copy made: taken away again by removeCopied(),
    // deepest first, while empty.
    std::vector<fs::path> madeFolders;

    std::optional<std::uint64_t> available() const
    {
        if (options.availableSpace) {
            return options.availableSpace(stickRoot);
        }
        std::error_code ec;
        const fs::space_info space = storageprobe::diskSpace(longPathSafe(stickRoot), ec);
        if (ec) {
            return std::nullopt;
        }
        return static_cast<std::uint64_t>(space.available);
    }

    std::uint64_t onStickSize(std::uint64_t bytes) const
    {
        const std::uint64_t cluster = std::max<std::uint64_t>(options.clusterBytes, 1);
        return (bytes + cluster - 1) / cluster * cluster;
    }

    // The size of a source, 0 for one that cannot be read (its copy says
    // why).
    static std::uint64_t sourceSize(const fs::path &source)
    {
        std::error_code ec;
        const std::uintmax_t size = fs::file_size(longPathSafe(source), ec);
        return ec ? 0 : static_cast<std::uint64_t>(size);
    }

    void run()
    {
        for (std::size_t index = 0; index < files.size(); ++index) {
            if (cancel.cancelled()) {
                std::lock_guard<std::mutex> guard(lock);
                cancelled = true;
                return;
            }
            const CopyAheadFile &file = files[index];
            // A place that is taken already would refuse the rename in
            // the save: not worth a copy now.
            if (std::string taken = placeTaken(file.destination); !taken.empty()) {
                std::lock_guard<std::mutex> guard(lock);
                errors[index] = std::move(taken);
                continue;
            }
            const std::uint64_t needed = onStickSize(sourceSize(file.source)) + options.reserveBytes;
            const std::optional<std::uint64_t> free = available();
            if (!free) {
                stopUnasked(index);
                return;
            }
            if (*free < needed) {
                stopFull(index);
                return;
            }
            // A name too long for its waiting name and that one's
            // temporary name: the save copies it as it copies any.
            if (!roomForWaitingName(file.destination)) {
                std::lock_guard<std::mutex> guard(lock);
                errors[index] = pathToUtf8(file.destination.filename())
                    + " has too long a name to be copied while the tracks are analysed; it is copied when you keep "
                      "the import";
                continue;
            }
            const fs::path waiting = waitingNameFor(file.destination);
            // Two files of one import for one place: the first is copied.
            if (!holdImportWaitingFile(waiting)) {
                std::lock_guard<std::mutex> guard(lock);
                errors[index] = pathToUtf8(file.destination.filename()) + " is in this import twice; not copied twice";
                continue;
            }
            {
                std::lock_guard<std::mutex> guard(lock);
                held[index] = true;
            }
            // A file under the waiting name that nothing held is what an
            // import that was interrupted left. Holding this source's
            // bytes, read whole, it is taken as it is (Resume): nothing
            // copied again. Otherwise replaced. Never a link.
            {
                std::error_code ec;
                if (fs::is_regular_file(fs::symlink_status(longPathSafe(waiting), ec)) && !ec) {
                    const FileCopyResult kept = takeWaitingFile(file.source, waiting, cancel);
                    if (kept.cancelled) {
                        std::lock_guard<std::mutex> guard(lock);
                        cancelled = true;
                        return;
                    }
                    if (kept.copied) {
                        {
                            std::lock_guard<std::mutex> guard(lock);
                            CopiedAhead done;
                            done.destination = file.destination;
                            done.waiting = waiting;
                            done.bytes = kept.bytes;
                            done.sha256 = kept.sha256;
                            done.endsSha256 = kept.endsSha256;
                            done.sourceModified = kept.sourceModified;
                            copied[index] = done;
                        }
                        if (options.onStick) {
                            options.onStick(index);
                        }
                        continue;
                    }
                    fs::remove(longPathSafe(waiting), ec);
                }
            }
            // The folders the copy will make, recorded before it makes
            // them.
            std::vector<fs::path> missing;
            for (fs::path at = file.destination.parent_path(); inside(stickRoot, at); at = at.parent_path()) {
                std::error_code ec;
                if (fs::symlink_status(longPathSafe(at), ec).type() != fs::file_type::not_found) {
                    break;
                }
                missing.push_back(at);
            }
            {
                std::lock_guard<std::mutex> guard(lock);
                madeFolders.insert(madeFolders.end(), missing.begin(), missing.end());
            }

            FileCopyOptions copying;
            copying.cancel = cancel;
            copying.flushEach = false;
            copying.chunkSize = options.chunkSize;
            if (options.progress) {
                copying.progress = [this, index](std::uint64_t written) {
                    options.progress(index, written);
                };
            }
            {
                std::lock_guard<std::mutex> guard(lock);
                tried[index] = true;
            }
            const FileCopyResult result = copyFileVerified(file.source, waiting, copying);
            if (result.cancelled) {
                std::lock_guard<std::mutex> guard(lock);
                cancelled = true;
                return;
            }
            if (!result.copied) {
                {
                    std::lock_guard<std::mutex> guard(lock);
                    errors[index] = result.error;
                }
                // A copy that failed for want of room is the stick full,
                // and so is every one after it.
                const std::optional<std::uint64_t> left = available();
                if (!left) {
                    stopUnasked(index);
                    return;
                }
                if (*left < needed) {
                    stopFull(index);
                    return;
                }
                continue;
            }
            {
                std::lock_guard<std::mutex> guard(lock);
                CopiedAhead done;
                done.destination = file.destination;
                done.waiting = waiting;
                done.bytes = result.bytes;
                done.sha256 = result.sha256;
                done.endsSha256 = result.endsSha256;
                done.sourceModified = result.sourceModified;
                copied[index] = done;
            }
            if (options.onStick) {
                options.onStick(index);
            }
        }
    }

    // Why the file cannot go to `destination` because something is
    // there already, or cannot be looked at; empty when the place is
    // free.
    static std::string placeTaken(const fs::path &destination)
    {
        std::error_code ec;
        const fs::file_status status = fs::symlink_status(longPathSafe(destination), ec);
        const std::string name = pathToUtf8(destination.filename());
        if (status.type() == fs::file_type::not_found) {
            return {};
        }
        if (ec) {
            return "could not look at the place for " + name + " on the stick; not copied";
        }
        return name + " is on the stick already; not replaced";
    }

    // The stick did not say how much room it has: gone, most likely.
    // Never told as a full stick.
    void stopUnasked(std::size_t index)
    {
        std::lock_guard<std::mutex> guard(lock);
        const std::size_t left = files.size() - index;
        stopped = "Seabass could not ask the stick how much room it has left, so " + std::to_string(left)
            + (left == 1 ? " track was" : " tracks were")
            + " not copied. The stick may have been removed: check that it is still plugged in.";
    }

    void stopFull(std::size_t index)
    {
        std::lock_guard<std::mutex> guard(lock);
        const std::size_t left = files.size() - index;
        stopped = "The stick ran out of room. " + std::to_string(left) + (left == 1 ? " track" : " tracks")
            + " did not fit and " + (left == 1 ? "was" : "were")
            + " not copied. Make room on the stick, or import fewer tracks.";
    }
};

CopyAhead::CopyAhead(fs::path stickRoot, std::vector<CopyAheadFile> files, Options options)
    : m_state(std::make_unique<State>(std::move(stickRoot)))
{
    m_state->files = std::move(files);
    m_state->options = std::move(options);
    m_state->copied.resize(m_state->files.size());
    m_state->errors.resize(m_state->files.size());
    m_state->held.resize(m_state->files.size(), false);
    m_state->tried.resize(m_state->files.size(), false);
}

CopyAhead::~CopyAhead()
{
    cancel();
    wait();
    try {
        removeCopied();
    } catch (...) {
        // Out of memory for the list of what was removed: what stays is
        // what a pulled stick leaves, for the next import's sweep.
    }
}

std::string CopyAhead::refusal() const
{
    const State &s = *m_state;
    for (const CopyAheadFile &file : s.files) {
        if (!inside(s.stickRoot, file.destination)) {
            return "A track was planned for a place outside the stick, so nothing "
                   "was copied. Start the import "
                   "again.";
        }
    }
    std::uint64_t needed = s.options.reserveBytes;
    for (const CopyAheadFile &file : s.files) {
        needed += s.onStickSize(State::sourceSize(file.source));
    }
    const std::optional<std::uint64_t> free = s.available();
    if (!free) {
        return "Seabass could not find out how much room is free on the stick, so "
               "nothing was copied. Check that "
               "the stick is still plugged in, then try again.";
    }
    if (*free < needed) {
        return "The tracks do not fit on the stick: they need " +
           megabytes(needed) + " and the stick has " + megabytes(*free) +
           " free. Nothing was copied. Make room on the stick, or import fewer "
           "tracks.";
    }
    return {};
}

std::string CopyAhead::start()
{
    if (m_state->started) {
        return "This import has already started.";
    }
    if (std::string why = refusal(); !why.empty()) {
        return why;
    }
    m_state->started = true;
    State *state = m_state.get();
    m_state->worker = std::thread([state]() {
        try {
            state->run();
        } catch (...) {
            std::lock_guard<std::mutex> guard(state->lock);
            state->stopped =
                "The copy to the stick stopped on an error Seabass did "
                "not expect. Nothing was added "
                "to the libraries. Try the import again.";
        }
    });
    return {};
}

void CopyAhead::cancel()
{
    m_state->cancel.cancel();
}

void CopyAhead::wait()
{
    if (m_state->worker.joinable()) {
        m_state->worker.join();
    }
}

std::optional<CopiedAhead> CopyAhead::copied(std::size_t index) const
{
    std::lock_guard<std::mutex> guard(m_state->lock);
    return index < m_state->copied.size() ? m_state->copied[index] : std::nullopt;
}

std::string CopyAhead::error(std::size_t index) const
{
    std::lock_guard<std::mutex> guard(m_state->lock);
    return index < m_state->errors.size() ? m_state->errors[index] : std::string();
}

std::size_t CopyAhead::onStickCount() const
{
    std::lock_guard<std::mutex> guard(m_state->lock);
    return static_cast<std::size_t>(std::count_if(m_state->copied.begin(), m_state->copied.end(), [](const auto &c) {
        return c.has_value();
    }));
}

std::string CopyAhead::stopped() const
{
    std::lock_guard<std::mutex> guard(m_state->lock);
    return m_state->stopped;
}

bool CopyAhead::cancelled() const
{
    std::lock_guard<std::mutex> guard(m_state->lock);
    return m_state->cancelled;
}

bool CopyAhead::cancelRequested() const
{
    return m_state->cancel.cancelled();
}

std::string CopyAhead::flush()
{
    wait();
    std::vector<fs::path> files;
    {
        std::lock_guard<std::mutex> guard(m_state->lock);
        for (const auto &c : m_state->copied) {
            if (c) {
                files.push_back(c->waiting);
            }
        }
    }
    if (files.empty()) {
        return {};
    }
    const std::string failed =
        "The copied tracks could not be written out to the stick, so none of "
        "them was added. "
        "Check that the stick is still plugged in, then import again.";
    try {
        // It waits for the closes first, and fails if one of them did.
        std::error_code error;
        const FilesystemFlush flushed = flushFilesystemOfChecked(pathToUtf8(m_state->stickRoot), error, &m_state->closes);
        if (flushed == FilesystemFlush::Failed) {
            return failed;
        }
        // Linux's syncfs() sends no cache flush to a vfat or exFAT
        // device; a file's fsync does, for the whole device. Where there
        // is no flush of a whole volume (Windows), each file.
        const bool eachFile = flushed == FilesystemFlush::Unsupported;
#if defined(__APPLE__)
        const bool oneFile = false;
#else
        const bool oneFile = !eachFile;
#endif
        for (const fs::path &file : files) {
            if (!eachFile && !oneFile) {
                break;
            }
            stick_backup::PosixArchiveFile handle(longPathSafe(file),
                                                  stick_backup::PosixArchiveFile::OpenMode::ReadWriteExisting);
            handle.barrier();
            if (!eachFile) {
                break;
            }
        }
    } catch (...) {
        return failed;
    }
    std::lock_guard<std::mutex> guard(m_state->lock);
    for (auto &c : m_state->copied) {
        if (c) {
            c->flushed = true;
        }
    }
    return {};
}

std::vector<fs::path> CopyAhead::removeCopied()
{
    wait();
    std::vector<fs::path> removed;
    std::lock_guard<std::mutex> guard(m_state->lock);
    for (std::size_t index = 0; index < m_state->files.size(); ++index) {
        const fs::path waiting = waitingNameFor(m_state->files[index].destination);
        fs::path temp = waiting;
        temp += ImportTempSuffix;
        // Only what this copy can have made: the waiting name of a file
        // it copied, and the temporary file of any it tried. A link is
        // never removed, nor anything under the destination's own name.
        for (const fs::path &candidate : {waiting, temp}) {
            if (candidate == waiting ? !m_state->copied[index] : !m_state->tried[index]) {
                continue;
            }
            std::error_code ec;
            const fs::file_status status = fs::symlink_status(longPathSafe(candidate), ec);
            if (ec || !fs::is_regular_file(status)) {
                continue;
            }
            if (fs::remove(longPathSafe(candidate), ec) && !ec) {
                removed.push_back(candidate);
            }
        }
        m_state->copied[index].reset();
        if (m_state->held[index]) {
            releaseImportWaitingFile(waiting);
            m_state->held[index] = false;
        }
    }
    // Deepest first, over every file: one file may have made a folder
    // another made a folder in.
    std::stable_sort(m_state->madeFolders.begin(),
                     m_state->madeFolders.end(),
                     [](const fs::path &a, const fs::path &b) {
                         return std::distance(a.begin(), a.end()) > std::distance(b.begin(), b.end());
                     });
    for (const fs::path &folder : m_state->madeFolders) {
        std::error_code ec;
        fs::remove(longPathSafe(folder),
                   ec);  // refuses a folder with something in it
    }
    m_state->madeFolders.clear();
    return removed;
}

}  // namespace seabass::infrastructure::track_import
