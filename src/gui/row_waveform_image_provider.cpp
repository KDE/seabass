// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/row_waveform_image_provider.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QFont>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QPainterPath>
#include <QSet>
#include <QQmlEngine>
#include <QThread>

#include <algorithm>
#include <chrono>
#include <cmath>

#include "domain/track_analysis.hpp"
#include "gui/cover_cache.hpp"
#include "gui/pooled_image_response.hpp"
#include "gui/qt_path.hpp"
#include "gui/track_analysis_cache.hpp"
#include "infrastructure/engine/libdjinterop_waveform_reader.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_path_index.hpp"

namespace seabass::gui
{

namespace
{

// Theme.qml's and WaveformView's values, dark mode (the only one). The
// strip is made off the GUI thread, where no QML item can be asked.
constexpr double BarOpacity = 0.8;
constexpr double UnplayedOpacity = 0.62;
constexpr double StackedFull = 1.2;
const QColor RekordboxLow(0x00, 0x50, 0xff);
const QColor RekordboxMid(0xe3, 0x8a, 0x26);
const QColor RekordboxHigh(0xf2, 0xf2, 0xee);
const QColor EngineLow(0x0b, 0x99, 0xe8);
const QColor EngineMid(0x23, 0xd5, 0x81);
const QColor EngineHigh(0xe4, 0xee, 0xee);
const QColor BlueBar(0x1e, 0x6c, 0xff);
const QColor MemoryCue(0xe4, 0xee, 0xf7);
const QColor HotCueDefault(0xff, 0xcc, 0x00);

QString stampOf(const QString &path)
{
    const QFileInfo info(path);
    if (!info.isFile()) {
        return QStringLiteral("-");
    }
    return QString::number(info.size()) + QLatin1Char('@') + QString::number(info.lastModified().toMSecsSinceEpoch());
}

QString cuesCanonical(const std::vector<RowStripCue> &cues)
{
    QString text;
    for (const RowStripCue &cue : cues) {
        text += QString::number(std::llround(cue.positionMs)) + QLatin1Char(',') + (cue.hot ? '1' : '0')
            + QLatin1Char(',') + QString::number(cue.loopEndMs < 0 ? -1 : std::llround(cue.loopEndMs)) + QLatin1Char(',')
            + (cue.color.isValid() ? cue.color.name(QColor::HexArgb) : QStringLiteral("-")) + QLatin1Char(',')
            + QString::number(cue.number) + QLatin1Char(';');
    }
    return text;
}

QColor ink(const QColor &on)
{
    return on.lightness() > 140 ? QColor(Qt::black) : QColor(Qt::white);
}

}  // namespace

RowWaveformService::RowWaveformService(const QString &cacheFile, std::int64_t capBytes, std::int64_t memoryBytes)
{
    if (!cacheFile.isEmpty()) {
        m_cache = std::make_shared<CoverCache>(cacheFile, capBytes, memoryBytes);
    }
}

RowWaveformService::~RowWaveformService() = default;

void RowWaveformService::injectAnalysis(const QString &sourceId, std::vector<domain::WaveformColumn> columns,
                                        const QString &look, const QString &folder)
{
    const std::lock_guard<std::mutex> guard(m_injectLock);
    m_injected.insert(sourceId, Injected{std::move(columns), look, folder});
}

void RowWaveformService::clearInjected()
{
    const std::lock_guard<std::mutex> guard(m_injectLock);
    m_injected.clear();
}

void RowWaveformService::hold()
{
    const std::lock_guard<std::mutex> guard(m_gateLock);
    m_held = true;
}

void RowWaveformService::release()
{
    {
        const std::lock_guard<std::mutex> guard(m_gateLock);
        m_held = false;
    }
    m_gate.notify_all();
}

void RowWaveformService::setRenderHook(std::function<void()> hook)
{
    const std::lock_guard<std::mutex> guard(m_hookLock);
    m_renderHook = std::move(hook);
}

void RowWaveformService::setKeepHook(std::function<void()> hook)
{
    const std::lock_guard<std::mutex> guard(m_hookLock);
    m_keepHook = std::move(hook);
}

std::shared_ptr<const infrastructure::rekordbox::AnlzPathIndex> RowWaveformService::indexFor(const QString &pioneerRoot,
                                                                                              bool &failed)
{
    namespace fs = std::filesystem;
    failed = false;
    std::error_code ec;
    const fs::path pdb = pathFromUtf8(pioneerRoot.toStdString()) / "rekordbox" / "export.pdb";
    const auto modified = infrastructure::lastWriteTime(pdb, ec);
    if (ec) {
        return nullptr;
    }
    const auto size = fs::file_size(pdb, ec);
    if (ec) {
        return nullptr;
    }
    const auto kept = [&]() -> const IndexEntry * {
        const auto found = m_indexes.find(pioneerRoot);
        if (found == m_indexes.end() || found->second.modified != modified || found->second.size != size) {
            return nullptr;
        }
        // A failed parse is believed only for a few seconds: a pdb caught
        // half written can come back with the same size and (2 s) time.
        const bool young = std::chrono::steady_clock::now() - found->second.failedAt
            < std::chrono::milliseconds(m_failedIndexLife.load());
        return found->second.index != nullptr || young ? &found->second : nullptr;
    };
    std::shared_ptr<std::mutex> parsing;
    {
        const std::lock_guard<std::mutex> guard(m_indexLock);
        if (const IndexEntry *entry = kept()) {
            failed = entry->index == nullptr;
            return entry->index;
        }
        auto &slot = m_parseLocks[pioneerRoot];
        if (!slot) {
            slot = std::make_shared<std::mutex>();
        }
        parsing = slot;
    }
    // Parsed outside the map's lock (a pdb takes a while, and the others'
    // lookups, other sticks or this one's hits, do not wait for it), by one
    // thread at a time for this folder: the others wait here and take its
    // result. A pdb that cannot be parsed is kept as that, under its stamp, for
    // m_failedIndexLife (then it is parsed again).
    const std::lock_guard<std::mutex> parse(*parsing);
    std::uint64_t epoch = 0;
    std::uint64_t generation = 0;
    {
        const std::lock_guard<std::mutex> guard(m_indexLock);
        if (const IndexEntry *entry = kept()) {
            failed = entry->index == nullptr;
            return entry->index;
        }
        epoch = m_indexEpoch;
        generation = m_indexGenerations[rootKey(pioneerRoot)];
    }
    m_parses.fetch_add(1);
    std::shared_ptr<const infrastructure::rekordbox::AnlzPathIndex> index;
    try {
        index = std::make_shared<const infrastructure::rekordbox::AnlzPathIndex>(pioneerRoot.toStdString());
    } catch (const std::exception &) {
        index = nullptr;
    }
    if (index == nullptr) {
        // A pdb that failed to parse may have been caught while it was
        // being written: kept as failed only if it is the file that was
        // looked at before, not one that changed under the parse.
        std::error_code again;
        const auto modifiedAfter = infrastructure::lastWriteTime(pdb, again);
        const auto sizeAfter = again ? std::uintmax_t{0} : fs::file_size(pdb, again);
        if (again || modifiedAfter != modified || sizeAfter != size) {
            failed = true;
            return nullptr;
        }
    }
    const std::lock_guard<std::mutex> guard(m_indexLock);
    failed = index == nullptr;
    if (epoch != m_indexEpoch || generation != m_indexGenerations[rootKey(pioneerRoot)]) {
        // A write of this export.pdb was noted since the parse began: what
        // it read may be the old file, so it is used this once, not kept.
        return index;
    }
    m_indexes[pioneerRoot] = IndexEntry{modified, size, index,
                                        index == nullptr ? std::chrono::steady_clock::now()
                                                         : std::chrono::steady_clock::time_point{}};
    return index;
}

QString RowWaveformService::rootKey(const QString &pioneerRoot)
{
    QString key = QDir::cleanPath(pioneerRoot).toLower();
    while (key.size() > 1 && key.endsWith(QLatin1Char('/'))) {
        key.chop(1);
    }
    return key;
}

QString RowWaveformService::folderKey(const QString &filePath)
{
    return (QFileInfo(QDir::cleanPath(filePath)).absolutePath() + QLatin1Char('/')).toLower();
}

QString RowWaveformService::keyFor(const RowStripRequest &request)
{
    QString who;
    QString folder = QStringLiteral("other/");
    {
        const std::lock_guard<std::mutex> guard(m_injectLock);
        if (const auto found = m_injected.constFind(request.sourceId); found != m_injected.constEnd()) {
            // The file key a test fakes: unchanged when its data is replaced.
            who = QStringLiteral("test|") + found->folder + QLatin1Char('|') + request.sourceId;
            // The same normalizer as the write hook's (forgetWrittenFolders
            // spells a noted path's folder through folderKey), so the two
            // keys match on every platform: on Windows a leading-slash path
            // is drive-relative, and absolutePath() prepends the current
            // drive there, while the raw injected folder kept it off.
            folder = folderKey(found->folder + QStringLiteral("/x"));
        }
    }
    if (who.isEmpty() && request.format == QLatin1String("rekordbox")) {
        bool failed = false;
        const auto index = indexFor(request.libraryPath, failed);
        if (failed) {
            return {};
        }
        const std::string identity = TrackAnalysisCache::rekordboxAnalysisIdentity(
            request.libraryPath.toStdString(), request.sourceId.toStdString(), index.get());
        if (identity.empty()) {
            return {};
        }
        who = QString::fromStdString(identity) + QLatin1Char('|') + request.sourceId;
        // The .DAT's folder, spelled as the write hook's: lowered, ending in '/'.
        folder = folderKey(who.left(who.indexOf(QLatin1Char('|'))));
    } else if (who.isEmpty() && request.format == QLatin1String("engine")) {
        // m.db's stamp moves with most writes (an Engine library has no
        // analysis files); one that keeps size inside a FAT tick is told by
        // the noted write: the durable replace notes it, and a save notes an
        // m.db it wrote in place once it ends (SaveContext).
        const QString db = QDir(request.libraryPath).filePath(QStringLiteral("Database2/m.db"));
        // The database's own folder: a noted write of m.db drops these strips.
        folder = folderKey(db);
        const QString stamp = stampOf(db);
        if (stamp == QLatin1String("-")) {
            return {};
        }
        who = db + QLatin1Char('|') + stamp + QLatin1Char('|') + stampOf(db + QStringLiteral("-wal")) + QLatin1Char('|')
            + request.sourceId;
    }
    if (who.isEmpty()) {
        return {};
    }
    const QString text = who + QStringLiteral("|") + QString::number(request.size.width()) + QLatin1Char('x')
        + QString::number(request.size.height()) + QStringLiteral("|v") + QString::number(RenderVersion) + QLatin1Char('|')
        + QString::number(std::llround(request.durationMs)) + QLatin1Char('|') + cuesCanonical(request.cues);
    // The folder first: forgetting a folder's strips is a range over the key.
    return QString::fromLatin1(KeyPrefix) + folder
        + QString::fromLatin1(QCryptographicHash::hash(text.toUtf8(), QCryptographicHash::Sha256).toHex());
}

void RowWaveformService::forgetWrittenFolders()
{
    // Under the lock for the whole of it: a thread that finds nothing behind
    // has waited for the one that took the writes to finish dropping them.
    const std::lock_guard<std::mutex> guard(m_writesLock);
    if (!m_writes.behind()) {
        return;
    }
    const infrastructure::AnalysisFileWriteReader::Writes written = m_writes.take();
    {
        // The export.pdb indexes of the roots written (all, if some writes
        // were forgotten): their stamp may not show a rewrite inside FAT's
        // two seconds at the same size. m_indexLock briefly, never a parse
        // lock; a parse in flight finds the generation moved and keeps
        // nothing.
        const std::lock_guard<std::mutex> indexGuard(m_indexLock);
        if (written.everything) {
            ++m_indexEpoch;
            m_indexes.clear();
        }
        for (const std::string &path : written.paths) {
            if (!infrastructure::isExportPdbPath(path)) {
                continue;
            }
            // <root>/rekordbox/export.pdb
            const QString root = QFileInfo(QFileInfo(pathToQString(pathFromUtf8(path))).absolutePath()).absolutePath();
            const QString wanted = rootKey(root);
            ++m_indexGenerations[wanted];
            for (auto it = m_indexes.begin(); it != m_indexes.end();) {
                it = rootKey(it->first) == wanted ? m_indexes.erase(it) : std::next(it);
            }
        }
    }
    if (!m_cache) {
        return;
    }
    if (written.everything) {
        m_cache->forgetKeysWithPrefix(QString::fromLatin1(KeyPrefix));
        return;
    }
    QSet<QString> folders;
    for (const std::string &path : written.paths) {
        folders.insert(folderKey(pathToQString(pathFromUtf8(path))));
    }
    for (const QString &folder : folders) {
        m_cache->forgetKeysWithPrefix(QString::fromLatin1(KeyPrefix) + folder);
    }
}

bool RowWaveformService::analyse(const RowStripRequest &request, domain::TrackAnalysis &analysis, QString &look)
{
    m_analysisLookups.fetch_add(1);
    {
        const std::lock_guard<std::mutex> guard(m_injectLock);
        if (const auto found = m_injected.constFind(request.sourceId); found != m_injected.constEnd()) {
            analysis.waveform = found->columns;
            look = found->look;
            return !analysis.waveform.empty();
        }
    }
    try {
        if (request.format == QLatin1String("rekordbox")) {
            bool failed = false;
            const auto index = indexFor(request.libraryPath, failed);
            if (failed) {
                // A pdb that cannot be read: no per-row search of it either.
                return false;
            }
            analysis = TrackAnalysisCache::shared().rekordboxAnalysis(request.libraryPath.toStdString(),
                                                                      request.sourceId.toStdString(), index.get());
        } else if (request.format == QLatin1String("engine")) {
            // One at a time: a library's database is opened for each.
            static std::mutex engineLock;
            const std::lock_guard<std::mutex> guard(engineLock);
            analysis = infrastructure::engine::readTrackAnalysis(request.libraryPath.toStdString(),
                                                                 request.sourceId.toStdString());
        }
    } catch (const std::exception &) {
        analysis = {};
    }
    look = QString::fromLatin1(domain::waveformLookName(analysis.waveformLook));
    m_reads.fetch_add(1);
    return !analysis.waveform.empty();
}

QString RowWaveformService::cacheKey(const RowStripRequest &request)
{
    // Writes noted are taken first, as strip() does: keyFor() reads the index.
    forgetWrittenFolders();
    return keyFor(request);
}

QImage RowWaveformService::strip(const RowStripRequest &request, const std::atomic<bool> &cancelled, QString &error)
{
    if (cancelled.load()) {
        error = QStringLiteral("cancelled");
        return {};
    }
    if (!request.size.isValid() || request.size.isEmpty() || request.size.width() > 8192 || request.size.height() > 2048) {
        error = QStringLiteral("no size");
        return {};
    }
    // Strips of a folder an analysis file was written in since are gone
    // before the lookup, as the analysis cache drops its entries. A write
    // that lands between that and the hit may have left a stale strip
    // behind: the lookup is made again after dropping it.
    std::uint64_t writesBefore = 0;
    QString key;
    for (int attempt = 0; attempt < 3; ++attempt) {
        // The serial first: a write noted while the forget runs is not
        // taken by it, and must show as a change below.
        writesBefore = infrastructure::analysisFileWriteSerial();
        forgetWrittenFolders();
        key = m_cache ? keyFor(request) : QString();
        if (key.isEmpty()) {
            break;
        }
        const QImage kept = m_cache->storedImage(key);
        if (kept.isNull()) {
            break;
        }
        if (infrastructure::analysisFileWriteSerial() == writesBefore) {
            return kept;
        }
    }
    if (cancelled.load()) {
        error = QStringLiteral("cancelled");
        return {};
    }
    domain::TrackAnalysis analysis;
    QString look;
    if (!analyse(request, analysis, look)) {
        error = QStringLiteral("no waveform");
        return {};
    }
    if (cancelled.load()) {
        error = QStringLiteral("cancelled");
        return {};
    }
    if (const int delay = m_delayMs.load(); delay > 0) {
        QThread::msleep(static_cast<unsigned long>(delay));
    }
    {
        // Held by a test: waits for release(), or for the cancel.
        std::unique_lock<std::mutex> lock(m_gateLock);
        while (m_held && !cancelled.load()) {
            m_gate.wait_for(lock, std::chrono::milliseconds(20));
        }
    }
    if (cancelled.load()) {
        error = QStringLiteral("cancelled");
        return {};
    }
    const QImage image = render(analysis.waveform, look, request.durationMs, request.cues, request.size);
    m_renders.fetch_add(1);
    std::function<void()> hook;
    {
        const std::lock_guard<std::mutex> guard(m_hookLock);
        hook = m_renderHook;
    }
    if (hook) {
        hook();
    }
    if (!key.isEmpty()) {
        // The encode first, outside every lock.
        const CoverCache::KeptImage kept = CoverCache::prepareImage(image, 0);
        // Not kept when an analysis file was written meanwhile: what was
        // read may be the old one, under the unchanged file key. The check
        // and the keeping are one step under the lock the folders are
        // forgotten under, so a write that lands after the check has its
        // folder forgotten after the strip is in.
        const std::lock_guard<std::mutex> guard(m_writesLock);
        if (infrastructure::analysisFileWriteSerial() == writesBefore) {
            std::function<void()> keepHook;
            {
                const std::lock_guard<std::mutex> hookGuard(m_hookLock);
                keepHook = m_keepHook;
            }
            if (keepHook) {
                keepHook();
            }
            m_cache->keepImage(key, kept);
        }
    }
    return image;
}

QImage RowWaveformService::render(const std::vector<domain::WaveformColumn> &columns, const QString &look,
                                  double durationMs, const std::vector<RowStripCue> &cues, const QSize &size)
{
    QImage out(size, QImage::Format_ARGB32_Premultiplied);
    out.fill(Qt::transparent);
    const int w = size.width();
    const int h = size.height();
    const int n = static_cast<int>(columns.size());
    if (n == 0 || w <= 0 || h <= 0) {
        return out;
    }
    const bool threeBand = look == QLatin1String("rekordbox-3band");
    const bool engine = look == QLatin1String("engine");
    const bool layered = threeBand || engine;
    const bool bottom = !engine;

    // One bar a pixel: the loudest of the columns under it, as the view's.
    std::vector<double> low(w), mid(w), high(w);
    for (int px = 0; px < w; ++px) {
        const int i0 = std::min(n - 1, static_cast<int>(static_cast<long long>(px) * n / w));
        const int i1 = std::clamp(static_cast<int>((static_cast<long long>(px + 1) * n + w - 1) / w) - 1, i0, n - 1);
        double l = 0, m = 0, hi = 0;
        for (int i = i0; i <= i1; ++i) {
            l = std::max(l, columns[i].low);
            m = std::max(m, columns[i].mid);
            hi = std::max(hi, columns[i].high);
        }
        if (threeBand) {
            const double sum = l + m + hi;
            const double mh = m + hi;
            l = std::min(1.0, sum / StackedFull);
            m = std::min(1.0, mh / StackedFull);
            hi = std::min(1.0, hi / StackedFull);
        }
        low[px] = std::clamp(l, 0.0, 1.0);
        mid[px] = std::clamp(m, 0.0, 1.0);
        high[px] = std::clamp(hi, 0.0, 1.0);
    }

    QImage bars(size, QImage::Format_ARGB32_Premultiplied);
    bars.fill(Qt::transparent);
    {
        QPainter p(&bars);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        if (layered) {
            const double base = bottom ? h : h / 2.0;
            const double reach = bottom ? h : h / 2.0;
            const auto outline = [&](const std::vector<double> &values, const QColor &color) {
                QPainterPath path;
                path.moveTo(0, base);
                for (int px = 0; px < w; ++px) {
                    const double y = base - values[px] * reach;
                    path.lineTo(px, y);
                    path.lineTo(px + 1, y);
                }
                path.lineTo(w, base);
                if (!bottom) {
                    for (int px = w - 1; px >= 0; --px) {
                        const double y = base + values[px] * reach;
                        path.lineTo(px + 1, y);
                        path.lineTo(px, y);
                    }
                }
                path.closeSubpath();
                p.fillPath(path, color);
            };
            outline(low, engine ? EngineLow : RekordboxLow);
            outline(mid, engine ? EngineMid : RekordboxMid);
            outline(high, engine ? EngineHigh : RekordboxHigh);
        } else {
            for (int px = 0; px < w; ++px) {
                const double top = std::max({low[px], mid[px], high[px]});
                if (top <= 0) {
                    continue;
                }
                const double whiten = std::min(1.0, high[px] / top) * 0.85;
                const QColor color(static_cast<int>(BlueBar.red() + (255 - BlueBar.red()) * whiten),
                                   static_cast<int>(BlueBar.green() + (255 - BlueBar.green()) * whiten),
                                   static_cast<int>(BlueBar.blue() + (255 - BlueBar.blue()) * whiten));
                p.fillRect(QRectF(px, h - top * h, 1, top * h), color);
            }
        }
    }
    {
        QPainter p(&out);
        p.setOpacity(BarOpacity * UnplayedOpacity);
        p.drawImage(0, 0, bars);
    }

    if (durationMs > 0 && !cues.empty()) {
        QPainter p(&out);
        p.setRenderHint(QPainter::Antialiasing, true);
        const double scale = std::clamp(h / 80.0, 1.0, 3.0);
        const double flag = std::round(10 * scale);
        QFont font = p.font();
        font.setPixelSize(std::max(6, static_cast<int>(std::round(8 * scale))));
        font.setBold(true);
        p.setFont(font);
        const double lineW = std::max(2.0, std::round(2 * scale / 2));
        for (const RowStripCue &cue : cues) {
            const double x = std::clamp(cue.positionMs / durationMs, 0.0, 1.0) * w;
            const QColor color = cue.hot ? (cue.color.isValid() ? cue.color : HotCueDefault) : MemoryCue;
            if (cue.loopEndMs > cue.positionMs) {
                const double x2 = std::clamp(cue.loopEndMs / durationMs, 0.0, 1.0) * w;
                QColor wash = color;
                wash.setAlphaF(0.22);
                p.fillRect(QRectF(x, 0, std::max(1.0, x2 - x), h), wash);
                p.fillRect(QRectF(x, h - lineW, std::max(1.0, x2 - x), lineW), color);
            }
            const double left = std::clamp(x - lineW / 2, 0.0, w - lineW);
            p.fillRect(QRectF(left, 0, lineW, h), color);
            const double flagLeft = std::clamp(left, 0.0, w - flag);
            const QRectF box(flagLeft, cue.hot ? 0 : h - flag, flag, flag);
            p.fillRect(box, color);
            p.setPen(ink(color));
            p.drawText(box, Qt::AlignCenter, cue.hot ? QString::number(cue.number) : QStringLiteral("M"));
        }
    }
    return out;
}

RowWaveformImageProvider::RowWaveformImageProvider(std::shared_ptr<RowWaveformService> service)
    : m_service(std::move(service))
{
    // Two: a stick read waiting does not hold up the cache hits, and a
    // stick is not asked for more in parallel than it answers.
    for (int i = 0; i < 2; ++i) {
        m_workers.emplace_back([this] { work(); });
    }
}

RowWaveformImageProvider::~RowWaveformImageProvider()
{
    // Queued tasks go; running ones are waited for. A task owns its
    // request and the service (shared_ptr) and reaches no QObject, and
    // the response it hands its image to is guarded by its link
    // (PooledImageResponse), so nothing a task uses dies under it, at quit
    // or when a page goes.
    std::deque<QRunnable *> dropped;
    // A render held by a test must not keep the workers from ending.
    m_service->release();
    {
        const std::lock_guard<std::mutex> guard(m_queueLock);
        m_stopping = true;
        dropped.swap(m_queue);
    }
    m_wake.notify_all();
    for (std::thread &worker : m_workers) {
        worker.join();
    }
    for (QRunnable *job : dropped) {
        delete job;
    }
}

void RowWaveformImageProvider::work()
{
    for (;;) {
        QRunnable *job = nullptr;
        {
            std::unique_lock<std::mutex> lock(m_queueLock);
            m_wake.wait(lock, [this] { return m_stopping || !m_queue.empty(); });
            if (m_stopping) {
                return;
            }
            // The newest first. One that was cancelled meanwhile only
            // reports that when it is run (no reading, no drawing).
            job = m_queue.back();
            m_queue.pop_back();
        }
        job->run();
        delete job;
    }
}

QString RowWaveformImageProvider::idFor(const RowStripRequest &request)
{
    QJsonArray cues;
    for (const RowStripCue &cue : request.cues) {
        cues.append(QJsonArray{cue.positionMs, cue.hot ? 1 : 0, cue.loopEndMs,
                               cue.color.isValid() ? cue.color.name(QColor::HexRgb) : QString(), cue.number});
    }
    const QJsonObject payload{{"f", request.format}, {"p", request.libraryPath}, {"s", request.sourceId},
                              {"d", request.durationMs}, {"r", request.revision}, {"c", cues}};
    const QString text = QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact));
    QString id;
    for (const QChar c : text) {
        id += QString::number(c.unicode() | 0x10000, 16).mid(1);
    }
    return id;
}

