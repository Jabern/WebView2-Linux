#!/bin/sh
# Download Microsoft's public WebView2 SDK (BSD-style license) from NuGet and unpack it
# into sdk/<version>/ at the top of this repository. The tests build against its headers.
#
#   scripts/fetch-sdk.sh [VERSION]     default 1.0.2478.35; the newer-API tests use 1.0.4402.50
set -eu
VERSION="${1:-1.0.2478.35}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DIR="$ROOT/sdk/$VERSION"
mkdir -p "$DIR"
curl -fL --retry 3 -o "$DIR/sdk.nupkg" \
  "https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/$VERSION"
(cd "$DIR" && unzip -q -o sdk.nupkg && rm sdk.nupkg)
echo "WebView2 SDK $VERSION unpacked in $DIR"
