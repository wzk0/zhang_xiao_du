// Optional offline indexes for uploaded ZDX files. A miss leaves the device
// free to use a local cache or the original streaming implementation.
#pragma once
#include "reader_index.h"
#include "reader_pagemap.h"
#include "reader_text.h"
#include "reader_zdx.h"

int reader_preindex_chapters(reader_zdx_t *z, reader_book_index_t *out);
int reader_preindex_item(reader_zdx_t *z, const reader_book_index_t *idx, int i,
                         uint32_t *offset, char *title);
int reader_preindex_pages(reader_zdx_t *z, uint32_t key, reader_pagemap_t *map);
int reader_preindex_report(reader_zdx_t *z, reader_charset_report_t *out, uint32_t *text_crc);