bool RowWaveformImageProvider::requestFromId(const QString &id, RowStripRequest &request)
{
    if (id.isEmpty() || id.size() % 4 != 0) {
        return false;
    }
    QString text;
    for (qsizetype i = 0; i < id.size(); i += 4) {
        bool ok = false;
        const ushort unit = id.mid(i, 4).toUShort(&ok, 16);
        if (!ok) {
            return false;
        }
        text += QChar(unit);
    }
    const QJsonObject o = QJsonDocument::fromJson(text.toUtf8()).object();
    if (o.isEmpty()) {
        return false;
    }
    request.format = o.value("f").toString();
    request.libraryPath = o.value("p").toString();
    request.sourceId = o.value("s").toString();
    request.durationMs = o.value("d").toDouble();
    request.revision = o.value("r").toInt();
    request.cues.clear();
    for (const QJsonValue &value : o.value("c").toArray()) {
        const QJsonArray a = value.toArray();
        if (a.size() < 5) {
            continue;
        }
        RowStripCue cue;
        cue.positionMs = a.at(0).toDouble();
        cue.hot = a.at(1).toInt() != 0;
        cue.loopEndMs = a.at(2).toDouble(-1);
        const QString color = a.at(3).toString();
        cue.color = color.startsWith(QLatin1Char('#')) ? QColor(color) : QColor();
        cue.number = a.at(4).toInt();
        request.cues.push_back(cue);
    }
    return !request.sourceId.isEmpty();
}

