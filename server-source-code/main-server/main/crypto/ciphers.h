// this file declares the supported ciphers and hash functions

#ifndef LEMON_CIPHERS_H
#define LEMON_CIPHERS_H

#include <stddef.h>
#include "../definitions.h"

const char *ciphers__name(int64 type);
int64 ciphers__type(const char *name);
boole ciphers__crypt(int64 type, const uint8 key[32], const uint8 iv[16], uint8 *data, uint64 size);
boole ciphers__sha256(const uint8 *data, uint64 size, uint8 output[32]);
boole ciphers__hmac(const uint8 key[32], const uint8 *data, uint64 size, uint8 output[32]);
void ciphers__clear(void *data, uint64 size);

#endif
