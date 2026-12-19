# MTProxy-WEB release validation

## Multiprocess WEB relay

The release build passed for the native executable, WEB relay, controller and statistics server. Caddy accepted the generated routes. Regressions covered both `plain` and `dd` with `https`, `https-lanes`, `websocket` and `websocket-lanes` through a local Caddy HTTPS listener and a TCP echo backend. The tests checked session creation, data transfer and cleanup. The four local carrier tests also passed with AddressSanitizer and UndefinedBehaviorSanitizer. Separate four-worker runs killed a relay worker and froze a relay worker with open streams. Streams on the other workers kept transferring in both runs and replacement workers accepted new sessions. The supplied Node load driver held 48 sessions and verified echo traffic and cleanup.

The load runs below used loopback, Caddy 2.6.2, TLS, a fresh connection ramp with 32 in-flight setup attempts and one 16 KiB echo transfer per session. Each successful session opened one WebSocket and one backend stream. Setup includes bridge retrieval, `HELLO`, and the WebSocket upgrade. Echo rates count payload once. RSS and FD counts cover relay processes only. Each row is one short run on a shared nine-logical-CPU environment.

| Relay | Concurrent sessions and streams | Setup p50 / p95 / p99 (ms) | Echo p50 / p95 / p99 (ms) | Echo MiB/s | Loaded relay RSS (MiB) | Loaded relay FDs |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Supplied build, one process | 96 | 58.86 / 72.36 / 86.02 | 9.10 / 13.10 / 13.27 | 48.48 | 15.72 | 198 |
| Updated build, one process | 96 | 55.24 / 113.48 / 114.81 | 7.05 / 8.70 / 9.49 | 59.48 | 14.47 | 198 |
| Updated build, 40 workers | 1,000 | 85.30 / 101.29 / 104.55 | 9.46 / 14.80 / 65.90 | 38.21 | 199.60 | 2,206 |
| Updated build, 40 workers | 5,000 | 55.74 / 91.15 / 264.04 | 8.54 / 11.51 / 265.00 | 37.69 | 626.42 | 10,206 |

All four runs completed without setup or transfer errors. At 5,000, the ramp took 10.23 seconds. The relay processes used 4.99 combined CPU seconds from launch through the ramp and echo. After cleanup, active sessions, active streams and accounted carrier bytes returned to zero. Relay FDs returned to 206 and combined RSS dropped to 195.66 MiB. Combined RSS can count shared pages more than once. The 96-session runs varied in setup-tail latency, so the data only describes these samples.

The local runs establish a 5,000-session synthetic result. They did not exercise Telegram RPC, public Cloudflare traffic, actual client builds, a long soak or the 40-physical-core server. The local hard file-descriptor limit was 16,384 per process. A single Caddy handling 10,000 WebSocket tunnels through loopback would need roughly 20,000 socket descriptors before overhead. Validate the remaining stages on a test origin and dedicated generators.

### Run staged tests

Use the documented `websocket` carrier on a disposable deployment and Node.js 22 or later on the load generator. This example reads a local test key for an enabled dd profile. Give remote load generators that key privately. Tests with the default echo size of zero hold real authenticated bridge sessions without sending synthetic MTProto payloads. When the backend is a TCP echo fixture, add an echo size such as `16384` as the last argument.

```bash
BENCH_DOMAIN=webproxy-test.example.com
for sessions in 1000 5000 10000 25000 50000 75000 100000; do
  { printf dd; sudo cat /etc/mtproxy-web/client-secret; } |
    node webproxy/bench.mjs "https://$BENCH_DOMAIN/" "$sessions" 60 32 || break
done
```

For higher stages, split the target across dedicated generators to avoid exhausting client ephemeral ports or generator descriptors. Repeat the selected stage with a longer hold and staggered reconnect bursts. Use verified Telegram clients for uploads and downloads on a Telegram backend. Record setup and echo percentiles alongside Caddy and per-worker CPU, RSS, open FDs, streams and bytes. A WEB session represents one carrier session. It can contain multiple backend TCP streams.

