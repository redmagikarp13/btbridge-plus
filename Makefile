# SPDX-License-Identifier: GPL-3.0-only
# BTBridge build. Needs only the Xcode Command Line Tools.
#
#   make                build build/release/BTBridge.app (-O3, LTO, stripped)
#   make CONFIG=debug   build build/debug/BTBridge.app (-O0, debug info, dSYM)
#   make tools          build the developer tools (caps, tone, reconnect)
#   make test           build the app, check what it links, run the unit tests (test-asan: with sanitizers)
#   make test-aptx      run the aptX encoder adapter suite; needs libavcodec, like aptx-app
#   make aptx-app       build build/release/BTBridge-aptx.app, the opt-in aptX flavor (needs libavcodec too)
#   make install        copy the release app to /Applications
#   make TEST_HOOKS=1   compile in the --autostart/--duration/--stats test hooks

CC = clang
MIN_MACOS = 14.2
CONFIG ?= release
TEST_HOOKS ?= 0
# aptX classic frames per packet (spec 003 plan D-B gate): 1 (256 B, 187.5 pkt/s) or 3 (768 B,
# 62.5 pkt/s) at the default RTP header of 0 octets; each of those grows by 12 with APTX_H=12.
# Build-global for every FFmpeg-bound aptX target: the -DAPTX_FRAMES_PER_PACKET line
# below goes to the tone and to both test-aptx recipes, each of which compiles the packetiser, the
# adapter and the test in one command, so no target can test an N other than the one it was asked
# for (spec 003 T6 quality review, R2: a knob the tests ignored made `make test-aptx APTX_N=3`
# green while testing N = 1). Threading the flag is half of it: a command-line knob is no prerequisite,
# so the test-aptx recipes also rebuild unconditionally or a warm tree still runs the previous N (see the
# note above test-aptx). The adapter still asserts N == 1 (a2dp_codec_aptx.c:67), so any other
# value is a compile-time refusal everywhere it is linked until its emission schedule is generalized
# - a separate task, not a flag. `make test`'s FFmpeg-free targets (the packetiser suite included)
# do not take the knob; run that one directly with -D for an N = 3 packetiser exercise.
APTX_N ?= 1
# The knob as a compiler flag, and only when it departs from the in-header default: at APTX_N = 1
# (the default) this is empty, so the default compile lines stay byte-identical to the pre-knob ones
# rather than carrying a -D that duplicates aptx_rtp.h's fallback define.
APTX_N_FLAG = $(if $(filter 1,$(APTX_N)),,-DAPTX_FRAMES_PER_PACKET=$(APTX_N))

# Octets of RTP header the packetiser puts in front of the frames (spec 010 REQ-7, plan D-E). The
# default is 0, matching aptx_rtp.h: no header, no sequence number, no timestamp, no payload type and
# no marker on the wire, which is the geometry the audible A/B of spec 003 E29..E32 approved. 12 is the
# negative control that measurement was taken against and nothing else, so `make -s test APTX_H=12` is
# RED BY DESIGN: it fails 7 of the packet suite's 17 assertions and the target exits non-zero. That is
# the control working - a run that came back green at H=12 would mean the suite stopped naming the
# default - so do not "repair" it; compare the count instead (spec 010 T4).
# What stops a knob-built artifact from being read as the default is the stamp below plus the
# `aptx build: H=.. N=.. max_packet=..` line that the three binaries running packetiser or encoder
# assertions print before their first check: test_codec_aptx, test_aptx_encode and tone. The aptX flavor
# bundle is the exception and is stamped indirectly (its own compile line carries the -D, and the stamp
# removes it when H or N changes); it prints nothing, because T4 may not touch app/ - `git diff --stat
# -- src/engine app` is empty for this commit (spec 003 BG-4 for the default itself, BG-3 for the
# asymmetry of threading the flag only where the packetiser is compiled). Same conditional
# form as APTX_N_FLAG and for the same reason: at the default this is empty, so the default compile
# lines stay byte-identical, and the flag is passed to the aptX targets only - never to $(APP), which
# compiles no aptX at all (REQ-9).
APTX_H ?= 0
APTX_H_FLAG = $(if $(filter 0,$(APTX_H)),,-DAPTX_RTP_HEADER_BYTES=$(APTX_H))

# The geometry the artifacts in this tree were last BUILT at: the removal of what depends on it happens
# at parse time (a $(shell), which -n does not suppress, so it is wrapped in the dry-run guard), and the
# record itself is written by the recipes that produce the artifacts. The file is only ever an order-only
# prerequisite, so its timestamp decides nothing. Both live down below, after APTX_APP, because they expand
# paths while make reads the file.

BUILD = build/$(CONFIG)
APP = $(BUILD)/BTBridge.app

# Rewrite this checkout's absolute path to "./" in everything the compiler records
# (__FILE__, debug info), so no build embeds the builder's home directory.
# Quoted so a workspace path containing spaces (e.g. iCloud/Google Drive) survives shell splitting.
PREFIX_MAP = -ffile-prefix-map='$(CURDIR)/'=./

ifeq ($(CONFIG),release)
# Release: no debug info at all; -Wl,-S drops the debug map (which names the object
# files' absolute and temporary paths) and -Wl,-x local symbols.
OPT = -O3 -flto -DNDEBUG
LDFLAGS = -flto -Wl,-dead_strip -Wl,-S -Wl,-x
# Then strip everything the loader doesn't need (Xcode's "All Symbols").
STRIP = strip
else ifeq ($(CONFIG),debug)
OPT = -O0 -g
LDFLAGS =
STRIP = true
else
$(error CONFIG must be release or debug)
endif

WARNINGS = -Wall -Wextra -Wno-unused-parameter
CFLAGS = $(WARNINGS) $(OPT) $(PREFIX_MAP) -mmacosx-version-min=$(MIN_MACOS)
OBJCFLAGS = $(CFLAGS) -fobjc-arc

# A stable signing identity keeps macOS's audio-capture permission across rebuilds
# (an ad-hoc signature changes with every build). Create one with
# scripts/make-signing-cert.sh; without it the app is signed ad hoc.
SIGN_ID ?= $(shell security find-identity -p codesigning 2>/dev/null | grep -q '"BTBridge Local Signing"' \
	&& echo "BTBridge Local Signing" || echo -)

LDAC_DIR = third_party/libldac
LDAC_LIB = $(BUILD)/libldac.a
# libldac (AOSP, Apache-2.0) is built as-is, with its own warnings silenced.
LDAC_CFLAGS = -w $(OPT) $(PREFIX_MAP) -mmacosx-version-min=$(MIN_MACOS) -I$(LDAC_DIR)/inc

