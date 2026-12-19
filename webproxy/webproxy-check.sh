#!/usr/bin/env bash
# Read-only. Uses the loopback admin port from webproxy/start.sh.
# Usage: sudo bash webproxy-check.sh [seconds] [admin_port]
set -euo pipefail
export LC_ALL=C
seconds=${1:-30}
port=${2:-18181}
[[ $seconds =~ ^[1-9][0-9]{0,2}$ && $port =~ ^[1-9][0-9]{0,4}$ ]] && (( seconds <= 300 && port <= 65535 )) ||
  { echo "Use a duration of 1-300 seconds and an admin port of 1-65535." >&2; exit 2; }
admin="http://127.0.0.1:$port"
local_get() {
  curl -q --noproxy '*' -fsS --max-time 3 "$admin/$1"
}
snapshot() {
  local data
  data=$(local_get metrics) || return 1
  [[ $data == *tproxy_sessions_created_total* ]] || return 1
  printf '%s\n' "$data" | awk '$1 ~ /^tproxy_[a-z0-9_]+$/ && $2 ~ /^[0-9]+$/ {print $1, $2}'
}
ready_status() {
  if local_get readyz >/dev/null 2>&1; then echo ready; else echo unavailable; fi
}
start=$(date +%s)
before=$(snapshot) || { echo "Relay metrics unavailable. Check the service and loopback admin port." >&2; exit 1; }
printf 'Backend before test = %s\n' "$(ready_status)"
echo "Try connecting ONE device now. Sampling all WEB traffic for $seconds seconds."
sleep "$seconds"
after=$(snapshot) || { echo "Relay metrics unavailable after the test." >&2; exit 1; }
printf 'Backend after test = %s\n' "$(ready_status)"
awk '
FILENAME == ARGV[1] {old[$1]=$2;next}
{new[$1]=$2}
END {
  if (new["tproxy_process_id"]!=old["tproxy_process_id"] || new["tproxy_process_start_seconds"]!=old["tproxy_process_start_seconds"]) {
    print "Relay restarted. Repeat the test."; exit 1
  }
  printf "Sessions before / after / limit = %d / %d / %d\n",old["tproxy_sessions_active"],new["tproxy_sessions_active"],new["tproxy_sessions_limit"]
  if ("tproxy_streams_limit" in new) {
    printf "Streams / limit = %d / %d, peers / limit = %d / %d, open WebSockets = %d, paused bytes = %d\n",new["tproxy_streams_active"],new["tproxy_streams_limit"],new["tproxy_peers_active"],new["tproxy_peers_limit"],new["tproxy_ws_active"],new["tproxy_ws_waiting_bytes"]
  }
  if (!("tproxy_bridge_issued_total" in new)) print "Original relay. Detailed bridge and WebSocket counters unavailable."
  n=split("bridge_issued bootstrap_full headers_over_30 session_full sessions_created sessions_closed peers_full ws_upgrades ws_handshake_rejected ws_attach_timeouts ws_pauses ws_wait_timeouts ws_drain_timeouts backend_dial_failed ws_rejected ws_timeouts ws_disconnected streams_opened streams_rejected bytes_up bytes_down",keys," ")
  for(i=1;i<=n;i++) {
    key="tproxy_"keys[i]"_total"
    if(key in old && key in new) printf "%-22s %+.0f\n",keys[i],new[key]-old[key]
  }
}' <(printf '%s\n' "$before") <(printf '%s\n' "$after")
# Discard every raw journal line. Counts are hints, not proof of header overflow.
if (( EUID == 0 )) && command -v journalctl >/dev/null; then
  journalctl --since="@$start" --no-pager -u mtproxy-web-relay.service -o cat 2>/dev/null |
    awk '/0000 +[[:xdigit:]][[:xdigit:]] / {
        if(index($0,"GET /?bridge=")) b++
        else if(index($0,"POST /api/v1/ses")) s++
        else if(index($0,"GET /api/v1/ws ")) w++
    } END {printf "Relay parser log matches (bridge/session/ws) = %d/%d/%d\n", b,s,w}' || echo "Relay journal unavailable"
  journalctl --since="@$start" --no-pager -u caddy.service -o cat 2>/dev/null |
    awk '/"status"[[:space:]]*:[[:space:]]*502/ {
        if(index($0,"/?bridge=")) b++
        else if(index($0,"/api/v1/session")) s++
        else if(index($0,"/api/v1/ws")) w++
    } END {printf "Caddy 502 log matches (bridge/session/ws) = %d/%d/%d\n",b,s,w}' || echo "Caddy journal unavailable"
fi
echo "Counters are shared across clients. Missing journal entries do not rule out an error."
