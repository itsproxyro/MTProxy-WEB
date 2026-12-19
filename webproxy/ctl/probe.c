#include "ctl.h"

#include <curl/curl.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <poll.h>
#include <time.h>

// One short-lived check. Keep bridge credentials out of argv and diagnostics.
struct response {
  char body[65536], token[44];
  size_t used;
  bool websocket, edge;
};

static size_t receive_body(char *ptr, size_t size, size_t count, void *arg) {
  struct response *r = arg;
  size_t n = size * count;
  if (n >= sizeof(r->body) - r->used) return 0;
  memcpy(r->body + r->used, ptr, n);
  r->used += n;
  r->body[r->used] = 0;
  return n;
}

static bool valid_token(const char *s) {
  return strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") == 43;
}

static size_t receive_header(char *ptr, size_t size, size_t count, void *arg) {
  struct response *r = arg;
  size_t n = size * count;
  char line[256];
  if (n >= sizeof(line)) return n;
  memcpy(line, ptr, n);
  line[n] = 0;
  char *s = strchr(line, ':');
  if (!s) return n;
  *s++ = 0;
  s += strspn(s, " \t");
  s[strcspn(s, " \r\n\t")] = 0;
  if (!strcasecmp(line, "X-Session-Token") && strlen(s) == 43 && valid_token(s))
    memcpy(r->token, s, 44);
  if (!strcasecmp(line, "X-Carrier-Mode")) r->websocket = same(s, "websocket");
  if (!strcasecmp(line, "CF-Ray")) r->edge = true;
  return n;
}

static CURL *setup(const char *url, struct curl_slist *resolve) {
  CURL *c = curl_easy_init();
  require(c, "Cannot initialize HTTPS.");
  curl_easy_setopt(c, CURLOPT_URL, url);
  curl_easy_setopt(c, CURLOPT_PROXY, "");
  curl_easy_setopt(c, CURLOPT_RESOLVE, resolve);
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 10L);
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
  curl_easy_setopt(c, CURLOPT_USERAGENT, "MTProxy-WEB/check");
  return c;
}

static long request(const char *url, struct curl_slist *resolve, const char *token,
                    bool remove, struct response *r) {
  static const char hello[9] = {16,0,0,0,0,0,0,1,1};
  struct curl_slist *headers = NULL;
  CURL *c = setup(url, resolve);
  memset(r, 0, sizeof(*r));
  if (token) {
    headers = curl_slist_append(NULL, fmt("Authorization: Bearer %s", token));
    require(headers, "Out of memory.");
    if (remove) {
      curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, "DELETE");
    } else {
      headers = curl_slist_append(headers, "Content-Type: application/octet-stream");
      require(headers, "Out of memory.");
      curl_easy_setopt(c, CURLOPT_POSTFIELDS, hello);
      curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)sizeof(hello));
    }
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
  }
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, receive_body);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, r);
  curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, receive_header);
  curl_easy_setopt(c, CURLOPT_HEADERDATA, r);
  CURLcode code = curl_easy_perform(c);
  long status = 0;
  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
  curl_easy_cleanup(c);
  curl_slist_free_all(headers);
  if (code != CURLE_OK) info(fmt("HTTPS error %d (%s)", (int)code, curl_easy_strerror(code)));
  return code == CURLE_OK ? status : 0;
}

