// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/hashing/sha256.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>

// CPU instruction sets for SHA-256. Each kernel carries its own target
// attribute (never a global -msha), and is only called after a run-time check.
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
#define SEABASS_SHA256_X86 1
#include <immintrin.h>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define SEABASS_SHA256_TARGET_X86
#else
#include <cpuid.h>
#define SEABASS_SHA256_TARGET_X86 __attribute__((target("sha,sse4.1,ssse3")))
#endif
// ARM64: clang only, little-endian only (the kernel loads the message with
// vrev32q_u8), and only where the SHA-2 intrinsics are usable under a target
// attribute: always on Apple, from clang 16 elsewhere (older clang gates them
// on __ARM_FEATURE_SHA2, which a per-function attribute does not set).
#elif defined(__aarch64__) && defined(__clang__) && defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) \
    && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && (defined(__APPLE__) || (defined(__linux__) && __clang_major__ >= 16))
#define SEABASS_SHA256_ARM64 1
#include <arm_neon.h>
#if !defined(__APPLE__)
#include <sys/auxv.h>
#endif
#endif

namespace seabass::infrastructure::hashing
{

namespace
{

using Sha256Compress = void (*)(std::uint32_t *state, const std::uint8_t *blocks, std::size_t count);

constexpr std::array<std::uint32_t, 64> RoundConstants = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

constexpr std::array<std::uint32_t, 8> InitialState = {
    0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
};

inline std::uint32_t rotr(std::uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}

inline std::uint32_t loadBigEndian32(const std::uint8_t *p)
{
    return (std::uint32_t(p[0]) << 24) | (std::uint32_t(p[1]) << 16) | (std::uint32_t(p[2]) << 8) | std::uint32_t(p[3]);
}

void compressScalarBlock(std::uint32_t *state, const std::uint8_t *block)
{
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = loadBigEndian32(block + i * 4);
    }
    for (int i = 16; i < 64; ++i) {
        std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    std::uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    std::uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

    for (int i = 0; i < 64; ++i) {
        std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        std::uint32_t ch = (e & f) ^ (~e & g);
        std::uint32_t t1 = h + s1 + ch + RoundConstants[static_cast<std::size_t>(i)] + w[i];
        std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        std::uint32_t t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

void compressScalar(std::uint32_t *state, const std::uint8_t *blocks, std::size_t count)
{
    for (std::size_t i = 0; i < count; ++i) {
        compressScalarBlock(state, blocks + i * 64);
    }
}

#ifdef SEABASS_SHA256_X86

bool cpuHasShaExtensions()
{
    unsigned ebx = 0;
    bool ssse3 = false;
    bool sse41 = false;
#if defined(_MSC_VER) && !defined(__clang__)
    int regs[4];
    __cpuid(regs, 0);
    if (regs[0] < 7) {
        return false;
    }
    __cpuid(regs, 1);
    ssse3 = (static_cast<unsigned>(regs[2]) & (1u << 9)) != 0;
    sse41 = (static_cast<unsigned>(regs[2]) & (1u << 19)) != 0;
    __cpuidex(regs, 7, 0);
    ebx = static_cast<unsigned>(regs[1]);
#else
    unsigned eax = 0, ecx = 0, edx = 0;
    if (__get_cpuid_max(0, nullptr) < 7) {
        return false;
    }
    __get_cpuid(1, &eax, &ebx, &ecx, &edx);
    ssse3 = (ecx & (1u << 9)) != 0;
    sse41 = (ecx & (1u << 19)) != 0;
    __cpuid_count(7, 0, eax, ebx, ecx, edx);
#endif
    return ssse3 && sse41 && (ebx & (1u << 29)) != 0;
}

SEABASS_SHA256_TARGET_X86 void compressShaNi(std::uint32_t *state, const std::uint8_t *data, std::size_t count)
{
    const __m128i byteSwap = _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);

    // The instructions want the state as ABEF and CDGH.
    __m128i tmp = _mm_loadu_si128(reinterpret_cast<const __m128i *>(&state[0]));
    __m128i state1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(&state[4]));
    tmp = _mm_shuffle_epi32(tmp, 0xB1);
    state1 = _mm_shuffle_epi32(state1, 0x1B);
    __m128i state0 = _mm_alignr_epi8(tmp, state1, 8);
    state1 = _mm_blend_epi16(state1, tmp, 0xF0);

    for (; count > 0; --count, data += 64) {
        const __m128i saveAbef = state0;
        const __m128i saveCdgh = state1;
        __m128i m[16];
        for (int g = 0; g < 16; ++g) {
            if (g < 4) {
                m[g] = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i *>(data + g * 16)), byteSwap);
            } else {
                m[g] = _mm_sha256msg2_epu32(
                    _mm_add_epi32(_mm_sha256msg1_epu32(m[g - 4], m[g - 3]), _mm_alignr_epi8(m[g - 1], m[g - 2], 4)),
                    m[g - 1]);
            }
            __m128i msg = _mm_add_epi32(
                m[g], _mm_loadu_si128(reinterpret_cast<const __m128i *>(&RoundConstants[static_cast<std::size_t>(g) * 4])));
            state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
            msg = _mm_shuffle_epi32(msg, 0x0E);
            state0 = _mm_sha256rnds2_epu32(state0, state1, msg);
        }
        state0 = _mm_add_epi32(state0, saveAbef);
        state1 = _mm_add_epi32(state1, saveCdgh);
    }