QQuickImageResponse *RowWaveformImageProvider::requestImageResponse(const QString &id, const QSize &requestedSize)
{
    RowStripRequest request;
    const bool valid = requestFromId(id, request);
    request.size = requestedSize;
    return PooledImageResponse::startOn(
        [this](QRunnable *job) {
            {
                const std::lock_guard<std::mutex> guard(m_queueLock);
                m_queue.push_back(job);
            }
            m_wake.notify_one();
        },
        [service = m_service, request, valid](const std::atomic<bool> &cancelled, QString &error) {
            if (!valid) {
                error = QStringLiteral("bad id");
                return QImage();
            }
            return service->strip(request, cancelled, error);
        });
}

std::shared_ptr<RowWaveformService> registerRowWaveformImageProvider(QQmlEngine *engine, const QString &cacheFile)
{
    const QString file = !cacheFile.isEmpty()
        ? cacheFile
        : QFileInfo(CoverCache::defaultDatabaseFile()).dir().filePath(QStringLiteral("row-waveforms.db"));
    auto service = std::make_shared<RowWaveformService>(file);
    registerRowWaveformImageProvider(engine, service);
    return service;
}

void registerRowWaveformImageProvider(QQmlEngine *engine, std::shared_ptr<RowWaveformService> service)
{
    engine->addImageProvider(QStringLiteral("rowwave"), new RowWaveformImageProvider(std::move(service)));
}

}  // namespace seabass::gui
