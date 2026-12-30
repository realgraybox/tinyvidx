CC      = gcc
comma  := ,
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share
MANDIR ?= $(DATADIR)/man
ICON_SIZES = 16 22 24 32 48 64 128 256
APPID   = io.github.realgraybox.tinyvidx

TARGET  = tinyvidx
SRCS    = tinyvidx.c
OBJS    = $(SRCS:.c=.o)

# Keep the previous behaviour: i386 toolchains link statically unless told otherwise.
TARGET_MACHINE := $(shell $(CC) -dumpmachine)
ifneq ($(findstring i386,$(TARGET_MACHINE)),)
    STATIC ?= 1
endif

CFLAGS  ?= -Os
CFLAGS  += -Wall -Wextra -Wshadow -Wformat=2 -std=gnu99 \
           -ffunction-sections -fdata-sections
CPPFLAGS += -I. -Ixbmfont
LDFLAGS += -Wl,--gc-sections,--sort-common,-s

# Smaller where the compiler and linker know these (about 15 KB of 93):
# no unwind tables, no position-independent code, no padding between segments.
# SMALL=0 leaves them out.
SMALL ?= 1
try = $(shell echo 'int main(void){return 0;}' | $(CC) $(1) -x c - -o /dev/null >/dev/null 2>&1 && echo "$(1)")
ifeq ($(SMALL),1)
    CFLAGS  += $(call try,-fno-asynchronous-unwind-tables) $(call try,-fno-stack-protector)
    CFLAGS  += $(call try,-fno-pie -no-pie)
    LDFLAGS += $(call try,-no-pie) $(call try,-Wl$(comma)-z$(comma)noseparate-code)
    LDFLAGS += $(call try,-Wl$(comma)--build-id=none) $(call try,-Wl$(comma)--hash-style=gnu)
endif
LDLIBS  ?= -lX11

ifeq ($(STATIC),1)
    LDFLAGS += -static
endif

# make ALL_FONTS=1: font = 7x14, 9x15 or 10x20 in the rc file too.
ifeq ($(ALL_FONTS),1)
    CPPFLAGS += -DXP_ALL_FONTS
endif

.PHONY: all clean install install-bin uninstall rc icons dist

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

tinyvidx.o: tinyvidx.c $(wildcard xfileselect/*.[ch] xbmfont/*.h xbmfont/fonts/*.h)

# an rc file with every setting at its default, to edit
rc: $(TARGET)
	./$(TARGET) -c /dev/null -d > tinyvidxrc.example

# make install: the program, its menu entry (desktop file), icons, man page,
# AppStream data and documentation, by install.sh (which a release archive
# has too). make install-bin: the program only.
install: $(TARGET)
	DESTDIR="$(DESTDIR)" PREFIX="$(PREFIX)" BINDIR="$(BINDIR)" DATADIR="$(DATADIR)" \
		MANDIR="$(MANDIR)" sh ./install.sh

install-bin: $(TARGET)
	install -d $(DESTDIR)$(BINDIR)
	install -m 755 $(TARGET) $(DESTDIR)$(BINDIR)/

uninstall:
	DESTDIR="$(DESTDIR)" PREFIX="$(PREFIX)" BINDIR="$(BINDIR)" DATADIR="$(DATADIR)" \
		MANDIR="$(MANDIR)" sh ./install.sh -u

# make dist VERSION=1.0.0 PLATFORM=i386-linux-uclibc-static
#   release archive tinyvidx-VERSION-PLATFORM.tar.gz (+ .sha256): the
#   program as built, install.sh, the desktop files, icons, man page,
#   README, LICENSE, the example rc file (and THIRD-PARTY-NOTICES, if there)
DIST = tinyvidx-$(VERSION)-$(PLATFORM)

dist: $(TARGET)
	@test -n "$(VERSION)" && test -n "$(PLATFORM)" || \
		{ echo "usage: make dist VERSION=1.0.0 PLATFORM=i386-linux-uclibc-static"; exit 1; }
	@grep -q 'XP_VERSION "$(VERSION)"' tinyvidx.c || \
		{ echo "VERSION $(VERSION) is not XP_VERSION in tinyvidx.c"; exit 1; }
	rm -rf $(DIST) $(DIST).tar.gz
	mkdir -p $(DIST)/desktop/icons
	cp $(TARGET) install.sh tinyvidx.1 README.md LICENSE $(wildcard THIRD-PARTY-NOTICES) tinyvidxrc.example $(DIST)/
	cp desktop/tinyvidx.desktop desktop/tinyvidx.svg desktop/$(APPID).metainfo.xml $(DIST)/desktop/
	cp desktop/icons/*.png $(DIST)/desktop/icons/
	chmod 755 $(DIST)/$(TARGET) $(DIST)/install.sh
	tar -cf - $(DIST) | gzip -9 > $(DIST).tar.gz
	sha256sum $(DIST).tar.gz > $(DIST).tar.gz.sha256
	rm -rf $(DIST)
	@echo "$(DIST).tar.gz"

# the PNG icons from desktop/tinyvidx.svg (needs rsvg-convert)
icons:
	for s in $(ICON_SIZES); do \
		rsvg-convert -w $$s -h $$s desktop/tinyvidx.svg -o desktop/icons/tinyvidx-$$s.png || exit 1; \
	done

clean:
	rm -f $(TARGET) $(OBJS)
	rm -rf tinyvidx-*-*/
