#!/usr/bin/env bash
# Take a kicad-cli archive that was built outside this workflow (the shared Mac mini runs
# macos-arm64 as a fab_pcb job, see the `macos_arm64_archive` input of nightly.yml) and
# repack it under tonight's name so release.sh publishes it with the others.
#
# The archive must match the given SHA-256 and carry the commit being published in
# kicad-cli/KICAD_COMMIT; anything else is refused.
#
# Usage: import-archive.sh <url> <sha256> <commit> <platform> <tag> <out dir>
set -euo pipefail

URL="$1" SHA256="$2" COMMIT="$3" PLATFORM="$4" TAG="$5" OUT="$6"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

case "$URL" in
  https://github.com/fabPlane/*) ;;
  *) echo "::error::refusing an archive from outside github.com/fabPlane: $URL"; exit 1 ;;
esac

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
curl -fsSL --retry 5 -o "$WORK/archive.tar.gz" "$URL"
echo "$SHA256  $WORK/archive.tar.gz" | sha256sum -c -
tar -xzf "$WORK/archive.tar.gz" -C "$WORK"

built="$(tr -d '[:space:]' < "$WORK/kicad-cli/KICAD_COMMIT")"
if [ "$built" != "$COMMIT" ]; then
  echo "::error::the archive was built from $built, not from $COMMIT"
  exit 1
fi
bash "$HERE/archive.sh" "$WORK/kicad-cli" "$PLATFORM" "$TAG" "$OUT"
