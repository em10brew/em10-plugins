# `make` builds every plugin into build/; copy build/*.EMP to C:\PLUGINS\ on
# the card. A folder with a plugin.toml is a plugin: name/ becomes
# build/NAME.EMP. `make new NAME=foo` starts one.
# sdk/ is vendored from em10-loader: keep the two in sync.
# Needs the mn10300-elf toolchain (github.com/em10brew/em10-toolchain), python3
# and Pillow.
TOOLCHAIN ?= mn10300-elf-
X = $(TOOLCHAIN)
CC = $(X)gcc
CFLAGS = -O2 -mno-am33 -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns \
	-fno-pic -fno-common -Wall -Wextra -Wno-unused-parameter
B = build
NAMES = $(filter-out template,$(patsubst %/plugin.toml,%,$(wildcard */plugin.toml)))
upper = $(shell echo $(1) | tr a-z A-Z)
PLUGINS = $(foreach n,$(NAMES),$(B)/$(call upper,$(n)).EMP)

all: $(PLUGINS)

.PHONY: all new logos
# an ELF that fails isacheck must not satisfy the next make
.DELETE_ON_ERROR:
.SECONDARY:
.SECONDEXPANSION:

$(B):
	mkdir -p $@

$(B)/%.elf: $$(wildcard $$*/*.c) $$(wildcard $$*/*.h) sdk/em10.h sdk/plugin.ld | $(B)
	$(CC) $(CFLAGS) -nostdlib -T sdk/plugin.ld -Wl,-q -o $@ $(filter %.c,$^) -lgcc
	TOOLCHAIN=$(X) sh sdk/isacheck.sh $@

define plugin
$(B)/$(call upper,$(1)).EMP: $(B)/$(1).elf $(1)/plugin.toml $(wildcard $(1)/logo.*) sdk/emp.py
	python3 sdk/emp.py $$< $(1)/plugin.toml $$@
endef
$(foreach n,$(NAMES),$(eval $(call plugin,$(n))))

new:
	@sh sdk/new.sh $(NAME)

# logo.png is what gets packed; this redraws each one from logo.svg (needs resvg)
logos:
	for f in */logo.svg; do resvg -w 240 -h 240 $$f $${f%.svg}.png; done
