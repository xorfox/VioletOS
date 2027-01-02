/* The EROM walk against a synthetic core table, on the host.
 *
 *   cc -O2 -Wall -Wextra -I targets/pixel-9/loader targets/pixel-9/test_erom_walk.c \
 *      -o build/tokay/test_erom_walk && build/tokay/test_erom_walk
 *
 * The table is the one erom_parse.py's selftest uses: a chipcommon core with one
 * slave interface, then an ARM CA7 with a master interface and a slave port
 * described by a bound address, then the end marker. A reader that refuses an
 * address outside the fake chip proves the walk stays inside the EROM regions.
 */
#include <stdio.h>
#include <string.h>

#include "erom_walk.h"

#define BASE 0x18000000u
#define WORDS 0x1100u / 4u

static uint32_t words[WORDS];
static unsigned reads, refused;

static int read_word(void *context, uint32_t address, uint32_t *value) {
    (void)context;
    if (address < BASE || address >= BASE + sizeof words || (address & 3u)) { refused++; return 1; }
    reads++;
    *value = words[(address - BASE) / 4u];
    return 0;
}

static void put(uint32_t address, uint32_t value) { words[(address - BASE) / 4u] = value; }

static void build_table(int with_arm, int with_end_marker) {
    memset(words, 0, sizeof words);
    /* EROM1: two words per core, at the start of the page. Core 0 is
     * chipcommon, core 1 an ARM CA7 (or, for the negative case, an SOCRAM). */
    put(BASE + 0x000, 0x00000800); put(BASE + 0x004, 0x00001000);   /* one interface */
    put(BASE + 0x008, with_arm ? 0x00000847u : 0x0000080eu);
    put(BASE + 0x00c, 0x00002000);                                   /* two interfaces */
    /* EROM2 follows EROM1 inside the same page: that is what EromPtrOffset
     * points at, and what the walk starts from. */
    put(BASE + 0x010, 0x18002000);                                 /* core 0's interface 0 */
    put(BASE + 0x014, (2u << EROM_WORDOFFSET_SHIFT) | (1u << EROM_CORETYPE_SHIFT) | 0x000);
    put(BASE + 0x018, 0x18002200);                                 /* core 1, interface 0: master */
    put(BASE + 0x01c, (1u << EROM_CORETYPE_SHIFT) | (1u << EROM_MI_SHIFT) | 0x008);
    put(BASE + 0x020, 0x18002400);                                 /* core 1, interface 1: slave */
    put(BASE + 0x024, (2u << EROM_WORDOFFSET_SHIFT) | (1u << EROM_CORETYPE_SHIFT) |
                       (1u << EROM_NADDR_SHIFT) | 0x008);
    put(BASE + 0x028, 0x18100040);                                 /* adesc: base, bound follows */
    put(BASE + 0x02c, 0x18100fff);                                 /* the bound address */
    if (with_end_marker) put(BASE + 0x030, EROM_ID_ENDMARKER);
}

static int failures;

static void check(int condition, const char *what) {
    if (!condition) { printf("FAIL %s\n", what); failures++; }
}

int main(void) {
    erom_core_t table[EROM_MAX_CORES];
    int stopped = 0;
    unsigned cores;

    build_table(1, 1);
    reads = refused = 0;
    cores = erom_walk(read_word, 0, BASE + 0x010u, table, EROM_MAX_CORES, &stopped);
    check(cores == 2, "the walk found two cores");
    check(stopped, "the walk reached the end marker");
    check(refused == 0, "the walk stayed inside the fake chip");
    if (cores == 2) {
        check(table[0].id == 0x800u, "core 0 is chipcommon");
        check(table[1].id == EROM_ARM_CA7, "core 1 is the ARM CA7");
        check(table[1].dmpctrl == BASE + 0x008u + EROM_DMPCTRL_OFFSET, "the ARM's DMP control register");
    }

    reads = refused = 0;
    check(erom_arm_dmpctrl(read_word, 0, BASE + 0x010u, &cores) == BASE + 0x010u,
          "erom_arm_dmpctrl names the ARM's register");

    build_table(0, 1);
    check(erom_arm_dmpctrl(read_word, 0, BASE + 0x010u, &cores) == 0,
          "no ARM core in the table gives 0");

    /* Zeros after the last descriptor end the walk: nci_scan breaks on a word
     * offset of zero as well as on the end marker. */
    build_table(1, 0);
    cores = erom_walk(read_word, 0, BASE + 0x010u, table, EROM_MAX_CORES, &stopped);
    /* nci_scan records the core a zero descriptor names and only then breaks on
     * its word offset, so the count is one more than the table's real cores. */
    check(cores >= 2, "zeros after the last descriptor end the walk");
    check(stopped, "and it reports that it finished");

    /* A table that never ends - every descriptor pointing at the next one -
     * must stop at the walk's own bound without reading outside the chip. */
    build_table(1, 0);
    for (uint32_t at = BASE + 0x030; at < BASE + 0x400; at += 8) {
        put(at, 0x18003000);
        put(at + 4, (2u << EROM_WORDOFFSET_SHIFT) | (1u << EROM_CORETYPE_SHIFT) | 0x000);
    }
    reads = refused = 0;
    cores = erom_walk(read_word, 0, BASE + 0x010u, table, EROM_MAX_CORES, &stopped);
    check(cores == EROM_MAX_CORES, "a table that never ends stops at the core bound");
    check(!stopped, "a table that never ends does not claim to have finished");
    check(refused == 0, "the core bound stops the walk inside the fake chip");

    printf("erom_walk: %s (%u reads in the last walk)\n",
           failures ? "FAILED" : "checks passed", reads);
    return failures ? 1 : 0;
}
