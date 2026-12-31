# SPDX-License-Identifier: GPL-3.0-or-later
# EglantinePS5: the sensor helper (sensor_helper.c), built as a payload for the console's ELF loader
# like the page helper. libkernel_sys has the calls an app is refused.

ifdef PS5_PAYLOAD_SDK
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
include /opt/ps5-payload-sdk/toolchain/prospero.mk
endif

ROOT := ../..
OUTPUT ?= $(ROOT)/build/sensor-helper/sensor-helper.elf
CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror
LDFLAGS := -Wl,--build-id=none

.PHONY: all clean

all: $(OUTPUT)

$(OUTPUT): sensor_helper.c sensor_protocol.h
	@mkdir -p -- $(@D)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ sensor_helper.c -lkernel_sys

clean:
	rm -f -- $(OUTPUT)
