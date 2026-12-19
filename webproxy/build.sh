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

# ZIP overlays and restored checkouts can have timestamps older than objects.
# Verify inputs and previous outputs before trusting an incremental build.
cd "$root"
inputs() {
    sha256sum Makefile {common,crypto,engine,jobs,mtproto,net,vv}/*.[ch] \
        webproxy/{build.sh,stats*.[ch],ctl/*.[ch],relay/{Makefile,*.[ch],bridge.js,vendor/*.[ch]}}
    printf '%s\n' "${SOURCE_DATE_EPOCH:-}" "${CC:-cc}" "${CPPFLAGS:-}" "${CFLAGS:-}" "${LDFLAGS:-}" "${HTTP_HEADERS:-64}"
}
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-$(stat -c %Y mtproto/mtproto-proxy.c)}"
inputs > "$output/.inputs.next"
force=()
if ! cmp -s "$output/.inputs.next" "$output/.inputs" ||
   ! cmp -s "$root/objs/bin/mtproto-proxy" "$output/mtproto-proxy" ||
   ! (cd "$output" && sha256sum -c --status .outputs 2>/dev/null); then
    force=(-B)
fi
make -C "$root" "${force[@]}" -j "${BUILD_JOBS:-4}"
make -C "$root/webproxy/relay" "${force[@]}" all -j "${BUILD_JOBS:-4}"
if ! cmp -s -- "$root/objs/bin/mtproto-proxy" "$output/mtproto-proxy"; then
    install -m 0755 -T -- "$root/objs/bin/mtproto-proxy" "$output/mtproto-proxy.new"
    mv -fT -- "$output/mtproto-proxy.new" "$output/mtproto-proxy"
fi
inputs | cmp -s - "$output/.inputs.next" || { echo "Sources changed while building. Retry." >&2; exit 1; }
(cd "$output" && sha256sum mtproto-proxy tproxy-server webproxyctl mtproxy-stats > .outputs.next)
mv -fT "$output/.outputs.next" "$output/.outputs"
mv -fT "$output/.inputs.next" "$output/.inputs"
printf 'Binaries built in %s\n' "$output"
