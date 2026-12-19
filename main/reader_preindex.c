#include "reader_preindex.h"
#include "reader_blob.h"
#include <string.h>

// Each record has a little-endian (key, payload length, CRC32) prefix.
// CRC covers key, length and payload. Only read the chosen record, without
// allocating a second anchor array or disturbing the inflate scratch buffers.
typedef struct {
    FILE *fp;
    uint32_t left, crc, expected;
} record_t;

static int find_record(reader_zdx_t *z, uint32_t key, record_t *r)
{
    if (!z || !z->fp || !z->index_start) return 0;
    uint32_t pos = z->index_start;
    for (int i = 0; i < 16; ++i) {
        uint8_t h[12];
        if ((uint64_t)pos + sizeof(h) > (uint32_t)z->file_size ||
            fseek(z->fp, (long)pos, SEEK_SET) || fread(h, 1, sizeof(h), z->fp) != sizeof(h)) return 0;
        pos += sizeof(h);
        uint32_t len = get_u32(h + 4);
        if (!len || len > (uint32_t)z->file_size - pos) return 0;
        if (get_u32(h) == key) {
            *r = (record_t){z->fp, len, uzlib_crc32(h, 8, UINT32_MAX), get_u32(h + 8)};
            return 1;
        }
        pos += len;
    }
    return 0;
}

static int take(record_t *r, void *dst, unsigned n)
{
    if (n > r->left || fread(dst, 1, n, r->fp) != n) return 0;
    r->crc = uzlib_crc32(dst, n, r->crc);
    r->left -= n;
    return 1;
}

static int valid(const record_t *r)
{
    return !r->left && ~r->crc == r->expected;
}

static int word(record_t *r, uint32_t *out)
{
    uint8_t b[4];
    if (!take(r, b, sizeof(b))) return 0;
    *out = get_u32(b);
    return 1;
}

int reader_preindex_report(reader_zdx_t *z, reader_charset_report_t *out, uint32_t *text_crc)
{
    record_t r;
    reader_charset_report_t report = {0};
    if (!find_record(z, 1, &r) || !word(&r, text_crc) || !word(&r, &report.total) ||
        !word(&r, &report.unsupported) || !word(&r, &report.sample_count) ||
        report.total > z->original_size || report.unsupported > report.total ||
        report.sample_count > 8 || report.sample_count > report.unsupported) return 0;
    for (unsigned i = 0; i < report.sample_count; ++i) {
        uint32_t cp;
        if (!word(&r, &cp) || cp < 128 || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return 0;
        report.sample[i] = cp;
    }
    if (!valid(&r)) return 0;
    *out = report;
    return 1;
}

// Records from the original uploader (key 2) stored at most 64 entries.
// Re-scan saturated directories because they may omit the rest of the book.
int reader_preindex_chapters(reader_zdx_t *z, reader_book_index_t *out)
{
    record_t r;
    uint32_t chars, count, prev = 0;
    memset(out, 0, sizeof(*out));
    int legacy = !find_record(z, 3, &r);
    if (legacy && !find_record(z, 2, &r)) return 0;
    long base = ftell(r.fp);
    uint32_t length = r.left;
    if (base < 0 || !word(&r, &chars) || chars != z->text_chars || chars > z->original_size ||
        !word(&r, &count) || !count || count > z->original_size || count > INT32_MAX) return 0;
    if (legacy ? count >= 64 : count > r.left / 9) return 0;
    uint32_t last = 8 + count * 8;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t offset;
        if (legacy) out->positions[i] = length - r.left;
        if (!word(&r, &offset) || offset >= z->original_size || (i && offset <= prev)) return 0;
        prev = offset;
        if (legacy) {
            uint8_t n, title[39];
            if (!take(&r, &n, 1) || !n || n > sizeof(title) || !take(&r, title, n)) return 0;
        } else {
            uint32_t end;
            if (!word(&r, &end) || end <= last || end > length) return 0;
            last = end;
        }
    }
    if (!legacy && last != length) return 0;
    uint8_t buf[256];
    while (r.left) if (!take(&r, buf, r.left < sizeof(buf) ? r.left : sizeof(buf))) return 0;
    if (!valid(&r)) return 0;
    out->legacy = legacy;
    out->directory = (uint32_t)base;
    out->length = length;
    out->count = (int)count;
    out->char_count = chars;
    return 1;
}

