// reader_store.c — see reader_store.h.
#include "reader_store.h"

#include "builtin_books.h"
#include "reader_bookmark.h"
#include "reader_fonts.h"
#include "reader_progress.h"
#include "reader_storage.h"
#include "reader_text.h"
#include "reader_zdx.h"
#include "reader_preindex.h"
#include "reader_records.h"

#include "dirent.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_littlefs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sys/stat.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "reader_store";
static const char *BOOKS_BASE = "/books";
static const char *BOOKS_LABEL = "books";
static const char *NVS_NAMESPACE = "reader";
static const char *NVS_PROGRESS_KEY = "progress";
static const char *NVS_BOOKMARK_KEY = "bm";
// Bit i (i >= 1) set means g_builtin_books[i] was deleted from the shelf.
// Bit 0 is the guide, which is never hidden. One NVS byte covers every sample;
// with only one deletable built-in today, bit 1 is the one in use.
static const char *NVS_HIDDEN_KEY = "hidden";

static bool s_store_mounted;
// Original upload name kept from begin_upload() to finish_upload(), so the shelf
// can show what the reader picked instead of the storage id.
static char s_upload_title[READER_BOOK_TITLE_MAX];
static uint8_t s_hidden_builtins;
static nvs_handle_t s_nvs;
static bool s_nvs_open;
static reader_progress_blob_t s_progress;
static reader_bookmark_blob_t s_bookmarks;
static SemaphoreHandle_t s_progress_lock;

static void bookmarks_load_locked(void);
static void bookmarks_save_locked(void);
static FILE *s_upload_fp;
static SemaphoreHandle_t s_upload_lock;

static void lock_init(void)
{
    if (!s_progress_lock) s_progress_lock = xSemaphoreCreateMutex();
    if (!s_upload_lock) s_upload_lock = xSemaphoreCreateMutex();
}

#define BOOK_EXT ".zdx"

static void book_path(const char *id, char *out, size_t out_size)
{
    snprintf(out, out_size, "%s/%s", BOOKS_BASE, id);
}

// One open decoder at a time. The reader is single-threaded (all access from
// the LVGL/input task), so a single cache avoids repeated fopen per page.
static reader_zdx_t s_zdx;
static char s_zdx_id[READER_BOOK_ID_MAX];
static bool s_zdx_open;
// Upload verification inflates every chunk on the 6 KiB HTTP task, so its
// ~18 KiB decoder must live in static storage, never on that task's stack.
static reader_zdx_t s_verify_zdx;

static void zdx_cache_close(void)
{
    if (s_zdx_open) {
        FILE *fp = s_zdx.fp;  // reader_zdx_close() clears z->fp
        reader_zdx_close(&s_zdx);
        if (fp) fclose(fp);
    }
    s_zdx_open = false;
    s_zdx_id[0] = '\0';
}

// Open the zdx decoder for a book (built-in or uploaded), reusing the cache
// when it is already the current book. Built-ins decode from a flash-backed
// memory image; uploads from a file. Returns a reader or NULL.
static reader_zdx_t *zdx_for(const char *id)
{
    if (!id) return NULL;
    if (s_zdx_open && strcmp(s_zdx_id, id) == 0) return &s_zdx;
    zdx_cache_close();

    int rc;
    if (strncmp(id, "builtin:", 8) == 0) {
        const reader_builtin_book_t *book = NULL;
        for (int i = 0; i < g_builtin_book_count; ++i) {
            if (strcmp(id, g_builtin_books[i].id) == 0) {
                book = &g_builtin_books[i];
                break;
            }
        }
        if (!book) return NULL;
        rc = reader_builtin_open(book, &s_zdx);
    } else {
        char path[READER_BOOK_ID_MAX + 16];
        book_path(id, path, sizeof(path));
        FILE *fp = fopen(path, "rb");
        if (!fp) return NULL;
        rc = reader_zdx_open(&s_zdx, fp);
        if (rc != 0) fclose(fp);
    }
    if (rc != 0) {
        memset(&s_zdx, 0, sizeof(s_zdx));
        return NULL;
    }
    strncpy(s_zdx_id, id, sizeof(s_zdx_id) - 1);
    s_zdx_id[sizeof(s_zdx_id) - 1] = '\0';
    s_zdx_open = true;
    return &s_zdx;
}

static void tmp_path(char *out, size_t out_size)
{
    snprintf(out, out_size, "%s/%s", BOOKS_BASE, READER_UPLOAD_TMP_NAME);
}

// Longest stored book file name (bytes, without the leading slash). LittleFS
// allows 64 bytes; 44 leaves room for the ".zdx" extension and the "~%08lx"
// suffix, so a 13-character Chinese title fits without being hashed. Existing
// books keep their (shorter) names: their ids are what NVS progress and
// bookmarks are keyed by, so the budget may only grow.
#define BOOK_ID_LIMIT 44
#define BOOK_STEM_LIMIT (BOOK_ID_LIMIT - (sizeof(BOOK_EXT) - 1))
#define REPLACE_BACKUP "/books/.replace.old"
#define REPLACE_ID "/books/.replace.id"

static bool valid_uploaded_id(const char *id)
{
    if (!id || id[0] == '.') return false;
    size_t len = strlen(id);
    return len > sizeof(BOOK_EXT) - 1 && len <= BOOK_ID_LIMIT &&
           !strchr(id, '/') && !strchr(id, '\\') &&
           strcmp(id + len - (sizeof(BOOK_EXT) - 1), BOOK_EXT) == 0;
}

