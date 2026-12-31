# SPDX-License-Identifier: GPL-3.0-or-later
# EglantinePS5: the launch helper of the home screen tiles (launch_helper.c), built as a payload
# for the console's ELF loader like the self-update helper. The tile's own program (forwarder.c)
# is a native app and is built by tools/build-forwarder.sh, which also runs this.

ifdef PS5_PAYLOAD_SDK
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
include /opt/ps5-payload-sdk/toolchain/prospero.mk
endif

ROOT := ../..
OUTPUT ?= $(ROOT)/build/forwarder/forward-launch.elf
CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror
LDFLAGS := -Wl,--build-id=none
LDLIBS := -lSceSystemService -lSceUserService

.PHONY: all clean

all: $(OUTPUT)

$(OUTPUT): launch_helper.c forward_request.h
	@mkdir -p -- $(@D)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ launch_helper.c $(LDLIBS)

clean:
	rm -f -- $(OUTPUT)
