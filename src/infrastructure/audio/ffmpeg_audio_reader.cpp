// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/audio/ffmpeg_audio_reader.hpp"

#include <QLoggingCategory>

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <utility>
#include <optional>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/log.h>
#include <libavutil/samplefmt.h>
#include <libavutil/version.h>
}

namespace seabass::infrastructure::audio
{

Q_LOGGING_CATEGORY(lcFfmpeg, "seabass.ffmpeg", QtWarningMsg)

namespace
{

// FFmpeg prints to stderr by default, at AV_LOG_INFO: the stream dump
// of every file it opens ("Duration: ... Stream #0:0 ...") and a LAME
// MP3's timestamp note (issue #196). Once, at the first reader any
// package that carries our FFmpeg makes: no noisier than AV_LOG_ERROR,
// and what is left goes to Seabass's own logging category rather than
// stderr, so a terminal or the stick's log shows only what matters.
// (At the first reader rather than when this file is loaded, because
// Qt Multimedia's plugin sets a log callback of its own when it loads
// and would otherwise overwrite this one where the two share FFmpeg's
// libraries.)
void quietenFfmpegLogging()
{
    static std::once_flag once;
    std::call_once(once, [] {
        av_log_set_level(AV_LOG_ERROR);
        av_log_set_callback([](void *, int level, const char *format, va_list args) {
            // A replaced callback is called for every level: the check
            // the default one does is ours now. The levels are mapped:
            // AV_LOG_ERROR and what is worse come out as a warning, as
            // a decode error on a damaged file is ordinary, and anything
            // below is dropped.
            if (level > AV_LOG_ERROR) {
                return;
            }
            char text[1024];
            std::vsnprintf(text, sizeof text, format, args);
            // FFmpeg's messages end in a newline; Qt's adds its own.
            std::string message = text;
            while (!message.empty() && (message.back() == '\n' || message.back() == '\r')) {
                message.pop_back();
            }
            qCWarning(lcFfmpeg, "%s", message.c_str());
        });
    });
}

// A file with more damaged packets than this is not decoded to its end:
// it is not audio with a scratch in it any more.
constexpr int MostDamagedPackets = 1000;

std::string ffmpegError(const char *what, int code)
{
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, text, sizeof text);
    return std::string(what) + ": " + text;
}

// One sample of a frame as a -1..1 value. `plane` is the channel's own
// for a planar format and the one interleaved plane otherwise, `index`
// the sample's place in it.
bool sampleValue(AVSampleFormat format, const std::uint8_t *plane, std::size_t index, double &value)
{
    switch (format) {
    case AV_SAMPLE_FMT_U8:
    case AV_SAMPLE_FMT_U8P:
        value = (plane[index] - 128.0) / 128.0;
        return true;
    case AV_SAMPLE_FMT_S16:
    case AV_SAMPLE_FMT_S16P:
        value = reinterpret_cast<const std::int16_t *>(plane)[index] / 32768.0;
        return true;
    case AV_SAMPLE_FMT_S32:
    case AV_SAMPLE_FMT_S32P:
        value = reinterpret_cast<const std::int32_t *>(plane)[index] / 2147483648.0;
        return true;
    case AV_SAMPLE_FMT_S64:
    case AV_SAMPLE_FMT_S64P:
        // To a float in one step, as a resampler does it: by way of a
        // double it would be rounded twice.
        value = static_cast<float>(reinterpret_cast<const std::int64_t *>(plane)[index]) * (1.0f / 9223372036854775808.0f);
        return true;
    case AV_SAMPLE_FMT_FLT:
    case AV_SAMPLE_FMT_FLTP:
        value = reinterpret_cast<const float *>(plane)[index];
        return true;
    case AV_SAMPLE_FMT_DBL:
    case AV_SAMPLE_FMT_DBLP:
        value = reinterpret_cast<const double *>(plane)[index];
        return true;
    default:
        return false;
    }
}

}  // namespace