// Hidden files are disposable. The full ID in the header prevents a filename
// hash collision from loading another book's cache.
// `aux` is a caller-defined word carried alongside the payload; the page-map
// cache uses it for the total page count, which cannot be derived from the
// anchors alone (the last group may be partial).
typedef struct {
    uint32_t version;
    uint32_t key1;
    uint32_t key2;
    uint32_t aux;
    uint32_t size;
    uint32_t crc;
    char id[READER_BOOK_ID_MAX];
} book_cache_header_t;
#define BOOK_CACHE_VERSION 2u

static void cache_path(const char *id, char kind, char *out, size_t size)
{
    snprintf(out, size, "%s/.%c%08lx", BOOKS_BASE, kind, (unsigned long)reader_book_id(id));
}

static size_t cache_read_ex(const char *id, char kind, uint32_t key1, uint32_t key2,
                            uint32_t *aux, void *data, size_t capacity)
{
    char path[32];
    cache_path(id, kind, path, sizeof(path));
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;
    book_cache_header_t h;
    bool valid = fread(&h, sizeof(h), 1, fp) == 1 && h.version == BOOK_CACHE_VERSION &&
                 h.key1 == key1 && h.key2 == key2 && h.size > 0 && h.size <= capacity &&
                 strncmp(h.id, id, sizeof(h.id)) == 0 &&
                 fread(data, 1, h.size, fp) == h.size &&
                 reader_crc32(data, h.size) == h.crc &&
                 fgetc(fp) == EOF && !ferror(fp);
    fclose(fp);
    if (valid && aux) *aux = h.aux;
    return valid ? h.size : 0;
}

static size_t cache_read(const char *id, char kind, uint32_t key1, uint32_t key2,
                         void *data, size_t capacity)
{
    return cache_read_ex(id, kind, key1, key2, NULL, data, capacity);
}

static void cache_write_ex(const char *id, char kind, uint32_t key1, uint32_t key2,
                           uint32_t aux, const void *data, size_t size)
{
    char path[32];
    cache_path(id, kind, path, sizeof(path));
    book_cache_header_t h = {.version = BOOK_CACHE_VERSION, .key1 = key1, .key2 = key2,
                             .aux = aux, .size = size,
                             .crc = reader_crc32(data, size)};
    snprintf(h.id, sizeof(h.id), "%s", id);
    FILE *fp = fopen(path, "wb");
    if (!fp) return;
    bool written = fwrite(&h, sizeof(h), 1, fp) == 1 && fwrite(data, 1, size, fp) == size;
    if (fclose(fp) != 0) written = false;
    if (!written) remove(path);
}

static void cache_write(const char *id, char kind, uint32_t key1, uint32_t key2,
                        const void *data, size_t size)
{
    cache_write_ex(id, kind, key1, key2, 0, data, size);
}

static bool cache_invalidate(const char *id, char kind)
{
    char path[32];
    cache_path(id, kind, path, sizeof(path));
    return remove(path) == 0 || errno == ENOENT;
}

int reader_store_history_load(const char *id, uint32_t offset, uint32_t layout,
                              uint32_t history[READER_PAGE_HISTORY_MAX])
{
    if (!s_store_mounted || !valid_uploaded_id(id)) return 0;
    size_t n = cache_read(id, 'h', offset, layout, history,
                          READER_PAGE_HISTORY_MAX * sizeof(*history));
    if (n % sizeof(*history)) return 0;
    int count = (int)(n / sizeof(*history));
    for (int i = 0; i < count; ++i) {
        if (history[i] >= offset || (i > 0 && history[i - 1] >= history[i])) return 0;
    }
    return count;
}

void reader_store_history_save(const char *id, uint32_t offset, uint32_t layout,
                               const uint32_t *history, int count)
{
    if (!s_store_mounted || !valid_uploaded_id(id) ||
        !history || count <= 0 || count > READER_PAGE_HISTORY_MAX) return;
    cache_write(id, 'h', offset, layout, history, (size_t)count * sizeof(*history));
}

int reader_store_pagemap_load(const char *id, uint32_t geometry, uint32_t book_size,
                              reader_pagemap_t *map)
{
    if (!id || !map) return 0;
    bool builtin = strncmp(id, "builtin:", 8) == 0;
    if (!builtin && (!s_store_mounted || !valid_uploaded_id(id))) return 0;
    reader_zdx_t *z = zdx_for(id);
    if (z && z->original_size == book_size && reader_preindex_pages(z, geometry, map)) return 1;
    if (builtin || !map->anchors || !map->capacity) return 0;
    uint32_t pages = 0;
    size_t n = cache_read_ex(id, 'p', geometry, book_size, &pages, map->anchors,
                             map->capacity * sizeof(uint32_t));
    if (n == 0 || n % sizeof(uint32_t) != 0 || pages == 0) return 0;
    uint32_t groups = (uint32_t)(n / sizeof(uint32_t));
    if (groups == 0 || groups > map->capacity) return 0;
    // The anchors must be strictly ascending and start at the book's first byte;
    // anything else is a stale/corrupt record and forces a rebuild.
    if (map->anchors[0] != 0) return 0;
    for (uint32_t i = 1; i < groups; ++i) {
        if (map->anchors[i] <= map->anchors[i - 1]) return 0;
    }
    uint32_t logical = 1 + (pages - 1) / READER_PAGEMAP_GROUP;
    uint32_t stride = reader_anchor_stride(logical, map->capacity);
    if (pages > book_size || groups != 1 + (logical - 1) / stride ||
        map->anchors[groups - 1] >= book_size) return 0;
    map->stride = stride;
    map->groups = logical;
    map->pages = pages;
    map->truncated = 0;
    return 1;
}

void reader_store_pagemap_save(const char *id, uint32_t geometry, uint32_t book_size,
                               const reader_pagemap_t *map)
{
    if (!s_store_mounted || !valid_uploaded_id(id) || !map || !map->anchors) return;
    // A truncated map would under-report what the reader can jump to, so it is
    // never cached: the next open simply rebuilds.
    if (map->truncated || map->groups == 0 || map->pages == 0) return;
    cache_write_ex(id, 'p', geometry, book_size, map->pages, map->anchors,
                   (size_t)reader_anchor_count(map) * sizeof(uint32_t));
}