    tmp = _mm_shuffle_epi32(state0, 0x1B);
    state1 = _mm_shuffle_epi32(state1, 0xB1);
    state0 = _mm_blend_epi16(tmp, state1, 0xF0);
    state1 = _mm_alignr_epi8(state1, tmp, 8);
    _mm_storeu_si128(reinterpret_cast<__m128i *>(&state[0]), state0);
    _mm_storeu_si128(reinterpret_cast<__m128i *>(&state[4]), state1);
}

bool hardwareAvailable()
{
    static const bool available = cpuHasShaExtensions();
    return available;
}

Sha256Compress hardwareKernel()
{
    return compressShaNi;
}

#elif defined(SEABASS_SHA256_ARM64)

bool cpuHasSha2()
{
#if defined(__APPLE__)
    return true;  // every arm64 Mac has SHA-2 (the FEAT_SHA256 sysctl only exists from macOS 12)
#else
    return (getauxval(AT_HWCAP) & (1UL << 6)) != 0;  // HWCAP_SHA2
#endif
}

__attribute__((target("sha2"))) void compressArmSha2(std::uint32_t *state, const std::uint8_t *data, std::size_t count)
{
    uint32x4_t state0 = vld1q_u32(&state[0]);
    uint32x4_t state1 = vld1q_u32(&state[4]);
    for (; count > 0; --count, data += 64) {
        const uint32x4_t saveAbcd = state0;
        const uint32x4_t saveEfgh = state1;
        uint32x4_t m[16];
        for (int g = 0; g < 16; ++g) {
            if (g < 4) {
                m[g] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + g * 16)));
            } else {
                m[g] = vsha256su1q_u32(vsha256su0q_u32(m[g - 4], m[g - 3]), m[g - 2], m[g - 1]);
            }
            const uint32x4_t wk = vaddq_u32(m[g], vld1q_u32(&RoundConstants[static_cast<std::size_t>(g) * 4]));
            const uint32x4_t previous = state0;
            state0 = vsha256hq_u32(state0, state1, wk);
            state1 = vsha256h2q_u32(state1, previous, wk);
        }
        state0 = vaddq_u32(state0, saveAbcd);
        state1 = vaddq_u32(state1, saveEfgh);
    }
    vst1q_u32(&state[0], state0);
    vst1q_u32(&state[4], state1);
}

bool hardwareAvailable()
{
    static const bool available = cpuHasSha2();
    return available;
}

Sha256Compress hardwareKernel()
{
    return compressArmSha2;
}

#else

bool hardwareAvailable()
{
    return false;
}

Sha256Compress hardwareKernel()
{
    return nullptr;
}

#endif

}  // namespace

Sha256::Sha256(Implementation implementation)
    : m_compress(implementation == Implementation::Automatic && hardwareAvailable() ? hardwareKernel() : compressScalar),
      m_state(InitialState)
{
}

