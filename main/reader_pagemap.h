// reader_pagemap.h — page numbering for the reader footer and the TOC page tab.
//
// Pages are a pure function of the layout geometry (font size, immersive mode,
// column width), so pagination has no closed form: the only way to know how
// many pages a book has, or which page a byte offset falls on, is to walk it
// with the paginator that will draw it. This module owns the bookkeeping for
// that walk and nothing else: it never touches ESP-IDF, LVGL or the file
// system, so the arithmetic is covered by host tests.
//
// Group numbers always cover the entire book. If the anchor array fills,
// double its stride and retain even entries. Seek from the closest retained
// anchor, then step through the remaining pages with the normal paginator.
#pragma once

#include <stdint.h>

// Base anchor interval. The TOC display percentage is independent of storage.
#define READER_PAGEMAP_GROUP 10u
#define READER_PAGEMAP_BUDGET 2048u

typedef struct {
    uint32_t *anchors;   // caller-owned array: page (i*stride*GROUP + 1)
    uint32_t capacity;   // anchors the array can hold
    uint32_t groups;     // logical groups of ten pages
    uint32_t stride;     // groups between stored anchors
    uint32_t pages;      // total pages in the book (exact, even when truncated)
    uint8_t truncated;   // no anchor storage available
} reader_pagemap_t;

// Advance one page: `offset` is where a page starts, `*next` receives where the
// following page starts. Returns 1 on success, 0 when `offset` is the last page
// (or the page cannot be laid out).
typedef int (*reader_pagemap_next_fn)(void *ctx, uint32_t offset, uint32_t *next);

// `done`/`total` are ORIGINAL byte offsets, so the caller can draw a bar.
typedef void (*reader_pagemap_progress_fn)(void *ctx, uint32_t done, uint32_t total);

// Prepare `map` over a caller-owned array (NULL/0 is allowed: only the page
// count is then collected).
void reader_pagemap_init(reader_pagemap_t *map, uint32_t *anchors, uint32_t capacity);

static inline uint32_t reader_anchor_stride(uint32_t groups, uint32_t capacity)
{
    uint32_t stride = 1;
    while (capacity && (uint64_t)capacity * stride < groups) stride *= 2;
    return stride;
}

static inline uint32_t reader_anchor_count(const reader_pagemap_t *map)
{
    return map->groups ? 1 + (map->groups - 1) / map->stride : 0;
}

// Walk once, compacting anchors in place when necessary.
void reader_pagemap_build(reader_pagemap_t *map, reader_pagemap_next_fn next, void *ctx,
                          uint32_t book_size, reader_pagemap_progress_fn progress,
                          void *progress_ctx);

// 1-based page containing `offset`, or 0 when the map holds nothing.
uint32_t reader_pagemap_page_at(const reader_pagemap_t *map, reader_pagemap_next_fn next,
                                void *ctx, uint32_t offset);

// Byte offset where 1-based `page` starts. Returns 1 on success, 0 when the page
// is outside the indexed range.
int reader_pagemap_offset_of(const reader_pagemap_t *map, reader_pagemap_next_fn next,
                             void *ctx, uint32_t page, uint32_t *offset);