static void sanitize_name(const char *in, char *out)
{
    size_t len = strlen(in);
    if (len >= 4 && (!strcmp(in + len - 4, ".txt") || !strcmp(in + len - 4, BOOK_EXT))) {
        len -= 4;
    }
    size_t used = 0;
    size_t short_prefix = 0;
    bool truncated = false;
    for (size_t pos = 0; pos < len;) {
        size_t width = 0;
        uint32_t cp = reader_utf8_decode(in + pos, len - pos, &width);
        pos += width;
        if (cp == READER_INVALID_CP || cp < 0x20 || cp == 0x7F ||
            (cp < 128 && strchr("/\\:\"'<>&", (int)cp))) continue;
        if (cp == '.' && (used == 0 || out[used - 1] == '.')) continue;
        if (used + width > BOOK_STEM_LIMIT || used + width + sizeof(BOOK_EXT) > READER_BOOK_ID_MAX) {
            truncated = true;
            break;
        }
        memcpy(out + used, in + pos - width, width);
        used += width;
        if (used + 9 <= BOOK_STEM_LIMIT && used + 9 + sizeof(BOOK_EXT) <= READER_BOOK_ID_MAX) {
            short_prefix = used;
        }
    }
    if (truncated) {
        used = short_prefix + (size_t)snprintf(out + short_prefix,
            READER_BOOK_ID_MAX - short_prefix, "~%08lx", (unsigned long)reader_book_id(in));
    } else if (used == 0) {
        memcpy(out, "book", 4);
        used = 4;
    }
    memcpy(out + used, BOOK_EXT, sizeof(BOOK_EXT));
}

static bool recover_replacement(void)
{
    struct stat st;
    if (stat(REPLACE_BACKUP, &st) != 0) {
        if (errno != ENOENT) return false;
        remove(REPLACE_ID);
        return true;
    }

    char id[READER_BOOK_ID_MAX] = {0};
    FILE *journal = fopen(REPLACE_ID, "rb");
    if (!journal) return false;
    size_t len = fread(id, 1, sizeof(id) - 1, journal);
    bool complete = !ferror(journal) && feof(journal) && strlen(id) == len;
    fclose(journal);
    if (!complete || !valid_uploaded_id(id)) return false;

    char dst[READER_BOOK_ID_MAX + 16];
    book_path(id, dst, sizeof(dst));
    if (stat(dst, &st) == 0) {
        if (remove(REPLACE_BACKUP) != 0) return false;
    } else if (errno != ENOENT || rename(REPLACE_BACKUP, dst) != 0) {
        return false;
    }
    remove(REPLACE_ID);
    return true;
}

static void load_progress(void)
{
    reader_progress_init(&s_progress);
    if (!s_nvs_open) return;
    uint8_t buf[READER_PROGRESS_BLOB_SIZE];
    size_t len = sizeof(buf);
    esp_err_t err = nvs_get_blob(s_nvs, NVS_PROGRESS_KEY, buf, &len);
    if (err == ESP_OK) {
        if (reader_progress_parse(buf, len, &s_progress) != 0) {
            ESP_LOGW(TAG, "进度记录校验失败，使用空记录");
            reader_progress_init(&s_progress);
        }
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "读取进度失败: %s", esp_err_to_name(err));
    }
}

esp_err_t reader_store_init(void)
{
    lock_init();
    esp_err_t err;

    esp_vfs_littlefs_conf_t conf = {
        .base_path = BOOKS_BASE,
        .partition_label = BOOKS_LABEL,
        .format_if_mount_failed = false,
        // A later partition-table change can make the books partition larger;
        // LittleFS then extends into the new blocks on mount instead of asking
        // for a reformat, so an existing library survives a layout grown.
        .grow_on_mount = true,
    };
    err = esp_vfs_littlefs_register(&conf);
    // A failed mount means LittleFS found no filesystem it can use, so no code
    // path in the firmware can read a byte of a book in that state: formatting
    // destroys nothing still reachable, and it is the only recovery that keeps
    // the device usable. Without a store, reader_store_init() fails, main.c
    // returns, and the screen stays dead. A partition-table change that MOVES
    // the books partition leaves stale image data inside the new bounds, which
    // a "is the partition blank" probe cannot detect, so refusing to format
    // here would brick the UI. Failures that are not "no filesystem" (out of
    // memory, missing partition, bad arguments) do not return ESP_FAIL.
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "书籍分区没有可挂载的文件系统，重新格式化");
        conf.format_if_mount_failed = true;
        err = esp_vfs_littlefs_register(&conf);
    }
    s_store_mounted = err == ESP_OK;
    if (!s_store_mounted) {
        ESP_LOGE(TAG, "书籍分区挂载失败: %s", esp_err_to_name(err));
    } else if (recover_replacement()) {
        char stale[READER_BOOK_ID_MAX + 16];
        tmp_path(stale, sizeof(stale));
        remove(stale);
    } else {
        ESP_LOGE(TAG, "书籍替换恢复失败");
    }

    err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &s_nvs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS 打开失败，进度将不保存: %s", esp_err_to_name(err));
    } else {
        s_nvs_open = true;
    }
    if (s_nvs_open) {
        uint8_t mask = 0;
        if (nvs_get_u8(s_nvs, NVS_HIDDEN_KEY, &mask) == ESP_OK) {
            s_hidden_builtins = mask;
        }
    }
    load_progress();
    bookmarks_load_locked();



    size_t total = 0, used = 0;
    if (reader_store_space(&total, &used, NULL) == ESP_OK) {
        ESP_LOGI(TAG, "书籍分区: 总计 %u B, 已用 %u B", (unsigned)total, (unsigned)used);
    }
    return ESP_OK;
}

