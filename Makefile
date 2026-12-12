# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors
#
# make [O=DIR] [CC=CC] [CFLAGS=FLAGS] [LDFLAGS=FLAGS]
# make install DESTDIR=DIR [O=DIR]

O ?= build
override O := $(abspath $(O))
CC ?= cc
CFLAGS ?= -Os
LDFLAGS ?=
DYLIB := $(O)/libudev.1.dylib

all: $(DYLIB)

$(O)/libudev.o: libudev.c libudev.h
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -std=gnu11 -Wall -Wextra -Werror -fvisibility=hidden -I. -c libudev.c -o $@

$(DYLIB): $(O)/libudev.o
	$(CC) $(LDFLAGS) -dynamiclib -install_name /usr/lib/libudev.1.dylib \
		-compatibility_version 1 -current_version 1.7.2 $< -o $@

install: all
	install -d $(DESTDIR)/usr/lib/pkgconfig $(DESTDIR)/usr/include
	install -m 755 $(DYLIB) $(DESTDIR)/usr/lib/
	ln -sf libudev.1.dylib $(DESTDIR)/usr/lib/libudev.dylib
	install -m 644 libudev.h $(DESTDIR)/usr/include/
	install -m 644 libudev.pc $(DESTDIR)/usr/lib/pkgconfig/

clean:
	rm -rf $(O)

.PHONY: all install clean
