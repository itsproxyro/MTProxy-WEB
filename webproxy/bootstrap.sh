#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
(( EUID == 0 )) || { echo "Run with sudo." >&2; exit 1; }
if ! command -v make >/dev/null || [[ ! -f /usr/include/json-c/json.h || ! -f /usr/include/sqlite3.h ]] ||
   ! dpkg-query -W -f='${db:Status-Status}\n' build-essential libssl-dev libcurl4-openssl-dev libjson-c-dev libsqlite3-dev zlib1g-dev 2>/dev/null |
      awk '$1 != "installed" {exit 1} END {if(NR != 6) exit 1}'; then
    export DEBIAN_FRONTEND=noninteractive
    apt-get update
    apt-get install -y build-essential libssl-dev libcurl4-openssl-dev libjson-c-dev libsqlite3-dev zlib1g-dev
fi
# Run the controller from this checkout even on a previously installed host.
bash build.sh
exec build/webproxyctl "$@"
