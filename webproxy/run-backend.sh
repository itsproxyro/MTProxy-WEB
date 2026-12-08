#!/usr/bin/env bash
set -euo pipefail

exec_binary=/opt/mtproxy-web/bin/mtproto-proxy
credentials=${CREDENTIALS_DIRECTORY:?systemd credentials are required}
read -r proxy_secret < "$credentials/client-secret"
[[ $proxy_secret =~ ^[0-9a-f]{32}$ ]]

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
    -C 4096 -S "$proxy_secret" "${nat_args[@]}" \
    --aes-pwd "$credentials/proxy-secret" "$credentials/proxy-multi.conf"