struct FfmpegAudioReader::State
{
    using Chunk = FfmpegAudioReader::Chunk;
    using IntegerChunk = FfmpegAudioReader::IntegerChunk;

    AVFormatContext *format = nullptr;
    AVCodecContext *codec = nullptr;
    AVPacket *packet = nullptr;
    AVFrame *frame = nullptr;
    std::function<bool()> interrupted;
    int stream = -1;
    int damaged = 0;
    // Where the damage sat and how much came out (Damage): counted
    // beside the decode, never read by it.
    std::uint64_t firstDamageAt = 0;
    std::uint64_t lastDamageAt = 0;
    std::uint64_t framesGiven = 0;
    std::uint64_t statedFrames = 0;
    bool statedExact = false;
    int statedRate = 0;
    std::string error;
    // The frame last handed out, converted.
    std::vector<float> samples;
    // The frame last handed out by nextIntegers().
    std::vector<std::int32_t> integers;
    // No more packets: the decoder is being emptied.
    bool draining = false;
    bool finished = false;
    // The interrupt callback has said stop: what libavformat reports
    // after that is not the file's end, even where it says end of file.
    bool wasInterrupted = false;

    ~State()
    {
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
        avformat_close_input(&format);
    }

    // The frame as floats, its channels side by side. Each sample is
    // rounded to a float here, before anyone adds channels up, as the
    // app's other decoder has them: a 32-bit or a double sample does not
    // fit a float, and the mean of two unrounded ones is now and then
    // the float next to the mean of the two rounded.
    bool take(const AVFrame *decoded, Chunk &chunk)
    {
        const int channels = decoded->ch_layout.nb_channels;
        if (channels <= 0 || decoded->nb_samples <= 0) {
            return false;
        }
        const AVSampleFormat sampleFormat = static_cast<AVSampleFormat>(decoded->format);
        const bool planar = av_sample_fmt_is_planar(sampleFormat) != 0;
        const std::size_t count = static_cast<std::size_t>(decoded->nb_samples);
        samples.resize(count * static_cast<std::size_t>(channels));
        for (std::size_t i = 0; i < count; ++i) {
            for (int channel = 0; channel < channels; ++channel) {
                double value = 0.0;
                const std::uint8_t *plane = planar ? decoded->extended_data[channel] : decoded->extended_data[0];
                const std::size_t index = planar ? i : i * static_cast<std::size_t>(channels) + static_cast<std::size_t>(channel);
                if (!sampleValue(sampleFormat, plane, index, value)) {
                    error = "the decoder gave samples in a format this cannot read";
                    return false;
                }
                samples[i * static_cast<std::size_t>(channels) + static_cast<std::size_t>(channel)] = static_cast<float>(value);
            }
        }
        chunk.samples = samples.data();
        chunk.frames = count;
        chunk.channels = channels;
        chunk.sampleRate = decoded->sample_rate;
        return true;
    }

