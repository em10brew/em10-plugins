#!/bin/sh
# isacheck.sh FILE.elf — fail if FILE holds an instruction the camera's
# MN103S core lacks: anything that disassembles differently as plain MN10300
# than as AM33-2 (extended registers, post-increment, LIW pairs, FPU).
# em10emu models AM33-2 and would run those without complaint.
# OBJDUMP names the disassembler, mn10300-elf-objdump on PATH if unset;
# the two listings stay beside FILE as .mn10300.dis and .am33.dis.
set -eu
od=${OBJDUMP:-mn10300-elf-objdump}
"$od" -d -m mn10300 "$1" > "$1.mn10300.dis"
"$od" -d -m am33-2 "$1" > "$1.am33.dis"
cmp -s "$1.mn10300.dis" "$1.am33.dis" && exit 0
echo "$1: AM33-only instructions:" >&2
diff "$1.mn10300.dis" "$1.am33.dis" | grep '^>' | head -20 >&2
exit 1