int reader_preindex_item(reader_zdx_t *z, const reader_book_index_t *idx, int i,
                         uint32_t *offset, char *title)
{
    if (!z || !z->fp || i < 0 || i >= idx->count || !idx->directory) return 0;
    uint32_t at = idx->legacy ? idx->positions[i] : 8u + 8u * i;
    uint8_t b[12];
    unsigned skip = (!idx->legacy && i && title) ? 4 : 0;
    unsigned n = title ? (idx->legacy ? 5 : 8) : 4;
    if (fseek(z->fp, idx->directory + at - skip, SEEK_SET) ||
        fread(b, 1, n + skip, z->fp) != n + skip) return 0;
    *offset = get_u32(b + skip);
    if (*offset >= z->original_size) return 0;
    if (!title) return 1;
    uint32_t start = idx->legacy ? at + 5 : (i ? get_u32(b) : 8u + 8u * idx->count);
    uint32_t end = idx->legacy ? start + b[4] : get_u32(b + skip + 4);
    if (end <= start || end > idx->length || fseek(z->fp, idx->directory + start, SEEK_SET)) return 0;
    n = end - start;
    if (n >= READER_TITLE_VIEW) n = READER_TITLE_VIEW - 1;
    if (fread(title, 1, n, z->fp) != n) return 0;
    size_t used = 0, len;
    while (used < n) {
        uint32_t cp = reader_utf8_decode(title + used, n - used, &len);
        if (cp < 32 || cp == READER_INVALID_CP || !len) break;
        used += len;
    }
    title[used] = 0;
    return used != 0;
}

int reader_preindex_pages(reader_zdx_t *z, uint32_t key, reader_pagemap_t *map)
{
    record_t r;
    uint32_t pages, offset = 0;
    int sparse = !find_record(z, key, &r);
    if (!map || (sparse && !find_record(z, key | 0x40000000u, &r)) ||
        !word(&r, &pages) || !pages ||
        pages > z->original_size) return 0;
    uint32_t groups = 1 + (pages - 1) / READER_PAGEMAP_GROUP;
    uint32_t step = reader_anchor_stride(groups, READER_PAGEMAP_BUDGET);
    if (sparse != (step > 1)) return 0;
    uint32_t stored = 1 + (groups - 1) / step;
    uint32_t keep = map->anchors ? map->capacity : 0;
    uint32_t stride = reader_anchor_stride(groups, keep);
    if (stride < step) stride = step;
    if (keep) map->anchors[0] = 0;
    // The first anchor is implicit. Remaining distances are unsigned LEB128.
    uint8_t buf[256];
    uint32_t index = 1, delta = 0;
    unsigned shift = 0;
    if (r.left > (stored - 1) * 5) return 0;
    while (r.left) {
        unsigned n = r.left < sizeof(buf) ? r.left : sizeof(buf);
        if (!take(&r, buf, n)) return 0;
        for (unsigned i = 0; i < n; ++i) {
            uint8_t b = buf[i];
            if (shift == 28 && b > 15) return 0;
            delta |= (uint32_t)(b & 127) << shift;
            if (b & 128) { shift += 7; continue; }
            if (!delta || delta >= z->original_size - offset || index >= stored) return 0;
            offset += delta;
            if (keep && index % (stride / step) == 0) map->anchors[index / (stride / step)] = offset;
            ++index;
            shift = delta = 0;
        }
    }
    if (shift || index != stored || !valid(&r)) return 0;
    map->pages = pages;
    map->groups = keep ? groups : 0;
    map->stride = stride;
    map->truncated = !keep;
    return 1;
}
