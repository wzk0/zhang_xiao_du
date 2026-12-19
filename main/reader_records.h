// Per-book offset sets. Old NVS offsets are used only until the first write.
// Caller serializes operations and owns paths and buffers.
#pragma once
#include <stdint.h>
enum { RECORD_ADD_OR_REMOVE, RECORD_REMOVE, RECORD_PROGRESS };
int reader_records_window(const char *path, const uint32_t *legacy, int count,
                          int first, uint32_t *out, int size);
int reader_records_edit(const char *path, const uint32_t *legacy, int count,
                        uint32_t offset, int operation);
