"""Read the chip's core list out of a `--wifi-erom` trial's log.

    python3 targets/pixel-9/erom_parse.py LOGFILE [--selftest]

The probe logs the chip's EROM as `wifi: EROM1 +0x0 = 0x...`, `wifi: EROM2
0x... = 0x...` and `wifi: OOBR 0x... = 0x...` lines, with the bases it derived
from chipcommon's EromPtrOffset. This walks EROM2 the way `nciutils.c`'s
`nci_scan` does - interface descriptors, then the slave-port address
descriptors - and prints, for every core, its id and revision, its interface
count, the backplane address of its DMP control register and its slave-port
base addresses.

Those are what the firmware download needs: the ARM core's DMP control register
is where `SICF_CPUHALT` goes, and the wrapper's node pointer is where
`idm_reset_control` is toggled.
"""
import argparse
import re
import sys

# nciutils.c
ID_ENDMARKER = 0xFFFFFFFF
ID_NODEPTR_MASK = 0xFFFFFFF8
ID_NODETYPE_MASK = 0x00000007
ID_WORDOFFSET_SHIFT = 28
ID_CORETYPE_SHIFT = 27
ID_MI_SHIFT = 26
ID_NADDR_SHIFT = 24
ID_COREINFOPTR_MASK = 0x00001FFF
COREINFO_COREID_MASK = 0x00000FFF
COREINFO_REV_MASK = 0x000FF000
COREINFO_REV_SHIFT = 12
IC_IFACECNT_SHIFT = 12
SLAVEPORT_BASE_ADDR_MASK = 0xFFFFFF00
SLAVEPORT_BOUND_ADDR_MASK = 0x00000040
SLAVEPORT_64BIT_ADDR_MASK = 0x00000020
SLAVEPORT_ADDR_SIZE_MASK = 0x0000001F
SLAVEPORT_ADDR_MIN_SHIFT = 8
DMP_DMPCTRL_REG_OFFSET = 8
EROM_VENDOR_BRCM = 0x800

# hndsoc.h
CORE_NAMES = {
    0x800: "chipcommon",
    0x80E: "SOCRAM",
    0x827: "PMU",
    0x83C: "PCIe Gen2",
    0x83E: "ARM CR4",
    0x847: "ARM CA7",
    0x50E: "NS SOCRAM",
}


class Erom:
    """The words a trial logged, by region and address."""

    def __init__(self):
        self.erom1 = {}
        self.erom2 = {}
        self.oobr = {}
        self.erom1_base = None
        self.erom2_base = None
        self.oobr_base = None
        self.cores = None

    def read(self, region, address):
        words = self.erom2 if region == "erom2" else self.oobr if region == "oobr" else self.erom1
        if address not in words:
            raise KeyError(f"{region} has no word at {address:#x}")
        return words[address]

    def load(self, text):
        for line in text.splitlines():
            found = re.search(r"wifi: EROM1 base (0x[0-9a-f]+) length (0x[0-9a-f]+) cores (\d+)", line)
            if found:
                self.erom1_base = int(found.group(1), 16)
                self.erom2_base = self.erom1_base + int(found.group(2), 16)
                self.cores = int(found.group(3))
                continue
            found = re.search(r"wifi: OOBR base (0x[0-9a-f]+)", line)
            if found:
                self.oobr_base = int(found.group(1), 16)
                continue
            found = re.search(r"wifi: EROM1 \+(0x[0-9a-f]+) = (0x[0-9a-f]+)", line)
            if found:
                self.erom1[self.erom1_base + int(found.group(1), 16)] = int(found.group(2), 16)
                continue
            found = re.search(r"wifi: EROM2 (0x[0-9a-f]+) = (0x[0-9a-f]+)", line)
            if found:
                self.erom2[int(found.group(1), 16)] = int(found.group(2), 16)
                continue
            found = re.search(r"wifi: OOBR (0x[0-9a-f]+) = (0x[0-9a-f]+)", line)
            if found:
                self.oobr[int(found.group(1), 16)] = int(found.group(2), 16)
        if self.erom1_base is None or self.erom2_base is None:
            raise SystemExit("erom_parse: the log has no 'wifi: EROM1 base ...' line; "
                             "it was not written by a --wifi-erom trial")
        if self.oobr_base is None:
            self.oobr_base = self.erom2_base & ~0x1FFF
        return self

    def walk(self):
        """Every core EROM2 describes, in order."""
        cores = []
        at = self.erom2_base
        while True:
            first = self.read("erom2", at)
            if first == ID_ENDMARKER:
                break
            desc_1 = self.read("erom2", at + 4)
            core_type = (desc_1 >> ID_CORETYPE_SHIFT) & 1
            offset = desc_1 & ID_COREINFOPTR_MASK
            region = "erom1" if core_type else "oobr"
            base = (self.erom1_base if core_type else self.oobr_base) + offset
            core_info = self.read(region, base)
            iface_cfg = self.read(region, base + 4)
            core_id = core_info & COREINFO_COREID_MASK
            if core_id < 0xFF:
                core_id |= EROM_VENDOR_BRCM
            core = {
                "id": core_id,
                "rev": (core_info & COREINFO_REV_MASK) >> COREINFO_REV_SHIFT,
                "iface_count": (iface_cfg >> IC_IFACECNT_SHIFT) & 0xF,
                "coreinfo_addr": base,
                # nci_initial_parse: the DMP control register sits 8 bytes above the
                # core's information block in the same region.
                "dmp_ctrl": base + DMP_DMPCTRL_REG_OFFSET,
                "region": region,
                "interfaces": [],
            }
            wordoffset = 0
            for _ in range(core["iface_count"]):
                iface_0 = self.read("erom2", at)
                at += 4
                iface_1 = self.read("erom2", at)
                at += 4
                master = (iface_1 >> ID_MI_SHIFT) & 1
                naddr = (iface_1 >> ID_NADDR_SHIFT) & 3
                wordoffset = (iface_1 >> ID_WORDOFFSET_SHIFT) & 0xF
                entry = {
                    "node_ptr": iface_0 & ID_NODEPTR_MASK,
                    "node_type": iface_0 & ID_NODETYPE_MASK,
                    "master": bool(master),
                    "slave_ports": [],
                }
                if not master and naddr:
                    for _ in range(naddr):
                        adesc = self.read("erom2", at)
                        at += 4
                        low = adesc & SLAVEPORT_BASE_ADDR_MASK
                        if adesc & SLAVEPORT_64BIT_ADDR_MASK:
                            high = self.read("erom2", at)
                            at += 4
                            ext_low = self.read("erom2", at)
                            at += 4
                            ext_high = self.read("erom2", at)
                            at += 4
                            entry["slave_ports"].append({"base": low, "high": high,
                                                         "ext_low": ext_low, "ext_high": ext_high})
                        elif adesc & SLAVEPORT_BOUND_ADDR_MASK:
                            high = self.read("erom2", at)
                            at += 4
                            entry["slave_ports"].append({"base": low, "high": high})
                        else:
                            size = adesc & SLAVEPORT_ADDR_SIZE_MASK
                            entry["slave_ports"].append(
                                {"base": low, "high": low + (1 << (size + SLAVEPORT_ADDR_MIN_SHIFT)) - 1})
                core["interfaces"].append(entry)
            cores.append(core)
            if wordoffset == 0:
                break
        return cores


