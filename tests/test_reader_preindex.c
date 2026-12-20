// Compare browser-produced records with a full device-side page walk.
#include "reader_preindex.h"
#include "builtin_books.h"
#include "reader_layout.h"
#include "../assets/fonts/reader_ascii_advance.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static reader_zdx_t book;
static uint32_t anchors[READER_PAGEMAP_BUDGET];
static char window[READER_PAGE_WINDOW], text[READER_LAYOUT_MAX_PAGE_BYTES];

static void check_book(const char *mode, int builtin)
{
    reader_book_index_t index;
    reader_charset_report_t report;
    uint32_t crc;
    reader_pagemap_t map;
    reader_pagemap_init(&map, anchors, READER_PAGEMAP_BUDGET);
    if (!strcmp(mode, "bad")) {
        assert(!reader_preindex_chapters(&book, &index));
        assert(!reader_preindex_pages(&book, READER_LAYOUT_KEY(16, 0), &map));
        assert(!reader_preindex_report(&book, &report, &crc));
        assert(!reader_zdx_verify(&book));
        return;
    }
    assert(reader_preindex_report(&book, &report, &crc));
    assert(reader_preindex_chapters(&book, &index));
    assert(index.char_count == book.text_chars);
    for (int i = 0; i < index.count && i < READER_ROWS; ++i)
        assert(reader_preindex_item(&book, &index, i, &index.items[i].offset, index.items[i].title));
    if (builtin) {
        assert(book.mem && !book.fp && index.directory && index.count > 0);
        for (int i = 0; i < index.count; ++i) {
            reader_chapter_info_t chapter;
            assert(reader_preindex_item(&book, &index, i, &chapter.offset, chapter.title));
            size_t n = strlen(chapter.title);
            assert(n && reader_zdx_read(&book, chapter.offset, window, n) == n);
            assert(!memcmp(window, chapter.title, n));
        }
        printf("%s: %d chapters, ", mode, index.count);
    } else if (!strcmp(mode, "epub")) {
        assert(index.count == 3 && index.items[1].offset == strlen("正文😀\n"));
        assert(!strcmp(index.items[1].title, "中段"));
        assert(index.items[2].offset == strlen("正文😀\n中段文本\n\n"));
    } else {
        assert(index.count == 65538);
        reader_chapter_info_t last;
        assert(reader_preindex_item(&book, &index, index.count-1, &last.offset, last.title));
        assert(strlen(last.title) > 39);
        assert( !strcmp(index.items[0].title, "第一章"));
        assert(!strcmp(index.items[1].title, "Chapter 2"));
    }
    uint32_t actual = UINT32_MAX;
    for (size_t pos = 0; pos < book.original_size;) {
        size_t n = reader_zdx_read(&book, pos, window, sizeof(window));
        assert(n);
        actual = uzlib_crc32(window, n, actual);
        pos += n;
    }
    assert(~actual == crc);
    if (!builtin) assert(report.unsupported == 1 && report.sample[0] == 0x1f600);
    assert(!reader_preindex_pages(&book, READER_LAYOUT_KEY(16, 0) ^ 0x10000u, &map));
    for (int font = 0; font < READER_FONT_SIZE_COUNT; ++font) {
        const reader_font_metrics_t *m = &g_reader_font_metrics[font];
        for (int imm = 0; imm <= 1; ++imm) {
            reader_pagemap_init(&map, anchors, imm ? 128 : READER_PAGEMAP_BUDGET);
            assert(reader_preindex_pages(&book, READER_LAYOUT_KEY(m->size, imm), &map));
            if (index.count > 65535) assert(map.pages > 20480 && map.stride > 1);
            unsigned pages = 0;
            for (size_t pos = 0; pos < book.original_size; ++pages) {
                if (pages % (READER_PAGEMAP_GROUP * map.stride) == 0)
                    assert(map.anchors[pages / READER_PAGEMAP_GROUP / map.stride] == pos);
                size_t n = reader_zdx_read(&book, pos, window, sizeof(window));
                reader_page_t page;
                assert(n && !reader_paginate_fit(window, n, 0, m->cols,
                    imm ? m->imm_lines : m->lines, m->size, READER_LAYOUT_BODY_W,
                    reader_ascii_advance[font], text, sizeof(text), &page));
                assert(page.next);
                pos += page.next;
            }
            assert(pages == map.pages);
            unsigned groups = 1 + (pages - 1) / READER_PAGEMAP_GROUP;
            assert(!map.truncated && map.groups == groups);
        }
    }
    puts("reader_preindex: PASS (14 layouts)");
}

int main(int argc, char **argv)
{
    if (argc == 1) {
        for (int i = 0; i < g_builtin_book_count; ++i) {
            assert(!reader_builtin_open(&g_builtin_books[i], &book));
            check_book(g_builtin_books[i].id, 1);
            reader_zdx_close(&book);
        }
    } else {
        FILE *fp = fopen(argv[1], "rb");
        assert(fp && !reader_zdx_open(&book, fp));
        check_book(argc > 2 ? argv[2] : "txt", 0);
        fclose(fp);
    }
}
