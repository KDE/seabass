// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QColor>
#include <QImage>
#include <QMap>
#include <QQuickAsyncImageProvider>
#include <QRunnable>
#include <QSize>
#include <QString>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "domain/track_analysis.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "domain/waveform.hpp"

class QQmlEngine;

namespace seabass::infrastructure::rekordbox
{
class AnlzPathIndex;
}

namespace seabass::gui
{

class CoverCache;

// A cue as a strip draws it: a line where it is, a flag, a wash and a bar
// for a loop.
struct RowStripCue
{
    double positionMs = 0;
    bool hot = false;
    double loopEndMs = -1;  // < 0: not a loop
    QColor color;           // invalid: the default of its kind
    int number = 0;         // a hot cue's number, 1 up

    bool operator==(const RowStripCue &other) const = default;
};

// What one strip is made from. The Image's id carries all of it but the
// size, which is the Image's sourceSize (device pixels).
struct RowStripRequest
{
    QString format;       // "rekordbox" or "engine"
    QString libraryPath;  // PIONEER folder, or the Engine Library folder
    QString sourceId;
    double durationMs = 0;
    int revision = 0;     // QML's analysisRevision: only makes the id differ
    std::vector<RowStripCue> cues;
    QSize size;           // set from the requested size
};

// A list row's overview waveform at the largest zoom stop, drawn in C++ on
// a pool thread (the same look as WaveformView's overview, played-less) and
// kept on the computer in its own cache file (row-waveforms.db), so a row
// scrolled to is an image read, not a stick read and a Canvas painted.
//
// Everything a pool task touches lives in this object, owned by shared_ptr
// by the provider and every task: never a QObject of the GUI thread.
class RowWaveformService
{
public:
    // Drawn strips change with this: a different drawing is another key.
    static constexpr int RenderVersion = 1;
    static constexpr const char *KeyPrefix = "rowwave:";
    static constexpr std::int64_t CacheCapBytes = 100LL * 1024 * 1024;
    static constexpr std::int64_t CacheMemoryBytes = 16LL * 1024 * 1024;

    // `cacheFile` empty: nothing is kept (every strip is drawn each time).
    explicit RowWaveformService(const QString &cacheFile, std::int64_t capBytes = CacheCapBytes,
                                std::int64_t memoryBytes = CacheMemoryBytes);
    ~RowWaveformService();

    // The strip: from the cache, else read, drawn and kept. Null with
    // `error` set when there is none to draw or `cancelled` came first.
    // Called on a pool thread; the GUI thread never does.
    QImage strip(const RowStripRequest &request, const std::atomic<bool> &cancelled, QString &error);

    // The key a strip is kept under: "rowwave:" + the track's analysis
    // folder + a hash of the analysis files' key (the analysis cache's:
    // path, size, time), the cues, the size and the render version. A
    // lookup reads no analysis. "" when there is no file key to keep it by
    // (a browsed backup's analysis, a library with no file to stat).
    // Strips of a folder an analysis file was written in (infrastructure::
    // noteAnalysisFileWritten) are dropped before the next lookup, as the
    // analysis cache drops its entries: a rewrite in place may keep the
    // file key, FAT's time being 2 s.
    QString cacheKey(const RowStripRequest &request);

    // The drawing itself (no cache, no reading), for tests.
    static QImage render(const std::vector<domain::WaveformColumn> &columns, const QString &look, double durationMs,
                         const std::vector<RowStripCue> &cues, const QSize &size);

    // For tests.
    CoverCache *cache() const { return m_cache.get(); }
    int renderCount() const { return m_renders.load(); }
    int readCount() const { return m_reads.load(); }
    // Analyses asked for (read, or injected): none for a strip that was kept.
    int analysisLookups() const { return m_analysisLookups.load(); }
    void setRenderDelayMs(int ms) { m_delayMs.store(ms); }
    // A gate before a strip is drawn: while held, a render waits (a
    // cancelled one gives up) until release(). A test checks what the page
    // shows meanwhile, with no clock to race.
    void hold();
    void release();
    // Called on the pool thread once a strip is drawn, before it is kept
    // (after the delay): a test writes an analysis file there, at exactly
    // the moment that matters.
    void setRenderHook(std::function<void()> hook);
    // Called with the lock the written folders are forgotten under held,
    // after the check that no analysis file was written and before the
    // strip is kept: where a write and a forget can no longer get in.
    void setKeepHook(std::function<void()> hook);
    // Parses of an export.pdb, successful or not.
    int indexParseCount() const { return m_parses.load(); }
    // How long a pdb that failed to parse is believed (default 5 s).
    void setFailedIndexLifeMs(int ms) { m_failedIndexLife.store(ms); }

