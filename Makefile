# Builds libhogan.so, a Vinyl extension loaded with `vinyld -E`, and
# libvmod_hogan.so.
#
#   make -C <hogan-src> VINYLSRC=<vinyl source tree> \
#       VINYLBUILD=<vinyl out-of-tree build dir> \
#       ROCKSDB=<directory printed by scripts/build-rocksdb.sh> \
#       [CFLAGS=...] [O=<outdir>] [HOGAN_DEBUG=1]
#
# VINYLBUILD may equal VINYLSRC for an in-tree Vinyl build. The library is
# written to $(O)/libhogan.so; O defaults to this directory. Objects and the
# generated VSC_hogan.[ch] go to $(O)/.build/.
#
# RocksDB is linked into libhogan.so from the static archive under ROCKSDB,
# and none of its symbols are exported: vinyld loads extensions with
# RTLD_GLOBAL, where they could meet another RocksDB in the process. A
# shared RocksDB of hogan's own is not an option either, because vinyld may
# load a copy of the extension from its working directory, away from any
# library installed next to the original.
#
# Vinyl does not install the storage headers and does not check an
# extension's version at load time, so build against the exact Vinyl tree
# whose vinyld will load the library.

VINYLSRC	?= $(error set VINYLSRC to the Vinyl source tree)
VINYLBUILD	?= $(VINYLSRC)
ROCKSDB		?= $(error set ROCKSDB to the directory printed by scripts/build-rocksdb.sh)
O		?= $(CURDIR)

CC		?= cc
PYTHON		?= python3
CFLAGS		?= -O2 -g -fno-omit-frame-pointer

HOGAN_SRCDIR	:= $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
BUILDDIR	:= $(O)/.build
LIB		:= $(O)/libhogan.so
VMOD		:= $(O)/libvmod_hogan.so
VMODTOOL	:= $(VINYLSRC)/lib/libvcc/vmodtool.py
VSCTOOL		:= $(VINYLSRC)/lib/libvsc/vsctool.py
MAP		:= $(HOGAN_SRCDIR)src/libhogan.map
CHECK		:= $(HOGAN_SRCDIR)scripts/check-build.sh
CHECKED		:= $(BUILDDIR)/checked

# A ROCKSDB directory left from another pin would link the wrong release
# without any other sign.
include $(HOGAN_SRCDIR)rocksdb.pin
ifeq ($(wildcard $(ROCKSDB)/stamp),)
$(error $(ROCKSDB) is not a finished scripts/build-rocksdb.sh build)
endif
include $(ROCKSDB)/stamp
ifneq ($(BUILT_SHA256),$(ROCKSDB_SHA256))
$(error $(ROCKSDB) was built from sha256 $(BUILT_SHA256), rocksdb.pin says $(ROCKSDB_SHA256))
endif

# The warning set mirrors what Vinyl's --enable-developer-warnings picks
# with GCC, so hogan holds itself to the same bar as the code it links into.
WFLAGS		:= -Wall -Werror -Wextra -Wcast-align -Wchar-subscripts \
		   -Wempty-body -Wformat -Wformat-y2k -Wformat-zero-length \
		   -Wmissing-field-initializers -Wmissing-prototypes \
		   -Wnested-externs -Wpointer-arith -Wpointer-sign \
		   -Wreturn-type -Wshadow -Wstrict-aliasing \
		   -Wstrict-prototypes -Wswitch -Wunused-parameter \
		   -Wunused-result -Wunused-but-set-variable -Wwrite-strings \
		   -Wno-sign-compare

INCLUDES	:= -I$(BUILDDIR) \
		   -I$(ROCKSDB)/include \
		   -I$(VINYLBUILD) \
		   -I$(VINYLBUILD)/include \
		   -I$(VINYLBUILD)/bin/vinyld \
		   -I$(VINYLBUILD)/lib/libvsc \
		   -I$(VINYLSRC)/include \
		   -I$(VINYLSRC)/bin/vinyld \
		   -I$(VINYLSRC)/lib/libvsc