static long long millis(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

// curl CONNECT_ONLY keeps the negotiated TLS transport and certificate checks.
static bool transfer(CURL *c, void *data, size_t size, bool send_data, long long end) {
  curl_socket_t fd;
  if (curl_easy_getinfo(c, CURLINFO_ACTIVESOCKET, &fd) != CURLE_OK || fd == CURL_SOCKET_BAD) return false;
  size_t off = 0;
  while (off < size) {
    size_t done = 0;
    int left = (int)(end - millis());
    if (left <= 0) return false;
    char *p = (char *)data + off;
    CURLcode code = send_data ? curl_easy_send(c,p,size-off,&done) : curl_easy_recv(c,p,size-off,&done);
    if (code == CURLE_AGAIN) {
      struct pollfd descriptor = {.fd = fd, .events = send_data ? POLLOUT : POLLIN};
      if (poll(&descriptor, 1, left) < 1) return false;
    } else if (code != CURLE_OK || !done) return false;
    else off += done;
  }
  return true;
}

static bool upgrade(CURL *c, const char *host, const char *base, const char *token) {
  unsigned char random[28], key[25], digest[20], accept[29];
  if (RAND_bytes(random, sizeof(random)) != 1) return false;
  EVP_EncodeBlock(key, random, 16);
  char *challenge = fmt("%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
  SHA1((unsigned char *)challenge, strlen(challenge), digest);
  EVP_EncodeBlock(accept, digest, 20);
  char *protocol = fmt("tproxy-v1.%s", token);
  char *req = fmt("GET %sapi/v1/ws HTTP/1.1\r\nHost: %s\r\nOrigin: https://%s\r\n"
                  "Connection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
                  "User-Agent: MTProxy-WEB/check\r\nSec-WebSocket-Key: %s\r\n"
                  "Sec-WebSocket-Protocol: %s\r\n\r\n", base,host,host,key,protocol);
  curl_easy_setopt(c, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
  curl_easy_setopt(c, CURLOPT_CONNECT_ONLY, 1L);
  CURLcode code = curl_easy_perform(c);
  if (code != CURLE_OK) {
    info(fmt("WSS transport error %d (%s)", (int)code, curl_easy_strerror(code)));
    return false;
  }
  long long end = millis() + 8000;
  if (!transfer(c, req, strlen(req), true, end)) return false;
  char buf[16384];
  size_t n = 0;
  while (n < 4 || memcmp(buf+n-4, "\r\n\r\n", 4)) {
    if (n == sizeof(buf)-1 || !transfer(c, buf+n, 1, false, end)) return false;
    ++n;
  }
  buf[n] = 0;
  int status = 0;
  if (sscanf(buf, "HTTP/1.1 %3d", &status) != 1) return false;
  info(fmt("WebSocket HTTP %d", status));
  if (status != 101) return false;
  bool accepted = false, echoed = false, ws = false;
  char *rest = buf, *line;
  while ((line = strsep(&rest, "\r\n")) != NULL) {
    char *v = strchr(line, ':');
    if (!v) continue;
    *v++ = 0;
    v += strspn(v, " \t");
    if (!strcasecmp(line,"Sec-WebSocket-Protocol")) echoed = same(v,protocol);
    if (!strcasecmp(line,"Sec-WebSocket-Accept")) accepted = same(v,(char *)accept);
    if (!strcasecmp(line,"Upgrade")) ws = !strcasecmp(v,"websocket");
  }
  if (!accepted || !echoed || !ws) return false;
  unsigned char ping[14] = {0x89,0x88}, pong[10];
  memcpy(ping+2, random+16, 4);
  for (int i=0; i<8; ++i) ping[6+i] = random[20+i] ^ ping[2+i%4];
  return transfer(c,ping,sizeof(ping),true,end) && transfer(c,pong,sizeof(pong),false,end) &&
      pong[0] == 0x8a && pong[1] == 8 && !memcmp(pong+2,random+20,8);
}

void ws_check(const char *host, const char *secret, bool local) {
  unsigned char key[17], digest[32];
  size_t size = web_secret(secret, key);
  char capability[44], *context = fmt("tdesktop-web-proxy-bridge-v1\n%s", host);
  require(size && HMAC(EVP_sha256(),key,(int)size,(unsigned char *)context,strlen(context),digest,NULL),
          "Cannot prepare the WEB check.");
  base64url(digest, sizeof(digest), capability);
  struct curl_slist *resolve = local ? curl_slist_append(NULL,fmt("%s:443:127.0.0.1",host)) : NULL;
  require(!local || resolve, "Cannot select loopback.");
  struct response r;
  long status = request(fmt("https://%s/?bridge=%s",host,capability),resolve,NULL,false,&r);
  info(fmt("%s bridge HTTP %ld, CF-Ray %s",local ? "Loopback TLS" : "Public", status,
           r.edge ? "present" : "absent"));
  const char marker[] = "bootstrap=\"";
  char *value = strstr(r.body, marker);
  require(status == 200 && value, "No relay bridge. Check the website response, profile and cache.");
  value += strlen(marker);
  require(valid_token(value) && value[43] == '"', "Invalid bridge bootstrap.");
  const char *marker_base = fmt("const relayBase=\"https://%s", host);
  const char *base = strstr(r.body, marker_base);
  require(base, "Missing relay bridge base.");
  base += strlen(marker_base);
  const char *end = strchr(base, '"');
  const size_t prefix = sizeof(WORKER_PREFIX) - 1;
  if (end && (size_t)(end - base) > prefix && !strncmp(base, WORKER_PREFIX, prefix)) {
    size_t n = strspn(base + prefix, "0123456789");
    require(n > 0 && n <= 2 && base + prefix + n + 1 == end && end[-1] == '/',
            "Invalid relay worker path.");
  } else {
    require(end == base + 1 && *base == '/', "Invalid relay bridge base.");
  }
  base = fmt("%.*s", (int)(end - base), base);
  char *url = fmt("https://%s%sapi/v1/session", host, base);
  char boot[44];
  memcpy(boot, value, 43);
  boot[43] = 0;
  status = request(url,resolve,boot,false,&r);
  info(fmt("Session HTTP %ld",status));
  require(status == 200 && r.token[0], "Session was not established.");
  char token[44];
  memcpy(token,r.token,44);
  bool ok = false;
  if (r.websocket && r.used == 8 && !memcmp(r.body,"\x11\0\0\0\0\0\0\0",8)) {
    CURL *c = setup(fmt("https://%s%sapi/v1/ws",host,base), resolve);
    ok = upgrade(c,host,base,token);
    curl_easy_cleanup(c);
  }
  long cleanup = request(url, resolve, token, true, &r);
  curl_slist_free_all(resolve);
  require(ok, "WEB handshake or ping failed. Compare origin and public results.");
  info("WELCOME, WebSocket subprotocol and ping/pong passed.");
  if (cleanup != 204) info(fmt("Session cleanup HTTP %ld. Check the DELETE route.",cleanup));
}
