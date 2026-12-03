#define _POSIX_C_SOURCE 200809L
#include "crunch/crunch.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char path[128];
    snprintf(path, sizeof(path), "/tmp/crunch_fuzz_xlsx_%ld.xlsx",
             (long)getpid());
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    if (size > 0) fwrite(data, 1u, size, f);
    fclose(f);

    CrError err;
    cr_error_clear(&err);
    CrTable *t = cr_io_read_xlsx(path, NULL, false, &err);
    if (t) cr_table_release(t);
    unlink(path);
    return 0;
}
