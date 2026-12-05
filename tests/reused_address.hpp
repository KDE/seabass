// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>

// An object freed and a new one put at its address, on purpose: for the
// tests of code that remembers an object by its address and compares the
// address later (#181). Left to the allocator, the second object lands on
// the first one's block only sometimes, and a test that needs it to is
// red or green by chance.
//
// reused_address.cpp replaces the global operator new and delete of the
// test binary it is linked into (one per program, so link it into one
// that needs it and nothing else). They are malloc() and free() until
// keepBlockOnce() is called.

namespace seabass::testing
{

// The next delete of `block` keeps it instead of freeing it, and the next
// allocation of `size` bytes after that, on any thread, is handed that
// block. `size` is the object's own: sizeof(TheClass).
void keepBlockOnce(const void *block, std::size_t size);

// Whether the block keepBlockOnce() named was freed and kept, and not yet
// handed out again.
bool blockKept();

}  // namespace seabass::testing
