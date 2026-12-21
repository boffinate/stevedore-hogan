# Builds libhogan.so, an engine extension loaded with the daemon's -E, and
# libvmod_hogan.so.
#
#   make -C <hogan-src> VCACHESRC=<engine source tree> \
#       VCACHEBUILD=<engine out-of-tree build dir> \
#       ROCKSDB=<directory printed by scripts/build-rocksdb.sh> \
#       [CFLAGS=...] [O=<outdir>] [HOGAN_DEBUG=1]
#
# VCACHEBUILD may equal VCACHESRC for an in-tree engine build.
# VINYLSRC and VINYLBUILD remain accepted for existing build callers.
# The library is written to $(O)/libhogan.so; O defaults to this directory. Objects and the
# generated VSC_hogan.[ch] go to $(O)/.build/.
#
# RocksDB is linked into libhogan.so from the static archive under ROCKSDB,
# and none of its symbols are exported: the daemon loads extensions with
# RTLD_GLOBAL, where they could meet another RocksDB in the process. A
# shared RocksDB of hogan's own is not an option either, because the daemon may
# load a copy of the extension from its working directory, away from any
# library installed next to the original.
#
# Neither engine installs the storage headers or checks extension versions
# at load time, so build against the exact engine tree that loads the library.

VCACHESRC	?= $(if $(VINYLSRC),$(VINYLSRC),$(error set VCACHESRC to the engine source tree))
VCACHEBUILD	?= $(if $(VINYLBUILD),$(VINYLBUILD),$(VCACHESRC))
ROCKSDB		?= $(error set ROCKSDB to the directory printed by scripts/build-rocksdb.sh)
O		?= $(CURDIR)

CC		?= cc
PYTHON		?= python3
CFLAGS		?= -O2 -g -fno-omit-frame-pointer

HOGAN_SRCDIR	:= $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
BUILDDIR	:= $(O)/.build
LIB		:= $(O)/libhogan.so
VMOD		:= $(O)/libvmod_hogan.so
VMODTOOL	?= $(VCACHESRC)/lib/libvcc/vmodtool.py
VSCTOOL		?= $(VCACHESRC)/lib/libvsc/vsctool.py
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

# The warning set mirrors what --enable-developer-warnings picks
# with GCC, so hogan holds itself to the same bar as the code it links into.
WFLAGS		:= -Wall -Werror -Wextra -Wcast-align -Wchar-subscripts \
		   -Wempty-body -Wformat -Wformat-y2k -Wformat-zero-length \
		   -Wmissing-field-initializers -Wmissing-prototypes \
		   -Wnested-externs -Wpointer-arith -Wpointer-sign \
		   -Wreturn-type -Wshadow -Wstrict-aliasing \
		   -Wstrict-prototypes -Wswitch -Wunused-parameter \
		   -Wunused-result -Wunused-but-set-variable -Wwrite-strings \
		   -Wno-sign-compare

INCLUDES	:= $(VCACHEAPI_CFLAGS) -I$(BUILDDIR) \
		   -I$(ROCKSDB)/include \
		   -I$(VCACHEBUILD) \
		   -I$(VCACHEBUILD)/include \
		   -I$(VCACHEBUILD)/bin/vinyld \
		   -I$(VCACHEBUILD)/lib/libvsc \
		   -I$(VCACHESRC)/include \
		   -I$(VCACHESRC)/bin/vinyld \
		   -I$(VCACHESRC)/lib/libvsc

# HOGAN_DEBUG=1 adds checks meant for test builds: every attribute hogan
# serves from its own copy is compared with the engine's. Kept apart from CFLAGS
# so that setting CFLAGS on the command line does not drop it.
ifeq ($(HOGAN_DEBUG),1)
DEBUG_DEFS	:= -DHOGAN_DEBUG
endif

# HOGAN_EXPERIMENT_SUITE=<options> builds hogan for running the test suite
# with those RocksDB tuning options, comma-separated, as the defaults of
# every store. For testing only; see scripts/docker-test.sh.
ifneq ($(HOGAN_EXPERIMENT_SUITE),)
DEBUG_DEFS	+= -DHOGAN_EXPERIMENT_SUITE='"$(HOGAN_EXPERIMENT_SUITE)"'
endif

# NOT_IN_A_VMOD: hogan links into the daemon like a built-in stevedore and
# needs the same view of the private headers (VSC_main.h for worker stats).
ALL_CFLAGS	:= $(CFLAGS) $(DEBUG_DEFS) -std=gnu11 -fPIC -pthread \
		   -DNOT_IN_A_VMOD $(WFLAGS) $(INCLUDES)
# BUILT_LIBS is what the RocksDB build was configured to link, from its
# stamp. RocksDB is C++ and the link is done by the C compiler, so the C++
# runtime is named here; it stays a shared library.
LDLIBS		:= $(ROCKSDB)/lib/librocksdb.a $(BUILT_LIBS) -lstdc++ -lm

OBJS		:= $(BUILDDIR)/hogan_storage.o $(BUILDDIR)/hogan_tags.o $(BUILDDIR)/hogan_generations.o $(BUILDDIR)/hogan_tag_filter.o $(BUILDDIR)/hogan_vary.o $(BUILDDIR)/VSC_hogan.o

# Rebuild when the compiler, flags, engine tree or RocksDB directory change.
# The daemon cannot reject a stevedore built against a different private ABI.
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
	$(HOGAN_SRCDIR)src/hogan_generations.h $(HOGAN_SRCDIR)src/hogan_tag_filter.h \
	$(HOGAN_SRCDIR)src/hogan_vary.h $(HOGAN_SRCDIR)src/hogan_codec.inc \
	$(HOGAN_SRCDIR)src/hogan_files.inc $(HOGAN_SRCDIR)src/hogan_disk.inc \
	$(HOGAN_SRCDIR)src/hogan_options.inc $(HOGAN_SRCDIR)src/hogan_reaper.inc \
	$(HOGAN_SRCDIR)src/hogan_purge.inc $(HOGAN_SRCDIR)src/hogan_stale.inc \
    $(BUILDDIR)/VSC_hogan.h $(FLAGS_STAMP)
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

$(BUILDDIR)/hogan_tags.o: $(HOGAN_SRCDIR)src/hogan_tags.c \
    $(HOGAN_SRCDIR)src/hogan_tags.h $(FLAGS_STAMP)
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

$(BUILDDIR)/hogan_generations.o: $(HOGAN_SRCDIR)src/hogan_generations.c \
    $(HOGAN_SRCDIR)src/hogan_generations.h $(HOGAN_SRCDIR)src/hogan_tags.h \
    $(FLAGS_STAMP)
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

$(BUILDDIR)/hogan_tag_filter.o: $(HOGAN_SRCDIR)src/hogan_tag_filter.c \
    $(HOGAN_SRCDIR)src/hogan_tag_filter.h $(HOGAN_SRCDIR)src/hogan_generations.h \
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