    // A waveform served for a source id instead of reading any file, as if
    // its analysis files were in `folder` (ends in '/') with a file key
    // that does not change when this is called again.
    void injectAnalysis(const QString &sourceId, std::vector<domain::WaveformColumn> columns, const QString &look,
                        const QString &folder = QStringLiteral("/test/anlz/"));
    void clearInjected();

private:
    struct Injected
    {
        std::vector<domain::WaveformColumn> columns;
        QString look;
        QString folder;
    };
    struct IndexEntry
    {
        std::filesystem::file_time_type modified;
        std::uintmax_t size = 0;
        // Null: the pdb is there and could not be parsed (kept under its
        // stamp for m_failedIndexLife, so a damaged one is not parsed again
        // for every row).
        std::shared_ptr<const infrastructure::rekordbox::AnlzPathIndex> index;
        // When the parse failed; unset for a parsed index.
        std::chrono::steady_clock::time_point failedAt;
    };
    // `failed` is set when the pdb is there and cannot be parsed. One
    // thread at a time parses a folder's; the others wait for its result.
    std::shared_ptr<const infrastructure::rekordbox::AnlzPathIndex> indexFor(const QString &pioneerRoot,
                                                                              bool &failed);
    bool analyse(const RowStripRequest &request, domain::TrackAnalysis &analysis, QString &look);
    QString keyFor(const RowStripRequest &request);
    void forgetWrittenFolders();

    std::shared_ptr<CoverCache> m_cache;
    std::atomic<int> m_renders{0};
    std::atomic<int> m_reads{0};
    std::atomic<int> m_analysisLookups{0};
    std::mutex m_writesLock;
    infrastructure::AnalysisFileWriteReader m_writes;
    std::atomic<int> m_delayMs{0};
    std::mutex m_gateLock;
    std::condition_variable m_gate;
    bool m_held = false;
    // The export.pdb indexes, one a PIONEER folder. The lock covers the
    // maps only: a pdb is parsed outside it, under its folder's own lock.
    std::mutex m_indexLock;
    std::map<QString, IndexEntry> m_indexes;
    std::map<QString, std::shared_ptr<std::mutex>> m_parseLocks;
    // Bumped (under m_indexLock) when a noted write of a root's export.pdb
    // drops its index, per root (see rootKey()) and for all at once: a parse
    // that began before is not kept, it may have read the old file.
    std::map<QString, std::uint64_t> m_indexGenerations;
    std::uint64_t m_indexEpoch = 0;
    static QString rootKey(const QString &pioneerRoot);
    // The key folder of a file's path, as the forget side spells a noted
    // path's folder: cleaned, absolute, lowered, ending in '/'.
    static QString folderKey(const QString &filePath);
    std::mutex m_hookLock;
    std::function<void()> m_renderHook;
    std::function<void()> m_keepHook;
    std::atomic<int> m_parses{0};
    std::atomic<int> m_failedIndexLife{5000};
    std::mutex m_injectLock;
    QMap<QString, Injected> m_injected;
};

// "image://rowwave/<id>", sourceSize = the size to draw at.
//
// Two worker threads of its own over one queue, the newest request first
// (the row just scrolled to is not behind the ones scrolled past), and a
// request the Image dropped (cancel(), when its delegate goes or its
// source changes) does no reading or drawing when its turn comes, nor once
// it is between steps.
class RowWaveformImageProvider : public QQuickAsyncImageProvider
{
public:
    explicit RowWaveformImageProvider(std::shared_ptr<RowWaveformService> service);
    // Stops the workers and waits for the tasks running: they hold the
    // service by shared_ptr and nothing else, so what is left is theirs.
    ~RowWaveformImageProvider() override;

    QQuickImageResponse *requestImageResponse(const QString &id, const QSize &requestedSize) override;

    // The id for a request (what qml/common/RowWaveformUrl.js builds too),
    // and back. Hex of the payload's UTF-16 units: an id comes through
    // Qt's URL handling partly decoded, so no character of it may matter.
    static QString idFor(const RowStripRequest &request);
    static bool requestFromId(const QString &id, RowStripRequest &request);

private:
    void work();

    std::shared_ptr<RowWaveformService> m_service;
    std::mutex m_queueLock;
    std::condition_variable m_wake;
    std::deque<QRunnable *> m_queue;  // the newest at the back, taken first
    bool m_stopping = false;
    std::vector<std::thread> m_workers;
};

// Registers it as "rowwave" on `engine`, over a cache in `cacheFile` (the
// default, next to the cover cache, when empty); returns the service.
std::shared_ptr<RowWaveformService> registerRowWaveformImageProvider(QQmlEngine *engine,
                                                                      const QString &cacheFile = QString());
// The same over a service made already (a test with more than one engine).
void registerRowWaveformImageProvider(QQmlEngine *engine, std::shared_ptr<RowWaveformService> service);

}  // namespace seabass::gui
