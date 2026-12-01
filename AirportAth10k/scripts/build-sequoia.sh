#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build the actual AirportItlwm-Sequoia production target. This script never
# installs a kext or writes to an EFI partition.

set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PROJECT_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
ITLWM_ROOT="$PROJECT_ROOT/refport/itlwm"
MAC_KERNEL_SDK_ROOT=\${MAC_KERNEL_SDK_ROOT:-"$PROJECT_ROOT/../Ath10kMac/MacKernelSDK"}
BUILD_ROOT=\${BUILD_ROOT:-"$PROJECT_ROOT/build/sequoia"}
SDK_LINK="$ITLWM_ROOT/MacKernelSDK"
CREATED_SDK_LINK=0

fail() {
    echo "ERROR: $*" >&2
    exit 1
}

cleanup() {
    if [ "$CREATED_SDK_LINK" -eq 1 ]; then
        rm -f "$SDK_LINK"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

[ "$(uname -s)" = "Darwin" ] || fail "AirportItlwm-Sequoia must be built on macOS with Xcode."
command -v xcodebuild >/dev/null 2>&1 || fail "xcodebuild not found; install Xcode or Command Line Tools."
command -v xcrun >/dev/null 2>&1 || fail "xcrun not found."
[ -f "$ITLWM_ROOT/itlwm.xcodeproj/project.pbxproj" ] || fail "Xcode project missing: $ITLWM_ROOT/itlwm.xcodeproj"
[ -f "$ITLWM_ROOT/itlwm.xcodeproj/xcshareddata/xcschemes/AirportItlwm-Sequoia.xcscheme" ] || fail "AirportItlwm-Sequoia shared scheme missing."

case "$MAC_KERNEL_SDK_ROOT" in
    /*) ;;
    *) MAC_KERNEL_SDK_ROOT="$(CDPATH= cd -- "$PROJECT_ROOT/$MAC_KERNEL_SDK_ROOT" 2>/dev/null && pwd)" ||
           fail "MacKernelSDK path does not exist: $MAC_KERNEL_SDK_ROOT" ;;
esac
[ -f "$MAC_KERNEL_SDK_ROOT/Library/x86_64/libkmod.a" ] || fail "MacKernelSDK libkmod.a missing: $MAC_KERNEL_SDK_ROOT/Library/x86_64/libkmod.a"
[ -d "$MAC_KERNEL_SDK_ROOT/Headers" ] || fail "MacKernelSDK Headers missing: $MAC_KERNEL_SDK_ROOT/Headers"

# The Xcode project references MacKernelSDK/Library/x86_64/libkmod.a.
# Reuse an existing checkout/link, or create a temporary ignored symlink.
if [ -e "$SDK_LINK" ] || [ -L "$SDK_LINK" ]; then
    [ -f "$SDK_LINK/Library/x86_64/libkmod.a" ] || fail "Existing $SDK_LINK does not contain the expected MacKernelSDK; refusing to overwrite it."
else
    ln -s "$MAC_KERNEL_SDK_ROOT" "$SDK_LINK"
    CREATED_SDK_LINK=1
fi

mkdir -p "$BUILD_ROOT"
PRODUCTS_ROOT="$BUILD_ROOT/Products"
INTERMEDIATES_ROOT="$BUILD_ROOT/Intermediates"
KEXT="$PRODUCTS_ROOT/Release/Sequoia/AirportItlwm.kext"

echo "Building AirportItlwm-Sequoia (Release, x86_64)"
echo "Project: $ITLWM_ROOT/itlwm.xcodeproj"
echo "MacKernelSDK: $MAC_KERNEL_SDK_ROOT"
echo "Output: $KEXT"

xcodebuild \
    -project "$ITLWM_ROOT/itlwm.xcodeproj" \
    -scheme AirportItlwm-Sequoia \
    -configuration Release \
    -sdk macosx \
    ARCHS=x86_64 \
    ONLY_ACTIVE_ARCH=NO \
    CODE_SIGNING_ALLOWED=NO \
    SYMROOT="$PRODUCTS_ROOT" \
    OBJROOT="$INTERMEDIATES_ROOT" \
    KERNEL_EXTENSION_HEADER_SEARCH_PATHS="$SDK_LINK/Headers" \
    KERNEL_FRAMEWORK_HEADERS="$SDK_LINK/Headers" \
    build

[ -d "$KEXT" ] || fail "xcodebuild succeeded but the expected kext was not found: $KEXT"
sh "$SCRIPT_DIR/check-sequoia-kext.sh" "$KEXT"

echo "Production Sequoia build and bundle checks passed."
echo "No kext was installed and no EFI volume was modified."
