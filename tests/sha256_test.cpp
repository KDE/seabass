// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <cstdlib>
#include <iostream>
#include <string>

#include "infrastructure/hashing/sha256.hpp"

using namespace seabass::infrastructure::hashing;

namespace
{

std::string hexOf(std::string_view text)
{
    return toHex(Sha256::of(text));
}

// assert() is compiled out of release builds; these checks must not be.
void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        std::exit(1);
    }
}

}  // namespace

int main()
{
    // FIPS 180-4 / NIST CAVP vectors. If any of these fail the whole
    // manifest scheme is worthless, so they come first.
    assert(hexOf("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    std::cout << "case 1 (empty message) OK\n";

    assert(hexOf("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    std::cout << "case 2 (\"abc\") OK\n";

    // 56 bytes: exercises the "padding does not fit, needs a second block" path.
    assert(hexOf("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")
           == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    std::cout << "case 3 (56-byte two-block message) OK\n";

    // Exactly one block of input (64 bytes) -- padding must go entirely
    // into a fresh block.
    assert(hexOf("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno")
           == "2ff100b36c386c65a1afc462ad53e25479bec9498ed00aa5a04de584bc25301b");
    std::cout << "case 4 (exactly 64 bytes) OK\n";

    {
        Sha256 hasher;
        std::string chunk(1000, 'a');
        for (int i = 0; i < 1000; ++i) {
            hasher.update(chunk);
        }
        assert(toHex(hasher.finish()) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
        std::cout << "case 5 (one million 'a', streamed in 1000-byte chunks) OK\n";
    }

    // Chunk boundaries must not matter: feed the same bytes in every
    // awkward split (1 + rest, 63 + rest, 64 + rest, 65 + rest, byte-by-byte).
    {
        std::string message;
        for (int i = 0; i < 300; ++i) {
            message.push_back(static_cast<char>('A' + (i * 7) % 26));
        }
        Sha256Digest whole = Sha256::of(message);
        for (std::size_t split : {std::size_t(1), std::size_t(63), std::size_t(64), std::size_t(65), std::size_t(127), std::size_t(128)}) {
            Sha256 hasher;
            hasher.update(std::string_view(message).substr(0, split));
            hasher.update(std::string_view(message).substr(split));
            assert(hasher.finish() == whole);
        }
        Sha256 byteWise;
        for (char c : message) {
            byteWise.update(std::string_view(&c, 1));
        }
        assert(byteWise.finish() == whole);
        std::cout << "case 6 (chunking is invisible) OK\n";
    }

    {
        Sha256Digest digest = Sha256::of("abc");
        std::string hex = toHex(digest);
        assert(hex.size() == 64);
        auto parsed = digestFromHex(hex);
        assert(parsed.has_value() && *parsed == digest);
        std::string upper = hex;
        for (char &c : upper) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        assert(digestFromHex(upper) == digest);
        assert(!digestFromHex(hex.substr(1)).has_value());
        assert(!digestFromHex(hex + "0").has_value());
        std::string bad = hex;
        bad[10] = 'g';
        assert(!digestFromHex(bad).has_value());
        std::cout << "case 7 (hex round trip, rejects malformed) OK\n";
    }

    // Both implementations (the CPU's instructions where there are any, and
    // the plain code, forced) against vectors from an independent SHA-256:
    // lengths around the 55/56 and 64-byte padding boundaries, and five
    // million bytes streamed in awkward chunk sizes.
    {
        std::cout << "hardware SHA-256 on this machine: " << (Sha256::hardwareAccelerated() ? "yes" : "no (plain code only)") << "\n";
        struct Vector
        {
            std::size_t length;
            const char *hex;
        };
        const Vector vectors[] = {
            {55, "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318"},
            {56, "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a"},
            {63, "7d3e74a05d7db15bce4ad9ec0658ea98e3f06eeecf16b4c6fff2da457ddc2f34"},
            {64, "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb"},
            {65, "635361c48bb9eab14198e76ea8ab7f1a41685d6ad62aa9146d301d4f17eb0ae0"},
            {119, "31eba51c313a5c08226adf18d4a359cfdfd8d2e816b13f4af952f7ea6584dcfb"},
            {120, "2f3d335432c70b580af0e8e1b3674a7c020d683aa5f73aaaedfdc55af904c21c"},
            {128, "6836cf13bac400e9105071cd6af47084dfacad4e5e302c94bfed24e013afb73e"},
            {1000, "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3"},
        };
        std::string big(5000003, '\0');
        for (std::size_t i = 0; i < big.size(); ++i) {
            big[i] = static_cast<char>((i * 31 + i / 251) & 0xff);
        }
        const char *bigHex = "fcfb6ee0e0022f0b53d2ee3543b83733cf06113d5e4055d68577a4b10e7956aa";
        for (const Sha256::Implementation implementation : {Sha256::Implementation::Automatic, Sha256::Implementation::Scalar}) {
            const char *name = implementation == Sha256::Implementation::Scalar ? "scalar" : "automatic";
            auto hexOfWith = [&](std::string_view text) {
                Sha256 hasher(implementation);
                hasher.update(text);
                return toHex(hasher.finish());
            };
            check(toHex(Sha256(implementation).finish()) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
                  std::string(name) + ": empty message");
            for (const Vector &v : vectors) {
                check(hexOfWith(std::string(v.length, 'a')) == v.hex, std::string(name) + ": " + std::to_string(v.length) + " bytes");
            }
            for (const std::size_t chunk : {std::size_t(1), std::size_t(7), std::size_t(63), std::size_t(64), std::size_t(65),
                                             std::size_t(1000), std::size_t(4096), std::size_t(65537), std::size_t(1u << 20) + 13}) {
                Sha256 hasher(implementation);
                for (std::size_t at = 0; at < big.size(); at += chunk) {
                    hasher.update(std::string_view(big).substr(at, chunk));
                }
                check(toHex(hasher.finish()) == bigHex, std::string(name) + ": 5 MB in chunks of " + std::to_string(chunk));
            }
        }
        std::cout << "case 8 (both implementations: boundaries, empty, 5 MB in odd chunks) OK\n";
    }

    std::cout << "all cases passed\n";
    return 0;
}
