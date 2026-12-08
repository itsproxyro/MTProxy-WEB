#include "relay.h"

#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <stdlib.h>
#include <string.h>

static const unsigned char token_label[] = "tproxy-server-token-v1";
static const unsigned char filter_label[] = "tproxy-server-token-filter-v1";

static bool mac(const unsigned char *key, size_t key_length,
                const unsigned char *message, size_t message_length, unsigned char output[32]) {
  unsigned int length = 0;
  return HMAC(EVP_sha256(), key, (int) key_length, message, message_length, output, &length) != NULL && length == 32;
}

bool configure_auth(struct config *config) {
  unsigned char filter[32];
  if (!mac(config->token_key, KEY_LEN, filter_label, sizeof(filter_label), filter)) return false;
  config->filter = EVP_CIPHER_CTX_new();
  bool good = config->filter && EVP_EncryptInit_ex(config->filter, EVP_aes_128_ecb(), NULL, filter, NULL) == 1 &&
              EVP_CIPHER_CTX_set_padding(config->filter, 0) == 1;
  OPENSSL_cleanse(filter, sizeof(filter));
  return good;
}

void base64url(const unsigned char *data, size_t size, char *out) {
  static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  unsigned bits = 0, acc = 0;
  for (size_t i = 0; i < size; ++i) {
    acc = (acc << 8) | data[i];
    bits += 8;
    while (bits >= 6) {
      bits -= 6;
      *out++ = alphabet[(acc >> bits) & 63];
    }
  }
  if (bits) *out++ = alphabet[(acc << (6 - bits)) & 63];
  *out = '\0';
}

void bridge_capability(const struct config *config, const unsigned char *secret,
                       size_t size, char out[TOKEN_LEN + 1]) {
  unsigned char result[32];
  char message[HOST_LEN + PREFIX_LEN + 96];
  size_t base_length = strlen(config->base);
  if (base_length == 1) {
    snprintf(message, sizeof(message), "tdesktop-web-proxy-bridge-v1\n%s", config->hostname);
  } else {
    snprintf(message, sizeof(message), "tdesktop-web-proxy-bridge-v2\n%s\n%.*s",
             config->hostname, (int) (base_length - 2), config->base + 1);
  }
  if (mac(secret, size, (const unsigned char *) message, strlen(message), result)) {
    base64url(result, sizeof(result), out);
  } else {
    out[0] = '\0';
  }
}

static bool tag(const struct config *config, const unsigned char *nonce, unsigned char out[16]) {
  unsigned char input[16] = {0};
  int written = 0;
  memcpy(input, nonce, 12);
  return EVP_EncryptUpdate(config->filter, out, &written, input, sizeof(input)) == 1 && written == 16;
}

static bool token_mac(const struct config *config, enum token_kind kind,
                      const unsigned char nonce[16], unsigned char output[32]) {
  unsigned char message[sizeof(token_label) + 1 + 16];
  memcpy(message, token_label, sizeof(token_label));
  message[sizeof(token_label)] = (unsigned char) kind;
  memcpy(message + sizeof(token_label) + 1, nonce, 16);
  return mac(config->token_key, KEY_LEN, message, sizeof(message), output);
}

bool make_token(const struct config *config, enum token_kind kind, char out[TOKEN_LEN + 1]) {
  unsigned char bytes[32], filter[16], signature[32];
  if (RAND_bytes(bytes, 12) != 1 || !tag(config, bytes, filter)) return false;
  memcpy(bytes + 12, filter, 4);
  if (!token_mac(config, kind, bytes, signature)) return false;
  memcpy(bytes + 16, signature, 16);
  base64url(bytes, sizeof(bytes), out);
  return true;
}

static int base64_value(unsigned char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '-') return 62;
  return c == '_' ? 63 : -1;
}

enum token_kind classify_token(const struct config *config, struct mg_str token, bool tagged_only) {
  unsigned char bytes[33], filter[16], signature[32];
  if (token.len != TOKEN_LEN || (base64_value((unsigned char) token.buf[TOKEN_LEN - 1]) & 3) != 0 ||
      mg_base64url_decode(token.buf, token.len, (char *) bytes, sizeof(bytes)) != 32) return EXTERNAL;
  if (tagged_only && (!tag(config, bytes, filter) || CRYPTO_memcmp(bytes + 12, filter, 4) != 0)) return EXTERNAL;
  for (enum token_kind kind = BOOTSTRAP; kind <= SESSION; ++kind) {
    if (token_mac(config, kind, bytes, signature) && CRYPTO_memcmp(bytes + 16, signature, 16) == 0) return kind;
  }
  return EXTERNAL;
}

static int hex_value(unsigned char c) {
  if (c >= '0' && c <= '9') return c - '0';
  c |= 32;
  return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static bool contains_secret(const struct config *config, struct mg_str value) {
  char decoded[HEADER_MAX];
  size_t length = 0;
  if (value.len > sizeof(decoded)) return true;
  if (value.len && memchr(value.buf, '%', value.len)) {
    for (size_t i = 0; i < value.len; ++i) {
      int first, second;
      if (value.buf[i] == '%' && i + 2 < value.len &&
          (first = hex_value((unsigned char) value.buf[i + 1])) >= 0 &&
          (second = hex_value((unsigned char) value.buf[i + 2])) >= 0) {
        decoded[length++] = (char) (first * 16 + second);
        i += 2;
      } else {
        decoded[length++] = value.buf[i];
      }
    }
    value = mg_str_n(decoded, length);
  }
  size_t run = 0;
  for (size_t i = 0; i < value.len; ++i) {
    int tail = base64_value((unsigned char) value.buf[i]);
    run = tail < 0 ? 0 : run + 1;
    if (run < TOKEN_LEN || (tail & 3)) continue;
    struct mg_str part = mg_str_n(value.buf + i + 1 - TOKEN_LEN, TOKEN_LEN);
    for (size_t j = 0; j < config->profile_count; ++j) {
      if (CRYPTO_memcmp(part.buf, config->profiles[j].capability, TOKEN_LEN) == 0) return true;
    }
    if (classify_token(config, part, true) != EXTERNAL) return true;
  }
  return false;
}

bool sensitive_metadata(const struct config *config, struct mg_http_message *request) {
  if (contains_secret(config, request->uri) || contains_secret(config, request->query)) return true;
  for (size_t i = 0; i < MG_MAX_HTTP_HEADERS && request->headers[i].name.len; ++i) {
    struct mg_http_header *header = &request->headers[i];
    if (contains_secret(config, header->name) || contains_secret(config, header->value)) return true;
  }
  return false;
}

void digest(struct mg_str data, unsigned char output[32]) {
  mg_sha256_ctx state;
  mg_sha256_init(&state);
  mg_sha256_update(&state, (const unsigned char *) data.buf, data.len);
  mg_sha256_final(output, &state);
}
