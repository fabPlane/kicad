#!/usr/bin/env bash
# Avoid the source checkout only when the scheduled main ref has a matching
# rolling manifest for every requested platform. The full checkout/test/build
# is still required on a manual dispatch, on force, or whenever this probe fails.
# The resolved SHA is pinned for the fallback checkout to avoid ref races.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
sha=""
skip=false
if [[ "${NIGHTLY_EVENT:-}" == schedule && "${FORCE:-}" != true && $# -gt 0 ]]; then
  if candidate="$(gh api "repos/$GH_REPO/git/ref/heads/$NIGHTLY_REF" --jq '.object | select(.type == "commit") | .sha' 2>/dev/null)" &&
     [[ "$candidate" =~ ^[0-9a-f]{40}$ ]]; then
    sha="$candidate"
    work="$(mktemp -d)"
    trap 'rm -rf "$work"' EXIT
    if gh release download nightly --pattern manifest.json --output "$work/manifest.json" 2>/dev/null &&
       python3 "$HERE/manifest.py" is-current "$work/manifest.json" "$sha" "$@" >/dev/null 2>&1; then
      skip=true
      echo "nightly already carries $sha for: $*" >&2
    fi
  fi
fi
printf 'sha=%s\nskip=%s\n' "$sha" "$skip"
