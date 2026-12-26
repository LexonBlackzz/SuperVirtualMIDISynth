#!/bin/sh
# publish.sh <file>: put a build on the download page (the release "latest-build"), in place of the last one.
set -eu
n=$(($(git rev-list --count HEAD) + 100))
page=latest-build
# (Windows and Linux may both want to make it)
gh release view $page >/dev/null 2>&1 || gh release create $page --prerelease --target "$GITHUB_SHA" --title "Build $n" --notes "" || true
gh api -X PATCH "repos/$GITHUB_REPOSITORY/git/refs/tags/$page" -f sha="$GITHUB_SHA" -F force=true >/dev/null
gh release upload $page "$1" --clobber
gh release edit $page --title "Build $n" --notes "$(git log -1 --format=%s)

Built automatically from $(git rev-parse --short HEAD)."
