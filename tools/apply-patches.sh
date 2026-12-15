#!/bin/bash
# Applies patches/<project>/*.patch of this tree to the OrangeFox sources. A patch that is already in
# the history is skipped, so it can run again.
# usage: tools/apply-patches.sh <source directory>
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
TOP=$(cd "${1:?usage: $0 <source directory>}" && pwd)
cd "$HERE/patches"
find . -name '*.patch' | sort | while read -r p; do
  p=${p#./}; project=$(dirname "$p")
  subject=$(git mailinfo /dev/null /dev/null < "$p" | sed -n 's/^Subject: //p')
  # No pipe: grep -q ends at the first match, git gets SIGPIPE and pipefail reports "not found"
  have=$(git -C "$TOP/$project" log -100 --format=%s)
  if grep -qxF -e "$subject" <<< "$have"; then
    echo "have    $project: $subject"; continue
  fi
  git -C "$TOP/$project" -c user.name=ef60 -c user.email=ef60@localhost am -q "$PWD/$p" ||
    { git -C "$TOP/$project" am --abort; echo "FAILED  $p" >&2; exit 1; }
  echo "applied $project: $subject"
done
