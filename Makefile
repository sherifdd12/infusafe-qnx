# InfuSafe: build for QNX 8.0 (x86_64 QEMU target by default).
#   source ~/qnx800/qnxsdp-env.sh && make
#   make ARCH=aarch64le   (Raspberry Pi 4 / other ARM targets)
ARCH ?= x86_64
CC    = qcc -Vgcc_nto$(ARCH)
CFLAGS = -Wall -Wextra -Wno-unused-parameter -O2 -Iinclude -Ibuild
OUT   = build/$(ARCH)
BINS  = guardian pumpd sensord safetyd dashd loadgen

all: $(addprefix $(OUT)/,$(BINS))

build/index_html.h: www/index.html tools/embed.py
	@mkdir -p build
	python3 tools/embed.py $< $@

$(OUT)/common.o: src/common.c include/*.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/dashd: src/dashd.c build/index_html.h $(OUT)/common.o
	$(CC) $(CFLAGS) $< $(OUT)/common.o -o $@ -lsocket

$(OUT)/%: src/%.c $(OUT)/common.o include/*.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $< $(OUT)/common.o -o $@

clean:
	rm -rf build

.PHONY: all clean
