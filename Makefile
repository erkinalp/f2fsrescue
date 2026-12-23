# f2fsrescue - build the rescue toolchain.
#
#   make            build bin/f2fsrescue bin/fsverdict bin/fsprobe
#   make test       run the regression suite (set RESCUE_IMAGE to a test image)
#   make install    install into $(PREFIX)/sbin (default /usr/local/sbin)
#   make clean

CC      ?= cc
CFLAGS  ?= -O2 -g -Wall
CPPFLAGS += -Iinclude

TOOLS   := f2fsrescue fsverdict fsprobe
BINDIR  := bin
PREFIX  ?= /usr/local

.PHONY: all test clean install

all: $(addprefix $(BINDIR)/,$(TOOLS))

$(BINDIR)/%: src/%.c include/f2fs_fs.h
	@mkdir -p $(BINDIR)
	$(CC) -std=gnu17 $(CPPFLAGS) $(CFLAGS) -o $@ $<

test: all
	BIN="$(CURDIR)/$(BINDIR)" RESCUE_IMAGE="$(RESCUE_IMAGE)" \
		RESCUE_LARGE_DIR_IMAGE="$(RESCUE_LARGE_DIR_IMAGE)" \
		./tests/rescue-tests.sh

install: all
	install -d "$(DESTDIR)$(PREFIX)/sbin"
	install -m 0755 $(addprefix $(BINDIR)/,$(TOOLS)) "$(DESTDIR)$(PREFIX)/sbin/"

clean:
	rm -rf $(BINDIR)
