CC ?= cc
AR ?= ar
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
CPPFLAGS += -D_FILE_OFFSET_BITS=64 -Isrc
WARNINGS = -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wformat=2
FUSE_CFLAGS ?= $(shell $(PKG_CONFIG) fuse3 --cflags 2>/dev/null)
FUSE_LIBS ?= $(shell $(PKG_CONFIG) fuse3 --libs 2>/dev/null)
OBJDIR = .obj
LIB_OBJS = $(OBJDIR)/pfs3.o $(OBJDIR)/pfs3_write.o $(OBJDIR)/pfs3_transaction.o
LIB_VERSION = 0.20.0
LIB_SONAME = libpfs3.so.1
LIB_SHARED = libpfs3.so.$(LIB_VERSION)

.PHONY: all core clean test test-core safety-test sanitize install-runtime

all: core fusepfs3

core: libpfs3.a libpfs3.so pfs3tool pfs3rw pfs3stress pfs3probe pfs3compat pfs3fulltest pfs3nearfull pfs3beta pfs3featuretest pfs3realdirtest pfs3compare pfs3qualcase

$(OBJDIR):
	mkdir -p $(OBJDIR)

$(OBJDIR)/pfs3.o: src/pfs3.c src/pfs3.h src/pfs3_internal.h | $(OBJDIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -fPIC -c $< -o $@

$(OBJDIR)/pfs3_write.o: src/pfs3_write.c src/pfs3.h src/pfs3_internal.h | $(OBJDIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -fPIC -c $< -o $@

$(OBJDIR)/pfs3_transaction.o: src/pfs3_transaction.c src/pfs3.h src/pfs3_internal.h | $(OBJDIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -fPIC -c $< -o $@

libpfs3.a: $(LIB_OBJS)
	$(AR) rcs $@ $^

$(LIB_SHARED): $(LIB_OBJS)
	$(CC) $(CFLAGS) -shared -Wl,-soname,$(LIB_SONAME) -o $@ $^

$(LIB_SONAME): $(LIB_SHARED)
	ln -sfn $(LIB_SHARED) $(LIB_SONAME)

libpfs3.so: $(LIB_SONAME)
	ln -sfn $(LIB_SONAME) libpfs3.so

pfs3tool: src/main.c src/pfs3.h libpfs3.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) src/main.c libpfs3.a -o $@

pfs3rw: src/rwtool.c src/pfs3.h libpfs3.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) src/rwtool.c libpfs3.a -o $@

fusepfs3: src/fusepfs3.c src/pfs3.h libpfs3.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) $(FUSE_CFLAGS) src/fusepfs3.c libpfs3.a -pthread $(FUSE_LIBS) -o $@

pfs3probe: src/probe.c libpfs3.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) src/probe.c libpfs3.a -o $@

pfs3compat: src/compat.c src/pfs3.h libpfs3.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) src/compat.c libpfs3.a -o $@

pfs3fulltest: src/fulltest.c src/compat.c src/pfs3.h libpfs3.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) src/fulltest.c libpfs3.a -o $@

pfs3nearfull: src/nearfull.c src/fulltest.c src/compat.c src/pfs3.h libpfs3.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) src/nearfull.c libpfs3.a -o $@

pfs3beta: src/beta.c src/fulltest.c src/compat.c src/pfs3.h libpfs3.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) src/beta.c libpfs3.a -o $@

pfs3featuretest: src/featuretest.c src/pfs3.h libpfs3.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) src/featuretest.c libpfs3.a -o $@

pfs3realdirtest: src/realdirtest.c src/pfs3.h libpfs3.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) src/realdirtest.c libpfs3.a -o $@

pfs3compare: src/compare.c src/pfs3.h libpfs3.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) src/compare.c libpfs3.a -o $@

pfs3qualcase: src/qualcase.c src/pfs3.h libpfs3.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) src/qualcase.c libpfs3.a -o $@

pfs3stress: src/stress.c src/pfs3.h libpfs3.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) src/stress.c libpfs3.a -o $@

tests/link-smoke: tests/link_smoke.c src/pfs3.h libpfs3.so
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) tests/link_smoke.c -L. -lpfs3 -Wl,-rpath,'$$ORIGIN/..' -o $@

.NOTPARALLEL: test
test: all test-core safety-test large-test

