# SPDX-License-Identifier: GPL-3.0-or-later
# EglantinePS5: the helper of the launcher's local web page (page_helper.c), built as a payload for
# the console's ELF loader like the self-update helper.

ifdef PS5_PAYLOAD_SDK
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
include /opt/ps5-payload-sdk/toolchain/prospero.mk
endif

ROOT := ../..
OUTPUT ?= $(ROOT)/build/page-helper/page-helper.elf
CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror
LDFLAGS := -Wl,--build-id=none

.PHONY: all clean

all: $(OUTPUT)

$(OUTPUT): page_helper.c page_protocol.h file_protocol.h file_writer.h
	@mkdir -p -- $(@D)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ page_helper.c

clean:
	rm -f -- $(OUTPUT)
