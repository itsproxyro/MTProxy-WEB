#ifndef WEB_SECRET_H
#define WEB_SECRET_H
#include <stddef.h>
size_t web_secret(const char *value, unsigned char bytes[17]);
void base64url(const unsigned char *data, size_t size, char *out);
#endif
