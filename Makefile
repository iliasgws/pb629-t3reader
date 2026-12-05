# T3 Code reader client for the PocketBook Verse (PB629).
#
# Same ARM soft-float ABI and SDK as the main test app. Override
# SDK=/path/to/SDK-B288-6.10 to use another copy.

SDK ?= $(HOME)/pocketbook-dev/SDK-B288-6.10
SYSROOT := $(SDK)/usr/arm-obreey-linux-gnueabi/sysroot
CROSS := $(SDK)/usr/bin/arm-obreey-linux-gnueabi-
CC := $(CROSS)clang
STRIP := $(CROSS)strip

APP := t3reader
OUT := apps/$(APP).app
SRC := main.c
OBJ := build/main.o
CFLAGS := -O2 -g -Wall -Wextra -Wno-unused-parameter \
	-std=gnu11 -fsigned-char -fno-strict-aliasing \
	-march=armv7-a -mtune=cortex-a7 -mfpu=neon -mfloat-abi=softfp \
	-D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -DPB_SDK_VERSION=610 \
	-I$(SYSROOT)/usr/local/include -I$(SYSROOT)/usr/include -I.

LDFLAGS := -Wl,-rpath-link,$(SYSROOT)/usr/local/lib \
	-Wl,-rpath-link,$(SYSROOT)/usr/lib \
	-L$(SYSROOT)/usr/local/lib -L$(SYSROOT)/usr/lib
LIBS := -linkview -lcurl -lpthread -lm

.PHONY: all clean strip check

all: $(OUT)

$(OUT): $(OBJ)
	@mkdir -p apps
	$(CC) -o $@ $(OBJ) $(LDFLAGS) $(LIBS)
	@echo "built $@"

$(OBJ): $(SRC) | build
	$(CC) $(CFLAGS) -c $(SRC) -o $@

build:
	@mkdir -p build

strip: $(OUT)
	$(STRIP) --strip-all $(OUT)

check: $(OUT)
	@file $(OUT)
	@$(CROSS)readelf -A $(OUT) | grep -E 'Tag_CPU_arch:|Tag_ABI_VFP_args' || true
	@$(CROSS)readelf -d $(OUT) | grep NEEDED

clean:
	rm -rf build apps
