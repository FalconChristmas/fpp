
FULLBASEDIR := $(shell echo `pwd`)
BASEDIR := $(shell basename `pwd`)
SRCDIRS := channeloutput channeloutput/processors channeltester fseq mediaoutput oled playlist pru sensors util

SRCDIR = /opt/fpp/src/
ifneq '$(BASEDIR)' 'src'
	VPATH = ../src/
	SRCDIR = ../src/
	MKDIROUT = $(shell mkdir $(SRCDIRS))
else
	ifneq '$(FULLBASEDIR)' '/opt/fpp/src'
		SRCDIR = $(FULLBASEDIR)/
	endif
endif

include  ${SRCDIR}/makefiles/common/setup.mk

# Which of the optional libraries makefiles/common/setup.mk found.  It decides
# more than flags: headers gate class MEMBERS on __has_include() (mediaoutput/
# does, for gstreamer), so objects compiled before and after one appears or
# disappears disagree about class layouts -- and makefiles/common/ is not a
# prerequisite of anything, so installing gstreamer and running make rebuilt
# nothing, or only some objects, and linked the mix.  Every object and the PCH
# depend on this file (see the rule after DEPFILES), which is rewritten only
# when the set changes.  Core only: plugins include setup.mk too, and must not
# write into this tree.
BUILD_FEATURES := gstreamer=$(HAVE_GSTREAMER) rtsp-server=$(HAVE_GST_RTSP_SERVER) libdrm=$(HAVE_LIBDRM) samplerate=$(HAVE_SAMPLERATE)
BUILD_FEATURES_STAMP := .build-features
ifneq ($(shell cat $(BUILD_FEATURES_STAMP) 2>/dev/null),$(BUILD_FEATURES))
$(shell echo "$(BUILD_FEATURES)" > $(BUILD_FEATURES_STAMP))
endif

# include the platform fragments first....
# Each will have an ifdef for itself
include ${SRCDIR}/makefiles/platform/*.mk

##############################################################################
# Include a local Makefile if one exists to modify any of the above
-include Makefile.local
#
# Examples of some entries that might exist in Makefile.local:
#
#LIBS_fpp_so += -lX11
#CFLAGS += -DUSE_X11
#OBJECTS_fpp_so += channeloutput/X11Matrix.o channeloutput/X11VirtualDisplay.o
##############################################################################

# now include all the targets
include ${SRCDIR}/makefiles/*.mk

TARGETS_PHP := ../www/fppversion.php ../www/fppdefines.php

# Header dependency files written by $(DEPFLAGS) (see makefiles/common/setup.mk).
# -MMD puts each one next to its object, so this has to be expanded after every
# fragment above has finished appending to OBJECTS_ALL.  Derived from the object
# list rather than a */*.d wildcard because the core nests three deep
# (channeloutput/processors, overlays/wled, non-gpl/BBShiftPanel).
DEPFILES := $(OBJECTS_ALL:.o=.d)

# Prerequisite-only, so it reaches every object whatever rule builds it --
# several fragments (fppd.mk, fsequtils.mk, ...) have their own.
$(OBJECTS_ALL) $(PCH_FILE): $(BUILD_FEATURES_STAMP)

PWD := $(shell pwd)

# Delete a target whose recipe failed. GNU Make keeps it by default, which on a
# memory-tight board turns one OOM-killed compile into a permanently wrong tree:
# when the OOM killer takes cc1plus partway through writing fpp-pch.h.gch, the
# truncated .gch is left behind with a fresh mtime, so make reports it "up to
# date" and never rebuilds it. GCC then silently ignores the invalid PCH (no
# error, not even with -Winvalid-pch) and re-parses the header in every single
# TU -- the build still succeeds, just slower, forever, with nothing to say why.
.DELETE_ON_ERROR:

.PHONY: all
all: gitsubmodules $(TARGETS)
.DEFAULT_GOAL := all


.PHONY: gitsubmodules
ifneq '$(SUBMODULES)' ''
gitsubmodules:
	@! curl -S -s -o /dev/null -m 2 https://github.com/FalconChristmas/fpp/blob/master/README.md 2>&1 || (cd ..; \
		for submodule in $(SUBMODULES); do \
			git submodule sync $$submodule; \
		done; \
		git submodule foreach git fetch; \
		for submodule in $(SUBMODULES); do \
			git submodule update --init $$submodule; \
		done)
else
gitsubmodules:

