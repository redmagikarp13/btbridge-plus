#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# The app link guard of spec 010 REQ-10, run by `make test`.
#
# Until now "`otool -L` on the app is the guard" was prose. It sat in Makefile, in
# src/codec/a2dp_codec_aptx.c:6 and in tests/test_aptx_encode.c:9, and no command anywhere ran
# otool (spec 010 E13). The boundary those comments describe is the one this spec puts a real
# target on: after `make aptx-app` there IS a bundle that links libavcodec, so a $(CODEC) list
# that grows one line would make the product binary require Homebrew with every test still green.
# This script is the check the comments promised. It is deliberately dumb - read a dependency
# list, compare it against two names - so a reader can verify the whole guard in one pass.
#
# Four assertions, in the order they run:
#   1. $(BUILD)/BTBridge.app exists. `make test` now builds it as a prerequisite, so a missing
#      bundle means this command never built one. Missing FAILS instead of exiting 0: a guard
#      that skips reports green for an invariant it did not look at, which is the same reasoning
#      that makes test-aptx refuse rather than skip (constitution Art. VI).
#   2. the default bundle links neither libavcodec nor libavutil. That is the README's promise
#      that the default build needs only the Xcode Command Line Tools, and the reason
#      $(APTX_CODEC) lives outside $(CODEC) at all (spec 003 plan D-C').
#   3. if $(BUILD)/BTBridge-aptx.app exists AND this tree found FFmpeg (argument 2 = 1), that
#      bundle links BOTH libraries. The flavor exists to carry the aptX adapter, so a bundle with
#      that name and no libavcodec cannot do what its name says: the "flavor became a ghost of an
#      older build" case REQ-10 names. Asserting only the default (plan D-G, rejected) would let
#      the flavor's -D and -l lines disappear and leave every gate green.
#   4. a flavor bundle in a tree that did NOT find FFmpeg fails too. `make aptx-app` refuses
#      before rm -rf/mkdir without libavcodec, so a bundle on disk here was produced by a tree
#      that had it, or placed by hand. Stated as a cost, because it is the assertion that can
#      surprise: uninstalling FFmpeg turns `make test` red until the stale bundle is removed, and
#      the message names the remedy. The rule underneath is the one REQ-10 is written from - an
#      artifact the current command could not have built is not evidence about the current
#      command, and quietly ignoring it is the false green this task exists to close.
#
# An absent flavor means no assertion 3 or 4 (the target is opt-in), and the script prints that
# fact rather than saying nothing, so "this half was not checked" is never invisible.
#
# Every dependency list is printed as `otool -L` returned it, not summarised into "ok": the run
# has to be re-readable as evidence for the claim it makes about a binary.
#
# What it does NOT do, said because a guard that overstates itself gets trusted wrongly: it reads
# the artifact on disk, and a Makefile edit moves no prerequisite timestamp. Measured in T5,
# CODEC += $(APTX_CODEC) left `make test` green on a warm tree - the up-to-date $(APP) was never
# relinked, so there was nothing new to read - and only a rebuild made the failure appear. Plan D-H
# keeps the $(APP) rule off-limits this cycle, so tying the guard to the link line it describes is
# backlog (a recorded-command-line stamp, the sibling of the geometry stamp in the Makefile), not
# this script.
#
# Usage: scripts/check-app-links.sh [build-dir] [have-ffmpeg]   (from the repo root)
#   build-dir     directory holding the bundles, i.e. $(BUILD)              default build/release
#   have-ffmpeg   1 when pkg-config found libavcodec and libavutil, else 0   default 0

set -eu

build=${1:-build/release}
have_ffmpeg=${2:-0}

default_bundle="$build/BTBridge.app"
flavor_bundle="$build/BTBridge-aptx.app"
# The two names that may never appear in the default bundle, and must both appear in the flavor.
ffmpeg_libs="libavcodec libavutil"

failed=0

note() { printf '        %s\n' "$1"; }

# Print a bundle's real dependency list. The otool header line (the path) stays in the output so a
# reader can tell which binary each list belongs to. An otool that cannot read the file is a finding
# of its own, not an empty list: measured here, `otool -L` on a text file exits 0 and prints
# "<path>: is not an object file", so a guard that only looked at the exit status would report
# "links neither library" for a binary it never read. Both shapes fail before any assertion runs.
print_deps() {
	if ! deps_text=$(otool -L "$1" 2>&1); then
		echo "FAIL: otool could not read $1"
		printf '%s\n' "$deps_text" | sed -e 's/^/        otool: /'
		exit 1
	fi
	case "$deps_text" in
		*"compatibility version"*) ;;
		*)
			echo "FAIL: otool returned no dependency list for $1, so nothing was verified about it"
			printf '%s\n' "$deps_text" | sed -e 's/^/        otool: /'
			exit 1
			;;
	esac
	printf '==> otool -L %s\n' "$1"
	printf '%s\n' "$deps_text" | sed -e 's/^/    /'
	printf '\n'
}

