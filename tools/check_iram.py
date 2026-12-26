#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
"""Lists what this library's IRAM code takes from flash, code or constants. Interrupts go on while the flash is written
(a pairing being saved), and one that reads flash then ends in "Cache error". A `static const` inside an IRAM function
is such a constant unless it says DRAM_ATTR.

    tools/check_iram.py build/app.elf esp32c3|esp32s3|esp32c6      (exit 1 if there is any; needs the chip's objdump)
"""
import bisect
import re
import subprocess
import sys

FLASH = {"esp32c3": ((0x3C000000, 0x3C800000), (0x42000000, 0x42800000)),
         "esp32s3": ((0x3C000000, 0x3E000000), (0x42000000, 0x44000000)),
         "esp32c6": ((0x42000000, 0x43000000),)}
# These run in a task or after a panic, and may read flash. HOT: BR_HOT in br_fast.h, in RAM for speed only.
HOT = ("br_i_prepare_next_acl_tx", "br_i_e0_cipher", "queue_pair", "br_i_pick_clk", "br_i_process_acl_ack",
       "pair_built_in_time", "build_tx", "pack_c6_tx_request", "br_crc16_compute", "bitstream_append_stream",
       "bitstream_append_bytes", "br_air_build_packet_tx", "br_hec_compute", "br_air_extract_rx", "short_answer",
       "br_crypto_e0_xor", "br_hop_connection_79", "br_hop_perm5")
TASK = {"esp32c6": HOT + ("br_c6_recycle_cb", "__wrap_esp_panic_handler"), "esp32c3": HOT, "esp32s3": HOT}


def main():
    if len(sys.argv) != 3 or sys.argv[2] not in FLASH:
        sys.exit(__doc__)
    elf, chip = sys.argv[1:]
    prefix = "xtensa-esp32s3-elf-" if chip == "esp32s3" else "riscv32-esp-elf-"

    def run(tool, *args):
        return subprocess.run([prefix + tool, *args, elf], capture_output=True, text=True, check=True).stdout

    symbols = sorted((int(a, 16), n) for a, n in re.findall(r"^([0-9a-f]{8}) [tTrRdD] (\S+)$", run("nm"), re.M))
    starts = [a for a, _ in symbols]
    function, source, high, found, ours = "", "", {}, {}, set()
    for line in run("objdump", "-d", "-l", "--no-show-raw-insn", "-j", ".iram0.text").split("\n"):
        head = re.match(r"[0-9a-f]{8} <(.+)>:$", line)
        where = re.match(r"(/\S+):(\d+)", line)
        if head:
            function, source, high = head.group(1), "", {}
        elif where:
            source = where.group(0).split("softbr_a2dp/", 1)[1] if "softbr_a2dp/" in where.group(1) else ""
        elif source:
            ours.add(function)
            text = line.split(":", 1)[-1]
            seen = [int(x, 16) for x in re.findall(r"\b(?:0x)?([0-9a-f]{8})\b", text)]
            lui = re.search(r"\blui\s+(\w+),0x([0-9a-f]+)", text)
            low = re.search(r"\b(?:addi|l[bhw]u?|s[bhw])\s+\w+,(?:(\w+),(-?\d+)$|(-?\d+)\((\w+)\))", text)
            if lui:
                high[lui.group(1)] = int(lui.group(2), 16) << 12
            if low and (low.group(1) or low.group(4)) in high:
                seen.append((high[low.group(1) or low.group(4)] + int(low.group(2) or low.group(3))) & 0xFFFFFFFF)
            for a in seen:
                if any(lo <= a < hi for lo, hi in FLASH[chip]) and function not in TASK[chip]:
                    name = symbols[max(bisect.bisect_right(starts, a) - 1, 0)][1]
                    if "__func__" not in name and "assert" not in name: # printed once it has gone wrong
                        found.setdefault((function, name), source)
    for (f, name), src in sorted(found.items()):
        print(f"{src}: {f} takes {name} from flash")
    print(f"IRAM: {len(ours)} functions, {len(found)} flash references")
    sys.exit(1 if found or not ours else 0)


main()