esp_err_t reader_store_space(size_t *total, size_t *used, size_t *free_bytes)
{
    if (!s_store_mounted) return ESP_ERR_INVALID_STATE;
    size_t t = 0, u = 0;
    esp_err_t err = esp_littlefs_info(BOOKS_LABEL, &t, &u);
    if (err != ESP_OK) return err;
    if (total) *total = t;
    if (used) *used = u;
    if (free_bytes) *free_bytes = u <= t ? t - u : 0;
    return ESP_OK;
}

static int enumerate_books(reader_book_info_t *out, int first, int max,
                           reader_book_visitor_t visitor, void *ctx)
{
    reader_book_info_t one;
    // A full refresh (first == 0) follows every transfer or deletion.
    // With a clean directory, subsequent windows need only readdir up to
    // the visible rows. Keep verifying every entry if any probe failed.
    static int verified_total = -1;
    bool all = visitor != NULL;
    bool fast = !all && first > 0 && verified_total >= 0;
    bool clean = true;
    int count = 0;

    for (int i = 0; i < g_builtin_book_count; ++i) {
        // Deleted samples stay in Flash but disappear from the shelf. The
        // protected guide (index 0) is never filtered out.
        if (i > 0 && i < 8 && (s_hidden_builtins & (1u << i))) continue;
        const reader_builtin_book_t *book = &g_builtin_books[i];
        int slot = count++ - first;
        if (!all && (slot < 0 || slot >= max)) continue;
        reader_book_info_t *b = all ? &one : &out[slot];
        snprintf(b->id, sizeof(b->id), "%s", book->id);
        snprintf(b->title, sizeof(b->title), "%s", book->title);
        // Shelf shows the compressed footprint; progress/subtitle use the
        // uncompressed length (both from the generated zdx metadata).
        b->size = (uint32_t)book->zdx_len;
        b->orig_size = book->orig_size;
        b->builtin = true;
        if (all && !visitor(b, ctx)) return count;
    }

    if (!s_store_mounted) return count;
    DIR *dir = opendir(BOOKS_BASE);
    if (!dir) return count;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        const char *name = ent->d_name;
        if (name[0] == '.') continue;  // skip .upload.tmp and hidden files
        size_t nlen = strlen(name);
        if (nlen < 4 || strcmp(name + nlen - 4, BOOK_EXT) != 0) continue;

        if (fast && count >= first + max) break;
        if (fast && count < first) { ++count; continue; }
        char path[READER_BOOK_ID_MAX + 16];
        book_path(name, path, sizeof(path));
        struct stat st;
        if (stat(path, &st) != 0) { clean = false; continue; }

        // A name that does not fit the id field could never be reopened for
        // reading, so skip it instead of silently truncating the id.
        if (nlen >= READER_BOOK_ID_MAX) { clean = false; continue; }

        FILE *fp = fopen(path, "rb");
        if (!fp) { clean = false; continue; }
        // Header-only probe: no ~18 KiB decoder on this task's small stack.
        uint32_t orig_size = 0, text_chars = 0;
        if (reader_zdx_probe(fp, &orig_size, &text_chars) != 0) {
            clean = false;
            // Unreadable/legacy file: skip rather than offer a broken shelf row.
            fclose(fp);
            continue;
        }
        fclose(fp);
        int slot = count++ - first;
        if (!all && (slot < 0 || slot >= max)) continue;
        reader_book_info_t *b = all ? &one : &out[slot];
        snprintf(b->id, sizeof(b->id), "%.*s",
                 (int)(sizeof(b->id) - 1), name);
        const char *id_for_title = b->id;
        // Show the NAME, not the storage id. Uploads store the browser's file
        // name; older books only have the id, whose "~%08lx" uniqueness hash is
        // stripped before display.
        if (cache_read(id_for_title, 'n', 0, 0, b->title, sizeof(b->title)) == 0) {
            reader_storage_display_title(name, b->title, sizeof(b->title));
        } else {
            b->title[sizeof(b->title) - 1] = '\0';
        }
        b->size = (uint32_t)st.st_size;
        b->orig_size = orig_size;
        b->builtin = false;
        if (all && !visitor(b, ctx)) break;
    }
    closedir(dir);
    if (fast && clean) return verified_total;
    if (!all) verified_total = clean ? count : -1;
    if (fast) return enumerate_books(out, first, max, NULL, NULL);
    return count;
}

int reader_store_window(reader_book_info_t *out, int first, int max)
{
    return enumerate_books(out, first, max, NULL, NULL);
}

int reader_store_visit(reader_book_visitor_t visitor, void *ctx)
{
    return enumerate_books(NULL, 0, 0, visitor, ctx);
}

int reader_store_read(const char *id, size_t offset, char *buf, size_t len)
{
    if (!id || !buf || len == 0) return 0;

    // Built-in books are zdx images in flash; uploads are zdx files. Both go
    // through the same decoder so logical byte offsets stay identical.
    reader_zdx_t *z = zdx_for(id);
    if (!z) return 0;
    return (int)reader_zdx_read(z, offset, buf, len);
}

// Old uploads have no random-access directory. Cache only the byte offsets;
// titles are read from the original text. If Flash is full a bounded-memory
// scan can still locate a requested entry.
#define OFFSET_VERSION 3u
#define LOCAL_PREFIX (sizeof(((reader_book_index_t *)0)->positions) / sizeof(uint32_t))