test-core: core tests/link-smoke
	LD_LIBRARY_PATH=. ./tests/link-smoke
	python3 tests/make_test_image.py tests/test-pfs3.img
	./pfs3tool info tests/test-pfs3.img --raw
	./pfs3tool partitions tests/test-pfs3-rdb.hdf
	./pfs3tool info tests/test-pfs3-rdb.hdf --partition 1
	./pfs3tool ls tests/test-pfs3.img / --raw
	./pfs3tool tree tests/test-pfs3.img / --raw
	rm -f tests/extracted-readme.txt
	./pfs3tool extract tests/test-pfs3.img README.TXT tests/extracted-readme.txt --raw
	cmp tests/extracted-readme.txt tests/expected-readme.txt
	rm -f tests/test-pfs3-probe.img
	./pfs3probe tests/test-pfs3.img tests/test-pfs3-probe.img LIBPFS3.TEST --raw
	./pfs3tool ls tests/test-pfs3-probe.img / --raw | grep LIBPFS3.TEST
	cp tests/test-pfs3.img tests/test-pfs3-compat.img
	./pfs3compat tests/test-pfs3-compat.img --raw
	./pfs3tool verify tests/test-pfs3-compat.img --raw
	./pfs3tool ls tests/test-pfs3-compat.img / --raw | grep LP3.64K
	@set -eu; scratch=$$(mktemp -d /dev/shm/libpfs3-core-XXXXXX); \
	trap 'rm -rf "$$scratch"' EXIT HUP INT TERM; \
	cp tests/test-pfs3.img "$$scratch/libpfs3-test.img"; \
	./pfs3fulltest "$$scratch/libpfs3-test.img" --raw --operations 500 --checkpoint 100 --seed 0x5050 --journal tests/fulltest-make-journal.log; \
	./pfs3fulltest "$$scratch/libpfs3-test.img" --raw --verify-only; \
	./pfs3rw verify tests/test-pfs3.img; \
	./tests/beta_transaction.sh; \
	./pfs3featuretest "$$scratch/features.img"; \
	./pfs3stress --image "$$scratch/stress.img" --operations 2000 --seed 0x15001 --ops-per-second 0 --summary tests/stress-summary.txt


sanitize:
	$(MAKE) clean
	$(MAKE) CFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer'
	ASAN_OPTIONS=detect_leaks=1 ./pfs3stress --operations 10000 --ops-per-second 0 --summary tests/stress-sanitize-summary.txt

