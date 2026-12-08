#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
revision=c8adb8b7c6b7fc46c12ae3acb68be9070c26a8e8
archive_sha256=a78b48f536180143dd7005785ca397310c36ee0b132e19949a45d64f586ab549
output=$root/webproxy/build

if [[ $(uname -m) != x86_64 ]]; then
    echo "This MTProxy source uses x86-64 CPU instructions. Build on amd64." >&2
    exit 1
fi

if [[ ${1:-} == --if-needed && -x $output/tproxy-server && -x $output/mtproto-proxy &&
      -f $output/relay-revision && $(< "$output/relay-revision") == "$revision" ]] &&
   make -C "$root" -q objs/bin/mtproto-proxy &&
   cmp -s -- "$root/objs/bin/mtproto-proxy" "$output/mtproto-proxy"; then
    printf 'Using current WEB build in %s\n' "$output"
    exit 0
fi

work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT

download() {
    curl --fail --silent --show-error --location --retry 2 \
        --connect-timeout 10 --max-time 180 --proto '=https' --proto-redir '=https' \
        --output "$2" "$1"
}

verify_sha256() {
    printf '%s  %s\n' "$1" "$2" | sha256sum --check
}

go_bin=${TPROXY_GO:-go}
if ! go_version=$("$go_bin" version 2>/dev/null) ||
   ! [[ $go_version =~ go1\.([0-9]+)([.[:space:]]|$) ]] ||
   (( BASH_REMATCH[1] < 20 )); then
    if [[ -n ${TPROXY_GO:-} ]]; then
        echo "TPROXY_GO must point to a working Go compiler (1.20+)." >&2
        exit 1
    fi
    go_archive=go1.27.4.linux-amd64.tar.gz
    download "https://go.dev/dl/$go_archive" "$work/$go_archive"
    verify_sha256 7226736c2339719cda28fbf3a54d71aa63bcefe376e98cef00034268dab24840 "$work/$go_archive"
    tar -xzf "$work/$go_archive" -C "$work"
    go_bin=$work/go/bin/go
else
    go_bin=$(realpath -- "$(command -v "$go_bin")")
fi

relay_source=$root/webproxy/tproxy-server
if [[ -f $relay_source/go.mod ]]; then
    if [[ $(git -C "$relay_source" rev-parse HEAD 2>/dev/null) != "$revision" ]] ||
       [[ -n $(git -C "$relay_source" status --porcelain --untracked-files=all) ]]; then
        echo "The relay submodule must be clean and at $revision." >&2
        exit 1
    fi
else
    download "https://codeload.github.com/telegramdesktop/tproxy-server/tar.gz/$revision" "$work/relay.tar.gz"
    verify_sha256 "$archive_sha256" "$work/relay.tar.gz"
    tar -xzf "$work/relay.tar.gz" -C "$work"
    relay_source=$work/tproxy-server-$revision
fi

make -C "$root" -j "${BUILD_JOBS:-4}" COMMIT=96cfd2faeeb6f0c98a79b5d2c5f1dc94fdff3806-web
(
    cd -- "$relay_source"
    export CGO_ENABLED=0 GOTOOLCHAIN=local GOFLAGS=-mod=readonly
    "$go_bin" test ./...
    "$go_bin" mod verify
    "$go_bin" build -trimpath -o "$work/tproxy-server" ./cmd/tproxy-server
)

install -d -- "$output"
install -m 0755 -T -- "$root/objs/bin/mtproto-proxy" "$output/mtproto-proxy.new"
install -m 0755 -T -- "$work/tproxy-server" "$output/tproxy-server.new"
mv -fT -- "$output/mtproto-proxy.new" "$output/mtproto-proxy"
mv -fT -- "$output/tproxy-server.new" "$output/tproxy-server"
printf '%s\n' "$revision" > "$output/relay-revision"
printf 'Binaries built in %s\n' "$output"
