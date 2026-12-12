#!/usr/bin/env bash
set -euo pipefail

exec_binary=/opt/mtproxy-web/bin/mtproto-proxy
credentials=${CREDENTIALS_DIRECTORY:?systemd credentials are required}
read -r proxy_secret < "$credentials/client-secret"
[[ $proxy_secret =~ ^[0-9a-f]{32}$ ]]

# A single systemd credential pins both files to the same generation.
routes=$credentials
if [[ -f $credentials/telegram.bundle ]]; then
    routes=${RUNTIME_DIRECTORY:?missing private runtime directory}
    umask 077
    head -n 1 "$credentials/telegram.bundle" | base64 --decode > "$routes/proxy-secret"
    tail -n +2 "$credentials/telegram.bundle" > "$routes/proxy-multi.conf"
fi

tag_args=()
if [[ -n ${WEB_PROXY_TAG:-} ]]; then
    if [[ ! $WEB_PROXY_TAG =~ ^[0-9a-fA-F]{32}$ ]]; then
        echo "WEB_PROXY_TAG must contain exactly 32 hexadecimal characters." >&2
        exit 2
    fi
    tag_args=(-P "$WEB_PROXY_TAG")
fi

nat_args=()
if [[ -n ${WEB_NAT_INFO:-} ]]; then
    nat_args=(--nat-info "$WEB_NAT_INFO")
fi

backend_port=${WEB_BACKEND_PORT:?missing backend port}
stats_args=(-p "$backend_port")
if [[ -n ${WEB_STATS_PORT:-} ]]; then
    stats_args=(-p "$WEB_STATS_PORT" --http-stats)
fi

exec "$exec_binary" \
    --client-listen-ipv4 127.0.0.1 -H "$backend_port" \
    "${stats_args[@]}" \
    -C 4096 -S "$proxy_secret" "${tag_args[@]}" "${nat_args[@]}" \
    --aes-pwd "$routes/proxy-secret" "$routes/proxy-multi.conf"
