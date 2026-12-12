#include "secret.h"
#include <ctype.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
  if (bits)
    *out++ = alphabet[(acc << (6 - bits)) & 63];
  *out = '\0';
}

// Length determines the encoding before any prefix is interpreted.
size_t web_secret(const char *value, unsigned char bytes[17]) {
  size_t n = strlen(value);
  if (n == 32 || n == 34) {
    for (size_t i = 0; i < n; i += 2) {
      if (!isxdigit((unsigned char)value[i]) || !isxdigit((unsigned char)value[i + 1]))
        return 0;
      char hex[] = {value[i], value[i + 1], 0};
      bytes[i / 2] = (unsigned char)strtoul(hex, NULL, 16);
    }
    if (n == 32 || bytes[0] == 0xdd)
      return n / 2;
  } else if (n >= 22 && n <= 24) {
    size_t raw = strspn(value, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_");
    if ((raw != 22 && raw != 23) || (n != raw && n != 24) || strspn(value + raw, "=") != n - raw)
      return 0;
    unsigned char input[25] = "========================", decoded[18];
    for (size_t i = 0; i < raw; i++)
      input[i] = value[i] == '-' ? '+' : value[i] == '_' ? '/' : value[i];
    if (EVP_DecodeBlock(decoded, input, 24) != 18)
      return 0;
    size_t size = raw - 6;
    char canonical[24];
    base64url(decoded, size, canonical);
    if (memcmp(value, canonical, raw))
      return 0;
    memcpy(bytes, decoded, size);
    if (size == 16 || bytes[0] == 0xdd)
      return size;
  }
  fprintf(stderr, "Invalid WEB secret. Use 16 bytes or dd plus 16 bytes. Fake-TLS (ee plus key and domain) "
                  "requires native -D.\n");
  return 0;
}
