#!/usr/bin/env python3
# pack.py <stock boot.img> <dir with boot/ and lib/modules/ from CI> <module list> <out dir>
import sys, struct, gzip, hashlib, os, glob

if len(sys.argv) != 5:
    raise SystemExit("usage: pack.py <stock boot.img> <artifact dir> <module list> <output dir>")

stock, art, lst, out = sys.argv[1:]
with open(stock, "rb") as f:
    b = f.read()

# This packer only supports Android boot image v2. Never reinterpret an
# unknown header layout as a valid image.
if len(b) < 1660 or b[:8] != b"ANDROID!":
    raise SystemExit("ERROR: input is not a complete Android boot image")
ks, ka, rs, ra, ss, sa, ta, pg, hv, osv = struct.unpack_from("<10I", b, 8)
if hv != 2 or ss != 0:
    raise SystemExit("ERROR: expected boot header v2 with no second-stage image")
if pg not in (2048, 4096, 8192, 16384):
    raise SystemExit("ERROR: unsupported boot page size: %d" % pg)
header_size = struct.unpack_from("<I", b, 1644)[0]
recovery_dtbo_size = struct.unpack_from("<I", b, 1632)[0]
if header_size < 1660 or header_size > pg:
    raise SystemExit("ERROR: invalid boot v2 header_size: %d" % header_size)
if recovery_dtbo_size != 0:
    raise SystemExit("ERROR: stock boot contains a recovery DTBO section; refusing to discard it")

al = lambda x: (x + pg - 1) // pg * pg
kernel_off = pg
ramdisk_off = kernel_off + al(ks)
if ks == 0 or rs == 0 or ramdisk_off + rs > len(b):
    raise SystemExit("ERROR: kernel/ramdisk sizes exceed input boot image")
ramdisk = b[ramdisk_off:ramdisk_off + rs]

module_dirs = glob.glob(os.path.join(art, "lib", "modules", "*"))
if len(module_dirs) != 1 or not os.path.isdir(module_dirs[0]):
    raise SystemExit("ERROR: expected exactly one kernel release directory under lib/modules")
mdir = module_dirs[0]
module_files = {f[:-3].replace("-", "_"): f for f in os.listdir(mdir) if f.endswith(".ko")}
deps = {}
with open(os.path.join(mdir, "modules.dep"), "r") as f:
    for line in f:
        m, d = line.split(":", 1)
        deps[os.path.basename(m)] = [os.path.basename(x) for x in d.split()]

# Translate Agate recovery module names to the Ares implementations.
swap = {
    "panel-k11t-42-02-0a-dsc-cmd.ko": ["panel-k10-42-02-0a-dsc-cmd.ko"],
    "agate_charger.ko": ["ares_charger.ko"],
    "fts_touch_spi.ko": ["focaltech_ares.ko"],
}
want, missing = [], []
with open(lst, "r") as f:
    requested = f.read().split()
if not requested:
    raise SystemExit("ERROR: recovery module list is empty")
for name in requested:
    for candidate in swap.get(name, [name]):
        key = candidate[:-3].replace("-", "_") if candidate.endswith(".ko") else ""
        if key in module_files:
            want.append(module_files[key])
        else:
            missing.append(candidate)
if missing:
    raise SystemExit("ERROR: required modules are missing from this build: " + ", ".join(sorted(set(missing))))
if len(want) != len(set(want)):
    raise SystemExit("ERROR: recovery module list resolves to duplicate modules")

need = set()
visiting = set()
def add(module):
    if module in need:
        return
    if module in visiting:
        raise SystemExit("ERROR: dependency cycle detected at " + module)
    if module not in module_files.values():
        raise SystemExit("ERROR: dependency is absent from artifact: " + module)
    visiting.add(module)
    for dependency in deps.get(module, []):
        add(dependency)
    visiting.remove(module)
    need.add(module)

for module in want:
    add(module)

files = {m: open(os.path.join(mdir, m), "rb").read() for m in sorted(need)}
load_list = "".join(m + "\n" for m in want).encode()
files["modules.load"] = files["modules.load.recovery"] = load_list
files["modules.dep"] = "".join(
    "/lib/modules/%s:%s\n" % (m, "".join(" /lib/modules/" + d for d in deps.get(m, [])))
    for m in sorted(need)
).encode()
for extra in ("modules.alias", "modules.softdep", "modules.builtin", "modules.builtin.modinfo"):
    path = os.path.join(mdir, extra)
    if os.path.exists(path):
        with open(path, "rb") as f:
            files[extra] = f.read()

