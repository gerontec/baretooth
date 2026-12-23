/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Plain main for replaying libFuzzer findings with a host compiler (no libFuzzer):
 *     replay <file> [file ...]
 * Feeds each file's bytes to LLVMFuzzerTestOneInput once, in order.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

extern int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static int run_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", path);
        return 1;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        fprintf(stderr, "cannot seek %s\n", path);
        return 1;
    }
    long len = ftell(f);
    if (len < 0) {
        fclose(f);
        fprintf(stderr, "cannot size %s\n", path);
        return 1;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        fprintf(stderr, "cannot seek %s\n", path);
        return 1;
    }
    size_t size = (size_t)len;
    uint8_t *buf = (uint8_t *)malloc(size > 0u ? size : 1u);
    if (!buf) {
        fclose(f);
        fprintf(stderr, "out of memory reading %s\n", path);
        return 1;
    }
    if (size > 0u && fread(buf, 1u, size, f) != size) {
        free(buf);
        fclose(f);
        fprintf(stderr, "short read on %s\n", path);
        return 1;
    }
    fclose(f);
    int rc = LLVMFuzzerTestOneInput(buf, size);
    free(buf);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <file> [file ...]\n", argv[0]);
        return 2;
    }
    for (int i = 1; i < argc; i++) {
        if (run_file(argv[i]) != 0) {
            return 1;
        }
    }
    return 0;
}