bool Sha256::hardwareAccelerated()
{
    return hardwareAvailable();
}

void Sha256::processBlocks(const std::uint8_t *blocks, std::size_t count)
{
    m_compress(m_state.data(), blocks, count);
}

void Sha256::update(std::span<const std::byte> bytes)
{
    assert(!m_finished && "Sha256::update() after finish()");
    if (m_finished) {
        return;
    }
    const auto *p = reinterpret_cast<const std::uint8_t *>(bytes.data());
    std::size_t remaining = bytes.size();
    m_totalBytes += remaining;

    if (m_bufferLength > 0) {
        std::size_t take = std::min(remaining, m_buffer.size() - m_bufferLength);
        std::memcpy(m_buffer.data() + m_bufferLength, p, take);
        m_bufferLength += take;
        p += take;
        remaining -= take;
        if (m_bufferLength == m_buffer.size()) {
            processBlocks(m_buffer.data(), 1);
            m_bufferLength = 0;
        }
    }
    if (remaining >= m_buffer.size()) {
        const std::size_t blocks = remaining / m_buffer.size();
        processBlocks(p, blocks);
        p += blocks * m_buffer.size();
        remaining -= blocks * m_buffer.size();
    }
    if (remaining > 0) {
        std::memcpy(m_buffer.data(), p, remaining);
        m_bufferLength = remaining;
    }
}

void Sha256::update(std::string_view text)
{
    update(std::as_bytes(std::span<const char>(text.data(), text.size())));
}

Sha256Digest Sha256::finish()
{
    if (m_finished) {
        assert(false && "Sha256::finish() called twice");
        return m_digest;
    }
    const std::uint64_t bitLength = m_totalBytes * 8;

    // Padding: a single 0x80, zeros up to 56 mod 64, then the 64-bit
    // big-endian message length in bits.
    m_buffer[m_bufferLength++] = 0x80;
    if (m_bufferLength > 56) {
        std::memset(m_buffer.data() + m_bufferLength, 0, m_buffer.size() - m_bufferLength);
        processBlocks(m_buffer.data(), 1);
        m_bufferLength = 0;
    }
    std::memset(m_buffer.data() + m_bufferLength, 0, 56 - m_bufferLength);
    for (int i = 0; i < 8; ++i) {
        m_buffer[56 + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(bitLength >> (56 - 8 * i));
    }
    processBlocks(m_buffer.data(), 1);

    for (std::size_t i = 0; i < 8; ++i) {
        m_digest[i * 4 + 0] = static_cast<std::uint8_t>(m_state[i] >> 24);
        m_digest[i * 4 + 1] = static_cast<std::uint8_t>(m_state[i] >> 16);
        m_digest[i * 4 + 2] = static_cast<std::uint8_t>(m_state[i] >> 8);
        m_digest[i * 4 + 3] = static_cast<std::uint8_t>(m_state[i]);
    }
    m_finished = true;
    return m_digest;
}

Sha256Digest Sha256::of(std::span<const std::byte> bytes)
{
    Sha256 hasher;
    hasher.update(bytes);
    return hasher.finish();
}

Sha256Digest Sha256::of(std::string_view text)
{
    Sha256 hasher;
    hasher.update(text);
    return hasher.finish();
}

std::string toHex(const Sha256Digest &digest)
{
    static constexpr char Alphabet[] = "0123456789abcdef";
    std::string out;
    out.reserve(digest.size() * 2);
    for (std::uint8_t byte : digest) {
        out.push_back(Alphabet[byte >> 4]);
        out.push_back(Alphabet[byte & 0x0f]);
    }
    return out;
}

std::optional<Sha256Digest> digestFromHex(std::string_view hex)
{
    if (hex.size() != 64) {
        return std::nullopt;
    }
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    Sha256Digest digest{};
    for (std::size_t i = 0; i < 32; ++i) {
        int hi = nibble(hex[i * 2]);
        int lo = nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return std::nullopt;
        }
        digest[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return digest;
}

}  // namespace seabass::infrastructure::hashing
