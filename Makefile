# sfile — super file: detailed file header decoding
CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11
PREFIX  ?= /usr/local

SRC     = src/sfile.c src/geotag.c
BIN     = sfile
GEN     = tools/gen_formats.py
TABLE   = src/formats.h src/formats.json

SCAR_SRC = src/scar.c
SCAR_BIN = scar

all: $(BIN) $(SCAR_BIN)

$(BIN): $(SRC) src/formats.h
	$(CC) $(CFLAGS) -o $@ $(SRC)

# scar — file carver built on sfile's format table (src/scar.c).
# Links zlib: gzip members are sized by inflating the stream.
# (The file target below also answers `make scar`.)
$(SCAR_BIN): $(SCAR_SRC) src/formats.h src/footers.h
	$(CC) $(CFLAGS) -o $@ $(SCAR_SRC) -lz

# stag / sgeo -- geotag tools. They do NOT link against sfile: they run
# the sfile binary and parse its "Geotagging:" section through the
# client seam in src/geotag_client.c (see docs/geotag-contract.md).
stag: src/stag.c src/geotag_client.c src/geotag_client.h
	$(CC) $(CFLAGS) -o $@ src/stag.c src/geotag_client.c -lm

sgeo: src/sgeo.c src/geotag_client.c src/geotag_client.h
	$(CC) $(CFLAGS) -o $@ src/sgeo.c src/geotag_client.c -lpng -lcurl -lm

# Regenerate the format table from the collected reference code.
# (Requires tools/all_formats.cpp; overrides live in tools/overrides.json.)
table: $(GEN) tools/all_formats.cpp
	python3 $(GEN) tools/all_formats.cpp src/formats.json src/formats.h

test: $(BIN)
	./tests/run_tests.sh

test-scar: $(SCAR_BIN)
	python3 tests/test_scar.py

install: $(BIN) $(SCAR_BIN)
	mkdir -p $(PREFIX)/bin
	cp $(BIN) $(PREFIX)/bin/
	cp $(SCAR_BIN) $(PREFIX)/bin/
	chmod 755 $(PREFIX)/bin/$(BIN) $(PREFIX)/bin/$(SCAR_BIN)

clean:
	rm -f $(BIN) $(SCAR_BIN) stag sgeo *.o

.PHONY: all table test test-scar install clean
