#!/bin/bash
# PC: builds and runs the test of the dynamic vibration conversion with the host compiler.
# Signals are generated as data; nothing is played.
set -e
D=$(cd "$(dirname "$0")" && pwd)
O=${TMPDIR:-/tmp}/dynvib_test.$$
gcc -O2 -Wall -Werror -I"$D/../../audio" -o "$O" "$D/dynvib_test.c" "$D/../../audio/dynvib_dsp.c" -lm
"$O"
rc=$?
rm -f "$O"
exit $rc
