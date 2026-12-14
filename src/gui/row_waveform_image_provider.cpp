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

std::shared_ptr<const infrastructure::rekordbox::AnlzPathIndex> RowWaveformService::indexFor(const QString &pioneerRoot)
{
    namespace fs = std::filesystem;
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
    {
        const std::lock_guard<std::mutex> guard(m_indexLock);
        if (auto found = m_indexes.find(pioneerRoot);
            found != m_indexes.end() && found->second.modified == modified && found->second.size == size) {
            return found->second.index;
        }
    }
    // Parsed outside the lock: a pdb takes a while, and the others' lookups
    // (other sticks, or this one's hits) do not wait for it. Two threads
    // that miss together parse twice, and the later insert wins.
    try {
        auto index = std::make_shared<const infrastructure::rekordbox::AnlzPathIndex>(pioneerRoot.toStdString());
        const std::lock_guard<std::mutex> guard(m_indexLock);
        m_indexes[pioneerRoot] = IndexEntry{modified, size, index};
        return index;
    } catch (const std::exception &) {
        return nullptr;
    }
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
            folder = found->folder.toLower();
        }
    }
    if (who.isEmpty() && request.format == QLatin1String("rekordbox")) {
        const auto index = indexFor(request.libraryPath);
        const std::string identity = TrackAnalysisCache::rekordboxAnalysisIdentity(
            request.libraryPath.toStdString(), request.sourceId.toStdString(), index.get());
        if (identity.empty()) {
            return {};
        }
        who = QString::fromStdString(identity) + QLatin1Char('|') + request.sourceId;
        // The .DAT's folder, spelled as the write hook's: lowered, ending in '/'.
        const QString dat = who.left(who.indexOf(QLatin1Char('|')));
        folder = dat.left(dat.lastIndexOf(QLatin1Char('/')) + 1).toLower();
    } else if (who.isEmpty() && request.format == QLatin1String("engine")) {
        // m.db's stamp moves with every write (an Engine library has no
        // analysis files), so nothing else is needed.
        const QString db = QDir(request.libraryPath).filePath(QStringLiteral("Database2/m.db"));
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
    if (!m_cache) {
        return;
    }
    if (written.everything) {
        m_cache->forgetKeysWithPrefix(QString::fromLatin1(KeyPrefix));
        return;
    }
    QSet<QString> folders;
    for (const std::string &path : written.paths) {
        folders.insert((QFileInfo(QDir::cleanPath(pathToQString(pathFromUtf8(path)))).absolutePath() + QLatin1Char('/'))
                           .toLower());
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
            const auto index = indexFor(request.libraryPath);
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
    // before the lookup, as the analysis cache drops its entries.
    forgetWrittenFolders();
    const std::uint64_t writesBefore = infrastructure::analysisFileWriteSerial();
    const QString key = m_cache ? keyFor(request) : QString();
    if (!key.isEmpty() && !m_lookupDisabled.load()) {
        const QImage kept = m_cache->storedImage(key);
        if (!kept.isNull()) {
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
    const QImage image = render(analysis.waveform, look, request.durationMs, request.cues, request.size);
    m_renders.fetch_add(1);
    // Not kept when an analysis file was written meanwhile: what was read
    // may be the old one, under the unchanged file key.
    if (!key.isEmpty() && infrastructure::analysisFileWriteSerial() == writesBefore) {
        m_cache->keepImage(key, image, 0);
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
    m_pool.setMaxThreadCount(2);
}

RowWaveformImageProvider::~RowWaveformImageProvider()
{
    // Queued tasks go; running ones are waited for. A task owns its
    // request and the service (shared_ptr) and reaches no QObject, and
    // the response it hands its image to is guarded by its link
    // (PooledImageResponse), so nothing a task uses dies under it, at quit
    // or when a page goes.
    m_pool.clear();
    m_pool.waitForDone();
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
    // Newest first: a row just scrolled to is not behind the ones passed.
    const int priority = m_nextPriority.fetch_add(1) + 1;
    return PooledImageResponse::start(
        m_pool,
        [service = m_service, request, valid](const std::atomic<bool> &cancelled, QString &error) {
            if (!valid) {
                error = QStringLiteral("bad id");
                return QImage();
            }
            return service->strip(request, cancelled, error);
        },
        priority);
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
