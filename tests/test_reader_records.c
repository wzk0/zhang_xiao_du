#include "reader_records.h"
#include <assert.h>
#include <stdio.h>
int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *path = argv[1];
    uint32_t legacy[] = {0, 1000}, rows[4];
    for (int i = 100; i; --i)
        assert(reader_records_edit(path, legacy, 2, i, RECORD_ADD_OR_REMOVE) == 1);
    assert(reader_records_window(path, NULL, 0, 98, rows, 4) == 102);
    assert(rows[0] == 98 && rows[3] == 1000);
    assert(reader_records_edit(path, NULL, 0, 99, RECORD_REMOVE) == 1);
    assert(reader_records_edit(path, NULL, 0, 100, RECORD_ADD_OR_REMOVE) == 0);
    assert(reader_records_window(path, NULL, 0, 0, rows, 4) == 100 && rows[0] == 0);
    assert(reader_records_edit(path, NULL, 0, 123456, RECORD_PROGRESS) == 1);
    assert(reader_records_edit(path, NULL, 0, 123456, RECORD_PROGRESS) == 0);
    assert(reader_records_window(path, NULL, 0, 0, rows, 4) == 1 && rows[0] == 123456);
    assert(reader_records_edit(path, legacy, 2, 123456, RECORD_REMOVE) == 1);
    assert(reader_records_window(path, legacy, 2, 0, rows, 4) == 0);
    puts("reader_records: PASS");
}
