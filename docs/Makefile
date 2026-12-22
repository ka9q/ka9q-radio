# Copyright 2026, Phil Karn, KA9Q

prefix	?= /usr/local
mandir  ?= $(prefix)/share/man

PAGES1 = aprs.1 control.1 cwd.1 fft-gen.1 jt-decoded.1 metadump.1 monitor.1 opussend.1 \
	pcmsend.1 pcmrecord.1 ctcss.1 powers.1 tune.1 wd-record.1
PAGES8 = radiod.8 aprsfeed.8 packetd.8 p25d.8

.PHONY: clean all install uninstall purge previews

all:	previews

clean:
	rm -f PREVIEW.txt PREVIEW.html

PAGES = $(PAGES1) $(PAGES8)

previews: PREVIEW.txt PREVIEW.html

PREVIEW.txt: $(PAGES) Makefile
	mandoc -Tutf8 $(PAGES) | col -b > $@

PREVIEW.html: $(PAGES) Makefile
	{ \
	  printf '%s\n' '<!doctype html><html><head><meta charset="utf-8">' \
	    '<title>ka9q-radio manual pages</title>' \
	    '</head><body>'; \
	  mandoc -Thtml -O fragment $(PAGES); \
	  printf '%s\n' '</body></html>'; \
	} > $@

install:
	install -d -m 0755 $(DESTDIR)$(mandir) $(DESTDIR)$(mandir)/man1 $(DESTDIR)$(mandir)/man8
	install -m 0644 $(PAGES1) $(DESTDIR)$(mandir)/man1
	install -m 0644 $(PAGES8) $(DESTDIR)$(mandir)/man8

uninstall:
	rm -f $(addprefix $(DESTDIR)$(mandir)/man1/,$(PAGES1))
	rm -f $(addprefix $(DESTDIR)$(mandir)/man8/,$(PAGES8))

purge:
	@test "$(CONFIRMED)" = "1" || { echo "Refusing to run purge directly. Use top-level make purge."; exit 1; }
	if [ -d "$(DESTDIR)$(mandir)/man1" ]; then \
		cd $(DESTDIR)$(mandir)/man1 && rm -f $(PAGES1); \
	fi
	if [ -d "$(DESTDIR)$(mandir)/man8" ]; then \
		cd $(DESTDIR)$(mandir)/man8 && rm -f $(PAGES8); \
	fi