# libavcodec discovery for the aptX classic adapter (spec 003 plan D-C). Homebrew installs
# pkg-config and the FFmpeg .pc files together, so pkg-config is the only discovery mechanism:
# no Homebrew prefix spelled out here, no $(HOME)/... path, no vendored .a and no -all_load.
# Measured on this machine (spec 003 E1/E14): pkg-config 2.x at the front of PATH, libavcodec
# 63.1.101 and libavutil 61.1.101 from the Homebrew ffmpeg 9.0.1 formula.
#
# Absence must not be a parse-time error. $(error ...) in this file would break every target,
# including plain `make` and `make test`, for anyone without FFmpeg - a worse failure than the
# one it prevents (plan D-C). So these four variables only *record* what was found, and each aptX
# target that needs them checks HAVE_FFMPEG in its own recipe and exits 1 with a message naming
# pkg-config. A contributor without FFmpeg keeps a working build and loses exactly one target.
# pkg-config is looked up by name once, and every use of it is guarded by that lookup: calling a
# tool that is not installed would print "pkg-config: Command not found" three times at parse time
# before the target's own message, and a build whose failure output is mostly noise is a build
# nobody reads. Same information, one line.
PKG_CONFIG    := $(shell command -v pkg-config 2>/dev/null)
FFMPEG_OK     := $(if $(PKG_CONFIG),$(shell $(PKG_CONFIG) --exists libavcodec libavutil && echo yes))
FFMPEG_CFLAGS := $(if $(PKG_CONFIG),$(shell $(PKG_CONFIG) --cflags libavcodec libavutil))
FFMPEG_LIBS   := $(if $(PKG_CONFIG),$(shell $(PKG_CONFIG) --libs libavcodec libavutil))
HAVE_FFMPEG   := $(if $(filter yes,$(FFMPEG_OK)),1,0)

# What $(BUILD)/tone gains for the aptX route, and only when FFmpeg was found (spec 003 plan D-C').
# With libavcodec present the tone links the adapter plus the pure packetiser (aptx_rtp.c stays out of
# $(APTX_CODEC) so test_aptx_encode, which adds it by hand, does not compile it twice) and gets
# -DBTBRIDGE_HAVE_APTX=1 plus the shared -DAPTX_FRAMES_PER_PACKET knob. Without it all three lists are
# empty: the tone still builds LDAC-only, no aptX path is compiled in, and codec=aptx fails at runtime
# naming pkg-config. The $(APP)/$(CODEC) recipe is untouched, so the product binary still links no
# libavcodec - and since spec 010 T5 that is no longer a comment-only claim: `make test` runs
# scripts/check-app-links.sh, which reads `otool -L` of the bundles built here and fails naming the
# library (REQ-10).
ifeq ($(HAVE_FFMPEG),1)
TONE_APTX_SRCS  = $(APTX_CODEC) src/codec/aptx_rtp.c
TONE_APTX_CFLAGS = $(FFMPEG_CFLAGS) -DBTBRIDGE_HAVE_APTX=1 -DAPTX_FRAMES_PER_PACKET=$(APTX_N) \
                   $(APTX_H_FLAG)
TONE_APTX_LIBS  = $(FFMPEG_LIBS)
else
TONE_APTX_SRCS   =
TONE_APTX_CFLAGS =
TONE_APTX_LIBS   =
endif

INCLUDES = -Isrc/bluetooth -Isrc/audio -Isrc/codec -Isrc/engine -I$(LDAC_DIR)/inc

