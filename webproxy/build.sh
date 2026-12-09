#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
output=$root/webproxy/build

if [[ $(uname -m) != x86_64 ]]; then
    echo "This MTProxy source uses x86-64 CPU instructions. Build on amd64." >&2
    exit 1
fi

install -d -- "$output"
exec 9>"$output/.lock"
flock 9

make -C "$root" -j "${BUILD_JOBS:-4}" COMMIT=96cfd2faeeb6f0c98a79b5d2c5f1dc94fdff3806-web
make -C "$root/webproxy/relay" -j "${BUILD_JOBS:-4}"
if ! cmp -s -- "$root/objs/bin/mtproto-proxy" "$output/mtproto-proxy"; then
    install -m 0755 -T -- "$root/objs/bin/mtproto-proxy" "$output/mtproto-proxy.new"
    mv -fT -- "$output/mtproto-proxy.new" "$output/mtproto-proxy"
fi
printf 'Binaries built in %s\n' "$output"