case "$have_ffmpeg" in
	0|1) ;;
	*)
		echo "FAIL: cannot run the link guard: have-ffmpeg is \"$have_ffmpeg\", not 0 or 1"
		note "the Makefile passes \$(HAVE_FFMPEG); a manual run takes it as the second argument"
		note "usage: scripts/check-app-links.sh [build-dir] [have-ffmpeg]"
		exit 1
		;;
esac

command -v otool >/dev/null 2>&1 || {
	echo "FAIL: otool not found - this guard needs the Xcode Command Line Tools"
	exit 1
}

# The dependencies of $1 naming $2, empty when there are none. grep exits 1 on a clean hit-list,
# hence the `|| true`: "no libavcodec here" is the answer assertion 2 wants, not an error.
lib_lines() {
	otool -L "$1" 2>/dev/null | grep -F -- "$2" || true
}

# --- assertion 1: the default bundle was built -------------------------------------------------
default_bin="$default_bundle/Contents/MacOS/BTBridge"
if [ ! -d "$default_bundle" ] || [ ! -f "$default_bin" ]; then
	echo "FAIL: $default_bundle not found - run make first"
	note "make test builds $(basename "$default_bundle") before this script, so its absence means"
	note "the app was never produced by this tree; a skipped check would print green for a guard"
	note "that looked at nothing, which is the failure mode spec 010 REQ-10 exists to remove"
	exit 1
fi

# --- assertions 2-4 ------------------------------------------------------------------------------
print_deps "$default_bin"

default_bad=""
for lib in $ffmpeg_libs; do
	hit=$(lib_lines "$default_bin" "$lib")
	[ -n "$hit" ] || continue
	default_bad="$default_bad$lib"
	echo "FAIL: the default bundle links $lib, which the product binary must not require"
	printf '%s\n' "$hit" | sed -e 's/^/        dependency: /'
done
if [ -n "$default_bad" ]; then
	note "what pulled it in: a source or a library added to CODEC or to the \$(APP) link line in the"
	note "Makefile. Only \$(APTX_APP) and the FFmpeg-bound aptX targets (tools' TONE_APTX_*, the"
	note "test-aptx recipes) may carry \$(APTX_CODEC) or \$(FFMPEG_LIBS) - see spec 003 plan D-C'."
	note "\`make install\` copies this bundle to /Applications, so a libavcodec here is a Homebrew"
	note "requirement on every machine that installs the app."
	failed=1
fi

if [ ! -d "$flavor_bundle" ]; then
	# The OK line belongs to assertion 2 alone: printing it after that assertion failed would put a
	# sentence in the report that the lines above it just contradicted.
	if [ "$failed" -eq 0 ]; then
		echo "OK: $default_bundle links neither libavcodec nor libavutil"
	fi
	echo "--: $flavor_bundle does not exist, so the flavor half of the guard has nothing to assert"
	note "aptx-app is opt-in; run \`make aptx-app\` and this script again with have-ffmpeg=1"
	exit "$failed"
fi

flavor_bin="$flavor_bundle/Contents/MacOS/BTBridge"
if [ ! -f "$flavor_bin" ]; then
	echo "FAIL: $flavor_bundle exists but has no Contents/MacOS/BTBridge"
	note "a bundle directory without its binary is a build that stopped halfway; the \$(APTX_APP)"
	note "recipe rm -rf's and recreates it, so this shape did not come from a finished run"
	exit 1
fi

print_deps "$flavor_bin"

if [ "$have_ffmpeg" != "1" ]; then
	# Assertion 4, before the content of the list: on a tree with no FFmpeg there is no correct
	# answer for this bundle, so the honest report is the mismatch and the two ways out.
	echo "FAIL: $flavor_bundle exists in a tree that found no libavcodec (have-ffmpeg=$have_ffmpeg)"
	note "the flavor cannot be rebuilt here: make aptx-app refuses without pkg-config's libavcodec,"
	note "so this bundle came from a tree that had FFmpeg (or was made by hand) and its presence"
	note "says nothing about what the current command links. Remove it (make clean, or"
	note "rm -rf \"$flavor_bundle\") or restore ffmpeg, then run the check again."
	exit 1
fi

flavor_missing=""
for lib in $ffmpeg_libs; do
	hit=$(lib_lines "$flavor_bin" "$lib")
	[ -n "$hit" ] && continue
	flavor_missing="$flavor_missing $lib"
	echo "FAIL: the aptX flavor bundle does not link $lib, the only reason it exists"
done
if [ -n "$flavor_missing" ]; then
	note "missing from the list above:$flavor_missing"
	note "what that means: \$(APTX_APP) was built without \$(APTX_CODEC), -DBTBRIDGE_HAVE_APTX=1 or"
	note "\$(FFMPEG_LIBS), so its aptX menu item cannot start aptX while its name claims it can."
	note "Rebuild with \`make aptx-app\` and read the recipe in the Makefile."
	failed=1
fi

if [ "$failed" -eq 0 ]; then
	echo "OK: $default_bundle links neither libavcodec nor libavutil"
	echo "OK: $flavor_bundle links libavcodec and libavutil"
fi
[ "$failed" -eq 0 ] || exit 1
exit 0