static int scan_chapters(reader_zdx_t *z, reader_book_index_t *idx, FILE *file,
                         int wanted, uint32_t *result, reader_index_progress_fn progress, void *ctx)
{
    static char chunk[1024];
    char line[192];
    size_t start = 0, len = 0;
    uint32_t total = z->original_size, crc = UINT32_MAX;
    int count = 0;
    bool writing = file != NULL;
    for (size_t pos = 0; pos < total;) {
        size_t n = reader_zdx_read(z, pos, chunk, sizeof(chunk));
        if (!n) return -1;
        for (size_t i = 0; i < n; ++i) {
            unsigned char c = chunk[i];
            if (idx && (c & 0xc0) != 0x80 && c != ' ' && (c < 9 || c > 13)) ++idx->char_count;
            bool newline = c == '\n' || c == '\r';
            if (!newline && len < sizeof(line)) line[len++] = (char)c;
            if (!newline && pos + i + 1 < total) continue;
            if (len && reader_chapter_match(line, len)) {
                uint32_t off = start;
                if (count == wanted) { *result = off; return 1; }
                if (idx && (unsigned)count < LOCAL_PREFIX) idx->positions[count] = off;
                if (writing) {
                    writing = fwrite(&off, sizeof(off), 1, file) == 1;
                    crc = uzlib_crc32(&off, sizeof(off), crc);
                }
                ++count;
            }
            start = pos + i + 1;
            len = 0;
        }
        pos += n;
        if (progress) progress(pos, total, ctx);
        if (pos % 32768 == 0) vTaskDelay(1);
    }
    if (!idx) return 0;
    idx->synthetic = !count;
    idx->count = count ? count : 1;
    if (writing && count) {
        book_cache_header_t h = {.version = OFFSET_VERSION, .key1 = total, .key2 = z->file_size,
                                 .aux = idx->char_count, .size = count * sizeof(uint32_t), .crc = ~crc};
        snprintf(h.id, sizeof(h.id), "%s", s_zdx_id);
        idx->cached = !fseek(file, 0, SEEK_SET) && fwrite(&h, sizeof(h), 1, file) == 1;
    }
    return 1;
}

static bool load_offsets(FILE *fp, const char *id, reader_zdx_t *z, reader_book_index_t *idx)
{
    book_cache_header_t h;
    if (fread(&h, sizeof(h), 1, fp) != 1 || h.version != OFFSET_VERSION ||
        h.key1 != z->original_size || h.key2 != (uint32_t)z->file_size ||
        strncmp(h.id, id, sizeof(h.id)) || !h.size || h.size % 4 ||
        h.size / 4 > h.key1 || h.aux > h.key1) return false;
    uint32_t crc = UINT32_MAX, prev = 0;
    for (uint32_t i = 0; i < h.size / 4; ++i) {
        uint32_t off;
        if (fread(&off, 4, 1, fp) != 1 || off >= h.key1 || (i && off <= prev)) return false;
        if (i < LOCAL_PREFIX) idx->positions[i] = off;
        crc = uzlib_crc32(&off, 4, crc);
        prev = off;
    }
    if (~crc != h.crc) return false;
    idx->count = h.size / 4;
    idx->char_count = h.aux;
    idx->cached = 1;
    return true;
}

esp_err_t reader_store_build_index(const char *id, reader_book_index_t *out,
                                   reader_index_progress_fn progress, void *ctx)
{
    if (!id || !out) return ESP_ERR_INVALID_ARG;
    reader_zdx_t *z = zdx_for(id);
    if (!z) return ESP_ERR_NOT_FOUND;
    if (reader_preindex_chapters(z, out)) return ESP_OK;
    char path[32];
    FILE *file = NULL;
    if (s_store_mounted && valid_uploaded_id(id)) {
        cache_path(id, 'i', path, sizeof(path));
        file = fopen(path, "rb");
        if (file) {
            bool ok = load_offsets(file, id, z, out);
            fclose(file);
            if (ok) return ESP_OK;
        }
        file = fopen(path, "wb");
        book_cache_header_t empty = {0};
        if (file && fwrite(&empty, sizeof(empty), 1, file) != 1) {
            fclose(file);
            remove(path);
            file = NULL;
        }
    }
    memset(out, 0, sizeof(*out));
    if (progress) progress(0, z->original_size, ctx);
    int rc = scan_chapters(z, out, file, -1, NULL, progress, ctx);
    if (file) {
        if (fclose(file)) out->cached = 0;
        if (!out->cached) remove(path);
    }
    return rc > 0 ? ESP_OK : ESP_FAIL;
}

int reader_store_chapter(const char *id, const reader_book_index_t *idx, int i,
                         uint32_t *offset, char *title)
{
    if (i < 0 || i >= idx->count) return 0;
    reader_zdx_t *z = zdx_for(id);
    if (!z) return 0;
    if (idx->directory) return reader_preindex_item(z, idx, i, offset, title);
    if ((unsigned)i < LOCAL_PREFIX) *offset = idx->positions[i];
    else {
        bool found = false;
        if (idx->cached) {
            char path[32];
            cache_path(id, 'i', path, sizeof(path));
            FILE *fp = fopen(path, "rb");
            if (fp) {
                found = !fseek(fp, sizeof(book_cache_header_t) + 4u * i, SEEK_SET) &&
                        fread(offset, 4, 1, fp) == 1 && *offset < z->original_size;
                fclose(fp);
            }
        }
        if (!found && scan_chapters(z, NULL, NULL, i, offset, NULL, NULL) != 1) return 0;
    }
    if (title) {
        if (idx->synthetic) snprintf(title, READER_TITLE_VIEW, "%s", "开篇");
        else {
            char buf[READER_TITLE_VIEW];
            size_t n = reader_zdx_read(z, *offset, buf, sizeof(buf));
            size_t len = 0;
            while (len < n && buf[len] != '\n' && buf[len] != '\r') ++len;
            reader_excerpt(buf, len, READER_TITLE_VIEW, title, READER_TITLE_VIEW);
        }
    }
    return 1;
}

