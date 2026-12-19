#pragma once
#include <stddef.h>
#include <stdint.h>

// A view into a variable-length directory. Four rows is the viewport size,
// independent of the number of chapters, bookmarks or books.
#define READER_ROWS 4
#define READER_TITLE_VIEW 256
typedef struct {
    uint32_t offset;
    char title[READER_TITLE_VIEW];
} reader_chapter_info_t;

typedef struct {
    reader_chapter_info_t items[READER_ROWS];
    int count;
    size_t char_count;
    uint32_t directory;    // absolute ZDX payload offset, zero for local scans
    uint32_t length;
    uint32_t positions[64]; // legacy key-2 record positions or first local offsets
    int legacy;
    int cached;
    int synthetic;
} reader_book_index_t;

static inline int reader_window_start(int count, int selected)
{
    int start = selected - READER_ROWS / 2;
    if (start > count - READER_ROWS) start = count - READER_ROWS;
    return start > 0 ? start : 0;
}
