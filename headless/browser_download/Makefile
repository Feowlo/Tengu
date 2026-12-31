# SPDX-License-Identifier: GPL-3.0-or-later
# EglantinePS5: the browser helper of a download (helper.c), built as a payload for the console's ELF
# loader like the launcher's page helper.

ifdef PS5_PAYLOAD_SDK
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
include /opt/ps5-payload-sdk/toolchain/prospero.mk
endif

ROOT := ../..
OUTPUT ?= $(ROOT)/build/browser-helper/browser-helper.elf
CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror
LDFLAGS := -Wl,--build-id=none
LDLIBS := -lSceSystemService -lSceUserService

.PHONY: all clean

all: $(OUTPUT)

$(OUTPUT): helper.c watch_ps5.c watch.h link.h protocol.h browser_metadata.h
	@mkdir -p -- $(@D)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ helper.c watch_ps5.c $(LDLIBS)

clean:
	rm -f -- $(OUTPUT)