endif
force:

optimized: all

release: optimized

debug: all

asan: all

tsan: all

ubsan: all

local: $(TARGETS)

# The version comes from git, which make can't see: the script runs on every
# build and rewrites a file only when its contents change, so a new commit
# rebuilds what shows the version and nothing else.  (Tied to fppversion.sh
# alone, a pull and make kept reporting the old version.)
.PHONY: FORCE
FORCE:

fppversion.c: fppversion.sh FORCE
	sh $(SRCDIR)fppversion.sh $(PWD)
	# -d short_open_tag=1: the generator is written with <?, and a PHP command
	# line with short tags off (macOS's Homebrew php) prints it unrun.
	php -d short_open_tag=1 fppdefines.php > ../www/fppdefines.php.new
	if cmp -s ../www/fppdefines.php.new ../www/fppdefines.php; then rm -f ../www/fppdefines.php.new; else mv -f ../www/fppdefines.php.new ../www/fppdefines.php; fi
	chmod 664 ../www/fppdefines.php

# Objects are compiled as $(SRCDIR)$<, so their .d files name fppversion.c by
# that path: without this, a deleted fppversion.c (with its .d left behind)
# was "No rule to make target".
ifneq '$(SRCDIR)' ''
$(SRCDIR)fppversion.c: fppversion.c ;
endif

# Order-only below: FPP's objects don't include it (plugins do), so a new
# version must not rebuild them; it only has to exist first.
fppversion_defines.h: fppversion.c