esp_err_t reader_store_begin_upload(const char *name, char *out_id, size_t out_id_size)
{
    if (!name || !out_id || out_id_size < 8 || !s_store_mounted) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_upload_lock) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_upload_lock, 0) != pdTRUE) return ESP_ERR_INVALID_STATE;
    if (s_upload_fp) {
        xSemaphoreGive(s_upload_lock);
        return ESP_ERR_INVALID_STATE;  // another upload is in progress
    }

    char base[READER_BOOK_ID_MAX];
    sanitize_name(name, base);
    reader_storage_clean_title(name, s_upload_title, sizeof(s_upload_title));
    if (strlen(base) >= out_id_size || !recover_replacement()) {
        xSemaphoreGive(s_upload_lock);
        return ESP_FAIL;
    }
    snprintf(out_id, out_id_size, "%s", base);

    char path[READER_BOOK_ID_MAX + 16];
    tmp_path(path, sizeof(path));
    s_upload_fp = fopen(path, "wb");
    if (!s_upload_fp) {
        xSemaphoreGive(s_upload_lock);
        return ESP_FAIL;
    }
    xSemaphoreGive(s_upload_lock);
    return ESP_OK;
}

esp_err_t reader_store_write_chunk(const char *data, size_t len)
{
    if (!data || len == 0) return ESP_OK;
    if (!s_upload_lock || xSemaphoreTake(s_upload_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = ESP_OK;
    if (!s_upload_fp) {
        err = ESP_ERR_INVALID_STATE;
    } else if (fwrite(data, 1, len, s_upload_fp) != len) {
        err = errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
    }
    xSemaphoreGive(s_upload_lock);
    return err;
}

// Verify a freshly uploaded zdx and count unsupported code points by streaming
// its original text in one pass. The decoder validates each chunk as it is read.
// The HTTP task uses a dedicated static decoder.
static int verify_and_count(const char *path, reader_charset_report_t *coverage_out)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    reader_zdx_t *z = &s_verify_zdx;
    // A noncanonical image can contain an empty final chunk. Verify any
    // chunks that the original-length walker would otherwise never visit.
    if (reader_zdx_open(z, fp) != 0 ||
        ((uint64_t)(z->chunk_count - 1) * z->chunk_size >= z->original_size &&
         reader_zdx_verify(z) != 0)) {
        reader_zdx_close(z);
        fclose(fp);
        return -1;
    }

    char buf[512 + 4];
    size_t carry = 0;
    reader_charset_report_t total = {0};
    // A phone-generated report avoids a second UTF-8 / font lookup pass.
    // Still inflate every byte and check its CRC before committing the book.
    uint32_t expected = 0, crc = UINT32_MAX;
    bool indexed = reader_preindex_report(z, &total, &expected);
    size_t offset = 0;
    while (offset < z->original_size) {
        size_t n = reader_zdx_read(z, offset, buf + carry, 512);
        if (n == 0) {
            reader_zdx_close(z);
            fclose(fp);
            return -1;
        }
        size_t len = carry + n;
        offset += n;
        if (offset % (32u * 1024u) == 0) vTaskDelay(1);

        if (indexed) {
            crc = uzlib_crc32(buf, n, crc);
            continue;
        }

        // Do not scan an incomplete UTF-8 sequence at the window boundary;
        // carry those bytes into the next window instead of miscounting them.
        size_t usable = len;
        size_t lead = len;
        while (lead > 0 && ((unsigned char)buf[lead - 1] & 0xC0) == 0x80) --lead;
        if (lead > 0) {
            unsigned char c = (unsigned char)buf[lead - 1];
            size_t need = (c < 0x80) ? 1 :
                          ((c & 0xE0) == 0xC0) ? 2 :
                          ((c & 0xF0) == 0xE0) ? 3 :
                          ((c & 0xF8) == 0xF0) ? 4 : 1;
            if (len - (lead - 1) < need) usable = lead - 1;
        } else {
            usable = 0;
        }

        if (usable > 0) {
            reader_charset_report_t report;
            if (reader_scan_charset(buf, usable, reader_font_supported_cb, NULL, &report) == 0) {
                reader_charset_report_merge(&total, &report);
            }
        }
        carry = len - usable;
        if (carry > 0 && carry <= 4) memmove(buf, buf + usable, carry);
        else carry = 0;
    }
    // Any leftover carried bytes are an incomplete UTF-8 tail; ignore them.
    reader_zdx_close(z);
    fclose(fp);
    if (indexed && ~crc != expected) return -1;
    if (coverage_out) *coverage_out = total;
    return 0;
}

static bool commit_upload(const char *tmp, const char *dst, const char *id)
{
    struct stat st;
    if (stat(dst, &st) != 0) {
        return errno == ENOENT && rename(tmp, dst) == 0;
    }

    FILE *journal = fopen(REPLACE_ID, "wb");
    if (!journal) return false;
    size_t len = strlen(id);
    bool written = fwrite(id, 1, len, journal) == len;
    if (fclose(journal) != 0) written = false;
    if (!written || rename(dst, REPLACE_BACKUP) != 0) return false;

    // Recovery restores the old file if the final rename failed or power was
    // lost before it. Once the destination exists, the replacement is committed.
    bool committed = rename(tmp, dst) == 0;
    if (!recover_replacement()) ESP_LOGE(TAG, "书籍替换恢复失败");
    return committed;
}

esp_err_t reader_store_finish_upload(const char *id, reader_charset_report_t *coverage_out)
{
    if (!valid_uploaded_id(id) || !s_upload_lock) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_upload_lock, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (!s_upload_fp) {
        xSemaphoreGive(s_upload_lock);
        return ESP_ERR_INVALID_STATE;
    }
    int close_result = fclose(s_upload_fp);
    int close_error = errno;
    s_upload_fp = NULL;

    char tmp[READER_BOOK_ID_MAX + 16];
    char dst[READER_BOOK_ID_MAX + 16];
    tmp_path(tmp, sizeof(tmp));
    book_path(id, dst, sizeof(dst));

    reader_charset_report_t coverage = {0};
    if (close_result != 0) {
        remove(tmp);
        xSemaphoreGive(s_upload_lock);
        return close_error == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
    }
    if (verify_and_count(tmp, &coverage) != 0) {
        ESP_LOGW(TAG, "上传文件不是有效的 zdx 或已损坏: %s", tmp);
        remove(tmp);
        xSemaphoreGive(s_upload_lock);
        return ESP_ERR_INVALID_ARG;
    }
    zdx_cache_close();  // invalidate any decoder pointing at the old file
    esp_err_t err = cache_invalidate(id, 'i') && cache_invalidate(id, 'h') &&
                    cache_invalidate(id, 'p') && cache_invalidate(id, 'n') &&
                    commit_upload(tmp, dst, id)
                        ? ESP_OK : ESP_FAIL;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "保存上传书籍失败: %s", dst);
        remove(tmp);
        s_upload_title[0] = '\0';
    } else {
        // The title is stored NEXT TO the book (cache kind 'n'): the on-flash
        // name is an id that may be truncated and hashed, and the shelf must
        // show the file name the reader actually chose.
        if (s_upload_title[0]) {
            cache_write(id, 'n', 0, 0, s_upload_title, strlen(s_upload_title) + 1);
            ESP_LOGI(TAG, "已保存 %s as 《%s》 (%u 个未覆盖字符)", id, s_upload_title,
                     (unsigned)coverage.unsupported);
        } else {
            ESP_LOGI(TAG, "已保存 %s (%u 个未覆盖字符)", id, (unsigned)coverage.unsupported);
        }
        s_upload_title[0] = '\0';
    }
    if (coverage_out) *coverage_out = coverage;
    xSemaphoreGive(s_upload_lock);
    return err;
}

