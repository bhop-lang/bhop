#!/bin/sh
# Native build only. The compiler does not yet select package C dependencies.
set -eu
if [ "$#" -lt 2 ]; then
    echo 'usage: sh pkg/http/build.sh SOURCE OUTPUT [extra bhopc build options]' >&2
    exit 2
fi
root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
source=$1 output=$2
shift 2
bhopc=${BHOPC:-"$root/bootstrap/build/bhopc"}
case $(uname -s) in
    Darwin)
        out=$(CDPATH= cd -- "$(dirname "$output")" && pwd)
        name=bhop_http_tls
        test_flag=
        if [ "${BHOP_HTTP_TLS_TEST_BUILD:-}" = 1 ]; then
            name=bhop_http_tls_test
            test_flag=-DBHOP_HTTP_TLS_TEST_ROOT
        fi
        xcrun clang -fobjc-arc -fblocks -std=c11 -Wall -Wextra -Werror $test_flag \
            -dynamiclib -install_name "$out/lib$name.dylib" \
            "$root/pkg/http/tls-apple.m" -framework Foundation -framework Network \
            -framework Security -o "$out/lib$name.dylib"
        exec "$bhopc" build "$source" -o "$output" "$root/pkg/net/shim.c" \
            -L "$out" -l "$name" "$@"
        ;;
    Linux)
        exec "$bhopc" build "$source" -o "$output" "$root/pkg/net/shim.c" \
            "$root/pkg/http/tls-linux.c" -l ssl -l crypto "$@"
        ;;
    *) echo 'http: no TLS build backend for this host' >&2; exit 2 ;;
esac
