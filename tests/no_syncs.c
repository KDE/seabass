/*
 * SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

/*
 * Linked into every test program on Linux, never into the app: when ctest
 * sets SEABASS_TESTS_NO_SYNCS=1, the kernel answers this process's fsync(),
 * fdatasync(), syncfs() and sync_file_range() with success and does
 * nothing.
 *
 * Waiting for the disk was most of the suite's time (align_playlist_change_
 * test: 560 s, 22 s without). It buys a test nothing: what a sync adds is
 * that data survives a power cut, and no test cuts the power. The ones that
 * cut a save off do it at a step of the save, and read back through the
 * same page cache.
 *
 * A seccomp filter, not a replaced fsync(): SQLCipher is loaded with
 * RTLD_DEEPBIND and would go on syncing. Programs a test starts inherit it.
 *
 * SEABASS_TESTS_REAL_SYNCS=1 leaves every test its syncs. The tests in
 * tests/real_syncs.txt always have them.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#if defined(__x86_64__)
#define NATIVE_ARCH AUDIT_ARCH_X86_64
#elif defined(__aarch64__)
#define NATIVE_ARCH AUDIT_ARCH_AARCH64
#endif

static int isSet(const char *name)
{
    const char *value = getenv(name);
    return value && *value && strcmp(value, "0") != 0;
}

__attribute__((constructor)) static void switchSyncsOff(void)
{
    if (!isSet("SEABASS_TESTS_NO_SYNCS") || isSet("SEABASS_TESTS_REAL_SYNCS")) {
        return;
    }
#ifdef NATIVE_ARCH
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NATIVE_ARCH, 0, 5),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_fsync, 4, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_fdatasync, 3, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_syncfs, 2, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_sync_file_range, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | 0),
    };
    struct sock_fprog program = {sizeof(filter) / sizeof(filter[0]), filter};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0
        && syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_SPEC_ALLOW, &program) == 0) {
        fprintf(stderr, "*** SYNCS ARE OFF in this test: fsync() and its like do nothing. "
                        "SEABASS_TESTS_REAL_SYNCS=1 turns them on.\n");
        return;
    }
    fprintf(stderr, "*** Syncs could not be switched off (%s): this test syncs for real.\n", strerror(errno));
#else
    fprintf(stderr, "*** Syncs are not switched off on this processor: this test syncs for real.\n");
#endif
}