    // The frame as the decoder's integers at the stream's bit depth, its
    // channels side by side. 16 and 32 bit integer frames only: anything
    // else is not converted but an error, and so is a sample that the
    // shift down to the bit depth would lose a set bit of.
    bool takeIntegers(const AVFrame *decoded, IntegerChunk &chunk)
    {
        const int channels = decoded->ch_layout.nb_channels;
        if (channels <= 0 || decoded->nb_samples <= 0) {
            return false;
        }
        // Only the decoders whose integers are known to sit at the top of
        // their sample, the low bits zero (FLAC's, and plain signed PCM's):
        // one that kept a 24 bit sample at the bottom of a 32 bit one
        // would give wrong values here without an error.
        switch (codec->codec_id) {
        case AV_CODEC_ID_FLAC:
        case AV_CODEC_ID_PCM_S16LE:
        case AV_CODEC_ID_PCM_S16BE:
        case AV_CODEC_ID_PCM_S24LE:
        case AV_CODEC_ID_PCM_S24BE:
        case AV_CODEC_ID_PCM_S32LE:
        case AV_CODEC_ID_PCM_S32BE:
            break;
        default:
            error = std::string("the decoder ") + avcodec_get_name(codec->codec_id)
                + " is not one whose integers this reads";
            return false;
        }
        const AVSampleFormat sampleFormat = static_cast<AVSampleFormat>(decoded->format);
        const AVSampleFormat packed = av_get_packed_sample_fmt(sampleFormat);
        int width = 0;
        if (packed == AV_SAMPLE_FMT_S16) {
            width = 16;
        } else if (packed == AV_SAMPLE_FMT_S32) {
            width = 32;
        } else {
            error = "the decoder gave samples that are not 16 or 32 bit integers";
            return false;
        }
        // The bit depth as the decoder has it for the frames it gives
        // (FLAC's from STREAMINFO, by way of the stream's codec
        // parameters): a 24 bit sample comes in the top 24 bits of a 32
        // bit one.
        const int bits = codec->bits_per_raw_sample;
        if (bits <= 0 || bits > width) {
            error = "the decoder does not say how many bits its samples have";
            return false;
        }
        const int shift = width - bits;
        // A defence: FLAC's and PCM's decoders leave the bits below the
        // depth zero, so this refuses nothing they give.
        const std::uint32_t below = shift == 0 ? 0U : (std::uint32_t{1} << shift) - 1U;
        const bool planar = av_sample_fmt_is_planar(sampleFormat) != 0;
        const std::size_t count = static_cast<std::size_t>(decoded->nb_samples);
        integers.resize(count * static_cast<std::size_t>(channels));
        // Planar frames are read as well as packed, though FLAC's decoder
        // and PCM's give packed ones: the planar way is not run by any
        // test.
        for (std::size_t i = 0; i < count; ++i) {
            for (int channel = 0; channel < channels; ++channel) {
                const std::uint8_t *plane = planar ? decoded->extended_data[channel] : decoded->extended_data[0];
                const std::size_t index = planar ? i : i * static_cast<std::size_t>(channels) + static_cast<std::size_t>(channel);
                const std::int32_t value = width == 16 ? std::int32_t{reinterpret_cast<const std::int16_t *>(plane)[index]}
                                                       : reinterpret_cast<const std::int32_t *>(plane)[index];
                if ((static_cast<std::uint32_t>(value) & below) != 0) {
                    error = "the decoder gave " + std::to_string(bits) + " bit samples with bits set below them";
                    return false;
                }
                // An arithmetic shift: the sign stays.
                integers[i * static_cast<std::size_t>(channels) + static_cast<std::size_t>(channel)] = value >> shift;
            }
        }
        chunk.samples = integers.data();
        chunk.frames = count;
        chunk.channels = channels;
        chunk.sampleRate = decoded->sample_rate;
        chunk.bitsPerSample = bits;
        return true;
    }

    // One more damaged packet left out, at the place the decoded audio
    // has reached. True while the decode may go on.
    bool countDamage()
    {
        if (damaged == 0) {
            firstDamageAt = framesGiven;
        }
        lastDamageAt = framesGiven;
        return ++damaged <= MostDamagedPackets;
    }

    // The audio has ended: cleanly, unless a read was interrupted on the
    // way, which some demuxers report as the end of the file.
    void end()
    {
        finished = true;
        if (wasInterrupted && error.empty()) {
            error = "reading the file failed: the read was interrupted";
        }
    }