cpio = bytearray()
ino = [300000]
def entry(name, mode, data=b""):
    ino[0] += 1
    h = [ino[0], mode, 0, 0, 2 if mode & 0o040000 else 1, 0, len(data), 0, 0, 0, 0, len(name) + 1, 0]
    cpio.extend(b"070701" + "".join("%08X" % v for v in h).encode() + name.encode() + b"\0")
    cpio.extend(b"\0" * (-len(cpio) % 4))
    cpio.extend(data)
    cpio.extend(b"\0" * (-len(cpio) % 4))

entry("lib", 0o040755)
entry("lib/modules", 0o040755)
for name, data in files.items():
    entry("lib/modules/" + name, 0o100644, data)

with open(os.path.join(art, "boot", "Image"), "rb") as f:
    kernel = gzip.compress(f.read(), 9, mtime=0)
newrd = ramdisk + gzip.compress(bytes(cpio), 9, mtime=0)
with open(os.path.join(art, "boot", "mt6893.dtb"), "rb") as f:
    dtb = f.read()
if len(dtb) < 40 or struct.unpack_from(">I", dtb, 0)[0] != 0xD00DFEED:
    raise SystemExit("ERROR: invalid MT6893 DTB")

cmd = b[64:576].split(b"\0")[0] + b" android_arch_task_struct_size=512"
if len(cmd) >= 512:
    raise SystemExit("ERROR: boot command line exceeds header capacity")
h = bytearray(b[:pg])
struct.pack_into("<I", h, 8, len(kernel))
struct.pack_into("<I", h, 16, len(newrd))
struct.pack_into("<I", h, 1648, len(dtb))
h[64:576] = cmd.ljust(512, b"\0")
sha = hashlib.sha1()
for part in (kernel, newrd, b"", b"", dtb):
    sha.update(part)
    sha.update(struct.pack("<I", len(part)))
h[576:608] = sha.digest().ljust(32, b"\0")
img = bytes(h) + b"".join(p.ljust(al(len(p)), b"\0") for p in (kernel, newrd, dtb))
if len(img) > 134217728:
    raise SystemExit("ERROR: generated boot image exceeds the existing 128 MiB safety ceiling")
with open(os.path.join(out, "boot-test.img"), "wb") as f:
    f.write(img)

with open(os.path.join(art, "boot", "ares.dtbo"), "rb") as f:
    overlay = bytearray(f.read())
if len(overlay) < 40 or struct.unpack_from(">I", overlay, 0)[0] != 0xD00DFEED:
    raise SystemExit("ERROR: invalid Ares DT overlay")
overlay_size = struct.unpack_from(">I", overlay, 4)[0]
if overlay_size < 40 or overlay_size > len(overlay):
    raise SystemExit("ERROR: invalid Ares DT overlay totalsize: %d" % overlay_size)
overlay = overlay[:overlay_size]
# AOSP's mkdtimg documentation requires DTB/DTBO blobs to be 4-byte
# aligned before they are appended to a DT table image.
if len(overlay) % 4:
    overlay.extend(b"\0" * (-len(overlay) % 4))
    struct.pack_into(">I", overlay, 4, len(overlay))
dtbo_total = 64 + len(overlay)
dtbo = struct.pack(">8I", 0xD7B7AB1E, dtbo_total, 32, 32, 1, 32, pg, 0)
dtbo += struct.pack(">8I", len(overlay), 64, 0, 0, 0, 0, 0, 0) + overlay
if len(dtbo) != dtbo_total or struct.unpack_from(">I", dtbo, 68)[0] != len(overlay):
    raise SystemExit("ERROR: generated DTBO table size validation failed")
with open(os.path.join(out, "dtbo-test.img"), "wb") as f:
    f.write(dtbo)

print("boot_bytes=%d modules_in_ramdisk=%d modules_in_load_list=%d missing=0" % (len(img), len(need), len(want)))
