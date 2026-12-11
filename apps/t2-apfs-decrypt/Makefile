CC ?= cc
CFLAGS ?= -Wall -Wextra -O2
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin

t2-apfs-decrypt: t2-apfs-decrypt.c
	$(CC) $(CFLAGS) -o $@ $<

install: t2-apfs-decrypt
	install -Dm755 t2-apfs-decrypt $(DESTDIR)$(BINDIR)/t2-apfs-decrypt

clean:
	rm -f t2-apfs-decrypt

.PHONY: install clean
