#include "reader_records.h"
#include "uzlib.h"
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <limits.h>

// Sorted offsets with per-entry checksums allow random reads. File length
// gives the count. An empty file overrides an emptied legacy bookmark list.
typedef struct {
    FILE *fp;
    const uint32_t *legacy;
    int count;
} offsets_t;

static int open_offsets(offsets_t *src, const char *path, const uint32_t *legacy, int count)
{
    *src = (offsets_t){fopen(path, "rb"), legacy, count};
    if (!src->fp) return errno == ENOENT;
    long length;
    if (fseek(src->fp, 0, SEEK_END) || (length = ftell(src->fp)) < 0 ||
        length % 8 || length / 8 > INT_MAX) {
        fclose(src->fp);
        return 0;
    }
    src->count = (int)(length / 8);
    rewind(src->fp);
    return 1;
}

static int read_one(offsets_t *src, int i, uint32_t *offset)
{
    if (!src->fp) {
        *offset = src->legacy[i];
        return 1;
    }
    uint32_t pair[2];
    if (fread(pair, sizeof(pair), 1, src->fp) != 1 ||
        pair[1] != ~uzlib_crc32(pair, 4, UINT32_MAX)) return 0;
    *offset = pair[0];
    return 1;
}

static int write_one(FILE *fp, uint32_t offset)
{
    uint32_t pair[] = {offset, ~uzlib_crc32(&offset, 4, UINT32_MAX)};
    return fwrite(pair, sizeof(pair), 1, fp) == 1;
}

int reader_records_window(const char *path, const uint32_t *legacy, int count,
                          int first, uint32_t *out, int size)
{
    offsets_t src;
    if (first < 0 || !open_offsets(&src, path, legacy, count)) return -1;
    int n = src.count;
    if (out && first < n && size > 0) {
        if (src.fp && fseek(src.fp, 8L * first, SEEK_SET)) n = -1;
        for (int i = 0; i < size && i < n - first; ++i)
            if (!read_one(&src, first + i, out + i)) { n = -1; break; }
    }
    if (src.fp) fclose(src.fp);
    return n;
}

int reader_records_edit(const char *path, const uint32_t *legacy, int count,
                        uint32_t offset, int operation)
{
    char tmp[96];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) return -1;
    offsets_t src;
    if (!open_offsets(&src, path, legacy, count)) return -1;
    uint32_t old;
    if (operation == RECORD_PROGRESS && src.count == 1 &&
        read_one(&src, 0, &old) && old == offset) {
        if (src.fp) fclose(src.fp);
        return 0;
    }
    FILE *dst = fopen(tmp, "wb");
    int ok = dst != NULL, found = 0, inserted = 0;
    if (ok && operation == RECORD_PROGRESS) {
        ok = write_one(dst, offset);
    } else if (ok) {
        uint32_t prev = 0;
        for (int i = 0; ok && i < src.count; ++i) {
            uint32_t cur;
            if (!read_one(&src, i, &cur) || (i && cur <= prev)) { ok = 0; break; }
            prev = cur;
            if (cur == offset) { found = 1; continue; }
            if (operation == RECORD_ADD_OR_REMOVE && !found && !inserted && cur > offset) {
                ok = write_one(dst, offset);
                inserted = 1;
            }
            if (ok) ok = write_one(dst, cur);
        }
        if (ok && !inserted && !found && operation == RECORD_ADD_OR_REMOVE)
            ok = write_one(dst, offset);
    }
    if (src.fp) fclose(src.fp);
    if (dst && fclose(dst)) ok = 0;
    if (!ok || (operation == RECORD_REMOVE && !found)) {
        remove(tmp);
        return ok ? 0 : -1;
    }
    // LittleFS rename replaces the destination atomically. Never unlink a
    // good bookmark file to make room for a failed update.
    if (rename(tmp, path)) { remove(tmp); return -1; }
    return operation == RECORD_ADD_OR_REMOVE ? !found : 1;
}
