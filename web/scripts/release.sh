#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# release.sh <the page as one file> <commit>: puts it in the release "player", always under the same address:
# https://github.com/<repository>/releases/download/player/baretooth-player.html. Needs gh and GH_REPO=<owner>/<name>
set -euo pipefail
page=$1 commit=$2
dir=$(mktemp -d)
cp "$page" "$dir/baretooth-player.html"
notes="Download \`baretooth-player.html\` and open it in Chrome, Edge or Firefox. It installs the player on an ESP32-C3, S3 or C6 \
and plays your music on Bluetooth headphones: [how to try it](https://github.com/$GH_REPO#try-it-in-your-browser).

Built from $commit."
if gh release view player > /dev/null 2>&1; then
  gh api -X PATCH "repos/$GH_REPO/git/refs/tags/player" -f sha="$commit" -F force=true > /dev/null
  gh release upload player "$dir/baretooth-player.html" --clobber
  gh release edit player --notes "$notes"
else
  gh release create player "$dir/baretooth-player.html" --prerelease --target "$commit" --title "Web player" --notes "$notes"
fi
