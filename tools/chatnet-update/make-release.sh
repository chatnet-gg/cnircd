#!/bin/bash
# Make a signed release directory.  make-release.sh <git_dir> <ref> <version> <seq> <signing_key> <out_dir>   (<version> is x.y.z or x.y.z-N for a fix of a released version)
set -euo pipefail
[ $# = 6 ] || { sed -n 2p "$0"; exit 2; }
GIT=$1; REF=$2; V=$3; SEQ=$4; KEY=$5; OUT=$6/$V
C=$(git -C "$GIT" rev-parse --verify "$REF^{commit}" | cut -c1-8)
mkdir -p "$OUT"
# The scripts already on the nodes (node-build.sh / node-upgrade.sh of 1.5.0) still look for etc/chatnet-{common,clients,webirc,swhois}.conf
# in the source: the standard now lives in standard/. Put copies in the tarball (not in the repository) so those scripts work
# until every node has the new ones. Remove this block when no node runs them any more.
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
git -C "$GIT" archive --format=tar --prefix="cnircd-$C/" -o "$T/src.tar" "$C"
if git -C "$GIT" cat-file -e "$C:standard/common.conf" 2>/dev/null && ! git -C "$GIT" cat-file -e "$C:etc/chatnet-common.conf" 2>/dev/null; then
  mkdir -p "$T/x/cnircd-$C/etc"
  for p in common clients webirc swhois; do git -C "$GIT" show "$C:standard/$p.conf" > "$T/x/cnircd-$C/etc/chatnet-$p.conf"; done
  tar -rf "$T/src.tar" -C "$T/x" "cnircd-$C/etc"
fi
gzip -n -c "$T/src.tar" > "$(realpath "$OUT")/cnircd-$C.tar.gz"
printf 'format=1\nseq=%s\nversion=%s\ncommit=%s\nsha256=%s\n' "$SEQ" "$V" "$C" "$(sha256sum "$OUT/cnircd-$C.tar.gz" | cut -d' ' -f1)" > "$OUT/manifest"
rm -f "$OUT/manifest.sig"
ssh-keygen -q -Y sign -f "$KEY" -n cnircd-release "$OUT/manifest"
echo "release $V (seq $SEQ, $C) in $OUT"
