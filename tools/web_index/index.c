// No WASI, network or host imports. JS grows memory past __heap_base and
// places UTF-8 there. Use the exact same buffers as reader_app.c.
#include "reader_layout.h"
#include "reader_pagemap.h"
#include "reader_index.h"
#include "reader_text.h"
#include "reader_ascii_advance.h"
#include "coverage.h"

#define EXPORT(name) __attribute__((export_name(#name)))
static uint32_t anchors[READER_PAGEMAP_BUDGET];
static reader_charset_report_t report;
// The web preview keeps all distinct missing code points. Only the small
// backwards-compatible sample travels with the book.
static uint8_t missing_bits[0x110000 / 8];
EXPORT(missing) const uint8_t *missing(void) { return missing_bits; }

static int supported(uint32_t cp, void *ctx)
{
    (void)ctx;
    unsigned mask = 1u << (cp % 8);
    if (cp < sizeof(coverage) * 8 && (coverage[cp / 8] & mask)) return 1;
    if (cp < 0x110000) missing_bits[cp / 8] |= mask;
    return 0;
}

EXPORT(scan) const reader_charset_report_t *scan(const char *text, unsigned length)
{
    __builtin_memset(missing_bits, 0, sizeof(missing_bits));
    reader_scan_charset(text, length, supported, NULL, &report);
    return &report;
}

EXPORT(chapter) int chapter(const char *line, unsigned length)
{
    return reader_chapter_match(line, length < 191 ? length : 191);
}

EXPORT(layouts) int layouts(void) { return READER_FONT_SIZE_COUNT * 2; }
EXPORT(key) unsigned key(unsigned mode)
{
    return READER_LAYOUT_KEY(g_reader_font_sizes[mode / 2], mode & 1);
}
EXPORT(positions) const uint32_t *positions(void) { return anchors; }
EXPORT(group) unsigned group(void) { return READER_PAGEMAP_GROUP; }
EXPORT(budget) unsigned budget(void) { return READER_PAGEMAP_BUDGET; }

EXPORT(paginate) unsigned paginate(const char *text, unsigned length, unsigned mode)
{
    const reader_font_metrics_t *m = &g_reader_font_metrics[mode / 2];
    char out[READER_LAYOUT_MAX_PAGE_BYTES];
    unsigned pages = 0, stride = 1;
    for (unsigned pos = 0; pos < length; ++pages) {
        if (pages % READER_PAGEMAP_GROUP == 0) {
            unsigned g = pages / READER_PAGEMAP_GROUP;
            if (g / stride == READER_PAGEMAP_BUDGET) {
                for (unsigned i = 0; 2 * i < READER_PAGEMAP_BUDGET; ++i)
                    anchors[i] = anchors[2 * i];
                stride *= 2;
            }
            if (g % stride == 0) anchors[g / stride] = pos;
        }
        unsigned n = length - pos;
        if (n > READER_PAGE_WINDOW) n = READER_PAGE_WINDOW;
        reader_page_t page;
        if (reader_paginate_fit(text + pos, n, 0, m->cols,
                                mode & 1 ? m->imm_lines : m->lines, m->size,
                                READER_LAYOUT_BODY_W, reader_ascii_advance[mode / 2],
                                out, sizeof(out), &page) || !page.next) return 0;
        pos += page.next;
    }
    return pages;
}