    // Decodes until a frame has come, the file has ended, or an error
    // is set. `taken` converts the frame into an Out (take() or
    // takeIntegers()); one it gives nothing for is passed over.
    template<typename Out, typename Take>
    std::optional<Out> decodeNext(Take taken)
    {
        while (!finished && error.empty()) {
            const int received = avcodec_receive_frame(codec, frame);
            if (received == 0) {
                Out chunk;
                const bool given = taken(frame, chunk);
                av_frame_unref(frame);
                if (given) {
                    framesGiven += chunk.frames;
                    return chunk;
                }
                continue;
            }
            if (received == AVERROR_EOF) {
                end();
                return std::nullopt;
            }
            // Out of memory is not damage in the file: the decode ends.
            if (received == AVERROR(ENOMEM)) {
                error = ffmpegError("decoding failed", received);
                return std::nullopt;
            }
            if (received != AVERROR(EAGAIN)) {
                // A frame the decoder could not make of what it was
                // given: damaged audio. Left out, as a packet it refuses
                // is below, and the decode goes on; a decoder that
                // refuses everything ends it.
                if (!countDamage()) {
                    error = ffmpegError("decoding failed", received);
                    return std::nullopt;
                }
                continue;
            }
            // The decoder wants more: the next packet of the audio
            // stream, or the word that there is none.
            if (draining) {
                // Emptied and still asking: nothing more will come.
                end();
                return std::nullopt;
            }
            const int read = av_read_frame(format, packet);
            if (read < 0) {
                if (read != AVERROR_EOF) {
                    error = ffmpegError("reading the file failed", read);
                    return std::nullopt;
                }
                draining = true;
                avcodec_send_packet(codec, nullptr);
                continue;
            }
            if (packet->stream_index == stream) {
                const int sent = avcodec_send_packet(codec, packet);
                if (sent == AVERROR(EAGAIN)) {
                    // Cannot be: the decoder has just asked for a packet.
                    // Said rather than lost, should the loop ever change.
                    error = "the decoder took no packet after asking for one";
                } else if (sent == AVERROR(ENOMEM)) {
                    error = ffmpegError("decoding failed", sent);
                } else if (sent < 0 && sent != AVERROR_EOF) {
                    // A damaged packet: left out, and the decode goes on,
                    // as a player's does. What comes after it is then
                    // earlier by what the packet held: damagedPackets()
                    // says that this happened.
                    if (!countDamage()) {
                        error = ffmpegError("decoding failed", sent);
                    }
                }
            }
            av_packet_unref(packet);
        }
        return std::nullopt;
    }
};

std::string FfmpegAudioReader::libraryVersion()
{
    const unsigned version = avcodec_version();
    return "lavc " + std::to_string(AV_VERSION_MAJOR(version)) + "." + std::to_string(AV_VERSION_MINOR(version)) + "."
        + std::to_string(AV_VERSION_MICRO(version));
}

