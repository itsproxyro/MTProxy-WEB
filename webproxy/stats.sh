#!/usr/bin/env bash
set -euo pipefail

if (( EUID != 0 )); then
    echo "Run this command with sudo." >&2
    exit 1
fi

source_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
app=/opt/mtproxy-stats
settings=/etc/mtproxy-stats
config=$settings/dashboard.json
keyfile=$settings/dashboard.key
unit=mtproxy-stats.service
unit_path=/etc/systemd/system/$unit
umask 077
exec 9>>/run/mtproxy-stats.lock
flock 9

refresh=0
if [[ ! -x $app/bin/mtproxy-stats || ! -f $unit_path || ! -f $app/stats/index.html ||
      ! -f $app/stats/dashboard.css || ! -f $app/stats/dashboard.js ]]; then
    refresh=1
fi
if [[ -x $source_dir/build/mtproxy-stats ]]; then
    if ! cmp -s "$source_dir/build/mtproxy-stats" "$app/bin/mtproxy-stats" ||
       ! cmp -s "$source_dir/systemd/$unit" "$unit_path"; then
        refresh=1
    fi
    for asset in index.html dashboard.css dashboard.js; do
        if ! cmp -s "$source_dir/stats/$asset" "$app/stats/$asset"; then
            refresh=1
        fi
    done
fi
if (( refresh )) && [[ ! -x $source_dir/build/mtproxy-stats ]]; then
    echo "The statistics binary is missing. Build the statistics target during setup." >&2
    exit 1
fi

install -d -m 0755 "$settings"
if [[ ! -e $config ]]; then
    printf '%s\n' '{"listen_port":8080,"native_port":null,"standalone_http":true}' > "$config"
    chmod 0644 "$config"
fi
if [[ ! -e $keyfile ]]; then
    key=$(openssl rand -base64 32 | tr '/+' '_-' | tr -d '=')
    printf '%s\n' "$key" > "$keyfile"
    chmod 0400 "$keyfile"
fi

key=$(<"$keyfile")
port_pattern='"listen_port"[[:space:]]*:[[:space:]]*([0-9]{1,5})[[:space:]]*[,}]'
if [[ ! $key =~ ^[A-Za-z0-9_-]{43}$ || ! $(<"$config") =~ $port_pattern ]]; then
    echo "The dashboard configuration or key is invalid." >&2
    exit 1
fi
port=${BASH_REMATCH[1]}
if (( refresh )); then
    install -d -m 0755 "$app" "$app/bin" "$app/stats"
    install -m 0755 "$source_dir/build/mtproxy-stats" "$app/bin/"
    install -m 0644 "$source_dir"/stats/{index.html,dashboard.css,dashboard.js} "$app/stats/"
    install -m 0644 "$source_dir/systemd/$unit" "$unit_path"
    systemctl daemon-reload
    systemctl restart "$unit"
else
    systemctl start "$unit"
fi
for attempt in {1..10}; do
    if curl -qfsI --max-time 1 --noproxy '*' --config - >/dev/null <<< "url = \"http://127.0.0.1:$port/stats/$key/\""; then
        systemctl enable --quiet "$unit"
        host=127.0.0.1
        read -r -a addresses <<< "$(hostname -I 2>/dev/null || true)"
        for address in "${addresses[@]}"; do
            if [[ $address =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
                host=$address
                break
            fi
        done
        printf 'http://%s:%s/stats/%s/\n' "$host" "$port" "$key"
        exit 0
    fi
    sleep .2
done

echo "The dashboard did not respond. Check journalctl -u $unit." >&2
exit 1