void reader_store_abort_upload(void)
{
    if (!s_upload_lock) return;
    if (xSemaphoreTake(s_upload_lock, pdMS_TO_TICKS(1000)) != pdTRUE) return;
    if (s_upload_fp) {
        fclose(s_upload_fp);
        s_upload_fp = NULL;
    }
    zdx_cache_close();
    char tmp[READER_BOOK_ID_MAX + 16];
    tmp_path(tmp, sizeof(tmp));
    remove(tmp);
    xSemaphoreGive(s_upload_lock);
}

esp_err_t reader_store_delete(const char *id)
{
    if (!valid_uploaded_id(id) || !s_store_mounted) return ESP_ERR_INVALID_ARG;
    if (s_zdx_open && strcmp(s_zdx_id, id) == 0) zdx_cache_close();
    char path[READER_BOOK_ID_MAX + 16];
    book_path(id, path, sizeof(path));
    if (remove(path) != 0) return ESP_ERR_NOT_FOUND;
    (void)cache_invalidate(id, 'i');
    (void)cache_invalidate(id, 'h');
    (void)cache_invalidate(id, 'p');
    (void)cache_invalidate(id, 'n');
    return ESP_OK;
}

static void progress_save_locked(void)
{
    if (!s_nvs_open) return;
    uint8_t buf[READER_PROGRESS_BLOB_SIZE];
    int n = reader_progress_serialize(&s_progress, buf, sizeof(buf));
    if (n <= 0) return;
    esp_err_t err = nvs_set_blob(s_nvs, NVS_PROGRESS_KEY, buf, (size_t)n);
    if (err == ESP_OK) err = nvs_commit(s_nvs);
    if (err != ESP_OK) ESP_LOGW(TAG, "保存进度失败: %s", esp_err_to_name(err));
}

// Keep v1 NVS blobs readable. New records use the full stable book ID,
// not its hash or the old 16-bit chapter number. A newer file wins.
static void record_path(const char *id, char kind, char *path, size_t size)
{
    snprintf(path, size, "%s/.%c-%s", BOOKS_BASE, kind, id);
}

static bool read_progress(const char *id, uint32_t *offset)
{
    if (!id || !s_progress_lock || xSemaphoreTake(s_progress_lock, pdMS_TO_TICKS(500)) != pdTRUE)
        return false;
    char path[72];
    record_path(id, 'r', path, sizeof(path));
    reader_progress_entry_t old;
    int n = reader_progress_find(&s_progress, reader_book_id(id), &old);
    bool found = reader_records_window(path, &old.offset, n, 0, offset, 1) == 1;
    xSemaphoreGive(s_progress_lock);
    return found;
}

bool reader_store_has_progress(const char *id)
{
    uint32_t offset;
    return read_progress(id, &offset);
}

uint32_t reader_store_get_offset(const char *id)
{
    uint32_t offset;
    return read_progress(id, &offset) ? offset : 0;
}

int reader_store_set_offset(const char *id, uint32_t offset)
{
    if (!id || !s_progress_lock || xSemaphoreTake(s_progress_lock, pdMS_TO_TICKS(500)) != pdTRUE)
        return -1;
    char path[72];
    record_path(id, 'r', path, sizeof(path));
    int rc = reader_records_edit(path, NULL, 0, offset, RECORD_PROGRESS);
    xSemaphoreGive(s_progress_lock);
    return rc;
}

uint8_t reader_store_get_setting(const char *key, uint8_t fallback)
{
    if (!s_nvs_open || !key) return fallback;
    uint8_t value = fallback;
    esp_err_t err = nvs_get_u8(s_nvs, key, &value);
    if (err != ESP_OK) return fallback;
    return value;
}

