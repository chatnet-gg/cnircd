#!/bin/bash
# Make a signed release directory.  make-release.sh <git_dir> <ref> <version> <seq> <signing_key> <out_dir>   (<version> is x.y.z or x.y.z-N for a fix of a released version)
set -euo pipefail
[ $# = 6 ] || { sed -n 2p "$0"; exit 2; }
GIT=$1; REF=$2; V=$3; SEQ=$4; KEY=$5; OUT=$6/$V
C=$(git -C "$GIT" rev-parse --verify "$REF^{commit}" | cut -c1-8)
mkdir -p "$OUT"
git -C "$GIT" archive --format=tar.gz --prefix="cnircd-$C/" -o "$(realpath "$OUT")/cnircd-$C.tar.gz" "$C"
printf 'format=1\nseq=%s\nversion=%s\ncommit=%s\nsha256=%s\n' "$SEQ" "$V" "$C" "$(sha256sum "$OUT/cnircd-$C.tar.gz" | cut -d' ' -f1)" > "$OUT/manifest"
rm -f "$OUT/manifest.sig"
ssh-keygen -q -Y sign -f "$KEY" -n cnircd-release "$OUT/manifest"
echo "release $V (seq $SEQ, $C) in $OUT"
