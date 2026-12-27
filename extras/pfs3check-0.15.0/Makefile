CC ?= cc
CPPFLAGS ?=
CFLAGS ?= -O2 -g
WARNINGS = -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wformat=2
PREFIX ?= /usr
DESTDIR ?=

.PHONY: all clean test fuzz ubsan install

all: build/pfs3check

build/pfs3check: src/pfs3check.c
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -std=c11 $< -o $@

test: build/pfs3check
	python3 tests/test_checker.py

fuzz: build/pfs3check
	python3 tests/fuzz_smoke.py

ubsan: build/pfs3check
	mkdir -p build
	$(CC) $(CPPFLAGS) -O1 -g $(WARNINGS) -Werror -std=c11 \
		-fsanitize=undefined -fno-omit-frame-pointer \
		src/pfs3check.c -o build/pfs3check-ubsan
	cp build/pfs3check build/pfs3check-release
	cp build/pfs3check-ubsan build/pfs3check
	UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 python3 tests/test_checker.py
	mv build/pfs3check-release build/pfs3check

install: build/pfs3check
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 0755 build/pfs3check "$(DESTDIR)$(PREFIX)/bin/pfs3check"
	install -d "$(DESTDIR)$(PREFIX)/share/man/man8"
	install -m 0644 docs/pfs3check.8 "$(DESTDIR)$(PREFIX)/share/man/man8/pfs3check.8"
	install -d "$(DESTDIR)$(PREFIX)/share/doc/pfs3check"
	install -m 0644 README.md CHECKER-DESIGN.md CHANGELOG.md NOTICE \
		"$(DESTDIR)$(PREFIX)/share/doc/pfs3check/"

clean:
	rm -f build/pfs3check build/pfs3check-ubsan build/pfs3check-release
