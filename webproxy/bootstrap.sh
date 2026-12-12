#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
(( EUID == 0 )) || { echo "Run with sudo." >&2; exit 1; }
if [[ ! -x build/webproxyctl ]]; then
    export DEBIAN_FRONTEND=noninteractive
    apt-get update
    apt-get install -y build-essential libssl-dev libcurl4-openssl-dev libjson-c-dev
    make -C relay ctl
fi
exec build/webproxyctl "$@"
