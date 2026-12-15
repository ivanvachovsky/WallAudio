#!/usr/bin/env python3
"""Packs the Bluetooth chip's firmware (bootloader, partition table, app) into one file for the
S3's "btfw" flash partition. The S3 stores it there and installs it on the Bluetooth chip when the
chip runs a different version.

Format (little-endian), 64-byte header then the three images back to back:
  char magic[4] = "ZBTF"; uint32 header_version = 1; char version[32];
  uint32 boot_len, ptab_len, app_len; uint32 crc32 (zlib) of the three images; uint8 reserved[8]
usage: make_bt_package.py <bt build dir> <out file>
"""
import struct, sys, zlib, os

build, out = sys.argv[1], sys.argv[2]
boot = open(os.path.join(build, 'bootloader', 'bootloader.bin'), 'rb').read()
ptab = open(os.path.join(build, 'partition_table', 'partition-table.bin'), 'rb').read()
app_name = [f for f in os.listdir(build) if f.endswith('.bin') and not f.startswith('ota_data')][0]
app = open(os.path.join(build, app_name), 'rb').read()
# the version lives in esp_app_desc_t: 32 bytes into the app image, magic 0xABCD5432, version at +16
magic, = struct.unpack_from('<I', app, 32)
assert magic == 0xABCD5432, 'app description not found'
version = app[48:80].split(b'\0')[0]
payload = boot + ptab + app
hdr = struct.pack('<4sI32sIIII8s', b'ZBTF', 1, version, len(boot), len(ptab), len(app), zlib.crc32(payload) & 0xffffffff, b'\0' * 8)
assert len(hdr) == 64
open(out, 'wb').write(hdr + payload)
print(f'{out}: Bluetooth firmware {version.decode()}, {len(hdr) + len(payload)} bytes')
