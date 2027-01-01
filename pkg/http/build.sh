#!/bin/sh
# Compatibility entry point. Native dependencies come from package manifests.
set -eu
if [ "$#" -lt 2 ]; then
    echo 'usage: sh pkg/http/build.sh SOURCE OUTPUT [extra bhopc build options]' >&2
    exit 2
fi
root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
source=$1 output=$2
shift 2
bhopc=${BHOPC:-"$root/bootstrap/build/bhopc"}
exec "$bhopc" build "$source" -o "$output" "$@"