install-runtime: fusepfs3 pfs3tool pfs3rw extras/pfs3check-0.15.0/build/pfs3check
	install -D -m 0755 gui/amidisk-toolbox $(DESTDIR)/usr/bin/amidisk-toolbox
	install -D -m 0755 extras/pfs3check-0.15.0/build/pfs3check $(DESTDIR)/usr/lib/amidisk/pfs3check
	install -m 0644 gui/hdf.py gui/toolbox_gtk.py gui/*.svg $(DESTDIR)/usr/lib/amidisk/
	cd gui/handlers && sha256sum -c SHA256SUMS
	install -d $(DESTDIR)/usr/lib/amidisk/handlers
	install -m 0644 gui/handlers/* $(DESTDIR)/usr/lib/amidisk/handlers/
	install -D -m 0644 gui/amidisk.desktop $(DESTDIR)/usr/share/applications/amidisk.desktop
	install -D -m 0644 gui/disk.svg $(DESTDIR)/usr/share/icons/hicolor/scalable/apps/amidisk.svg
	install -D -m 0755 fusepfs3 $(DESTDIR)/usr/bin/fusepfs3
	install -D -m 0755 pfs3tool $(DESTDIR)/usr/bin/pfs3tool
	install -D -m 0755 pfs3rw $(DESTDIR)/usr/bin/pfs3rw
	install -D -m 0644 packaging/fusepfs3.1 $(DESTDIR)/usr/share/man/man1/fusepfs3.1
	install -D -m 0644 README.md $(DESTDIR)/usr/share/doc/fusepfs3/README.md
	install -D -m 0644 docs/QUALIFICATION-SUMMARY.md $(DESTDIR)/usr/share/doc/fusepfs3/QUALIFICATION-SUMMARY.md
	install -D -m 0644 LICENSE-PFS3-ORIGINAL $(DESTDIR)/usr/share/doc/fusepfs3/LICENSE-PFS3-ORIGINAL
	install -D -m 0644 NOTICE $(DESTDIR)/usr/share/doc/fusepfs3/NOTICE
	install -D -m 0644 docs/TRANSACTIONS.md $(DESTDIR)/usr/share/doc/fusepfs3/TRANSACTIONS.md
	install -D -m 0644 docs/TEST-REPORT-2026-10-03.md $(DESTDIR)/usr/share/doc/fusepfs3/TEST-REPORT-2026-10-03.md

clean:
	rm -f tests/large-callbacks tests/regression-callbacks tests/transaction-faults tests/audit-callbacks tests/indexed-transaction
	rm -f fusepfs3 pfs3tool pfs3rw pfs3stress pfs3probe pfs3compat pfs3fulltest pfs3nearfull pfs3beta pfs3featuretest pfs3realdirtest pfs3compare pfs3qualcase libpfs3.a libpfs3.so libpfs3.so.0 libpfs3.so.*
	rm -f pfs3stress-asan tests/audit-callbacks tests/regression-callbacks tests/transaction-faults
	rm -f tests/test-pfs3.img tests/test-pfs3-rdb.hdf tests/test-pfs3-probe.img tests/test-pfs3-compat.img tests/extracted-readme.txt
	rm -f tests/stress-summary.txt tests/stress-sanitize-summary.txt tests/fulltest-make-journal.log tests/link-smoke
	rm -rf $(OBJDIR)

# The shim is confined to tests: NEVER link it into the production executable.
CORE_SOURCES = src/pfs3.c src/pfs3_write.c src/pfs3_transaction.c

tests/regression-callbacks: tests/regression_callbacks.c tests/shim/fuse3/fuse.h src/fusepfs3.c $(CORE_SOURCES) src/pfs3.h src/pfs3_internal.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -Itests/shim -DPFS3_TEST_HOOKS tests/regression_callbacks.c $(CORE_SOURCES) -pthread -o $@

tests/audit-callbacks: tests/audit_callbacks.c tests/shim/fuse3/fuse.h src/fusepfs3.c libpfs3.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -Itests/shim tests/audit_callbacks.c libpfs3.a -pthread -o $@

tests/transaction-faults: tests/transaction_faults.c $(CORE_SOURCES) src/pfs3.h src/pfs3_internal.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -DPFS3_TEST_HOOKS tests/transaction_faults.c $(CORE_SOURCES) -Wl,--wrap=time -Wl,--wrap=pwrite64 -o $@

safety-test: pfs3rw pfs3tool tests/regression-callbacks tests/transaction-faults extras/pfs3check-0.15.0/build/pfs3check
	./tests/regression-callbacks
	PFS3_INDEPENDENT_CHECKER="$(PFS3_INDEPENDENT_CHECKER)" ./tests/transaction-faults
	python3 tests/locking_regression.py

PFS3_INDEPENDENT_CHECKER ?= $(abspath extras/pfs3check-0.15.0/build/pfs3check)
extras/pfs3check-0.15.0/build/pfs3check: extras/pfs3check-0.15.0/src/pfs3check.c
	$(MAKE) -C extras/pfs3check-0.15.0

.PHONY: large-test
large-test: tests/large-callbacks
	./tests/large-callbacks

tests/large-callbacks: tests/large.c tests/regression_callbacks.c src/fusepfs3.c $(CORE_SOURCES) src/pfs3.h src/pfs3_internal.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -Itests/shim -DPFS3_TEST_HOOKS tests/large.c $(CORE_SOURCES) -pthread -o $@

# Optional full 4 GiB boundary tests use fresh images supplied by the Python
# test driver, never a user image. This is a callback test, not a mount.
tests/largefile-boundaries: tests/largefile_boundaries.c tests/regression_callbacks.c src/fusepfs3.c $(CORE_SOURCES) src/pfs3.h src/pfs3_internal.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -Itests/shim -DPFS3_TEST_HOOKS tests/largefile_boundaries.c $(CORE_SOURCES) -pthread -o $@

tests/indexed-transaction: tests/indexed_transaction.c $(CORE_SOURCES) src/pfs3.h src/pfs3_internal.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -DPFS3_TEST_HOOKS tests/indexed_transaction.c $(CORE_SOURCES) -Wl,--wrap=time -o $@