```bash
sudo systemctl show caddy mtproxy-web-relay mtproxy-web-backend -p LimitNOFILE
sudo bash webproxy/webproxy-check.sh 30
curl -fsS http://127.0.0.1:18181/metrics
sysctl fs.file-max net.core.somaxconn net.core.netdev_max_backlog net.ipv4.ip_local_port_range
sysctl net.ipv4.tcp_max_syn_backlog net.ipv4.tcp_rmem net.ipv4.tcp_wmem
ss -s
nstat -az | grep -E 'ListenOverflows|ListenDrops|TCPBacklogDrop'
```

Size Caddy's descriptor limit for both sides of each tunnel plus HTTP and administrative traffic. Check aggregate use against `fs.file-max`. Observe listen queues and drop deltas before changing backlog or NIC settings. Size backend ports, socket memory and keepalive using the measured per-session stream count and the slow-client workload. Apply CPU affinity, IRQ or RSS queue changes only after measuring per-core utilization and the NIC's NUMA placement on the target host.

## Previous release notes

**Status — candidate for a controlled rollout.** The stale executable problem is reproduced by the old control flow and covered by an upgrade test. The Android device failure remains unlocalized before successful bootstrap allocation. No production host or public DNS setting was changed.

Baseline [main at fa0852b](https://github.com/itsproxyro/MTProxy-WEB/tree/fa0852bd6ecb43ce9132c18b90ed0f2c77106a00) was downloaded and its source file contents matched the supplied archive. Line numbers below refer to the baseline unless marked updated. The overlay applies at that repository root. The full archive can be used independently.

## Interpreting the device failure

Windows reported three new bootstraps, sessions and upgrades, with 37 streams. Android reported zero for all four. The local health probe checks the backend. Opening the public homepage checks a different HTTP request. Neither proves that Telegram sent a canonical bootstrap to this relay.

1. In `webproxy/relay/vendor/mongoose.c`, `http_cb` around line 5298 could drop malformed requests before `event_for_listener` in `webproxy/relay/http.c` at line 780 dispatched an HTTP message. Logging was disabled. Zero parser log matches is inconclusive.
2. In that HTTP file, `bridge_profile` at line 84 requires an exact GET, path and canonical query. In `public_request` at line 596, unrecognized credentials can reach the public site and return 200. Recognized credentials in misplaced metadata are protected separately. A case-sensitive Host comparison at lines 99 and 615 could also reject an otherwise equivalent DNS name. The new comparison accepts DNS case variations with optional port 443 and still requires exactly one matching Host. There is no captured evidence that this device sent mixed case.
3. `serve_bridge` at line 138 allocates a bootstrap before delivering JavaScript. For a fresh request reaching that relay, failure inside JavaScript, HELLO, the WebSocket upgrade or the backend would occur after issuance. A cached page, another origin, an earlier rejection or no request can give the same old result. The supplied counters cannot distinguish them. No platform-specific bypass was added.

### Collect the missing evidence

Use the same enabled profile and newly generated link in each app. Keep the link private. Record the client and WebView versions, network, UTC time and edge mode. Use a quiet window on the correct origin. Run this command once for Android and again for Desktop. Start each attempt after the prompt, keep the app foregrounded, then send and receive a small file if connected.

```bash
sudo /opt/mtproxy-web/bin/webproxyctl link --secret-mode plain
sudo bash webproxy/webproxy-check.sh 45
```

Supply the configured admin port as the second argument if it differs from 18181. Use the [counter definitions](relay/README.md) and compare deltas. Repeated checks on busy hosts are aggregate observations.

| First relevant observation | Next check |
| --- | --- |
| No completed HTTP request | Inspect parser, header, body, incomplete and timeout counters. Check DNS A and AAAA, TLS, Caddy routing and edge events at that time. An accepted socket alone cannot identify a request. |
| HTTP increased with no bridge attempt | Check app link handling and whether the correct host, path and query reached the origin. Caddy or an edge may have served a different response. |
| Attempt without issuance | Compare shape, mismatch, Host and bootstrap capacity. Reissue the link from the installed controller and compare locally. Never post the capability. |
| Issuance without session | Look for JS missing, timeout or error reports, rejected HELLO, cookies, token state, saturation or backend readiness. Reports are best effort and cannot detect a script that never ran. |
| Session without WS | Confirm the selected carrier. For WebSocket inspect rejection reasons, missing upgrade and attachment timeout. HTTP mode needs no upgrade. |
| Attachment without traffic | Look at stream opens, backend dial failures, pauses, bytes both ways and disconnect reasons. Test foreground return and network change separately. |

For a staging comparison first use direct DNS and then the proxied mode with the same hostname, certificate and profile. Allow DNS to converge and confirm which origin answered. Changing live DNS or carrier can disrupt users. Keep full URLs, request dumps, credentials, subprotocols, IP addresses, logs and dashboard paths private.

## Client and wire compatibility

Reviewed [protocol v1](https://github.com/telegramdesktop/tproxy-server/blob/c8adb8b7c6b7fc46c12ae3acb68be9070c26a8e8/PROTOCOL.md), [base paths](https://github.com/telegramdesktop/tproxy-server/blob/c8adb8b7c6b7fc46c12ae3acb68be9070c26a8e8/BASE_PATH.md), [Android transport](https://github.com/TelegramMessenger/Telegram-Android/blob/master/TMessagesProj/src/main/java/org/telegram/utils/proxy/WebProxyTransport.java), [Android tester](https://github.com/TelegramMessenger/Telegram-Android/blob/master/TMessagesProj/src/main/java/org/telegram/utils/proxy/WebProxyConnectionTester.java), [Desktop design](https://github.com/telegramdesktop/tdesktop/blob/dev/docs/web-proxy-plan.md), [iOS integration](https://github.com/telegramdesktop/tproxy-server/blob/c8adb8b7c6b7fc46c12ae3acb68be9070c26a8e8/IOS.md) and the [native backend](https://github.com/TelegramMessenger/MTProxy). Client branch links can change. Desktop and iOS findings are based on the published designs. No installed client build was certified.

- Both `tg://webproxy?server=HOST&secret=HEX` and `https://t.me/webproxy?server=HOST&secret=HEX` carry a DNS hostname and secret. Root profiles use 16 bytes or 17 with a leading dd byte. Prefixes on a 16-byte key do not change the mode. The optional path variant encodes slashes as %2F and uses Base64URL with the 0x70 marker. The derivation uses the decoded secret, retaining dd. The root context uses v1 and the path-bound context uses v2. The original root derivation already matched the two reference vectors. The path variant was reviewed but did not receive a device test.
- Android transport lines 229–322 check WebMessage listener support, normalize the host and derive the bridge. The HTTPS GET carries one unpadded 43-character base64url capability. The 32-byte navigation nonce is in the URL fragment and never reaches the server. Do not send it as another query parameter. Lines 457–543 and 631–698 cover WebView setup and initialization. The page installs the callback before sending the native init message. Android can inject its own text adapter when ArrayBuffer support is unavailable. The tester allows 10 seconds for readiness and 20 seconds for its native check. Longer relay retries cannot override those budgets.
- Desktop can use an injected interface or the restricted loopback parent and MessagePort boundary. The reference iOS design uses WKWebView. The frozen fragment name does not identify the OS. Actual support depends on the client build. This relay does not select by User-Agent. It retains HTTPS, CSP, same-origin requests, omitted fetch credentials, no-store responses and the restricted loopback parent. The WS handshake authenticates by session subprotocol and checks Host. There is no new Origin allowlist for clients with differing Origin behavior.
- The bootstrap authorizes a binary HELLO POST. The response supplies WELCOME, a session token, cursor and carrier. A valid retry can return the same live session. A signed token still requires live state. HTTP uses sequenced uploads and cursor-based long polls. WS uses the negotiated session or lane subprotocol. OPEN creates a backend TCP connection, DATA remains opaque and flow credit bounds outstanding data. Established WebSockets must reconnect after loss. Native MTProxy sources, plain/dd/ee modes, -M, -P and IPv6 support are unchanged. Native mode coverage was not rerun.

## Defects and changes

| Area | Finding and correction |
| --- | --- |
| Update | Old `webproxy/ctl/web.c` lines 507–541 started an installed service without calling the installation path used at line 458. Starting an active unit could leave its old process untouched. The old bootstrap could also reuse its controller. Updated `start` near line 542 invokes the checkout upgrade. `activate` near line 362 checks executable device and inode against MainPID, starts or restarts affected units and verifies readiness. |
| Build and recovery | Restored timestamps or an obsolete output could fool incremental builds. A build lock, source and output digests, embedded bridge dependency and temporary output renames protect the normal build. Unchanged files are skipped. Managed changes keep rollback copies and a fingerprinted previous release. A handled activation error restores prior files and service state. This is a per-file transaction with recovery, without power-failure atomicity across all files. |
| HTTP | Fixed DNS case comparison and missing visibility into early rejection. Enforced bounded head and body handling, including early oversized HELLO rejection, incomplete EOF handling and parser error accounting. Kept canonical queries, duplicate credential checks and token validation. Header count defaults to 64, with a separate 16 KiB byte cap. |
| WebSocket | Hardened early validation of masking, flags, control and fragmented frame lengths. Kept HTTP/1.1 version 13, key and Upgrade checks. The bridge now verifies the selected subprotocol. Receive capacity grows in bounded steps and large idle allocations can be released. |
| Bridge | Corrected handling of typed-array ranges, reduced redundant copies and removed an Array.at dependency. Tightened parent checks and isolated lane failures. Added bounded HTTP retry with jitter for transport failures and 429, 502–504, 520–524. Added one optional authenticated diagnostic per unused bootstrap with three allowed codes. The diagnostic route is a local extension. |
| Lifecycle | A main socket timeout could close a session after its stream pass and leave stream records behind. The same tick now reaps them. Closed lanes release resources sooner with bounded ID tracking. New sessions wait for configured backend readiness through a retry response. Active clients retain independent state. |
| Operations | The check script samples the actual process image, resources and stage counters. It counts selected Caddy errors without printing raw records. Use `stats link` privately for the dashboard. Existing keys, SQLite location, timer schedule and Caddy configuration are retained by ordinary upgrades. |

## Install, upgrade and rollback

Use a trusted clean checkout on an amd64 Debian or Ubuntu host with systemd. For the full archive, extract it to an empty directory and enter the repository root. The smaller overlay requires the matching baseline. Keep private, restorable backups of the configuration, installed files, units, Caddyfile and SQLite state before upgrading. Use a maintenance window.

**Fresh install.** Point DNS directly at the host, ensure any AAAA is also correct and reserve TCP 80 and 443. Replace the example hostname. Omit the last two arguments if there is no tag.

```bash
read -r -s -p "Sponsor tag (32 hex digits) " TAG
sudo bash webproxy/start.sh webproxy.example.com --carrier websocket -P "$TAG"
unset TAG
```

**Existing installation.** This builds and installs the local source. It does not fetch remote updates. No new tag, domain, secret or carrier is needed.

```bash
sudo bash webproxy/bootstrap.sh upgrade
sudo /opt/mtproxy-web/bin/webproxyctl check --public
```

Alternatively, `sudo bash webproxy/start.sh webproxy.caddyhub.net` from the new checkout also upgrades the existing installation of that hostname and includes the HTTPS wait. Keep its link output private. Direct upgrade checks local readiness. A later independent public check does not trigger automatic recovery.

**Health and executable identity.** Run the last two probes for the multiplexed websocket profile. The origin probe requires trusted TLS at local Caddy. A private origin CA may need to be trusted locally. Do not bypass certificate validation.

```bash
sudo systemctl is-active caddy mtproxy-web-backend mtproxy-web-relay mtproxy-web-refresh.timer
sudo /opt/mtproxy-web/bin/webproxyctl check --public
pid=$(systemctl show mtproxy-web-relay.service -p MainPID --value)
sudo sha256sum webproxy/build/tproxy-server /opt/mtproxy-web/bin/tproxy-server "/proc/$pid/exe"
sudo readelf -n "/proc/$pid/exe" | grep 'Build ID'
sudo /opt/mtproxy-web/bin/webproxyctl check --websocket --origin
sudo /opt/mtproxy-web/bin/webproxyctl check --websocket
```

All three hashes should match after deployment. Repeat with a fresh PID if a restart occurs. The probes check protocol readiness, not file transfer through Telegram.

**Software rollback.** Use the newer checkout. One changed release is retained under `/etc/mtproxy-web/software.previous`. Changes to recorded files since the upgrade can block restoration. Use the independent backup in that case. The separate `rollback` action restores a previous Telegram routes/key pair only.

```bash
sudo ./webproxy/build/webproxyctl rollback-software
sudo /opt/mtproxy-web/bin/webproxyctl check --public
```

### Caddy and Cloudflare

Keep TLS verified on both legs, use Full (strict) when proxied and preserve the correct Host, SNI, method, query, Authorization and WebSocket subprotocol. Enable [WebSockets](https://developers.cloudflare.com/network/websockets/). Caddy terminates HTTPS and proxies to the loopback HTTP listener. Visitor HTTP/2 or HTTP/3 does not mean that the relay receives that protocol. The tested upgrade on the relay leg is HTTP/1.1. Do not route on untrusted forwarded headers.

Bypass caching and response transformations for the bridge query, API paths under the configured base and private statistics. Avoid redirect, script injection, forced compression or challenge rules on those requests. Keep public site protections in place. Honor `Cache-Control: no-store, no-transform` and retain long-poll timeouts above 25 seconds with margin. An idle edge or network transition can still close a socket. Review edge and Caddy events for 400/403, rate limits and 5xx responses before adjusting rules. Redact query parameters, private paths, authorization and subprotocol headers in any external logging system. The local checker does not sanitize existing upstream logs.

## Observed results

Tests ran on Linux using local sockets, test keys and an echo backend. The release build and an incremental rebuild passed, as did shell syntax and JavaScript parsing. The archives contain source only.

| Run | Observed result |
| --- | --- |
| Relay integration | Passed eight relay launches covering plain and dd, malformed queries, Host case, 45 extra headers, excess and duplicate headers, partial and chunked bodies, token state, diagnostic replay, HELLO, limits, WS fragments, interleaved control frames, coalescing, HTTP replay, both lane modes, backend loss, recovery and refusal while unready. |
| C flow regression | Pause, one-time resume, main timeout and zero residual stream records passed. Valgrind reported zero errors and zero bytes outstanding. |
| Memory checks | ASan and UBSan suite passed with leak detection disabled because LeakSanitizer could not run under the environment's tracing restrictions. Separate Valgrind 3.24 runs for all eight relay processes reported zero errors and all heap blocks freed. No ThreadSanitizer result. |
| Browser | Chromium 156.0.8078.129 and local Caddy 2.6.2 passed 12 combinations. Four carriers crossed with a simulated injected binary interface, a real loopback MessagePort and a simulated native interface using the Base64 script extracted from the Android source. Verified WELCOME and three echoed bytes. The browser fixture uses a temporary certificate and its public key pin. |
| Installer | Passed isolated install, trusted local TLS, WSS, repeated start from an older relay, byte comparison, no-op upgrade, restart and readiness fault injection, automatic recovery and manual rollback. Configuration, profile, key and backend environment hashes survived. Real Caddy and relay ran in namespaces with simulated systemctl, Telegram downloads and backend. This did not exercise a live systemd manager or a populated dashboard database. |
| Short soak | Final run passed 90 seconds and 349 rounds. An earlier build passed 150 seconds and 581 rounds. Peak 128 sessions comprised 126 responding clients, a slow reader and one unattached session. Checked reconnects, partial HTTP, attach and idle timeouts, then zero active sessions, streams and accounted bytes. This is not a day-long soak. |

### Before and after

Medians of three alternating runs per build and workload. Open multiplexed loopback WS connections, one stream per client, up to 32 driving threads, no Caddy, no TLS, local Python echo. Throughput counts payload once. Latency is send-to-echo per transfer. CPU is relay process seconds during transfers. RSS is sampled after transfers before closing sockets. FD counts are before, loaded and after cleanup.

| Workload | Build | MiB/s | p50 ms | p95 ms | CPU s | RSS KiB | Setup s | FDs |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| 64 × 25 × 32 KiB | Original | 22.28 | 43.97 | 49.05 | 0.41 | 14204 | 0.353 | 6 / 134 / 6 |
| 64 × 25 × 32 KiB | Updated | 22.41 | 43.88 | 48.53 | 0.41 | 14864 | 0.415 | 6 / 134 / 6 |
| 8 × 12 × 512 KiB | Original | 121.23 | 25.32 | 72.74 | 0.33 | 14076 | 0.051 | 6 / 22 / 6 |
| 8 × 12 × 512 KiB | Updated | 133.49 | 24.74 | 44.49 | 0.30 | 13312 | 0.061 | 6 / 22 / 6 |

Small transfers were nearly unchanged. Setup was slower in both workloads and the 64-client RSS sample rose by 660 KiB. Larger transfers improved in this local test. Connected idle CPU samples ranged from 0 to 0.02 CPU seconds over one second. The sample is too short for idle cost estimates. Host scheduling and the driver affect these numbers. No TCP tuning or capacity increase was inferred.

### Reproduce

From the repository root, use a disposable Linux test host. Python, Playwright, Chromium and analysis tools are test dependencies only. Browser testing needs free loopback port 443 with permission to bind. Supply a trusted source copy to exercise the Android shim. The installer test requires Caddy, user namespaces and mount, PID and network isolation. Use the original checkout's built relay for OLD. Run the two benchmark commands with each build three times.

```bash
bash webproxy/build.sh
bash webproxy/tests/flow.sh
python3 webproxy/tests/relay.py
python3 webproxy/tests/relay.py --soak 90
python3 webproxy/tests/relay.py --bench 64 --loops 25
python3 webproxy/tests/relay.py --bench 8 --loops 12 --size 524288
ANDROID_TRANSPORT=/path/to/WebProxyTransport.java CHROMIUM=/path/to/chromium python3 webproxy/tests/browser.py
OLD=/path/to/original/webproxy/build/tproxy-server
TEST_READINESS_FAILURE=1 bash webproxy/tests/install.sh "$OLD"
make -C webproxy/relay ../build/asan OUT=../build/asan OBJECT_DIR=../build/instrumented \
  CFLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" \
  LDFLAGS="-fsanitize=address,undefined -no-pie"
ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 python3 webproxy/tests/relay.py --binary webproxy/build/asan
valgrind --leak-check=full --error-exitcode=99 webproxy/build/relay/flow-test
```

For the integration memory check, pass an executable wrapper to `--binary` that runs `exec valgrind --leak-check=full --error-exitcode=99 /absolute/path/to/tproxy-server "$@"`. Use matching debug symbols for the system C library.

## Capacity and remaining work

The relay runs one event loop with a 25 ms maximum poll wait. Session lookups, per-session stream lookup and periodic scans are linear in their respective lists. Bootstrap storage has 4096 slots. Native backend workers do not parallelize this relay. Defaults are 128 sessions, configurable between 1 and 1024, 128 streams per session, 4096 global live streams, 3072 public and 32 admin peers, 16384 relay descriptors. Each active stream needs a backend socket in addition to carrier sockets. The 32 MiB session and 512 MiB global accounting limits exclude other allocations and kernel buffers. These are bounds, not a per-user RAM estimate.

Saturation can defer admission with 503, refuse streams or close peers. Shutdown allows a bounded 500 ms WS flush. A process restart loses in-memory sessions. For expansion, benchmark multiple independent hostnames and backends, retaining session affinity across bootstrap, HTTP and WS requests. Measure backend RPC availability, Caddy and relay CPU, RSS, FD headroom, queue pressure and reconnect bursts before changing limits.

Before broad release, validate actual Android, Desktop and supported iOS builds, foreground changes, slow and lossy mobile links, direct and proxied DNS, public TLS and HTTP/3, sustained uploads and downloads, a real systemd upgrade with historical stats, restart storms and at least a day of representative traffic. Partial delivery was exercised but kernel short writes were not deterministically forced. No evidence supports 100,000–200,000 simultaneous connections.

## Source inventory

### Modified (16)

- `webproxy/README.md`
- `webproxy/bootstrap.sh`
- `webproxy/build.sh`
- `webproxy/ctl/ctl.h`
- `webproxy/ctl/files.c`
- `webproxy/ctl/main.c`
- `webproxy/ctl/web.c`
- `webproxy/relay/Makefile`
- `webproxy/relay/README.md`
- `webproxy/relay/bridge.js`
- `webproxy/relay/http.c`
- `webproxy/relay/relay.h`
- `webproxy/relay/state.c`
- `webproxy/relay/vendor/mongoose.c`
- `webproxy/relay/vendor/mongoose.h`
- `webproxy/webproxy-check.sh`

### Added (6)

- `webproxy/VALIDATION.md`
- `webproxy/tests/browser.py`
- `webproxy/tests/flow.c`
- `webproxy/tests/flow.sh`
- `webproxy/tests/install.sh`
- `webproxy/tests/relay.py`

No source files were deleted. Generated objects, test logs, local dependencies and binaries are excluded from both packages.