# HOGAN_DEBUG=1 adds checks meant for test builds: every attribute hogan
# serves from its own copy is compared with Vinyl's. Kept apart from CFLAGS
# so that setting CFLAGS on the command line does not drop it.
ifeq ($(HOGAN_DEBUG),1)
DEBUG_DEFS	:= -DHOGAN_DEBUG
endif

# HOGAN_WALK_SUITE=off, count, kill or on builds hogan for running the
# whole test suite with that walk= default in every store with tags=, a
# short gap between passes and a purge history table that starts at 4
# slots. For testing only; see scripts/docker-test.sh.
ifeq ($(HOGAN_WALK_SUITE),off)
DEBUG_DEFS	+= -DHOGAN_WALK_SUITE=HOGAN_WALK_OFF
endif
ifeq ($(HOGAN_WALK_SUITE),count)
DEBUG_DEFS	+= -DHOGAN_WALK_SUITE=HOGAN_WALK_COUNT
endif
ifeq ($(HOGAN_WALK_SUITE),kill)
DEBUG_DEFS	+= -DHOGAN_WALK_SUITE=HOGAN_WALK_KILL
endif
ifeq ($(HOGAN_WALK_SUITE),on)
DEBUG_DEFS	+= -DHOGAN_WALK_SUITE=HOGAN_WALK_ON
endif

# HOGAN_WAL_SUITE=1 builds hogan for running the test suite with wal=1 as
# the default in every store that does not set wal=. For testing only; see
# scripts/docker-test.sh.
ifeq ($(HOGAN_WAL_SUITE),1)
DEBUG_DEFS	+= -DHOGAN_WAL_SUITE=1
endif

# HOGAN_EXPERIMENT_SUITE=<options> builds hogan for running the test suite
# with those RocksDB tuning options (docs/experiments.md), comma-separated,
# as the defaults of every store. For testing only; see
# scripts/docker-test.sh.
ifneq ($(HOGAN_EXPERIMENT_SUITE),)
DEBUG_DEFS	+= -DHOGAN_EXPERIMENT_SUITE='"$(HOGAN_EXPERIMENT_SUITE)"'
endif

# NOT_IN_A_VMOD: hogan links into vinyld like a built-in stevedore and
# needs the same view of the private headers (VSC_main.h for worker stats).
ALL_CFLAGS	:= $(CFLAGS) $(DEBUG_DEFS) -std=gnu11 -fPIC -pthread \
		   -DNOT_IN_A_VMOD $(WFLAGS) $(INCLUDES)
# BUILT_LIBS is what the RocksDB build was configured to link, from its
# stamp. RocksDB is C++ and the link is done by the C compiler, so the C++
# runtime is named here; it stays a shared library.
LDLIBS		:= $(ROCKSDB)/lib/librocksdb.a $(BUILT_LIBS) -lstdc++ -lm

OBJS		:= $(BUILDDIR)/hogan_storage.o $(BUILDDIR)/hogan_tags.o $(BUILDDIR)/hogan_generations.o $(BUILDDIR)/hogan_vary.o $(BUILDDIR)/VSC_hogan.o

# Rebuild when the compiler, flags, Vinyl tree or RocksDB directory change.
# A library built against another Vinyl tree would load and then misbehave,
# because Vinyl does not check an extension's version.
FLAGS_STAMP	:= $(BUILDDIR)/flags
FLAGS_NOW	:= $(CC) $(ALL_CFLAGS) $(LDFLAGS) $(LDLIBS)
$(shell mkdir -p $(BUILDDIR))
ifneq ($(file <$(FLAGS_STAMP)),$(FLAGS_NOW))
$(file >$(FLAGS_STAMP),$(FLAGS_NOW))
endif

all: $(CHECKED)

$(LIB): $(OBJS) $(MAP) $(ROCKSDB)/stamp
	$(CC) -shared $(CFLAGS) -pthread -o $@ $(OBJS) $(LDFLAGS) \
	    -Wl,--version-script=$(MAP) $(LDLIBS)