BLUETOOTH = src/bluetooth/ClassicSession.m src/bluetooth/A2DPLink.m src/bluetooth/avdtp.c src/bluetooth/avrcp.c
AUDIO = src/audio/SystemAudioTap.m src/audio/AudioDevices.m
# T3 promoted the vtable files here (plan D-9d): A2DPLink.m now negotiates through
# a2dp_codec_ldac and a2dp_codec_match_ids, so they are production code, not inert additions.
# Check the link with `make -s CONFIG=debug tools` and `nm` on the debug binaries - the release
# build is stripped, so nm reports nothing there either way.
CODEC = src/codec/ldac_rtp.c src/codec/a2dp_codec.c src/codec/a2dp_codec_ldac.c
# The aptX classic encoder adapter. Its own variable, and deliberately NOT added to $(CODEC)
# above: $(CODEC) feeds $(APP) and $(BUILD)/tone, so a single line there would make the product
# binary require Homebrew (spec 003 plan D-C', ADR-0008 not yet in force). Only targets that link
# $(FFMPEG_LIBS) may link $(APTX_CODEC), and $(APP) never does. That boundary used to be guarded by
# nobody: "`otool -L` on the app is the guard" was prose, and no command ran otool (spec 010 E13).
# scripts/check-app-links.sh is the guard now, run by `make test` against the bundle this command
# built (REQ-10). Measured with the mutation this closes: relinking $(APP) with $(APTX_CODEC) in
# $(CODEC) dies in the compiler on <libavcodec/avcodec.h>, and adding $(FFMPEG_LIBS) to the link
# line alone dies in the script, naming libavcodec and libavutil. T6 is the task that wires the
# adapter into a tool, behind HAVE_FFMPEG.
APTX_CODEC = src/codec/a2dp_codec_aptx.c
ENGINE = src/engine/BridgeEngine.m src/engine/ldac_abr.c
APP_SRCS = app/main.m app/AppDelegate.m
HEADERS = $(wildcard src/*/*.h app/*.h)

FRAMEWORKS = -framework Foundation
APP_FRAMEWORKS = $(FRAMEWORKS) -framework AppKit -framework IOBluetooth -framework CoreAudio

all: $(APP)

$(BUILD):
	mkdir -p $@

$(BUILD)/ldaclib.o: $(LDAC_DIR)/src/ldaclib.c | $(BUILD)
	$(CC) $(LDAC_CFLAGS) -c $< -o $@

$(BUILD)/ldacBT.o: $(LDAC_DIR)/src/ldacBT.c | $(BUILD)
	$(CC) $(LDAC_CFLAGS) -c $< -o $@

# libtool (not ar) so the archive's symbol table covers LTO bitcode objects too.
$(LDAC_LIB): $(BUILD)/ldaclib.o $(BUILD)/ldacBT.o
	libtool -static -no_warning_for_no_symbols -o $@ $^

$(APP): $(APP_SRCS) app/Info.plist $(BLUETOOTH) $(AUDIO) $(CODEC) $(ENGINE) $(HEADERS) $(LDAC_LIB) | $(BUILD)
	rm -rf $@ $(BUILD)/BTBridge.dSYM
	mkdir -p $@/Contents/MacOS
	cp app/Info.plist $@/Contents/Info.plist
	$(CC) $(OBJCFLAGS) $(INCLUDES) -Iapp -DBTBRIDGE_TEST_HOOKS=$(TEST_HOOKS) \
		$(APP_SRCS) $(BLUETOOTH) $(AUDIO) $(CODEC) $(ENGINE) $(LDAC_LIB) \
		-o $@/Contents/MacOS/BTBridge $(LDFLAGS) $(APP_FRAMEWORKS)
	if [ -d $@/Contents/MacOS/BTBridge.dSYM ]; then mv $@/Contents/MacOS/BTBridge.dSYM $(BUILD)/; fi
	$(STRIP) $@/Contents/MacOS/BTBridge
	codesign --force --sign "$(SIGN_ID)" $@

# Opt-in aptX app flavor (spec 010 plan D-A): a separate bundle, built only when the target is
# named. Deliberately outside `all`, `test` and `install`: the product binary stays exactly what
# $(APP) builds today, so the README's "Needs only the Xcode Command Line Tools" stays true and
# `make install` never copies a build that requires the Homebrew dylibs at runtime. `test:` still
# does not build it, but it does read it when it is there: scripts/check-app-links.sh requires both
# libraries in this bundle and refuses the bundle outright on a tree where HAVE_FFMPEG is 0, so a
# flavor left over from another build cannot be mistaken for this one (spec 010 REQ-10). The recipe
# mirrors $(APP) - same sources plus $(APTX_CODEC) and src/codec/aptx_rtp.c, same frameworks,
# strip, codesign, rm -rf of bundle and dSYM - and links FFmpeg dynamically through pkg-config
# (no -force_load, no static libs, no vendored dylib). The HAVE_FFMPEG guard lives in the recipe
# and fails, exactly like test-aptx: a $(error) at file scope would take plain `make` down for
# everyone without FFmpeg, and the guard runs before rm -rf/mkdir so a refusal leaves no
# half-built bundle behind. Message text is fixed so CI greps for it.
#
# Bundle identity (spec 010 T2 decision, recorded here because it is deliberate): the flavor
# keeps CFBundleIdentifier local.btbridge - it is by design the same product with a menu-picked
# codec (that selector is spec 010 REQ-4, a later task), and the shared identifier also keeps
# the System Audio Recording permission for both bundles instead of asking twice. What must
# differ is the visible name, so the two artifacts can never be confused: the .app directory is
# BTBridge-aptx.app and CFBundleName/CFBundleDisplayName become "BTBridge (aptX)" (plutil edits
# the copied plist in place). Two
# bundles with one identifier coexist fine on disk and in LaunchServices, which keys live
# instances by path; `make install` copies only $(APP), so the installed app is never the
# flavor. Both geometry knobs thread in here, in the conditional APTX_N_FLAG / APTX_H_FLAG form
# (spec 003 BG-3: never the unconditional tone form, and at the defaults both expand to nothing, so
# the command this recipe runs is the one T2 left), and the bundle is one of the artifacts the stamp below
# removes when H or N differ from what it was last built at - so an APTX_H=12 flavor can never be "already
# built" in a tree that last saw H = 0.
APTX_APP = $(BUILD)/BTBridge-aptx.app

# --- the geometry stamp (spec 010 T4, closing spec 003 BG-2) -------------------
# build/$(CONFIG)/aptx-geo records the H and N that the artifacts in this tree were LAST BUILT at, and
# the shell below removes every artifact whose octets depend on them when the pair asked for differs
# from the pair recorded. A command-line variable is no prerequisite, so without this `make test
# APTX_H=12` after `make test` answers "up to date", runs the cached H = 0 binary and prints 17
# assertions 0 failures for a knob it never compiled - measured by disabling the write, which is
# precisely the false green the stamp exists to make impossible.
#
# The removal stays at PARSE time on purpose: as a file target the stamp has no normal prerequisites, so
# once it exists make calls it up to date and skips the recipe forever. Invalidation is by REMOVAL and by
# nothing else, because the file is an ORDER-ONLY prerequisite wherever it is named: it must exist, and
# its timestamp decides nothing. Two measured reasons. As a normal prerequisite it is not even reliable -
# two back-to-back make invocations land inside the same second (aptx-geo and test_codec_aptx both at
# 1797120833), an equal timestamp does not rebuild, and the stale binary ran. And it would be wasteful the
# other way: the write happens after the compile returns, so a build crossing a second boundary would
# leave the stamp newer than the artifact it just made and cost one pointless rebuild on the next run.
# Warm tree at an unchanged geometry prints no aptX compile at all (measured: `make -n tools test` right
# after `make tools test`, three runs in a row).
#
# The WRITE moved to the end of the recipes that build the stamped artifacts (APTX_GEO_SET below), and
# that split is the point. A stamp written at parse time announces a geometry the tree has not produced
# yet: `make -s test APTX_H=13` reached the #error in aptx_rtp.h, compiled nothing, and left the file
# reading H=13 for a build that never happened - measured on the previous revision of this block.
# Written by the recipes, the stamp can only name a geometry that was actually compiled; a refused
# knob leaves it at the last value that built, with that value's artifacts removed as well, so nothing
# stale is left on disk either. APTX_GEO_SET rewrites only when the content differs, so the file stays a
# statement about the tree rather than about the last time a recipe ran; the order-only link above is what
# keeps that write from ever costing extra work.
#
# The removal is SKIPPED in a dry run, and it has to be asked for explicitly: $(shell) is not suppressed
# by -n while recipes are, so `make -n aptx-app APTX_H=12` used to delete the bundle and the test
# binaries while printing command lines only (measured). APTX_DRY recognises the three shapes the flag
# takes in MAKEFLAGS on this machine's GNU make 3.81, all measured: a word of its own ("n", from -n or
# --dry-run), glued into the short-option cluster make puts first ("sn" from -sn, "nB" from -Bn), and
# dashed after a long option ("-n", "-sn" following --no-print-directory - which is how test-aptx calls
# its own sub-make, so the case matters twice). Each exclusion in the two tests below is there because a
# real invocation was measured firing it wrongly: --% for --no-print-directory and --jobserver-fds,
# %=% for APTX_H=12 and for the first word of a multi-word override (SIGN_ID="BTBridge Local Signing"
# splits into "SIGN_ID=BTBridge", "Local", "Signing"), $(MAKECMDGOALS) for goals named clean/install and
# %/% for a path argument. The direction of the residue matters: reading a real build as a dry run
# silently disables the invalidation, so every one of those was checked against `make sub`-shaped
# inheritance, where the sub-make sees " --no-print-directory -s" and must NOT read as dry (verified).
# A command-line override carrying a space is not a fourth hazard the word-splitting has to dodge: on
# this machine's GNU make 3.81 the value lives in MAKEOVERRIDES, and the copy that reaches MAKEFLAGS
# keeps the embedded space escaped so the whole thing stays one NAME=value word - `FOO="bar -nv"` thus
# never surfaces `-nv` as a dashed word, and APTX_DRY stays empty under it while a real -n sets it to 1
# (both measured here).
#
# The paths stay quoted because $(BUILD) could be empty if BUILD were ever redefined, and rm -rf '' is
# harmless while rm -rf / is not; nothing here expands to the filesystem root today.
APTX_GEO = $(BUILD)/aptx-geo
APTX_GEO_WANTED = H=$(APTX_H) N=$(APTX_N)
APTX_GEO_TARGETS = '$(BUILD)/tone' '$(BUILD)/test_codec_aptx' '$(BUILD)/test_codec_aptx_asan' \
                   '$(BUILD)/test_aptx_encode' '$(BUILD)/test_aptx_encode_asan' '$(APTX_APP)'

APTX_MF_FIRST := $(filter-out $(MAKECMDGOALS) --% %=%,$(firstword $(MAKEFLAGS)))
APTX_MF_DASH := $(strip $(foreach w,$(MAKEFLAGS),$(if $(filter -%,$(w)),$(if $(findstring --,$(w)),,$(if $(findstring =,$(w)),,$(if $(findstring /,$(w)),,$(if $(findstring n,$(w)),1)))))))
APTX_DRY := $(if $(filter n -n,$(MAKEFLAGS)),1,$(if $(APTX_MF_DASH),1,$(if $(APTX_MF_FIRST),$(if $(findstring n,$(APTX_MF_FIRST)),1))))

$(if $(APTX_DRY),,$(shell if [ "$$(cat '$(APTX_GEO)' 2>/dev/null)" != '$(APTX_GEO_WANTED)' ]; then rm -rf $(APTX_GEO_TARGETS); fi))

# The file needs a rule only so that it EXISTS as an order-only prerequisite on a tree that has never
# recorded a build (a fresh clone, or a -n run that skipped the block above). The content is a deliberate
# non-value: no geometry has been realized, and the file appearing must not claim one. An operator cats
# this to see what the tree holds, so "unknown" is the honest answer before the first aptX artifact is
# built.
$(APTX_GEO): | $(BUILD)
	@printf 'H=unknown N=unknown\n' > $@

# The last line of every recipe that builds one of $(APTX_GEO_TARGETS). Placed right after the compile
# and before any test run: the artifact exists once the compiler returns, and the packet suite is
# expected to fail at H=12, so stamping after the run would lose the record for a build that happened.
APTX_GEO_SET = @if [ "$$(cat '$(APTX_GEO)' 2>/dev/null)" != '$(APTX_GEO_WANTED)' ]; then printf 'H=%s N=%s\n' '$(APTX_H)' '$(APTX_N)' > '$(APTX_GEO)'; fi

aptx-app: $(APTX_APP)

$(APTX_APP): $(APP_SRCS) app/Info.plist $(BLUETOOTH) $(AUDIO) $(CODEC) $(ENGINE) $(HEADERS) \
		$(LDAC_LIB) $(APTX_CODEC) src/codec/aptx_rtp.c | $(BUILD) $(APTX_GEO)
	@if [ "$(HAVE_FFMPEG)" != "1" ]; then \
		echo 'FAIL: libavcodec not found — install ffmpeg (pkg-config libavcodec)'; \
		exit 1; \
	fi
	rm -rf $@ $(BUILD)/BTBridge-aptx.dSYM
	mkdir -p $@/Contents/MacOS
	cp app/Info.plist $@/Contents/Info.plist
	plutil -replace CFBundleName -string 'BTBridge+ (aptX)' $@/Contents/Info.plist
	plutil -replace CFBundleDisplayName -string 'BTBridge+ (aptX)' $@/Contents/Info.plist
	$(CC) $(OBJCFLAGS) $(INCLUDES) $(FFMPEG_CFLAGS) $(APTX_N_FLAG) $(APTX_H_FLAG) -DBTBRIDGE_HAVE_APTX=1 \
		-Iapp -DBTBRIDGE_TEST_HOOKS=$(TEST_HOOKS) \
		$(APP_SRCS) $(BLUETOOTH) $(AUDIO) $(CODEC) $(APTX_CODEC) src/codec/aptx_rtp.c $(ENGINE) $(LDAC_LIB) \
		-o $@/Contents/MacOS/BTBridge $(LDFLAGS) $(APP_FRAMEWORKS) $(FFMPEG_LIBS)
	if [ -d $@/Contents/MacOS/BTBridge.dSYM ]; then mv $@/Contents/MacOS/BTBridge.dSYM $(BUILD)/BTBridge-aptx.dSYM; fi
	$(STRIP) $@/Contents/MacOS/BTBridge
	codesign --force --sign "$(SIGN_ID)" $@
	$(APTX_GEO_SET)

# Developer tools.
tools: $(BUILD)/caps $(BUILD)/tone $(BUILD)/reconnect

$(BUILD)/caps: tools/caps.m src/bluetooth/ClassicSession.m src/bluetooth/avdtp.c src/codec/a2dp_codec.c $(HEADERS) | $(BUILD)
	$(CC) $(OBJCFLAGS) $(INCLUDES) tools/caps.m src/bluetooth/ClassicSession.m src/bluetooth/avdtp.c src/codec/a2dp_codec.c \
		-o $@ $(LDFLAGS) $(FRAMEWORKS)
	$(STRIP) $@

$(BUILD)/tone: tools/tone.m $(BLUETOOTH) $(CODEC) $(HEADERS) $(LDAC_LIB) $(TONE_APTX_SRCS) \
		| $(BUILD) $(APTX_GEO)
	$(CC) $(OBJCFLAGS) $(INCLUDES) $(TONE_APTX_CFLAGS) tools/tone.m $(BLUETOOTH) $(CODEC) $(TONE_APTX_SRCS) $(LDAC_LIB) -o $@ $(LDFLAGS) $(FRAMEWORKS) $(TONE_APTX_LIBS)
	$(STRIP) $@
	$(APTX_GEO_SET)

$(BUILD)/reconnect: tools/reconnect.m | $(BUILD)
	$(CC) $(OBJCFLAGS) $< -o $@ $(LDFLAGS) $(FRAMEWORKS) -framework IOBluetooth
	$(STRIP) $@

# Tests.
$(BUILD)/test_avdtp: tests/test_avdtp.c src/bluetooth/avdtp.c src/bluetooth/avdtp.h \
		tests/avdtp_fixtures.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) tests/test_avdtp.c src/bluetooth/avdtp.c -o $@ $(LDFLAGS)

# Golden baseline of the LDAC SET_CONFIGURATION bytes (spec 002 REQ-5/REQ-7). Links
# ldac_rtp.c to call the real ldac_rtp_config, and avdtp.c to parse the payload back and to
# build it the way the link now does (avdtp_build_set_configuration, plan D-8). Since T3 the
# adapter is in the path too: check_vtable_path_matches_golden runs select_config from
# a2dp_codec_ldac.c / a2dp_codec.c, so the golden links the same codec files the app does.
# No Foundation: the binary pulls in no Obj-C (verified with `nm -u`, which lists no
# Foundation symbols), and it pins constants taken from ldacBT.h and the shared fixtures.
$(BUILD)/test_codec_golden: tests/test_codec_golden.c src/codec/ldac_rtp.c src/codec/ldac_rtp.h \
		src/codec/a2dp_codec.h src/codec/a2dp_codec.c src/codec/a2dp_codec_ldac.c \
		src/bluetooth/avdtp.c src/bluetooth/avdtp.h $(LDAC_DIR)/inc/ldacBT.h \
		tests/avdtp_fixtures.h $(LDAC_LIB) | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) tests/test_codec_golden.c src/codec/a2dp_codec.c src/codec/a2dp_codec_ldac.c \
		src/codec/ldac_rtp.c src/bluetooth/avdtp.c $(LDAC_LIB) -o $@ $(LDFLAGS)

# The vtable contract and its LDAC adapter (spec 002 REQ-1/REQ-2). Every check runs
# production code, so this links the adapter plus what it delegates to: ldac_rtp.c for the
# real encoder calls, avdtp.c for avdtp_parse_codec / a2dp_codec_name on the shared fixture,
# and a2dp_codec.c for the shared matcher the adapter assigns to .matches (plan D-9c) - the
# two codec files that are not in $(CODEC) yet land here (D-9d).
# No $(FRAMEWORKS): the binary pulls in no Obj-C, same as the golden.
$(BUILD)/test_codec_vtable: tests/test_codec_vtable.c src/codec/a2dp_codec.h src/codec/a2dp_codec.c \
		src/codec/a2dp_codec_ldac.c src/codec/ldac_rtp.c src/codec/ldac_rtp.h src/bluetooth/avdtp.c \
		src/bluetooth/avdtp.h $(LDAC_DIR)/inc/ldacBT.h tests/avdtp_fixtures.h $(LDAC_LIB) | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) tests/test_codec_vtable.c src/codec/a2dp_codec.c src/codec/a2dp_codec_ldac.c \
		src/codec/ldac_rtp.c src/bluetooth/avdtp.c $(LDAC_LIB) -o $@ $(LDFLAGS)

# aptX classic configuration selection (spec 003 REQ-1/REQ-4, plan D-F). Links only aptx_rtp.c,
# which includes no <libavcodec/*>: that separation (plan D-C') is what lets this run in `make test`
# on a machine without FFmpeg. The encoder adapter that does call libavcodec is planned as a
# separate target, `make test-aptx` (plan D-C'), and is not here yet. No $(FRAMEWORKS): the binary
# pulls in no Obj-C, like the others.
$(BUILD)/test_codec_aptx: tests/test_codec_aptx.c src/codec/aptx_rtp.c src/codec/aptx_rtp.h \
		src/codec/a2dp_codec.h src/bluetooth/avdtp.h | $(BUILD) $(APTX_GEO)
	$(CC) $(CFLAGS) $(INCLUDES) $(APTX_H_FLAG) tests/test_codec_aptx.c src/codec/aptx_rtp.c -o $@ $(LDFLAGS)
	$(APTX_GEO_SET)

# What our own source endpoint advertises (spec 003 T5, plan D-G): avdtp_build_local_capability, the
# twin of avdtp_build_set_configuration without the two SEID octets. It links the production LDAC
# adapter so the LDAC pin runs on that vtable's real fields instead of on a copy of them, which
# pulls ldac_rtp.c and libldac along - both vendored, so `make test` still asks for no Homebrew
# (plan D-C'). aptx_rtp.h is included for the config bits only; no .c of the aptX layer is linked
# here, and the adapter that needs libavcodec stays in test-aptx. No $(FRAMEWORKS): no Obj-C.
$(BUILD)/test_avdtp_advertise: tests/test_avdtp_advertise.c src/bluetooth/avdtp.c src/bluetooth/avdtp.h \
		src/codec/a2dp_codec.h src/codec/a2dp_codec.c src/codec/a2dp_codec_ldac.c \
		src/codec/ldac_rtp.c src/codec/ldac_rtp.h src/codec/aptx_rtp.h \
		$(LDAC_DIR)/inc/ldacBT.h tests/avdtp_fixtures.h $(LDAC_LIB) | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) tests/test_avdtp_advertise.c src/codec/a2dp_codec.c src/codec/a2dp_codec_ldac.c \
		src/codec/ldac_rtp.c src/bluetooth/avdtp.c $(LDAC_LIB) -o $@ $(LDFLAGS)

# aptX float-to-s32 sample scale (spec 003 REQ-7, plan D-E). No .c is linked at all: f2s32 is
# inline in src/codec/aptx_scale.h and the scale is a pure decision, and that header includes no
# <libavcodec/*>, so this belongs in `test:` rather than in `test-aptx` (plan D-C'). aptx_rtp.h is
# a prerequisite only for APTX_FRAME_SAMPLES, the width of one split; no Obj-C, so no $(FRAMEWORKS).
$(BUILD)/test_aptx_scale: tests/test_aptx_scale.c src/codec/aptx_scale.h src/codec/aptx_rtp.h \
		src/codec/a2dp_codec.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) tests/test_aptx_scale.c -o $@ $(LDFLAGS)

# The encoder adapter, and with it the only test binary in this repo that links libavcodec
# (spec 003 plan D-D/D-E, REQ-7). This is the target plan D-C' exists for: it is deliberately NOT a
# prerequisite of `test:` above, so `make test` still runs on a machine without FFmpeg, while the
# round-trip oracle - which needs the real encoder and the real decoder - runs under `test-aptx`.
# a2dp_codec.c is linked for the shared matcher the vtable assigns to .matches (plan D-9c), and
# aptx_rtp.c for aptx_config_select, which the adapter's select_config delegates to. No
# $(FRAMEWORKS): like the others, this binary pulls in no Obj-C.
$(BUILD)/test_aptx_encode: tests/test_aptx_encode.c $(APTX_CODEC) src/codec/aptx_rtp.c \
		src/codec/a2dp_codec_aptx.h src/codec/aptx_rtp.h src/codec/aptx_scale.h \
		src/codec/a2dp_codec.h src/codec/a2dp_codec.c src/bluetooth/avdtp.h | $(BUILD) $(APTX_GEO)
	$(CC) $(CFLAGS) $(INCLUDES) $(FFMPEG_CFLAGS) $(APTX_N_FLAG) $(APTX_H_FLAG) tests/test_aptx_encode.c $(APTX_CODEC) \
		src/codec/a2dp_codec.c src/codec/aptx_rtp.c -o $@ $(LDFLAGS) $(FFMPEG_LIBS)
	$(APTX_GEO_SET)

# Retry policy for the media-channel open (spec 008 REQ-2). Links avdtp.c for
# avdtp_channel_open_retryable, the same function ClassicSession.m's open loop calls.
# No $(FRAMEWORKS): the binary pulls in no Obj-C, same as the other test binaries.
$(BUILD)/test_channel_retry: tests/test_channel_retry.c src/bluetooth/avdtp.c src/bluetooth/avdtp.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) tests/test_channel_retry.c src/bluetooth/avdtp.c -o $@ $(LDFLAGS)

# Pacing equivalence of the codec-agnostic engine (spec 010 T1, REQ-3 / plan D-D). Pure arithmetic:
# it compares the shared inline in src/engine/engine_pacing.h (the expression the encode loop runs)
# against a transcription of the pkt[12]-sniff formula being deleted from BridgeEngine.m, plus the
# aptX call-count cases. No .c is linked, no Obj-C, no libavcodec - same shape as test_aptx_scale -
# so it belongs in `test:` and runs on a machine without FFmpeg. ldac_rtp.h is a prerequisite only
# for LDAC_RTP_FRAMES (the LDAC frames_per_call), never for a call into the encoder.
$(BUILD)/test_engine_pacing: tests/test_engine_pacing.c src/engine/engine_pacing.h \
		src/engine/media_tx.h src/codec/ldac_rtp.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) tests/test_engine_pacing.c -o $@ $(LDFLAGS)

# Send-queue discipline of the media path (spec 011 T1, REQ-2): one RTP packet in the send queue at a
# time, proven offline over socketpair(AF_UNIX, SOCK_STREAM) against a reader that emulates the
# consumer we measured, plus the absolute-deadline clock. Pure C, no Obj-C, no libavcodec, no radio -
# and no .c linked either: the whole surface is the inline header it is testing, same shape as
# test_engine_pacing above. ldac_rtp.h is NOT a prerequisite because 673 is not in this tree as a
# production constant; the packet length is a test input.
$(BUILD)/test_media_tx: tests/test_media_tx.c src/engine/media_tx.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) tests/test_media_tx.c -o $@ $(LDFLAGS)

$(BUILD)/test_avrcp: tests/test_avrcp.c src/bluetooth/avrcp.c src/bluetooth/avrcp.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) tests/test_avrcp.c src/bluetooth/avrcp.c -o $@ $(LDFLAGS)

# Five-step LDAC ABR controller (spec 015 T1, REQ-1). Pure C, zero Foundation/Obj-C, zero heap.
$(BUILD)/test_ldac_abr: tests/test_ldac_abr.c src/engine/ldac_abr.c src/engine/ldac_abr.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) tests/test_ldac_abr.c src/engine/ldac_abr.c -o $@ $(LDFLAGS)

# Local Mac->BT TX meter formatting and arithmetic (spec 020 T1, REQ-3). Header-only C, zero Obj-C.
$(BUILD)/test_tx_meter: tests/test_tx_meter.c src/engine/tx_meter.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) tests/test_tx_meter.c -o $@ $(LDFLAGS)

# The string guard runs before any test binary and on purpose: a message reworded in A2DPLink.m
# has to fail the target even when every C assertion still passes, because the golden's kErr*
# literals are a transcription and cannot notice by themselves (REQ-7, added by T1's quality
# review). The script's header explains the two normalizations and why it anchors on the Obj-C
# quotes.
#
# Before it, the syntax-only pass (T3 review, I-4). The gate below pins text in a file no test
# binary links - nothing in `test:` compiled A2DPLink.m at all - so the 24 message constants it pins
# were checked as strings and never as code. This line parses that file with the flags the app builds it
# with ($(OBJCFLAGS) is $(WARNINGS) $(OPT) $(PREFIX_MAP) -mmacosx-version-min plus -fobjc-arc, and
# $(INCLUDES) the same search paths as the $(APP) rule) and emits nothing. T4 is the trap it closes:
# once the engine reads the vtable's fields, `test:` would still not have compiled the layer the
# drift gate claims to protect. Measured on this machine: 0 warnings, CONFIG=release and debug.
#
# Spec 010 T5 (REQ-10) closes the gap that comment announced, in three moves.
#
# One: the syntax-only pass takes the two files the drift gate's claims live behind -
# src/engine/BridgeEngine.m, which since T1 reads the vtable's geometry fields, and
# app/AppDelegate.m, which owns the codec menu and the `pkg-config` refusal text - with the flags
# the $(APP) rule actually builds them with ($(OBJCFLAGS) plus -Iapp). Measured: 0 warnings,
# release and debug, about 1.1 s for the pair.
#
# Two: a second, gated pass parses app/AppDelegate.m the way $(APTX_APP) compiles it, with
# -DBTBRIDGE_HAVE_APTX=1, $(FFMPEG_CFLAGS) and the same conditional APTX_N_FLAG/APTX_H_FLAG the
# flavor recipe passes. That branch is the only place in app/ that includes a2dp_codec_aptx.h and
# therefore <libavcodec/*>, so without the flag it was the one layer of the flavor no gate ever
# compiled. It stays behind ifeq(HAVE_FFMPEG,1) on purpose: `make test` must keep working on a
# machine with no Homebrew (REQ-6 case 1), and on that machine the branch cannot be parsed at all.
# Cost measured on this tree: 0.4 s. Because -fsyntax-only emits no artifact, no knob can be
# satisfied by a cached binary here, so unlike the stamped aptX targets this pass needs no stamp.
#
# Three: `make test` now BUILDS the default app, as a prerequisite, and runs
# scripts/check-app-links.sh first. That is a deliberate change in what `make test` costs, and the
# reason is the finding this whole task answers: the guard that does not run protects nothing (E13),
# and a link assertion about $(APP) has to read a binary the current command produced - which is
# what a prerequisite guarantees and a timestamp cannot. The price, measured on this machine: the
# app's own build is ~5.8 s from clean (`make -s`), so a cold `make -s test` runs 7-9 s; a warm one
# is unchanged at ~2 s (three runs: 1.9, 2.5, 4.0 s, against 2.1 s before this change, and an
# up-to-date $(APP) costs make nothing). The script's first assertion is what keeps the prerequisite
# honest: with $(APP) removed from the list, a cold `make -s test` fails there with "run make first"
# (measured) instead of grading a bundle that does not exist.
#
# The script's second argument is $(HAVE_FFMPEG), which decides how the flavor bundle is read: with
# FFmpeg found, a bundle there must link both libraries; with it not found, a bundle there is a
# leftover this command could not have built and the run FAILS - measured: `make PKG_CONFIG=false
# -s test` on a tree holding BTBridge-aptx.app exits 1 naming it. That is the stale-artifact half of
# REQ-10, chosen over a skip on purpose: REQ-6 case 1 starts from `make clean`, so the documented
# no-FFmpeg path is unaffected, and the message names the remedy instead of hiding the bundle.
test: $(BUILD)/test_avdtp $(BUILD)/test_codec_golden $(BUILD)/test_codec_vtable $(BUILD)/test_codec_aptx \
		$(BUILD)/test_avdtp_advertise $(BUILD)/test_aptx_scale $(BUILD)/test_channel_retry \
		$(BUILD)/test_engine_pacing $(BUILD)/test_media_tx $(BUILD)/test_avrcp $(BUILD)/test_ldac_abr \
		$(BUILD)/test_tx_meter \
		$(APP) \
		scripts/check-golden-strings.sh scripts/check-app-links.sh \
		src/bluetooth/A2DPLink.m src/engine/BridgeEngine.m app/AppDelegate.m tests/test_codec_golden.c
	$(CC) -fsyntax-only $(OBJCFLAGS) $(INCLUDES) src/bluetooth/A2DPLink.m
	$(CC) -fsyntax-only $(OBJCFLAGS) $(INCLUDES) -Iapp src/engine/BridgeEngine.m app/AppDelegate.m
ifeq ($(HAVE_FFMPEG),1)
	$(CC) -fsyntax-only $(OBJCFLAGS) $(INCLUDES) $(FFMPEG_CFLAGS) $(APTX_N_FLAG) $(APTX_H_FLAG) \
		-DBTBRIDGE_HAVE_APTX=1 -Iapp app/AppDelegate.m
endif
	$(CC) -fsyntax-only $(OBJCFLAGS) $(INCLUDES) -DBTBRIDGE_HAVE_EXTRA_CODECS=1 -Iapp app/AppDelegate.m
	./scripts/check-app-links.sh "$(BUILD)" $(HAVE_FFMPEG)
	./scripts/check-golden-strings.sh
	./$(BUILD)/test_avdtp
	./$(BUILD)/test_codec_golden
	./$(BUILD)/test_codec_vtable
	./$(BUILD)/test_codec_aptx
	./$(BUILD)/test_avdtp_advertise
	./$(BUILD)/test_aptx_scale
	./$(BUILD)/test_channel_retry
	./$(BUILD)/test_engine_pacing
	./$(BUILD)/test_media_tx
	./$(BUILD)/test_avrcp
	./$(BUILD)/test_ldac_abr
	./$(BUILD)/test_tx_meter

# The FFmpeg-bound aptX suite: the encoder adapter and the round-trip oracle (spec 003 REQ-1,
# REQ-2, REQ-7). Opt-in on purpose - `test:` above never reaches libavcodec (plan D-C').
#
# The missing-FFmpeg guard lives HERE, in the recipe, and it FAILS instead of skipping. Both halves
# are deliberate. A $(error ...) at file scope would take `make` and `make test` down with it for
# everyone without Homebrew; and a recipe that printed "skipped" and exited 0 would turn an absent
# dependency into a green harness, which Art. VI forbids (a test suite that silently skips is worse
# than one that breaks). Message text is fixed so CI greps for it.
#
# The rm -f is what makes APTX_N trustworthy in a warm tree. The knob reaches this build on the command
# line only, so it is not a prerequisite of $(BUILD)/test_aptx_encode and make cannot notice it: without
# the removal, `make test-aptx` (N = 1) followed by `make test-aptx APTX_N=3` answers "is up to date.",
# runs the cached N = 1 binary and prints SNR 67.16 dB as though the knob had been honoured. Passing the
# flag into the compile line (T6 quality review, R2) fixed the cold tree only; a green N = 3 run in a
# warm one is the stale-artifact false green this repo has already paid for once, and the assertions
# cannot tell you the binary predates the flag. The rebuild costs about a second (measured: 1.15 s wall)
# and this target runs a handful of times, so reliability beats incrementality here - `make test`,
# `make tools` and the app stay incremental. Deleting first also means a refused compile leaves no
# older binary behind to run: the next direct ./test_aptx_encode then fails loudly instead of measuring
# the previous N.
#
# APTX_H (spec 010 T4) rides the same path, and the guard above is now belt-and-braces rather than the
# only one: the stamp's parse-time removal deletes $(BUILD)/test_aptx_encode whenever the (H, N) asked for
# differs from the pair it was last built at, so a changed H alone rebuilds it.
# The rm -f stays anyway because the stamp cannot provide the second half of what removal does - after a
# refused compile (APTX_H=13, say) no older binary is left on disk for a direct ./test_aptx_encode to
# run and report as this knob's result.
test-aptx:
	@if [ "$(HAVE_FFMPEG)" != "1" ]; then \
		echo 'FAIL: libavcodec not found — install ffmpeg (pkg-config libavcodec)'; \
		exit 1; \
	fi
	rm -f $(BUILD)/test_aptx_encode
	@$(MAKE) --no-print-directory $(BUILD)/test_aptx_encode
	@./$(BUILD)/test_aptx_encode

# Same suite under ASan/UBSan. Worth having precisely because encode() writes into a caller buffer
# and into buffers of its own sized in create(): the store past APTX_RTP_MAX_PACKET, the planar
# halves and the payload window are exactly what these sanitizers watch, and a "no allocation in
# encode()" claim is only as good as the run that would notice one.
#
# No rm -f needed here, unlike test-aptx: this recipe calls the compiler itself rather than delegating
# to a file target, so nothing can report "is up to date." and the binary cannot predate the APTX_N on
# the command line. Keep it that way if you edit it - turning it into a prerequisite would reintroduce
# the warm-tree trap the removal above exists to close. The APTX_GEO_SET line sits between the compile
# and the run for the same reason it does in test-asan below: this binary is one of the stamped
# artifacts, and a suite that fails at H = 12 must not erase the record of a build that happened.
test-aptx-asan:
	@if [ "$(HAVE_FFMPEG)" != "1" ]; then \
		echo 'FAIL: libavcodec not found — install ffmpeg (pkg-config libavcodec)'; \
		exit 1; \
	fi
	$(CC) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $(PREFIX_MAP) $(INCLUDES) \
		$(FFMPEG_CFLAGS) $(APTX_N_FLAG) $(APTX_H_FLAG) tests/test_aptx_encode.c $(APTX_CODEC) src/codec/a2dp_codec.c \
		src/codec/aptx_rtp.c -o $(BUILD)/test_aptx_encode_asan $(FFMPEG_LIBS)
	$(APTX_GEO_SET)
	./$(BUILD)/test_aptx_encode_asan

# Every test binary in `test:` under ASan/UBSan -- nine today, and the invariant is that the two lists
# stay in step, not that number. The golden variant matters because its localCapabilities
# builder writes built[14] via 14 unchecked built[n++] stores (no capacity guard), and
# ldac_rtp_create is called on paths that today return before its calloc.
test-asan: tests/test_avdtp.c src/bluetooth/avdtp.c src/bluetooth/avdtp.h tests/avdtp_fixtures.h \
		tests/test_codec_golden.c src/codec/ldac_rtp.c src/codec/ldac_rtp.h $(LDAC_DIR)/inc/ldacBT.h \
		tests/test_codec_vtable.c src/codec/a2dp_codec.h src/codec/a2dp_codec.c src/codec/a2dp_codec_ldac.c \
		tests/test_codec_aptx.c src/codec/aptx_rtp.c src/codec/aptx_rtp.h \
		tests/test_avdtp_advertise.c \
		tests/test_aptx_scale.c src/codec/aptx_scale.h \
		tests/test_channel_retry.c src/engine/engine_pacing.h \
		tests/test_engine_pacing.c tests/test_media_tx.c src/engine/media_tx.h \
		tests/test_avrcp.c src/bluetooth/avrcp.c src/bluetooth/avrcp.h \
		tests/test_ldac_abr.c src/engine/ldac_abr.c src/engine/ldac_abr.h \
		tests/test_tx_meter.c src/engine/tx_meter.h $(LDAC_LIB) | $(BUILD)
	$(CC) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $(PREFIX_MAP) $(INCLUDES) \
		tests/test_avdtp.c src/bluetooth/avdtp.c -o $(BUILD)/test_avdtp_asan
	./$(BUILD)/test_avdtp_asan
	# The golden's builder checks write into out[32] and exact[16] at the exact capacity, and
	# the refusal pins are sentinels past the end of info[] - this variant is what proves the
	# builder never stores one byte past out_cap.
	$(CC) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $(PREFIX_MAP) $(INCLUDES) \
		tests/test_codec_golden.c src/codec/a2dp_codec.c src/codec/a2dp_codec_ldac.c \
		src/codec/ldac_rtp.c src/bluetooth/avdtp.c $(LDAC_LIB) \
		-o $(BUILD)/test_codec_golden_asan
	./$(BUILD)/test_codec_golden_asan
	# Runs the adapter's delegation too. Note this does NOT catch an unpaired create/destroy:
	# Darwin's ASan has no leak detector (ASAN_OPTIONS=detect_leaks=1 aborts with "not
	# supported on this platform"), so the pairing in test_codec_vtable.c is by construction.
	# What this variant does cover is a store past the end of a buffer in the wrapper, which is
	# exactly the risk in an encode() that forwards to a length-blind callee.
	$(CC) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $(PREFIX_MAP) $(INCLUDES) \
		tests/test_codec_vtable.c src/codec/a2dp_codec.c src/codec/a2dp_codec_ldac.c src/codec/ldac_rtp.c \
		src/bluetooth/avdtp.c $(LDAC_LIB) -o $(BUILD)/test_codec_vtable_asan
	./$(BUILD)/test_codec_vtable_asan
	# The aptX config selection writes one octet into a caller buffer, and several of its rows hand
	# it a NULL out/out_len or a zero capacity - so this variant is what proves no store happens on
	# those paths. Still no libavcodec: aptx_rtp.c links none. The H knob is threaded here too, so an
	# APTX_H=12 sanitizer run exercises the header block this suite otherwise never compiles.
	$(CC) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $(PREFIX_MAP) $(INCLUDES) \
		$(APTX_H_FLAG) tests/test_codec_aptx.c src/codec/aptx_rtp.c -o $(BUILD)/test_codec_aptx_asan
	$(APTX_GEO_SET)
	./$(BUILD)/test_codec_aptx_asan
	# The advertisement builder stores its element with unchecked out[n++] writes and a memcpy of the
	# information bytes, and the harness then hands those same octets to avdtp_parse_codec, whose own
	# read window is what a wrong length octet would over-run. The exact-capacity case is not here -
	# tests/test_codec_golden_asan covers it, because avdtp_build_set_configuration now delegates
	# its tail to this builder (spec 003 T5).
	$(CC) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $(PREFIX_MAP) $(INCLUDES) \
		tests/test_avdtp_advertise.c src/codec/a2dp_codec.c src/codec/a2dp_codec_ldac.c src/codec/ldac_rtp.c \
		src/bluetooth/avdtp.c $(LDAC_LIB) -o $(BUILD)/test_avdtp_advertise_asan
	./$(BUILD)/test_avdtp_advertise_asan
	# The scale is inline arithmetic on a stack array, but the planar split in this test writes
	# 2 * APTX_FRAME_SAMPLES words and UBSan is what turns a float-cast-overflow (a rounded value
	# past the int32 domain) into a trap instead of a silent wrap. Still no libavcodec.
	$(CC) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $(PREFIX_MAP) $(INCLUDES) \
		tests/test_aptx_scale.c -o $(BUILD)/test_aptx_scale_asan
	./$(BUILD)/test_aptx_scale_asan
	# The retry policy is a pure comparison, but it runs under the same sanitizers so
	# every test binary in `test:` has an ASan/UBSan counterpart.
	$(CC) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $(PREFIX_MAP) $(INCLUDES) \
		tests/test_channel_retry.c src/bluetooth/avdtp.c -o $(BUILD)/test_channel_retry_asan
	./$(BUILD)/test_channel_retry_asan
	# The pacing equivalence is integer/double arithmetic on stack values, but it runs under the
	# same sanitizers so every test binary in `test:` has an ASan/UBSan counterpart (and UBSan is
	# what would trap a float-to-uint64 overflow if a geometry field ever reached it).
	$(CC) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $(PREFIX_MAP) $(INCLUDES) \
		tests/test_engine_pacing.c -o $(BUILD)/test_engine_pacing_asan
	./$(BUILD)/test_engine_pacing_asan
	# Same reason, and a sharper one here: this harness hands write() lengths taken from a table
	# (673, 700, 8388609) next to buffers sized by hand, so a case whose buffer is shorter than the
	# len it passes is exactly the class of test bug ASan catches -- and one of them used to be
	# harmless only because the validation at the top of media_tx_write_packet rejected the call
	# before write() read the buffer. The header is C only, so no new library enters this target.
	$(CC) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $(PREFIX_MAP) $(INCLUDES) \
		tests/test_media_tx.c -o $(BUILD)/test_media_tx_asan
	./$(BUILD)/test_media_tx_asan
	$(CC) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $(PREFIX_MAP) $(INCLUDES) \
		tests/test_avrcp.c src/bluetooth/avrcp.c -o $(BUILD)/test_avrcp_asan
	./$(BUILD)/test_avrcp_asan
	$(CC) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $(PREFIX_MAP) $(INCLUDES) \
		tests/test_ldac_abr.c src/engine/ldac_abr.c -o $(BUILD)/test_ldac_abr_asan
	./$(BUILD)/test_ldac_abr_asan
	$(CC) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $(PREFIX_MAP) $(INCLUDES) \
		tests/test_tx_meter.c -o $(BUILD)/test_tx_meter_asan
	./$(BUILD)/test_tx_meter_asan

install:
	$(MAKE) CONFIG=release
	rm -rf /Applications/BTBridge.app
	cp -R build/release/BTBridge.app /Applications/

clean:
	rm -rf build

.PHONY: all tools test test-aptx test-aptx-asan test-asan aptx-app install clean

# Spec 009 T0 (gate F0): HCI reachability spike. Deliberately NOT part of `all` or `test:` —
# it is a diagnostic, not product code, and it only enumerates/opens IOKit services.
HCI_PROBE = build/release/hci-probe
hci-probe: $(HCI_PROBE)
$(HCI_PROBE): tools/hci_probe.m src/bluetooth/avdtp.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< -framework Foundation -framework IOKit

# Spec 009 T0 stage 2A: takes the HCI slot with bluetoothd out and gives it back in the same
# process. Diagnostic only: not in `all`, not in `test:`, and it calls no external method.
HCI_STAGE2 = build/release/hci-stage2
hci-stage2: $(HCI_STAGE2)
$(HCI_STAGE2): tools/hci_stage2.m | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< -framework Foundation -framework IOKit

# Spec 009 T0' (gate F0): the Skywalk HCI/ACL channel probe. Same isolation as the two spikes above
# and for the same reason stated there — plus a sharper one here: with --freeze this binary stops
# bluetoothd and opens a kernel channel, so it must never be built or run by `make`, `make tools`
# or `make test:`; only `make skywalk-probe` produces it, and only the operator runs it.
# One source, no $(INCLUDES), Foundation + IOKit, exactly the hci-probe/hci-stage2 shape. The one
# difference is deliberate: OBJCFLAGS rather than CFLAGS, because this file is a .m and the tree's
# ARC flag lives there; the sibling spikes predate that need and were compiled without it.
SKYWALK_PROBE = build/release/skywalk-probe
skywalk-probe: $(SKYWALK_PROBE)
$(SKYWALK_PROBE): tools/skywalk_probe.m | $(BUILD)
	$(CC) $(OBJCFLAGS) -o $@ $< -framework Foundation -framework IOKit

# Spec 009 T1 (gate F0b): does the stored BR/EDR link key belong to us too, or only to the
# system's own client? Isolated for the same reason as the probe above, and because it reads
# a keychain: it is built only on demand and never by `make`, `make tools` or `make test:`.
# It prints no secret by construction (accounts are hashed, key material is hidden).
LINKKEY_PROBE = build/release/linkkey-probe
linkkey-probe: $(LINKKEY_PROBE)
$(LINKKEY_PROBE): tools/linkkey_probe.m | $(BUILD)
	$(CC) $(OBJCFLAGS) -o $@ $< -framework Foundation -framework Security

# Unpaced throughput probe with a stall deadline (see tools/burst.m). Diagnostic only: not part
# of `all`, `tools` or `test:`, because it deliberately writes faster than real time.
burst: $(BUILD)/burst
$(BUILD)/burst: tools/burst.m $(BLUETOOTH) $(CODEC) $(HEADERS) $(LDAC_LIB) | $(BUILD)
	$(CC) $(OBJCFLAGS) $(INCLUDES) tools/burst.m $(BLUETOOTH) $(CODEC) $(LDAC_LIB) -o $@ $(LDFLAGS) $(FRAMEWORKS)
