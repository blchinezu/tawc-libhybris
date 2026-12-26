/*
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * One copy of a library's patched code for all programs.
 *
 * Nearly every function of an Android library reads the thread pointer (for
 * its stack protector), so the TLS patcher changes nearly every page of
 * code, and each program had its own copy: 30 MB with Mali's driver. What
 * it writes there is the same each time, though. The thunks lie at a fixed
 * distance behind the library, and only they hold the program's TLS offset.
 * So the first program that loads a library stores its patched code in the
 * directory HYBRIS_PATCH_CACHE, and the next ones map that file.
 *
 * A file is a page with the header, the code segments, and a table of the
 * patched places (see hybris_tls_sites()). It is written once, under
 * another name, and renamed when it is on disk.
 */

#define _GNU_SOURCE
#include "tls_patcher.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#define PR_SET_VMA_ANON_NAME 0
#endif

#define PAGE 4096UL
#define ROUND(n) (((n) + PAGE - 1) & ~(PAGE - 1))
#define THUNK 16UL
/* Less code than this isn't worth a file. */
#define MIN_CODE (64 * 1024)
#define SAMPLES 16

struct header {
    char magic[8];
    uint64_t file_size;
    uint8_t id[32];
    uint64_t id_size;
    uint64_t elf_size;
    uint64_t segments;
    uint64_t start[HYBRIS_CODE_SEGMENTS]; /* from the library's start */
    uint64_t size[HYBRIS_CODE_SEGMENTS];
    uint64_t thunks;
};

static int describe(const struct hybris_code *code, size_t thunks, struct header *h)
{
    size_t all = 0;

    memset(h, 0, sizeof(*h));
    memcpy(h->magic, "TAWCPAT1", 8);
    h->file_size = code->file_size;
    if (code->id_size < 8 || code->id_size > sizeof(h->id))
        return 0;
    memcpy(h->id, code->id, code->id_size);
    h->id_size = code->id_size;
    h->elf_size = code->elf_size;
    h->segments = code->segments;
    for (size_t i = 0; i < code->segments; i++) {
        h->start[i] = (char *) code->segment[i].addr - code->start;
        h->size[i] = code->segment[i].size;
        all += h->size[i];
    }
    h->thunks = thunks;
    return all >= MIN_CODE && sysconf(_SC_PAGESIZE) == (long) PAGE;
}

static int name_file(const struct header *h, char *path, size_t size)
{
    const char *dir = getenv("HYBRIS_PATCH_CACHE");
    if (!dir || !*dir)
        return 0;
    int n = snprintf(path, size, "%s/", dir);
    for (size_t i = 0; i < h->id_size && n < (int) size; i++)
        n += snprintf(path + n, size - n, "%02x", h->id[i]);
    /* Room for the temporary name. */
    return n < (int) size - 16;
}

/* Where segment `n` is in the file; the table of places after the last. A
 * library without thunks has neither. */
static off_t place(const struct header *h, size_t n)
{
    off_t at = PAGE;
    for (size_t i = 0; i < n; i++)
        at += ROUND(h->size[i]);
    return at;
}

static off_t file_end(const struct header *h)
{
    return h->thunks ? place(h, h->segments) + (off_t) (h->thunks * sizeof(uint32_t)) : (off_t) PAGE;
}

/* The build ID says that it is this library. Look at some of the code, too. */
static int same_code(int fd, const struct header *h, const struct hybris_code *code)
{
    for (size_t i = 0; i < h->segments; i++) {
        size_t step = h->size[i] / SAMPLES & ~(PAGE - 1);
        for (size_t at = 0; step && at + step <= h->size[i]; at += step) {
            uint32_t stored[64];
            if (pread(fd, stored, sizeof(stored), place(h, i) + at) != (ssize_t) sizeof(stored)
                || !hybris_same_code(stored, (char *) code->segment[i].addr + at, 64))
                return 0;
        }
    }
    return 1;
}

int hybris_load_patched(const struct hybris_code *code)
{
    struct header want, h;
    char path[PATH_MAX];
    struct stat st;
    int fd, ret = 0;

    if (!describe(code, 0, &want) || !name_file(&want, path, sizeof(path)))
        return 0;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    if (pread(fd, &h, sizeof(h), 0) != (ssize_t) sizeof(h))
        goto out;
    want.thunks = h.thunks;
    if (memcmp(&h, &want, sizeof(h)) || h.thunks > code->room / THUNK
        || fstat(fd, &st) || st.st_size != file_end(&h))
        goto out;

    if (!h.thunks) {
        for (size_t i = 0; i < h.segments; i++)
            if (mprotect(code->segment[i].addr, code->segment[i].size, code->segment[i].prot))
                goto out;
        ret = 1;
        goto out;
    }
    if (!same_code(fd, &h, code))
        goto out;

    char *thunks = code->start + code->elf_size;
    size_t size = ROUND(h.thunks * THUNK), listed = h.thunks * sizeof(uint32_t);
    if (size > code->room)
        goto out;
    uint32_t *sites = mmap(NULL, listed, PROT_READ, MAP_PRIVATE | MAP_POPULATE, fd, place(&h, h.segments));
    if (sites == MAP_FAILED)
        goto out;
    if (mmap(thunks, size, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0) == MAP_FAILED) {
        munmap(sites, listed);
        goto out;
    }
    prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, thunks, size, ".thunks");
    hybris_write_thunks(code, sites, h.thunks, thunks);
    munmap(sites, listed);
    if (mprotect(thunks, size, PROT_READ | PROT_EXEC))
        goto out;

    for (size_t i = 0; i < h.segments; i++) {
        if (mmap(code->segment[i].addr, ROUND(h.size[i]), code->segment[i].prot,
                 MAP_FIXED | MAP_PRIVATE, fd, place(&h, i)) == MAP_FAILED) {
            /* With one of them in place the rest can't be patched as usual. */
            ret = i ? -1 : 0;
            goto out;
        }
    }
    ret = 1;
out:
    close(fd);
    return ret;
}

static int put(int fd, const void *data, size_t size)
{
    while (size > 0) {
        ssize_t n = write(fd, data, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return 0;
        data = (const char *) data + n;
        size -= n;
    }
    return 1;
}

void hybris_store_patched(const struct hybris_code *code, size_t thunks)
{
    struct { struct header h; char rest[PAGE - sizeof(struct header)]; } first = {0};
    char path[PATH_MAX], tmp[PATH_MAX];
    uint32_t *sites = NULL;

    if (!describe(code, thunks, &first.h) || !name_file(&first.h, path, sizeof(path)))
        return;
    if (thunks) {
        sites = malloc(thunks * sizeof(uint32_t));
        if (!sites || !hybris_tls_sites(code, code->start + code->elf_size, thunks, sites)) {
            free(sites);
            return;
        }
    }

    snprintf(tmp, sizeof(tmp), "%s.%d", path, (int) getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) {
        int ok = put(fd, &first, sizeof(first));
        for (size_t i = 0; ok && thunks && i < code->segments; i++)
            ok = put(fd, code->segment[i].addr, ROUND(code->segment[i].size));
        ok = ok && put(fd, sites, thunks * sizeof(uint32_t)) && fsync(fd) == 0;
        ok = close(fd) == 0 && ok;
        if (!ok || rename(tmp, path))
            unlink(tmp);
    }
    free(sites);
}