# Run after every link, so that neither library is used or installed with a
# RocksDB symbol exported or with a debug build of RocksDB inside.
$(CHECKED): $(LIB) $(VMOD) $(CHECK)
	sh $(CHECK) $(ROCKSDB) $(LIB) $(VMOD) $(MAP)
	touch $@

$(BUILDDIR)/VSC_hogan.c $(BUILDDIR)/VSC_hogan.h: \
    $(HOGAN_SRCDIR)src/VSC_hogan.vsc $(VSCTOOL) $(FLAGS_STAMP)
	cd $(BUILDDIR) && $(PYTHON) $(VSCTOOL) -ch $(HOGAN_SRCDIR)src/VSC_hogan.vsc

$(BUILDDIR)/hogan_storage.o: $(HOGAN_SRCDIR)src/hogan_storage.c \
	$(HOGAN_SRCDIR)src/hogan_api.h $(HOGAN_SRCDIR)src/hogan_tags.h \
	$(HOGAN_SRCDIR)src/hogan_vary.h $(HOGAN_SRCDIR)src/hogan_purge.inc \
	$(HOGAN_SRCDIR)src/hogan_stale.inc $(HOGAN_SRCDIR)src/hogan_walk.inc \
	$(HOGAN_SRCDIR)src/hogan_loadpurge.inc \
    $(BUILDDIR)/VSC_hogan.h $(FLAGS_STAMP)
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

$(BUILDDIR)/hogan_tags.o: $(HOGAN_SRCDIR)src/hogan_tags.c \
    $(HOGAN_SRCDIR)src/hogan_tags.h $(FLAGS_STAMP)
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

$(BUILDDIR)/hogan_generations.o: $(HOGAN_SRCDIR)src/hogan_generations.c \
    $(HOGAN_SRCDIR)src/hogan_generations.h $(HOGAN_SRCDIR)src/hogan_tags.h \
    $(FLAGS_STAMP)
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

$(BUILDDIR)/hogan_vary.o: $(HOGAN_SRCDIR)src/hogan_vary.c \
    $(HOGAN_SRCDIR)src/hogan_vary.h $(FLAGS_STAMP)
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

$(BUILDDIR)/VSC_hogan.o: $(BUILDDIR)/VSC_hogan.c $(BUILDDIR)/VSC_hogan.h \
    $(FLAGS_STAMP)
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

$(BUILDDIR)/vcc_hogan_if.c $(BUILDDIR)/vcc_hogan_if.h &: \
    $(HOGAN_SRCDIR)src/vmod_hogan.vcc $(VMODTOOL) $(FLAGS_STAMP)
	cd $(BUILDDIR) && $(PYTHON) $(VMODTOOL) -o vcc_hogan_if $(HOGAN_SRCDIR)src/vmod_hogan.vcc

$(BUILDDIR)/vmod_hogan.o: $(HOGAN_SRCDIR)src/vmod_hogan.c \
    $(HOGAN_SRCDIR)src/hogan_api.h $(BUILDDIR)/vcc_hogan_if.h $(FLAGS_STAMP)
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

$(BUILDDIR)/vcc_hogan_if.o: $(BUILDDIR)/vcc_hogan_if.c \
    $(BUILDDIR)/vcc_hogan_if.h $(FLAGS_STAMP)
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

$(VMOD): $(BUILDDIR)/vmod_hogan.o $(BUILDDIR)/vcc_hogan_if.o
	$(CC) -shared $(CFLAGS) -pthread -o $@ $^ $(LDFLAGS)

PREFIX ?= /usr/local
VMODDIR ?= $(PREFIX)/lib/vinyl/vmods
install: all
	install -d $(DESTDIR)$(PREFIX)/lib $(DESTDIR)$(VMODDIR)
	install -m 755 $(LIB) $(DESTDIR)$(PREFIX)/lib/libhogan.so
	install -m 755 $(VMOD) $(DESTDIR)$(VMODDIR)/libvmod_hogan.so

clean:
	rm -rf $(BUILDDIR) $(LIB) $(VMOD)

.PHONY: all clean install
