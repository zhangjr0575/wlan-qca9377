#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Validate the generated Sequoia production kext bundle without loading it.

set -eu

KEXT=\${1:-}
[ -n "$KEXT" ] || {
    echo "usage: $0 /path/to/AirportItlwm.kext" >&2
    exit 2
}
[ -d "$KEXT" ] || {
    echo "ERROR: kext bundle not found: $KEXT" >&2
    exit 1
}

PLIST="$KEXT/Contents/Info.plist"
[ -f "$PLIST" ] || {
    echo "ERROR: Info.plist missing: $PLIST" >&2
    exit 1
}
command -v plutil >/dev/null 2>&1 || {
    echo "ERROR: plutil not found." >&2
    exit 1
}
command -v lipo >/dev/null 2>&1 || {
    echo "ERROR: lipo not found." >&2
    exit 1
}
PLIST_BUDDY=/usr/libexec/PlistBuddy
[ -x "$PLIST_BUDDY" ] || {
    echo "ERROR: PlistBuddy not found." >&2
    exit 1
}

fail() {
    echo "ERROR: $*" >&2
    exit 1
}
plist_value() {
    "$PLIST_BUDDY" -c "Print $2" "$PLIST" 2>/dev/null
}

plutil -lint "$PLIST" >/dev/null || fail "Info.plist is invalid."

BUNDLE_ID=$(plist_value "$PLIST" ":CFBundleIdentifier") || fail "CFBundleIdentifier missing."
[ "$BUNDLE_ID" = "io.github.airportath10k.AirportAth10kRef" ] || fail "Unexpected bundle identifier: $BUNDLE_ID"

EXECUTABLE=$(plist_value "$PLIST" ":CFBundleExecutable") || fail "CFBundleExecutable missing."
[ -n "$EXECUTABLE" ] || fail "CFBundleExecutable is empty."
BINARY="$KEXT/Contents/MacOS/$EXECUTABLE"
[ -f "$BINARY" ] || fail "kext executable missing: $BINARY"

ARCHS=$(lipo -archs "$BINARY") || fail "Unable to inspect kext executable architectures."
[ "$ARCHS" = "x86_64" ] || fail "Expected an x86_64-only executable, got: $ARCHS"

CONTROLLER_ID=$(plist_value "$PLIST" ":IOKitPersonalities:NetworkController:CFBundleIdentifier") || fail "NetworkController personality missing."
[ "$CONTROLLER_ID" = "$BUNDLE_ID" ] || fail "NetworkController bundle identifier mismatch."
CONTROLLER_CLASS=$(plist_value "$PLIST" ":IOKitPersonalities:NetworkController:IOClass") || fail "NetworkController IOClass missing."
[ "$CONTROLLER_CLASS" = "AirportItlwm" ] || fail "Unexpected controller class: $CONTROLLER_CLASS"

PCI_MATCH=$(plist_value "$PLIST" ":IOKitPersonalities:itlwm:IOPCIMatch") || fail "PCI match personality missing."
case " $PCI_MATCH " in
    *"0x0042168c"*) ;;
    *) fail "QCA9377 PCI ID 0x0042168c is not present in IOPCIMatch." ;;
esac

for dependency in \
    "com.apple.iokit.IO80211Family" \
    "com.apple.iokit.IONetworkingFamily" \
    "com.apple.iokit.IOSkywalkFamily"
do
    plist_value "$PLIST" ":OSBundleLibraries:$dependency" >/dev/null ||
        fail "Required kernel dependency missing: $dependency"
done

echo "OK: $KEXT"
echo "  Bundle: $BUNDLE_ID"
echo "  Architecture: $ARCHS"
echo "  PCI match: 0x0042168c"
echo "  IO80211 / IONetworking / Skywalk dependencies: present"
shasum -a 256 "$BINARY"