FfmpegAudioReader::FfmpegAudioReader(const std::string &absoluteFilePath, std::function<bool()> interrupted)
    : d(std::make_unique<State>())
{
    quietenFfmpegLogging();
    d->interrupted = std::move(interrupted);
    if (absoluteFilePath.empty()) {
        d->error = "no such file: " + absoluteFilePath;
        return;
    }
    // The path as UTF-8, which is what libavformat takes on every
    // platform.
    // Files and nothing else: a file that is really a playlist of
    // addresses must not send this program onto the network.
    AVDictionary *options = nullptr;
    av_dict_set(&options, "protocol_whitelist", "file", 0);
    // The caller's word that it has waited long enough, asked by the
    // library while it reads: set before the file is opened, which
    // reads too.
    d->format = avformat_alloc_context();
    if (d->format == nullptr) {
        av_dict_free(&options);
        d->error = "out of memory";
        return;
    }
    d->format->interrupt_callback.callback = [](void *state) -> int {
        State *self = static_cast<State *>(state);
        if (self->interrupted && self->interrupted()) {
            self->wasInterrupted = true;
            return 1;
        }
        return 0;
    };
    d->format->interrupt_callback.opaque = d.get();
    // A large cover or index is otherwise one read of megabytes, and the
    // question above comes before a read only. As much as FFmpeg's buffer.
    av_dict_set(&options, "blocksize", "32768", 0);
    int result = avformat_open_input(&d->format, absoluteFilePath.c_str(), nullptr, &options);
    av_dict_free(&options);
    if (result < 0) {
        d->error = ffmpegError("the file could not be opened", result);
        return;
    }
    result = avformat_find_stream_info(d->format, nullptr);
    if (result < 0) {
        d->error = ffmpegError("the file's streams could not be read", result);
        return;
    }
    const AVCodec *decoder = nullptr;
    d->stream = av_find_best_stream(d->format, AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
    if (d->stream < 0 || decoder == nullptr) {
        d->error = "the file has no audio this can decode";
        return;
    }
    d->codec = avcodec_alloc_context3(decoder);
    d->packet = av_packet_alloc();
    d->frame = av_frame_alloc();
    if (d->codec == nullptr || d->packet == nullptr || d->frame == nullptr) {
        d->error = "out of memory";
        return;
    }
    result = avcodec_parameters_to_context(d->codec, d->format->streams[d->stream]->codecpar);
    if (result < 0) {
        d->error = ffmpegError("the decoder could not be set up", result);
        return;
    }
    // The stream's length as the container states it, kept for damage():
    // only read here, nothing below depends on it.
    {
        const AVStream *audio = d->format->streams[d->stream];
        const int rate = audio->codecpar->sample_rate;
        d->statedRate = rate > 0 ? rate : 0;
        if (rate > 0 && audio->duration != AV_NOPTS_VALUE && audio->duration > 0) {
            d->statedFrames = static_cast<std::uint64_t>(av_rescale_q(audio->duration, audio->time_base, AVRational{1, rate}));
            d->statedExact = d->format->duration_estimation_method == AVFMT_DURATION_FROM_STREAM;
        } else if (rate > 0 && d->format->duration > 0) {
            d->statedFrames = static_cast<std::uint64_t>(av_rescale(d->format->duration, rate, AV_TIME_BASE));
        }
    }
    // The stream's time base, so that the decoder can drop an encoder's
    // delay by the packets' own word (an MP3's, an AAC's).
    d->codec->pkt_timebase = d->format->streams[d->stream]->time_base;
    // One thread, on purpose: nothing rewrites the context beside us, and
    // a frame comes out as soon as its packet went in.
    d->codec->thread_count = 1;
    result = avcodec_open2(d->codec, decoder, nullptr);
    if (result < 0) {
        d->error = ffmpegError("the decoder could not be opened", result);
        return;
    }
}

FfmpegAudioReader::~FfmpegAudioReader() = default;

std::optional<FfmpegAudioReader::Chunk> FfmpegAudioReader::next()
{
    if (d->codec == nullptr || d->frame == nullptr || d->packet == nullptr) {
        return std::nullopt;
    }
    return d->decodeNext<Chunk>([this](const AVFrame *decoded, Chunk &chunk) { return d->take(decoded, chunk); });
}

std::optional<FfmpegAudioReader::IntegerChunk> FfmpegAudioReader::nextIntegers()
{
    if (d->codec == nullptr || d->frame == nullptr || d->packet == nullptr) {
        return std::nullopt;
    }
    return d->decodeNext<IntegerChunk>(
        [this](const AVFrame *decoded, IntegerChunk &chunk) { return d->takeIntegers(decoded, chunk); });
}

std::string FfmpegAudioReader::error() const
{
    return d->error;
}

long long FfmpegAudioReader::durationMs() const
{
    if (d->format == nullptr || d->format->duration <= 0) {
        return 0;
    }
    return static_cast<long long>(d->format->duration / (AV_TIME_BASE / 1000));
}

int FfmpegAudioReader::damagedPackets() const
{
    return d->damaged;
}

FfmpegAudioReader::Damage FfmpegAudioReader::damage() const
{
    Damage damage;
    damage.packets = d->damaged;
    damage.firstAtFrame = d->firstDamageAt;
    damage.lastAtFrame = d->lastDamageAt;
    damage.framesGiven = d->framesGiven;
    damage.statedFrames = d->statedFrames;
    damage.statedExact = d->statedExact;
    damage.sampleRate = d->statedRate;
    return damage;
}

}  // namespace seabass::infrastructure::audio
