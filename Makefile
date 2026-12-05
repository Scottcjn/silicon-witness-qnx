# Build silicon-witness for QNX 8.0 targets.
# Needs the QNX SDP environment first:  source ~/qnx800/qnxsdp-env.sh
#
#   silicon-witness-<arch>   command-line tool: prints one JSON report
#   witnessd-<arch>          resource manager: serves /dev/silicon-witness
CFLAGS  ?= -O2 -g -Wall -Wextra
LDLIBS  := -lm -lsocket
CORE    := src/witness.c src/witness.h
ARCHES  := x86_64 aarch64
QCC_x86_64  := -Vgcc_ntox86_64
QCC_aarch64 := -Vgcc_ntoaarch64le

all: $(foreach a,$(ARCHES),build/silicon-witness-$(a) build/witnessd-$(a)) build/seekprobe-x86_64

build/silicon-witness-%: $(CORE) | build
	qcc $(QCC_$*) $(CFLAGS) -o $@ src/witness.c $(LDLIBS)

build/witnessd-%: src/witnessd.c $(CORE) | build
	qcc $(QCC_$*) $(CFLAGS) -DWITNESS_NO_MAIN -o $@ src/witnessd.c src/witness.c $(LDLIBS)

build/seekprobe-%: tests/seekprobe.c | build
	qcc $(QCC_$*) $(CFLAGS) -o $@ $<

build:
	mkdir -p build

clean:
	rm -rf build

.PHONY: all clean