void reader_store_set_setting(const char *key, uint8_t value)
{
    if (!s_nvs_open || !key) return;
    if (nvs_set_u8(s_nvs, key, value) == ESP_OK) {
        (void)nvs_commit(s_nvs);
    }
}

// ---------------------------------------------------------------------------
// Bookmarks — persisted next to reading progress, guarded by the same mutex
// because both are touched from the input task and from rendering.
// ---------------------------------------------------------------------------
static void bookmarks_load_locked(void)
{
    reader_bookmark_init(&s_bookmarks);
    if (!s_nvs_open) return;
    uint8_t buf[READER_BOOKMARK_BLOB_SIZE];
    size_t len = sizeof(buf);
    if (nvs_get_blob(s_nvs, NVS_BOOKMARK_KEY, buf, &len) == ESP_OK) {
        if (reader_bookmark_parse(buf, len, &s_bookmarks) != 0) {
            ESP_LOGW(TAG, "书签数据损坏，已重置");
        }
    }
}

static void bookmarks_save_locked(void)
{
    if (!s_nvs_open) return;
    uint8_t buf[READER_BOOKMARK_BLOB_SIZE];
    int n = reader_bookmark_serialize(&s_bookmarks, buf, sizeof(buf));
    if (n <= 0) return;
    esp_err_t err = nvs_set_blob(s_nvs, NVS_BOOKMARK_KEY, buf, (size_t)n);
    if (err == ESP_OK) err = nvs_commit(s_nvs);
    if (err != ESP_OK) ESP_LOGW(TAG, "保存书签失败: %s", esp_err_to_name(err));
}

static int marks(const char *id, int first, uint32_t *out, int size, int op, uint32_t offset)
{
    if (!id || !s_progress_lock || xSemaphoreTake(s_progress_lock, pdMS_TO_TICKS(500)) != pdTRUE)
        return -1;
    char path[72];
    record_path(id, 'b', path, sizeof(path));
    uint32_t bid = reader_book_id(id), legacy[READER_BOOKMARK_MAX];
    int count = 0;
    for (unsigned i = 0; i < s_bookmarks.count; ++i) {
        const reader_bookmark_entry_t *e = &s_bookmarks.entries[i];
        if (e->book_id != bid) continue;
        int j = count++;
        while (j && legacy[j - 1] > e->offset) { legacy[j] = legacy[j - 1]; --j; }
        legacy[j] = e->offset;
    }
    int result = op < 0 ? reader_records_window(path, legacy, count, first, out, size)
                        : reader_records_edit(path, legacy, count, offset, op);
    xSemaphoreGive(s_progress_lock);
    return result;
}

int reader_store_marks(const char *id, int first, uint32_t *out, int size)
{
    return marks(id, first, out, size, -1, 0);
}

int reader_store_bookmark_toggle(const char *id, uint32_t offset)
{
    return marks(id, 0, NULL, 0, RECORD_ADD_OR_REMOVE, offset);
}

int reader_store_bookmark_remove(const char *id, uint32_t offset)
{
    return marks(id, 0, NULL, 0, RECORD_REMOVE, offset);
}

int reader_store_bookmark_excerpt(const char *id, uint32_t offset,
                                  char *out, size_t out_size)
{
    if (!id || !out || out_size == 0) return -1;
    char window[256];
    int n = reader_store_read(id, (size_t)offset, window, sizeof(window));
    if (n <= 0) {
        out[0] = '\0';
        return 0;
    }
    return reader_excerpt(window, (size_t)n, (int)out_size,
                          out, out_size);
}

esp_err_t reader_store_delete_book(const char *id)
{
    if (!id || id[0] == '\0') return ESP_ERR_INVALID_ARG;
    // The guide documents the device itself: it is the only built-in that
    // cannot be removed, so there is always something to read on a blank unit.
    if (strcmp(id, READER_BUILTIN_GUIDE_ID) == 0) return ESP_ERR_NOT_SUPPORTED;

    esp_err_t err;
    if (strncmp(id, "builtin:", 8) == 0) {
        // Built-in samples are compiled into Flash, so "delete" hides them from
        // the shelf. Persist the bit so the choice survives a reboot; a full
        // 0x0 reflash clears NVS and brings the samples back.
        int idx = -1;
        for (int i = 1; i < g_builtin_book_count && i < 8; ++i) {
            if (strcmp(id, g_builtin_books[i].id) == 0) { idx = i; break; }
        }
        if (idx < 0) return ESP_ERR_NOT_FOUND;
        s_hidden_builtins |= (uint8_t)(1u << idx);
        if (s_nvs_open) {
            if (nvs_set_u8(s_nvs, NVS_HIDDEN_KEY, s_hidden_builtins) == ESP_OK) {
                (void)nvs_commit(s_nvs);
            }
        }
        err = ESP_OK;
    } else {
        err = reader_store_delete(id);
    }
    if (err != ESP_OK) return err;

    // A later upload with the same name (or a re-flashed sample) must not
    // resume at this book's offsets or inherit its bookmarks. Both blobs live
    // under the same mutex.
    if (s_progress_lock &&
        xSemaphoreTake(s_progress_lock, pdMS_TO_TICKS(500)) == pdTRUE) {
        uint32_t bid = reader_book_id(id);
        char path[72];
        record_path(id, 'r', path, sizeof(path));
        remove(path);
        record_path(id, 'b', path, sizeof(path));
        remove(path);
        if (reader_progress_remove(&s_progress, bid)) progress_save_locked();
        if (reader_bookmark_remove_book(&s_bookmarks, bid)) bookmarks_save_locked();
        xSemaphoreGive(s_progress_lock);
    }
    return ESP_OK;
}
