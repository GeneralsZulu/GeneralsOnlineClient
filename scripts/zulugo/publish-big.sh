#!/usr/bin/env bash
# Publish the Zulu GO data archive next to the installers, named by its hash,
# and print the manifest fields the launcher reads (see resolveDataBig in
# launcher/ZuluLauncher.cpp):
#
#   publish-big.sh <archive> <bucket>
#     -> "big_url": "...", "big_sha256": "...", "big_size": "..."
#
# The object is gs://<bucket>/data/<stem>-<sha12><ext>, gzip-encoded so a
# launcher downloads about a third of the bytes (GCS decompresses for a
# client that does not ask for gzip). An object that already exists is the
# same bytes, so it is not uploaded again: a release that does not touch the
# art costs nothing here, and players already holding it download nothing.
set -euo pipefail

big=$1
bucket=$2
GCLOUD=${GCLOUD:-gcloud}

[ -s "$big" ] || { echo "publish-big: $big is missing or empty" >&2; exit 1; }
sha=$(sha256sum "$big" | cut -d' ' -f1)
size=$(stat -c%s "$big")
name=$(basename "$big")
object="data/${name%.*}-${sha:0:12}.${name##*.}"
uri="gs://$bucket/$object"

if "$GCLOUD" storage objects describe "$uri" >/dev/null 2>&1; then
	echo "[big] $uri already published" >&2
else
	"$GCLOUD" storage cp --gzip-local-all "$big" "$uri" >&2
	"$GCLOUD" storage objects update "$uri" --add-acl-grant=entity=AllUsers,role=READER >&2
fi

printf '  "big_url": "https://storage.googleapis.com/%s/%s",\n  "big_sha256": "%s",\n  "big_size": "%s",\n' \
	"$bucket" "$object" "$sha" "$size"
