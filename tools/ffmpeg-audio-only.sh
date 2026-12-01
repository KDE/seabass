# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# Sourced, not run: the FFmpeg that a package of Seabass carries inside
# its own programs, for the decoder an analysis reads a track's samples
# with (src/infrastructure/audio/ffmpeg_pcm_source.hpp). One description
# for every package that builds its own (tools/macos-monterey-dmg.sh,
# tools/linux-static-ffmpeg.sh), so that a file one package analyses the
# other analyses too.
#
# Why a package builds its own: Qt's binaries and a distribution's
# packages carry FFmpeg for the player, but a package of Seabass cannot
# lean on either. Qt's have no headers; a distribution's change their
# library names with every major version, so a program linked to one
# would not start on the next. Without an FFmpeg of its own the build
# falls back to decoding through Qt Multimedia, whose decoder sometimes
# never answers a start and crashes in libswresample on a newer FFmpeg
# (#154).
#
# What it is: static, and what Seabass decodes for an analysis and
# nothing else. The containers and codecs of the files a DJ library
# holds (MP3, FLAC, AAC and ALAC in MP4, Vorbis and Opus in Ogg, PCM in
# WAV and AIFF), read from files only. No video, no encoders, no filters,
# no network, no programs, and nothing found on the build machine by
# itself (--disable-autodetect): what is in the package is what is listed
# here. libswresample stays because the Opus decoder needs it. The two
# picture decoders are for cover art: a file that carries one has it as a
# second stream, and without a decoder for it FFmpeg reads on through the
# file looking for the picture's size and complains of it for every such
# track. PNG needs zlib, the system's, and so do compressed tags. Threads
# are asked for by name: the decoders set their tables up once, behind a
# lock, and several tracks are analysed at a time. LGPL: nothing here
# asks for the GPL or the non-free parts.
#
# The rare ones are in as well (MPEG Layer I and II under an .mp3 name,
# ADPCM in WAV, IMA and MACE in AIFF-C, AC-3 in MP4): a distribution's
# FFmpeg reads them, and a file that analyses with that must not fail in
# a package.
#
# The version and checksum are pins. 7.1 is the series Qt 6.8.3 itself
# carries. FFmpeg reads files from anywhere: when the 7.1 series gets a
# security release, ffmpeg_version and ffmpeg_sha256 move to it (the
# checksum of the .tar.gz from ffmpeg.org/releases), and the decoder
# comparison tests (ffmpeg_pcm_source_test, ffmpeg_decoders_test) are run
# once against a build made from this file.

ffmpeg_version=7.1.5
ffmpeg_sha256=a3cc1c02de1e25e7ff988600c901a4f5c5303651565a2feaf8e59a25d5af782d
ffmpeg_url="https://ffmpeg.org/releases/ffmpeg-$ffmpeg_version.tar.gz"

ffmpeg_demuxers=(mp3 flac mov ogg wav aiff aac)
ffmpeg_decoders=(mp3float mp3 mp2float mp2 mp1float mp1 flac aac alac vorbis opus ac3 eac3
    adpcm_ms adpcm_ima_wav adpcm_ima_qt mace3 mace6 mjpeg png
    pcm_u8 pcm_s8 pcm_s16le pcm_s16be pcm_s24le pcm_s24be pcm_s32le pcm_s32be
    pcm_f32le pcm_f32be pcm_f64le pcm_f64be pcm_alaw pcm_mulaw)
ffmpeg_parsers=(mpegaudio flac aac vorbis opus ac3 mjpeg png)
# The libraries a build makes, in the order a static link wants them.
ffmpeg_libs=(libavformat.a libavcodec.a libswresample.a libavutil.a)
ffmpeg_lib_names=(libavformat libavcodec libswresample libavutil)

# The configure arguments that say what is built, the same for every
# package; where it is built for (compiler, architecture, prefix) is the
# caller's to add.
ffmpeg_build_args=(--disable-shared --enable-static --enable-pic
    --disable-programs --disable-doc --disable-autodetect --disable-everything --disable-network
    --disable-avdevice --disable-avfilter --disable-swscale
    --enable-pthreads --enable-zlib --disable-iconv
    --enable-protocol=file
    "--enable-demuxer=$(IFS=,; echo "${ffmpeg_demuxers[*]}")"
    "--enable-decoder=$(IFS=,; echo "${ffmpeg_decoders[*]}")"
    "--enable-parser=$(IFS=,; echo "${ffmpeg_parsers[*]}")")

# What was asked for is what was built, read from what FFmpeg's configure
# wrote down in the build tree $1. A decoder left out because something
# it needs was not there is a warning to configure and a file Seabass
# cannot analyse to a DJ; an FFmpeg without threads is a race between two
# analyses; one without its x86 assembly ($2 = yes where the build is for
# x86) is several times slower. Says what is missing and returns 1.
ffmpeg_built_as_asked() {
    local tree="$1" wants_x86asm="${2:-no}" name upper
    local asked=(file_protocol)
    for name in "${ffmpeg_demuxers[@]}"; do asked+=("${name}_demuxer"); done
    for name in "${ffmpeg_decoders[@]}"; do asked+=("${name}_decoder"); done
    for name in "${ffmpeg_parsers[@]}"; do asked+=("${name}_parser"); done
    for name in "${asked[@]}"; do
        upper="$(echo "$name" | tr '[:lower:]' '[:upper:]')"
        grep -qxF "#define CONFIG_$upper 1" "$tree/config_components.h" ||
            { echo "FFmpeg was built without $name" >&2; return 1; }
    done
    for name in HAVE_PTHREADS CONFIG_ZLIB; do
        grep -qxF "#define $name 1" "$tree/config.h" ||
            { echo "FFmpeg: $name is not set" >&2; return 1; }
    done
    if [ "$wants_x86asm" = yes ]; then
        grep -qxF "#define HAVE_X86ASM 1" "$tree/config.h" ||
            { echo "FFmpeg was built without its x86 assembly" >&2; return 1; }
    fi
}

# FFmpeg writes the prefix, the library folder and the header folder into
# each pkg-config file as whole paths. Copies the files of the prefix $1
# into the folder $3 with every such path moved to the prefix $2, and
# checks the three lines. By awk's index(), which takes the path as it
# is, where sed would read it as a pattern.
ffmpeg_move_pkgconfig() {
    local from="$1" to="$2" into="$3" pc line
    mkdir -p "$into" || return 1
    for pc in "${ffmpeg_lib_names[@]}"; do
        awk -v from="$from" -v to="$to" '{
            out = ""
            while ((at = index($0, from)) > 0) {
                out = out substr($0, 1, at - 1) to
                $0 = substr($0, at + length(from))
            }
            print out $0
        }' "$from/lib/pkgconfig/$pc.pc" >"$into/$pc.pc" || return 1
        if grep -qF "$from" "$into/$pc.pc"; then
            echo "$pc.pc still names $from" >&2; return 1
        fi
        for line in "prefix=$to" "libdir=$to/lib" "includedir=$to/include"; do
            grep -qxF "$line" "$into/$pc.pc" ||
                { echo "$pc.pc does not say $line" >&2; cat "$into/$pc.pc" >&2; return 1; }
        done
    done
}
