CC ?= cc
CFLAGS ?= -O2 -pipe
CPPFLAGS ?=
WARNINGS = -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -Werror

.PHONY: all clean check install uninstall

all: touchd

check: touchd
	./touchd --version
	./touchd --help >/dev/null
	./touchd --edge-width-mm 12 --version >/dev/null
	@if ./touchd --edge-width-mm 1 --help >/dev/null 2>&1; then \
		echo "check: rejected edge width 1 mm" >&2; exit 1; \
	fi
	@if ./touchd --edge-width-mm 31 --help >/dev/null 2>&1; then \
		echo "check: rejected edge width 31 mm" >&2; exit 1; \
	fi

touchd: src/touchd.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -std=c17 -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2 -o $@ $<

clean:
	rm -f touchd

install: touchd
	install -Dm755 touchd $(DESTDIR)/usr/local/bin/touchd
	install -Dm644 systemd/touchd.service $(DESTDIR)/etc/systemd/system/touchd.service
	install -Dm644 systemd/60-touchd-modules.conf $(DESTDIR)/etc/modules-load.d/60-touchd.conf
	install -Dm644 config/touchd.conf.example $(DESTDIR)/etc/touchd/touchd.conf.example
	install -Dm644 man/touchd.1 $(DESTDIR)/usr/local/share/man/man1/touchd.1

uninstall:
	rm -f $(DESTDIR)/usr/local/bin/touchd
	rm -f $(DESTDIR)/etc/systemd/system/touchd.service
	rm -f $(DESTDIR)/etc/modules-load.d/60-touchd.conf
	rm -f $(DESTDIR)/etc/touchd/touchd.conf.example
	rm -f $(DESTDIR)/usr/local/share/man/man1/touchd.1