def report(cores):
    for index, core in enumerate(cores):
        name = CORE_NAMES.get(core["id"], "")
        print(f"core {index:2d}  id {core['id']:#05x} {name:<12s} rev {core['rev']:3d}  "
              f"ifaces {core['iface_count']}  {core['region']} info {core['coreinfo_addr']:#010x}  "
              f"dmpctrl {core['dmp_ctrl']:#010x}")
        for entry in core["interfaces"]:
            kind = "master" if entry["master"] else "slave "
            ports = " ".join(f"{p['base']:#010x}..{p['high']:#010x}" for p in entry["slave_ports"])
            print(f"          {kind} node {entry['node_ptr']:#010x} type {entry['node_type']}  {ports}")


def selftest():
    """A synthetic EROM2 with two cores, walked the way nciutils.c walks it."""
    erom1_base = 0x18000000
    # EROM1: two words per core. Core 0 is chipcommon (0x800, one interface),
    # core 1 an ARM CA7 (0x847, two interfaces).
    core_info = {0x000: 0x00000800, 0x004: 0x00001000,      # id 0x800, rev 0, 1 iface
                 0x008: 0x00000847, 0x00C: 0x00002000}      # id 0x847, rev 0, 2 ifaces
    erom2_base = erom1_base + 0x1000
    erom2 = {
        # core 0: one slave interface with no address regions
        erom2_base + 0x00: 0x18002000,
        erom2_base + 0x04: (2 << ID_WORDOFFSET_SHIFT) | (1 << ID_CORETYPE_SHIFT) | 0x000,
        # core 1, interface 0: a master, which may carry no address regions
        erom2_base + 0x08: 0x18002200,
        erom2_base + 0x0C: (1 << ID_CORETYPE_SHIFT) | (1 << ID_MI_SHIFT) | 0x008,
        # core 1, interface 1: a slave with one region, described by a bound address
        erom2_base + 0x10: 0x18002400,
        erom2_base + 0x14: (2 << ID_WORDOFFSET_SHIFT) | (1 << ID_CORETYPE_SHIFT) | (1 << ID_NADDR_SHIFT) | 0x008,
        erom2_base + 0x18: 0x18100040,          # adesc: base 0x18100000, bound address follows
        erom2_base + 0x1C: 0x18100FFF,          # the bound
        erom2_base + 0x20: ID_ENDMARKER,
    }
    text = [f"wifi: EROM1 base {erom1_base:#x} length 0x1000 cores 2",
            f"wifi: OOBR base {erom1_base:#x}"]
    text += [f"wifi: EROM1 +{offset:#x} = {word:#x}" for offset, word in core_info.items()]
    text += [f"wifi: EROM2 {address:#x} = {word:#x}" for address, word in erom2.items()]
    cores = Erom().load("\n".join(text)).walk()
    assert [c["id"] for c in cores] == [0x800, 0x847], [hex(c["id"]) for c in cores]
    assert cores[1]["dmp_ctrl"] == erom1_base + 0x008 + DMP_DMPCTRL_REG_OFFSET, hex(cores[1]["dmp_ctrl"])
    slave = cores[1]["interfaces"][1]
    assert slave["slave_ports"][0]["base"] == 0x18100000, slave
    assert slave["slave_ports"][0]["high"] == 0x18100FFF, slave
    print("erom_parse: selftest passed")
    report(cores)
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("log", nargs="?", help="a --wifi-erom trial's log")
    parser.add_argument("--selftest", action="store_true")
    args = parser.parse_args()
    if args.selftest:
        return selftest()
    if not args.log:
        parser.error("a log file or --selftest is required")
    with open(args.log) as f:
        cores = Erom().load(f.read()).walk()
    if not cores:
        print("erom_parse: EROM2 described no cores")
        return 1
    report(cores)
    for core in cores:
        if core["id"] in (0x847, 0x83E):
            print(f"\nthe ARM core's DMP control register is at {core['dmp_ctrl']:#010x} "
                  f"({core['region']}), reached through the BAR0 window")
    return 0


if __name__ == "__main__":
    sys.exit(main())
