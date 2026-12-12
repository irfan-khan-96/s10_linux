#!/usr/bin/env python3
# Make a boot.img for the phone as it is installed now: every image build gives the partitions
# new filesystem UUIDs and the initramfs finds root only by the UUID on the kernel command line
# (no fallback to the pmOS_root label). Replaces pmos_boot_uuid/pmos_root_uuid in the boot.img
# header and optionally adds the debug shell.
# Usage: bootimg-for-phone.py <in boot.img> <out boot.img> <boot uuid> <root uuid> [--debug]
import sys
src, dst, boot_uuid, root_uuid = sys.argv[1:5]
debug = "--debug" in sys.argv[5:]
d = bytearray(open(src, "rb").read())
assert d[:8] == b"ANDROID!", "not an Android boot image"
parts = bytes(d[64:576]).rstrip(b"\0").decode().split()
out = []
for p in parts:
    if p.startswith("pmos_boot_uuid="):
        p = "pmos_boot_uuid=" + boot_uuid
    elif p.startswith("pmos_root_uuid="):
        p = "pmos_root_uuid=" + root_uuid
    elif debug and p in ("quiet", "splash"):
        continue
    out.append(p)
if debug:
    out += ["pmos.debug-shell", "console=ttyGS0,115200", "console=tty0"]
cmd = " ".join(dict.fromkeys(out)).encode()
assert len(cmd) < 512, len(cmd)
d[64:576] = cmd.ljust(512, b"\0")
open(dst, "wb").write(d)
print("cmdline:", cmd.decode())
