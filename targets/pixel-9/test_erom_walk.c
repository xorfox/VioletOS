/* The EROM walk against the handset's own tables, on the host.
 *
 *   cc -O2 -Wall -Wextra -I targets/pixel-9/loader targets/pixel-9/test_erom_walk.c \
 *      -o build/tokay/test_erom_walk && build/tokay/test_erom_walk
 *
 * The words below are what two RAM trials logged from a Pixel 9's BCM4390:
 * chipcommon's EromPtrOffset (0x180070b0), EROM1 below it, EROM2 from it, and
 * the OOBR at its 8 KiB base. A reader that refuses any address the trials did
 * not read proves the walk stays inside the tables, and the expectations are the
 * decode the driver's own rules give: chipcommon with three interfaces, then the
 * PCIe core with three, then the table runs out mid-entry.
 */
#include <stdio.h>
#include <string.h>

#include "erom_walk.h"

#define OOBR 0x18006000u
#define EROM1 0x18007000u
#define EROM2 0x180070b0u

static const struct { uint32_t address, value; } chip[] = {
    /* the OOBR's cores: information block, then interface configuration */
    { OOBR + 0x140, 0x0004f000 }, { OOBR + 0x144, 0x000030b0 },   /* chipcommon */
    { OOBR + 0x1c0, 0x0008503c }, { OOBR + 0x1c4, 0x000030d0 },   /* PCIe Gen2 */
    { OOBR + 0x240, 0x0000f047 }, { OOBR + 0x244, 0x00002104 },   /* ARM CA7 */
    { OOBR + 0x2c0, 0x00059012 }, { OOBR + 0x2c4, 0x00005118 },
    { OOBR + 0x340, 0x00059012 }, { OOBR + 0x344, 0x00005148 },
    { OOBR + 0x3c0, 0x00059012 }, { OOBR + 0x3c4, 0x00003178 },
    { OOBR + 0x440, 0x00003063 }, { OOBR + 0x444, 0x00002198 },
    { OOBR + 0x4c0, 0x00010049 }, { OOBR + 0x4c4, 0x000021ac },
    { OOBR + 0x540, 0x00013057 }, { OOBR + 0x544, 0x000021c4 },
    { OOBR + 0x5c0, 0x00013057 }, { OOBR + 0x5c4, 0x000001d8 },
    { OOBR + 0x640, 0x00020040 }, { OOBR + 0x644, 0x000031d8 },
    { OOBR + 0x6c0, 0xffffffff },
    /* EROM1: two words per core, 22 of them */
    { EROM1 + 0x00, 0x00000065 }, { EROM1 + 0x04, 0x00001200 },
    { EROM1 + 0x08, 0x0003f03b }, { EROM1 + 0x0c, 0x00001210 },
    { EROM1 + 0x10, 0x0003f03b }, { EROM1 + 0x14, 0x0000121c },
    { EROM1 + 0x18, 0x0004003b }, { EROM1 + 0x1c, 0x00001228 },
    { EROM1 + 0x20, 0x00030027 }, { EROM1 + 0x24, 0x00001234 },
    { EROM1 + 0x28, 0x0000505f }, { EROM1 + 0x2c, 0x00001240 },
    { EROM1 + 0x30, 0x0000905e }, { EROM1 + 0x34, 0x0000124c },
    { EROM1 + 0x38, 0x0000905e }, { EROM1 + 0x3c, 0x00001258 },
    { EROM1 + 0x40, 0x0000c055 }, { EROM1 + 0x44, 0x00001264 },
    { EROM1 + 0x48, 0x0000c055 }, { EROM1 + 0x4c, 0x00001270 },
    { EROM1 + 0x50, 0x0000405c }, { EROM1 + 0x54, 0x0000127c },
    { EROM1 + 0x58, 0x0000e041 }, { EROM1 + 0x5c, 0x00001288 },
    { EROM1 + 0x60, 0x0000e041 }, { EROM1 + 0x64, 0x00001294 },
    { EROM1 + 0x68, 0x0000e041 }, { EROM1 + 0x6c, 0x000012a0 },
    { EROM1 + 0x70, 0x0000e041 }, { EROM1 + 0x74, 0x000012ac },
    { EROM1 + 0x78, 0x00300067 }, { EROM1 + 0x7c, 0x000012b8 },
    { EROM1 + 0x80, 0x00000068 }, { EROM1 + 0x84, 0x000012c4 },
    { EROM1 + 0x88, 0x0820043b }, { EROM1 + 0x8c, 0x000012d0 },
    { EROM1 + 0x90, 0x09200420 }, { EROM1 + 0x94, 0x000012dc },
    { EROM1 + 0x98, 0x0c20043b }, { EROM1 + 0x9c, 0x000002ec },
    { EROM1 + 0xa0, 0x0a20043b }, { EROM1 + 0xa4, 0x000002ec },
    { EROM1 + 0xa8, 0x0b20043b }, { EROM1 + 0xac, 0x000002ec },
    /* EROM2: the interface and address descriptors, as far as the trial read */
    { EROM2 + 0x00, 0x1851a000 }, { EROM2 + 0x04, 0x14000140 },
    { EROM2 + 0x08, 0x1851e000 }, { EROM2 + 0x0c, 0x20200140 },
    { EROM2 + 0x10, 0x18000004 },
    { EROM2 + 0x14, 0x1851c000 }, { EROM2 + 0x18, 0x20000140 },
    { EROM2 + 0x1c, 0x1c000012 },
    { EROM2 + 0x20, 0x1851b000 }, { EROM2 + 0x24, 0x140001c0 },
    { EROM2 + 0x28, 0x1851e000 }, { EROM2 + 0x2c, 0x302001c0 },
    { EROM2 + 0x30, 0x18001040 }, { EROM2 + 0x34, 0x18003fff },
    { EROM2 + 0x38, 0x1851d000 }, { EROM2 + 0x3c, 0x610001c0 },
    { EROM2 + 0x40, 0x08000013 }, { EROM2 + 0x44, 0x00000020 },
    { EROM2 + 0x48, 0x80000000 }, { EROM2 + 0x4c, 0xffffffff },
};

