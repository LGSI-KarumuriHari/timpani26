#!/bin/bash
# SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
# SPDX-License-Identifier: MIT
#
# Build the release-mode binary of a component and package it as a tarball
# with a SHA-256 checksum in dist/packages/.
#
# Usage: package.sh <component> <arch-label>
#   component   component to package (e.g. timpani-o)
#   arch-label  only used in the file name (e.g. amd64, arm64)
#
# Output:
#   <component>-<VERSION>-linux-<arch>.tar.gz
#   <component>-<VERSION>-linux-<arch>.tar.gz.sha256
#
# The tarball contains the cmake install tree (e.g. usr/bin/timpani-o), so it
# can be extracted with `tar -xzf <file> -C /`.
set -euo pipefail

COMPONENT="${1:?usage: package.sh <component> <arch-label>}"
ARCH="${2:?usage: package.sh <component> <arch-label>}"

PROJECT_ROOT="${GITHUB_WORKSPACE:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
cd "$PROJECT_ROOT"

VERSION="$(tr -d '[:space:]' < VERSION)"
OUT_DIR="$PROJECT_ROOT/dist/packages"
STAGE="$PROJECT_ROOT/dist/stage/$COMPONENT"
NAME="${COMPONENT}-${VERSION}-linux-${ARCH}"

export BUILD_DIR="$PROJECT_ROOT/dist/build/${COMPONENT}-release"
export BUILD_TYPE=Release
export BUILD_TESTS=OFF

rm -rf "$BUILD_DIR" "$STAGE"
mkdir -p "$OUT_DIR" "$STAGE"

"$PROJECT_ROOT/scripts/cpp/build.sh" "$COMPONENT"

DESTDIR="$STAGE" cmake --install "$BUILD_DIR" --prefix /usr

tar -czf "$OUT_DIR/$NAME.tar.gz" -C "$STAGE" .
(cd "$OUT_DIR" && sha256sum "$NAME.tar.gz" > "$NAME.tar.gz.sha256")

echo "Created $OUT_DIR/$NAME.tar.gz"
tar -tzf "$OUT_DIR/$NAME.tar.gz"
