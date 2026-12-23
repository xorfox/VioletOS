// Print a stock or live FDT through the probe loader's own bounds-checked
// reader. Host-only helper used by stock_dt.py; no hardware access.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static void out_char(char c) { (void)fputc((unsigned char)c, stdout); }
#include "loader/fdt.h"

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s TREE.dtb\n", argv[0]);
        return 2;
    }
    FILE *file = fopen(argv[1], "rb");
    if (!file) { perror(argv[1]); return 1; }
    if (fseek(file, 0, SEEK_END) || ftell(file) < 40 || ftell(file) > 64 * 1024 * 1024) {
        fprintf(stderr, "%s: invalid device tree file size\n", argv[1]);
        fclose(file);
        return 1;
    }
    long size = ftell(file);
    rewind(file);
    uint8_t *blob = malloc((size_t)size);
    if (!blob || fread(blob, 1, (size_t)size, file) != (size_t)size) {
        fprintf(stderr, "%s: could not read device tree\n", argv[1]);
        free(blob);
        fclose(file);
        return 1;
    }
    fclose(file);
    struct fdt_found found = fdt_report(blob, (uint32_t)size);
    free(blob);
    return found.ok ? 0 : 1;
}
