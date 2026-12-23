/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Standalone driver for replaying libFuzzer inputs without libFuzzer (works with gcc or clang).
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

extern int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static int run_file(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "error: cannot open %s\n", path);
        return 1;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fprintf(stderr, "error: cannot seek %s\n", path);
        fclose(fp);
        return 1;
    }
    long end = ftell(fp);
    if (end < 0) {
        fprintf(stderr, "error: cannot tell size of %s\n", path);
        fclose(fp);
        return 1;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fprintf(stderr, "error: cannot rewind %s\n", path);
        fclose(fp);
        return 1;
    }
    size_t   size = (size_t)end;
    uint8_t *buf  = (uint8_t *)malloc(size);
    uint8_t  dummy = 0;
    if (size > 0u && !buf) {
        fprintf(stderr, "error: out of memory reading %s (%zu bytes)\n", path, size);
        fclose(fp);
        return 1;
    }
    if (size > 0u && fread(buf, 1u, size, fp) != size) {
        fprintf(stderr, "error: short read on %s\n", path);
        free(buf);
        fclose(fp);
        return 1;
    }
    fclose(fp);

    (void)LLVMFuzzerTestOneInput(buf ? buf : &dummy, size);
    free(buf);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <input-file>...\n", argv[0]);
        return 2;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        if (run_file(argv[i]) != 0) {
            rc = 1;
        }
    }
    return rc;
}