# non-clang == g++ (incl. target-triplet g++ names); see note in setup.mk
ifeq '$(findstring clang,$(CXXCOMPILER))' ''
# Target-specific variables are inherited by a target's prerequisites, and
# $(PCH_FILE) is a prerequisite of every %.o -- including the fppinit objects,
# which do "CFLAGS := $(filter-out $(PCH_CFLAGS) -g1,$(CFLAGS))".  fppinit is
# prepended to TARGETS, so it is built first and its objects are always what
# pulls the shared .gch in, which means the .gch ends up built with flags that
# no translation unit ever uses.  gcc then silently discards it for every TU
# ("created with 'none' debug info, but used with 'dwarf-2'", or a _REENTRANT
# mismatch where -pthread is also dropped -- visible only under -Winvalid-pch),
# so the whole tree compiles as though there were no PCH while still paying to
# build one.  Pin the .gch's own flags so no dependent's target-specific CFLAGS
# can reach it.
fpp-pch.h.gch: CFLAGS := $(CFLAGS)
# The makefile fragments are prerequisites for the same reason they are on every
# %.o rule: they decide the flags.  A CFLAGS edit that rebuilds every object but
# leaves the .gch alone leaves the two disagreeing on macro state, and gcc then
# drops the PCH for the whole tree (loudly now, thanks to -Winvalid-pch, but
# still for the rest of that tree's life).  The headers, by contrast, come from
# $(DEPFLAGS) below: the hand-written list this replaced named only what
# fpp-pch.h included at the time and nothing transitive, so it had already
# drifted (fpp-json.h and Events.h are included directly and were both absent,
# as was common_mini.h one level under common.h).  Editing one of those left
# make reporting the .gch up to date, and every TU then compiled against the
# stale declarations in it.
#
# A .gch is only valid under the kernel page size it was written with: gcc lays
# out its GC pages in it by getpagesize() and mmaps the body from a page-aligned
# file offset, and checks neither when loading it.  One written under a 4K-page
# kernel and loaded under a 16K one makes cc1plus segfault at a different place
# in every TU.  Nothing else notices a kernel switch: make sees the .gch as up
# to date, and ccache caches .gch creation (FPP images set sloppiness
# pch_defines,time_macros) keyed on the compiler and inputs only, so even a
# clean rebuild gets the old page size's .gch back.  Rebuild it when the page
# size changes, and put the page size in its ccache key.  4K is the implicit
# default for both -- no stamp means 4096, and a 4K .gch keeps an unchanged
# ccache key -- so the common case never writes a stamp or rebuilds the .gch
# for it, and still hits the published caches and every existing one.
PCH_PAGESIZE := $(shell getconf PAGESIZE)
PCH_PAGESIZE_STAMP := .pch-pagesize
ifneq ($(shell cat $(PCH_PAGESIZE_STAMP) 2>/dev/null || echo 4096),$(PCH_PAGESIZE))
$(shell echo "$(PCH_PAGESIZE)" > $(PCH_PAGESIZE_STAMP))
endif
ifneq '$(PCH_PAGESIZE)' '4096'
PCH_CCACHE_NAMESPACE := CCACHE_NAMESPACE="$${CCACHE_NAMESPACE}pagesize$(PCH_PAGESIZE)"
endif
fpp-pch.h.gch: fpp-pch.h Makefile makefiles/*.mk makefiles/platform/*.mk $(wildcard $(PCH_PAGESIZE_STAMP))
	$(PCH_CCACHE_NAMESPACE) CCACHE_NOHARDLINK=true CCACHE_COMPRESS=true $(CCACHE) $(CXXCOMPILER) $(CFLAGS) $(DEPFLAGS) $(CXXFLAGS) $(CXXFLAGS_$@) -c $(SRCDIR)$< -o $@
	shasum $(PCH_FILE) > $(PCH_FILE).sum
endif

%.o: %.cpp %.h $(PCH_FILE) Makefile makefiles/*.mk makefiles/platform/*.mk | fppversion_defines.h
	$(CCACHE) $(CXXCOMPILER) $(CFLAGS) $(DEPFLAGS) $(CXXFLAGS) $(CXXFLAGS_$@) -c $(SRCDIR)$< -o $@

%.o: %.cpp $(PCH_FILE) Makefile makefiles/*.mk makefiles/platform/*.mk | fppversion_defines.h
	$(CCACHE) $(CXXCOMPILER) $(CFLAGS) $(DEPFLAGS) $(CXXFLAGS) $(CXXFLAGS_$@) -c $(SRCDIR)$< -o $@

%.o: %.c $(PCH_FILE) Makefile makefiles/*.mk makefiles/platform/*.mk | fppversion_defines.h
	$(CCACHE) $(CCOMPILER) $(CFLAGS) $(DEPFLAGS) $(CFLAGS_$@) -c $(SRCDIR)$< -o $@


rebuildplugins: cleanplugins plugins

plugins:
	@for DIR in /home/fpp/media/plugins/* ; do \
		if [ -d "$${DIR}" -a -f "$${DIR}/Makefile" ] ; then \
			echo "Building plugin $${DIR}" ; \
			make -C "$${DIR}" -f "$${DIR}/Makefile" ; \
		fi ; \
	done

cleanplugins:
	@for DIR in /home/fpp/media/plugins/* ; do \
		if [ -d "$${DIR}" -a -f "$${DIR}/Makefile" ] ; then \
			echo "Cleaning plugin $${DIR}" ; \
			make -C "$${DIR}" -f "$${DIR}/Makefile" clean ; \
		fi ; \
	done

cleanfpp:
	rm -f fppversion.c fppversion_defines.h $(OBJECTS_ALL) $(DEPFILES) $(TARGETS) $(TARGETS_PHP)

# fpp-pch.h.gch is named literally rather than as $(PCH_FILE): when the PCH is
# disabled, PCH_FILE is empty, and a .gch left behind by an
# earlier PCH-enabled build in the same tree would survive every clean.  However
# leave the PCH_FILE versions there so if a different filename contruct is used
# in the future, it may be cleaned
clean::
	rm -f fppversion.c fppversion_defines.h $(OBJECTS_ALL) $(DEPFILES) $(TARGETS) $(TARGETS_PHP) $(PCH_FILE) $(PCH_FILE).sum fpp-pch.h.gch fpp-pch.h.gch.sum fpp-pch.h.d .pch-pagesize

restart: fppd
	sudo ../scripts/fppd_stop
	sudo ../scripts/fppd_start

# Read back the header dependencies recorded by the last build.  Kept last so
# the rules these files carry can never win GNU Make's "first target seen
# becomes the default goal" race - .DEFAULT_GOAL is pinned above as well.
#
# Wrapped in $(wildcard ...) rather than left to -include: a bare -include of a
# name that does not exist yet sends Make looking for a rule to build it, and
# on a clean tree that is ~200 fruitless implicit-rule searches.  The wildcard
# drops the missing ones up front, and -include keeps a build working if one is
# deleted by hand.
-include $(wildcard $(DEPFILES))
# The PCH's own dep file needs its own -include: gcc names it after the -o
# argument with the suffix replaced, so it is fpp-pch.h.d, which $(DEPFILES) -
# built from the object list - never matches.
-include $(wildcard fpp-pch.h.d)
