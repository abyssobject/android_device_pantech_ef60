#!/bin/bash
# Packs recovery.img into a zip for TWRP or the Lineage Recovery, signed with the public AOSP test key.
# usage: tools/mkzip.sh <source directory> <recovery.img> <output.zip>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "${1:?usage: $0 <source directory> <recovery.img> <output.zip>}" && pwd)
IMG=$(realpath "$2"); OUT=$(realpath -m "$3"); KEY=$TOP/build/make/target/product/security/testkey
HOST=$TOP/out/host/linux-x86
if [ ! -f "$HOST/framework/signapk.jar" ]; then
  (cd "$TOP"; export ALLOW_MISSING_DEPENDENCIES=true; set +eu; source build/envsetup.sh; lunch twrp_ef60-ap2a-eng && m signapk)
fi
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/z/META-INF/com/google/android"
install -m 755 "$HERE/zip/update-binary" "$TMP/z/META-INF/com/google/android/update-binary"
echo '# see update-binary' > "$TMP/z/META-INF/com/google/android/updater-script"
cp "$IMG" "$TMP/z/recovery.img"
(cd "$TMP/z"; sha256sum recovery.img > recovery.sha256; find . -exec touch -d '2009-01-01 00:00:00Z' {} +
 zip -q -X -r "$TMP/unsigned.zip" META-INF recovery.img recovery.sha256)
"$TOP/prebuilts/jdk/jdk17/linux-x86/bin/java" -Djava.library.path="$HOST/lib64" -jar "$HOST/framework/signapk.jar" -w "$KEY.x509.pem" "$KEY.pk8" "$TMP/unsigned.zip" "$OUT"
sha256sum "$OUT"
