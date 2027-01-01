/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

// The cloud sandbox runs on gVisor, whose kernel differs from Linux in two calls that the browser relies on. Preloaded
// into every process of the sandbox (see devbox.py), this makes both behave as Linux does. It is not part of any build.
//
// - madvise() rejects MADV_FREE. LibGC asserts that the call succeeds, so every helper process aborts soon after it
//   frees memory. MADV_DONTNEED frees the same pages, only sooner.
// - lseek() rejects SEEK_HOLE on a memory file. LibIPC refuses a payload file whose holes it cannot rule out, so every
//   message over 64 KiB ends its connection, and the page's process with it. gVisor's memory files have no holes
//   that read as anything but zeroes the sender wrote, so the first hole is reported at the end of the file.

#define _GNU_SOURCE
#include <errno.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

int madvise(void* address, size_t length, int advice)
{
    long result = syscall(SYS_madvise, address, length, advice);
    if (result != 0 && advice == MADV_FREE) {
        int saved_errno = errno;
        result = syscall(SYS_madvise, address, length, MADV_DONTNEED);
        if (result != 0)
            errno = saved_errno;
    }
    return (int)result;
}

static off_t seek(int fd, off_t offset, int whence)
{
    off_t result = syscall(SYS_lseek, fd, offset, whence);
    if (result < 0 && errno == EINVAL && whence == SEEK_HOLE) {
        struct stat status;
        if (fstat(fd, &status) == 0 && offset >= 0 && offset <= status.st_size)
            return status.st_size;
        errno = EINVAL;
    }
    return result;
}

off_t lseek(int fd, off_t offset, int whence)
{
    return seek(fd, offset, whence);
}

off_t lseek64(int fd, off_t offset, int whence)
{
    return seek(fd, offset, whence);
}
