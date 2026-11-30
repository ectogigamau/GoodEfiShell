#!/usr/bin/env python3
"""mkfat.py - build a raw QEMU disk image (MBR + FAT16) from GoodEfiShell\\dist.

Layout produced (everything UEFI/OVMF needs to auto-boot the shell):
  disk.img                64 MiB raw, MBR with one FAT16 (0x06) partition
    \\                 all *.efi apps + startup.nsh (shell scans volume roots)
    \\EFI\\BOOT\\BOOTX64.EFI   copy of GoodEfiShell.efi -> OVMF boots it directly
    \\samples\\        test images for ImageViewer etc.

Long file names are written as standard LFN entry sequences so the EDK2
FAT driver sees the real names ("DualCommander.efi", not "DUALCOM~1.EFI").

Usage: python mkfat.py [out.img]
No third-party dependencies.
"""

import os
import struct
import sys

SECTOR = 512
DISK_MB = 64
SECTORS_PER_CLUSTER = 8
CLUSTER = SECTOR * SECTORS_PER_CLUSTER
RESERVED = 32
ROOT_ENTRIES = 512
ROOT_SECTORS = ROOT_ENTRIES * 32 // SECTOR

BOOT_SECTOR_LBA = 32  # start of the FAT partition


def fat_sizes(part_sectors):
    """Return fat_size (sectors per FAT) for FAT16, self-consistent."""
    fat = 8
    while True:
        data = part_sectors - RESERVED - ROOT_SECTORS - 2 * fat
        clusters = data // SECTORS_PER_CLUSTER
        need = (clusters + 2) * 2  # 16-bit entries, rounded up
        need = (need + SECTOR - 1) // SECTOR
        if need <= fat:
            return fat, clusters
        fat = need


def short_name(name, used):
    """Map a long name to an 8.3 name; add ~N when base > 8 chars or on clash."""
    up = name.upper()
    if "." in up:
        base, ext = up.rsplit(".", 1)
    else:
        base, ext = up, ""
    base = "".join(c for c in base if c not in '. ')
    ext = ext[:3]
    if len(base) <= 8:
        cand = (base, ext)
        if cand not in used:
            used.add(cand)
            return cand
    n = 1
    while True:
        # "~N" costs its own digits: total stem must stay <= 8 chars, or the
        # 32-byte dir record overflows and corrupts the whole directory.
        tag = "~%d" % n
        cand = (base[:8 - len(tag)] + tag, ext)
        if cand not in used:
            used.add(cand)
            return cand
        n += 1


def lfn_entries(name, seq_total, seq_index, short, checksum):
    """One LFN dir record (attr 0x0F). seq_index is 1-based, last has 0x40."""
    chars = name[seq_index * 13 - 13: seq_index * 13]
    pad = 13 - len(chars)
    if seq_index == seq_total:
        # terminate with NUL, fill the rest with 0xFFFF
        chars = chars + "\0" + "\uffff" * (pad - 1) if pad else chars + "\0"
    else:
        chars = chars + "\uffff" * pad
    out = bytearray(32)
    out[0] = seq_index | (0x40 if seq_index == seq_total else 0)
    out[11] = 0x0F          # attr: LFN
    out[12] = 0x1A          # type (always 0 for NT generation)
    out[13] = checksum
    for i, chunk in enumerate((chars[0:5], chars[5:11], chars[11:13])):
        base = (1, 14, 28)[i]
        for j, ch in enumerate(chunk):
            struct.pack_into("<H", out, base + j * 2, ord(ch))
    return bytes(out), short, checksum