static unsigned reads, refused;

static int read_word(void *context, uint32_t address, uint32_t *value) {
    (void)context;
    for (unsigned i = 0; i < sizeof chip / sizeof chip[0]; i++) {
        if (chip[i].address == address) { reads++; *value = chip[i].value; return 0; }
    }
    refused++;
    return 1;
}

static int failures;

static void check(int condition, const char *what) {
    if (!condition) { printf("FAIL %s\n", what); failures++; }
}

int main(void) {
    erom_core_t table[EROM_MAX_CORES];
    int stopped = 0;
    unsigned cores;

    /* EROM2's first two cores, exactly as the driver's rules decode them. */
    reads = refused = 0;
    cores = erom_walk(read_word, 0, EROM2, table, EROM_MAX_CORES, &stopped);
    check(cores == 2, "EROM2 names chipcommon and the PCIe core before it runs out");
    check(stopped == 2, "the walk says the table ran out, not that it ended");
    /* The trials stopped reading EROM2 at 0x180070fc, so the walk's next peek -
     * the word at 0x18007100 - is the one read it may not make, and it stops. */
    check(refused == 1, "the walk stopped at the first word the trials did not read");
    if (cores >= 2) {
        check(table[0].id == 0x800u, "core 0 is chipcommon");
        check(table[0].ifaces == 3, "chipcommon has three interfaces");
        check(table[0].iface[0].node_ptr == 0x1851a000u && table[0].iface[0].master,
              "chipcommon's first interface is its master at 0x1851a000");
        check(table[0].iface[1].node_ptr == 0x1851e000u && !table[0].iface[1].master,
              "chipcommon's second interface is a slave at 0x1851e000");
        check(table[0].iface[2].node_ptr == 0x1851c000u, "chipcommon's third is at 0x1851c000");
        check(table[1].id == 0x83cu, "core 1 is the PCIe core");
        check(table[1].ifaces == 3, "the PCIe core has three interfaces");
        check(table[1].iface[0].node_ptr == 0x1851b000u, "its first interface is at 0x1851b000");
        check(table[1].iface[1].node_ptr == 0x1851e000u, "its second is the shared 0x1851e000");
        check(table[1].iface[2].node_ptr == 0x1851d000u, "its third is at 0x1851d000");
        check(table[0].dmpctrl == OOBR + 0x148u, "chipcommon's DMP control register");
        check(table[1].dmpctrl == OOBR + 0x1c8u, "the PCIe core's DMP control register");
    }

    /* The OOBR's cores, which is where the ARM is. */
    reads = refused = 0;
    cores = erom_oobr_cores(read_word, 0, EROM2, table, EROM_MAX_CORES);
    check(cores == 11, "the OOBR holds eleven cores");
    check(refused == 0, "the OOBR walk stayed inside the tables");
    if (cores >= 3) {
        check(table[2].id == EROM_ARM_CA7, "the third OOBR core is the ARM CA7");
        check(table[2].dmpctrl == 0x18006248u, "its DMP control register is 0x18006248");
    }

    printf("erom_walk: %s (%u reads, %u refused in the last walk)\n",
           failures ? "FAILED" : "checks passed", reads, refused);
    return failures ? 1 : 0;
}
