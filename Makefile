# `make` builds every plugin into build/; copy build/*.EMP and
# build/LOAD.TXT to C:\PLUGINS\ on the card.
# sdk/ is vendored from em10-loader: keep the two in sync.
TOOLCHAIN ?= mn10300-elf-
X = $(TOOLCHAIN)
CC = $(X)gcc
CFLAGS = -O2 -mno-am33 -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns \
	-fno-pic -fno-common -Wall -Wextra -Wno-unused-parameter
B = build
PLUGINS = $(B)/FLAT.EMP $(B)/PARTCOL.EMP $(B)/HWCOL.EMP $(B)/HWKEY.EMP $(B)/RAWMONO.EMP \
	$(B)/FILMSIM.EMP $(B)/SYSDUMP.EMP $(B)/FOCUSBKT.EMP

all: $(PLUGINS) $(B)/LOAD.TXT

.PHONY: all
# an ELF that fails isacheck must not satisfy the next make
.DELETE_ON_ERROR:
.SECONDEXPANSION:

$(B):
	mkdir -p $@

$(B)/%.elf: $$(wildcard $$*/*.c) $$(wildcard $$*/*.h) sdk/em10.h sdk/plugin.ld | $(B)
	$(CC) $(CFLAGS) -nostdlib -T sdk/plugin.ld -Wl,-q -o $@ $(filter %.c,$^) -lgcc
	OBJDUMP=$(X)objdump sh sdk/isacheck.sh $@

$(B)/FLAT.EMP: $(B)/flat.elf
	python3 sdk/emp.py $< $@
$(B)/PARTCOL.EMP: $(B)/partcol.elf
	python3 sdk/emp.py $< $@
$(B)/HWCOL.EMP: $(B)/hwcol.elf
	python3 sdk/emp.py $< $@
$(B)/HWKEY.EMP: $(B)/hwkey.elf
	python3 sdk/emp.py $< $@
$(B)/RAWMONO.EMP: $(B)/rawmono.elf
	python3 sdk/emp.py $< $@
$(B)/FILMSIM.EMP: $(B)/filmsim.elf
	python3 sdk/emp.py $< $@
$(B)/SYSDUMP.EMP: $(B)/sysdump.elf
	python3 sdk/emp.py $< $@
# API 5 (focus_step, on_shot): an older loader refuses it instead of running it
$(B)/FOCUSBKT.EMP: $(B)/focusbkt.elf
	python3 sdk/emp.py $< $@ 5

$(B)/LOAD.TXT: Makefile | $(B)
	printf '# one plugin per line, loaded in this order (up to 6)\r\n# the four here all work on the plain loader build; FLAT needs the\r\n# picture-modes firmware patch, FOCUSBKT does not move the lens yet\r\nHWCOL.EMP\r\nRAWMONO.EMP\r\nFILMSIM.EMP\r\nSYSDUMP.EMP\r\n' > $@
