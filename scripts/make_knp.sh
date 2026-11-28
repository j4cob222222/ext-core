#!/bin/sh -e

# SPDX-FileCopyrightText: Copyright 2026 Lemon-Project
# SPDX-License-Identifier: GPL-3.0-or-later

# Packs the add-on bundle (.knp) and its release index.
#   make_knp.sh <library.so> <version> <min_app> <download base URL> [output folder]
# The bundle is a zip: manifest.json, bin/arm64-v8a/libext.so (stripped) and the source tree of this exact commit (src/) with LICENSE, so every download carries
# the source of its binary. index.json is what the launcher reads first: it names the bundle's URL and sha256.

LIB="$1"; VERSION="$2"; MIN_APP="$3"; BASE="$4"; OUT="${5:-out}"
[ -f "$LIB" ] && [ -n "$VERSION" ] && [ -n "$MIN_APP" ] && [ -n "$BASE" ] || { echo "usage: $0 <library.so> <version> <min_app> <base url> [out]" >&2; exit 2; }
case "$BASE" in https://*) ;; *) echo "the base URL must be https" >&2; exit 2 ;; esac

ID=ext
ABI=arm64-v8a
ENTRY="bin/$ABI/libext.so"
STAGE="$OUT/stage"
rm -rf "$STAGE"
mkdir -p "$STAGE/bin/$ABI"
cp "$LIB" "$STAGE/$ENTRY"
STRIP="${STRIP:-$(ls "${ANDROID_NDK_ROOT:-/nonexistent}"/toolchains/llvm/prebuilt/*/bin/llvm-strip 2>/dev/null | head -n 1)}"
[ -n "$STRIP" ] && "$STRIP" --strip-unneeded "$STAGE/$ENTRY"

SHA=$(sha256sum "$STAGE/$ENTRY" | cut -d ' ' -f 1)
SIZE=$(wc -c < "$STAGE/$ENTRY" | tr -d ' ')
COMMIT=$(git rev-parse --short=12 HEAD)
cat > "$STAGE/manifest.json" <<JSON
{"id":"$ID","version":"$VERSION","abi":"$ABI","upstream_commit":"$COMMIT","sha256":"$SHA","min_app":$MIN_APP,"size":$SIZE,"entry":"$ENTRY"}
JSON

git archive --prefix=src/ HEAD | tar -x -C "$STAGE"
cp LICENSE "$STAGE/LICENSE"
KNP="$OUT/$ID-$VERSION.knp"
rm -f "$KNP"
(cd "$STAGE" && zip -qr "../$ID-$VERSION.knp" manifest.json bin LICENSE src)

BSHA=$(sha256sum "$KNP" | cut -d ' ' -f 1)
BSIZE=$(wc -c < "$KNP" | tr -d ' ')
cat > "$OUT/index.json" <<JSON
{"id":"$ID","version":"$VERSION","abi":"$ABI","url":"$BASE/$ID-$VERSION.knp","bundle_sha256":"$BSHA","size":$BSIZE,"min_app":$MIN_APP}
JSON
rm -rf "$STAGE"
echo "$KNP ($BSIZE bytes, sha256 $BSHA)"