def short_entry(name83, ext83, attr, clusters, size, w_off, w_day, w_min, w_hour):
    out = bytearray(32)
    nb = name83.encode("ascii", "replace")[:8]
    out[0:8] = nb + b" " * (8 - len(nb))
    ne = ext83.encode("ascii", "replace")[:3]
    out[8:11] = ne + b" " * (3 - len(ne))
    out[11] = attr
    t = (w_hour << 11) | (w_min << 5) | (w_day // 2)
    d = (((w_off[0] - 1980) & 0x7F) << 9) | (w_off[1] << 5) | w_off[2]
    struct.pack_into("<H", out, 22, t)
    struct.pack_into("<H", out, 24, d)
    struct.pack_into("<H", out, 26, clusters)
    struct.pack_into("<I", out, 28, size)
    return bytes(out)


def entry_checksum(short_bytes):
    c = 0
    for b in short_bytes[:11]:
        c = (((c & 1) << 7) + (c >> 1) + b) & 0xFF
    return c


class Fat:
    def __init__(self, path):
        self.path = path
        self.part_sectors = DISK_MB * 1024 * 1024 // SECTOR - BOOT_SECTOR_LBA
        self.fat_size, self.data_clusters = fat_sizes(self.part_sectors)
        self.root_lba = BOOT_SECTOR_LBA + RESERVED + 2 * self.fat_size
        self.data_lba = self.root_lba + ROOT_SECTORS
        self.fat = [0] * (self.data_clusters + 2)
        self.fat[0] = 0xFFF8
        self.fat[1] = 0xFFFF
        self.next_cluster = 2
        self.used_short = set()
        self.buf = {}  # lba -> bytearray (sparse image)

    def sec(self, lba, data):
        self.buf[lba] = bytearray(data)

    def alloc_chain(self, n_clusters):
        first = self.next_cluster
        for i in range(n_clusters):
            c = first + i
            self.fat[c] = 0xFFFF if i == n_clusters - 1 else c + 1
        self.next_cluster += n_clusters
        return first

    def write_clusters(self, first, data):
        n = (len(data) + CLUSTER - 1) // CLUSTER
        c = first
        for i in range(n):
            chunk = data[i * CLUSTER:(i + 1) * CLUSTER]
            chunk += b"\0" * (CLUSTER - len(chunk))
            for j in range(SECTORS_PER_CLUSTER):
                self.sec(self.data_lba + (c - 2) * SECTORS_PER_CLUSTER + j,
                         chunk[j * SECTOR:(j + 1) * SECTOR])
            c = self.fat[c]
        return n

    def dir_records(self, name, attr, first, size):
        import time
        lt = time.localtime()
        name83, ext83 = short_name(name, self.used_short)
        se = short_entry(name83, ext83, attr, first, size,
                         (lt.tm_year, lt.tm_mon, lt.tm_mday),
                         lt.tm_sec, lt.tm_min, lt.tm_hour)
        recs = []
        exact83 = name83 + ("." + ext83 if ext83 else "")
        if name != exact83 and name.upper() != exact83:
            # mixed/lower case or beyond 8.3: keep the real name via LFN
            ck = entry_checksum(se)
            total = max(1, (len(name) + 1 + 12) // 13)
            for i in range(total, 0, -1):
                lfn, _, _ = lfn_entries(name, total, i, None, ck)
                recs.append(lfn)
        recs.append(se)
        for r in recs:
            if len(r) != 32:
                raise AssertionError("dir record for %r is %d bytes" % (name, len(r)))
        return recs

    def flush(self, root_dir_bytes, subdirs):
        """root_dir_bytes: records for the root; subdirs: [(lba,bytes)]."""
        # BPB
        bpb = bytearray(SECTOR)
        bpb[0:3] = b"\xEB\x3C\x90"
        bpb[3:11] = b"MSWIN4.1"
        struct.pack_into("<H", bpb, 11, SECTOR)
        bpb[13] = SECTORS_PER_CLUSTER
        struct.pack_into("<H", bpb, 14, RESERVED)
        bpb[16] = 2
        struct.pack_into("<H", bpb, 17, ROOT_ENTRIES)
        ps16 = self.part_sectors if self.part_sectors < 65536 else 0
        struct.pack_into("<H", bpb, 19, ps16)
        bpb[21] = 0xF8
        struct.pack_into("<H", bpb, 22, self.fat_size)
        struct.pack_into("<H", bpb, 24, 63)
        struct.pack_into("<I", bpb, 28, BOOT_SECTOR_LBA)  # HiddenSectors
        struct.pack_into("<I", bpb, 32, self.part_sectors)  # TotalSectors32
        bpb[36] = 0x80  # drive number
        bpb[38] = 0x29
        struct.pack_into("<I", bpb, 39, 0x11221122)
        bpb[43:54] = b"GOODEFI    "
        bpb[54:62] = b"FAT16   "
        bpb[510] = 0x55
        bpb[511] = 0xAA
        self.sec(BOOT_SECTOR_LBA, bpb)

        # FAT
        fat_bytes = bytearray()
        for v in self.fat:
            fat_bytes += struct.pack("<H", v)
        fat_bytes += b"\0" * (self.fat_size * SECTOR - len(fat_bytes))
        for i in range(self.fat_size):
            self.sec(BOOT_SECTOR_LBA + RESERVED + i, fat_bytes[i * SECTOR:(i + 1) * SECTOR])
            self.sec(BOOT_SECTOR_LBA + RESERVED + self.fat_size + i,
                     fat_bytes[i * SECTOR:(i + 1) * SECTOR])

        # directories
        root = root_dir_bytes + b"\0" * (ROOT_SECTORS * SECTOR - len(root_dir_bytes))
        for i in range(ROOT_SECTORS):
            self.sec(self.root_lba + i, root[i * SECTOR:(i + 1) * SECTOR])
        for lba, data in subdirs:
            n = (len(data) + SECTOR - 1) // SECTOR
            data += b"\0" * (n * SECTOR - len(data))
            for i in range(n):
                self.sec(lba + i, data[i * SECTOR:(i + 1) * SECTOR])

        # MBR
        mbr = bytearray(SECTOR)
        end_cyl = min(1023, self.part_sectors // 16 // 63)
        mbr[446] = 0x00
        mbr[447:450] = bytes([0, 1, 0])
        mbr[450] = 0x06
        mbr[451:454] = bytes([end_cyl & 0xFF, 0xFF, end_cyl >> 8])
        struct.pack_into("<I", mbr, 454, BOOT_SECTOR_LBA)
        struct.pack_into("<I", mbr, 458, self.part_sectors)
        mbr[510] = 0x55
        mbr[511] = 0xAA
        self.sec(0, mbr)

        total = DISK_MB * 1024 * 1024
        with open(self.path, "wb") as f:
            hole = 0
            for lba in sorted(self.buf):
                data = self.buf[lba]
                if lba * SECTOR > hole:
                    f.seek(lba * SECTOR)
                f.write(data)
                hole = lba * SECTOR + len(data)
            f.seek(total - 1)
            f.write(b"\0")


def dot_rec(name, cluster):
    """'.' / '..' subdirectory record (attr 0x10, size 0)."""
    import time
    lt = time.localtime()
    return short_entry(name, "", 0x10, cluster, 0,
                       (lt.tm_year, lt.tm_mon, lt.tm_mday),
                       lt.tm_sec, lt.tm_min, lt.tm_hour)


def build(dist, out):
    dist = os.path.abspath(dist)
    disk = Fat(out)

    # --- collect files ---
    root_files = []
    for name in sorted(os.listdir(dist)):
        p = os.path.join(dist, name)
        if os.path.isfile(p) and name.lower() != "readme.txt":
            root_files.append((name, open(p, "rb").read()))
    # BOOTX64: the shell itself, auto-booted by OVMF
    shell = os.path.join(dist, "GoodEfiShell.efi")
    bootx64 = open(shell, "rb").read()

    samples = []
    sdir = os.path.join(dist, "samples")
    if os.path.isdir(sdir):
        for name in sorted(os.listdir(sdir)):
            p = os.path.join(sdir, name)
            if os.path.isfile(p):
                samples.append((name, open(p, "rb").read()))

    # --- \EFI and \EFI\BOOT dir clusters (allocate first so ".." can link) ---
    efi_dir_first = disk.alloc_chain(1)
    boot_dir_first = disk.alloc_chain(1)

    boot_recs = dot_rec(".", boot_dir_first) + dot_rec("..", efi_dir_first)
    for name, data in [("BOOTX64.EFI", bootx64)]:
        n = (len(data) + CLUSTER - 1) // CLUSTER
        first = disk.alloc_chain(n)
        disk.write_clusters(first, data)
        boot_recs += b"".join(disk.dir_records(name, 0x20, first, len(data)))
    disk.write_clusters(boot_dir_first, boot_recs)

    efi_recs = dot_rec(".", efi_dir_first) + dot_rec("..", 0)
    efi_recs += b"".join(disk.dir_records("BOOT", 0x10, boot_dir_first,
                                          len(boot_recs)))
    disk.write_clusters(efi_dir_first, efi_recs)

    # --- samples dir cluster chain ---
    samples_first = None
    if samples:
        need = (64 + len(samples) * 64 + CLUSTER - 1) // CLUSTER
        samples_first = disk.alloc_chain(max(1, need))
        s_recs = dot_rec(".", samples_first) + dot_rec("..", 0)
        for name, data in samples:
            n = (len(data) + CLUSTER - 1) // CLUSTER
            first = disk.alloc_chain(n)
            disk.write_clusters(first, data)
            s_recs += b"".join(disk.dir_records(name, 0x20, first, len(data)))
        disk.write_clusters(samples_first, s_recs)

    # --- root dir ---
    root_recs = b""
    root_recs += b"".join(disk.dir_records("EFI", 0x10, efi_dir_first,
                                           len(efi_recs)))
    if samples_first is not None:
        root_recs += b"".join(disk.dir_records("samples", 0x10, samples_first,
                                               len(s_recs)))
    for name, data in root_files:
        n = (len(data) + CLUSTER - 1) // CLUSTER
        first = disk.alloc_chain(n)
        disk.write_clusters(first, data)
        root_recs += b"".join(disk.dir_records(name, 0x20, first, len(data)))

    disk.flush(root_recs, [])
    print("wrote %s (%d MiB, fat16, %d sectors/cluster=%dKB, fat %d sectors)"
          % (out, DISK_MB, SECTORS_PER_CLUSTER, CLUSTER // 1024, disk.fat_size))
    print("  root files: %d, samples: %d, EFI/BOOT/BOOTX64.EFI: %d bytes"
          % (len(root_files), len(samples), len(bootx64)))


if __name__ == "__main__":
    here = os.path.dirname(os.path.abspath(__file__))
    dist = os.path.join(here, "..", "dist")
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, "..", "qemu-run", "goodefi.img")
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    build(dist, out)
