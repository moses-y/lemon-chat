// this file declares the Camellia cipher function

#ifndef LEMON_CIPHER_CAMELLIA_H
#define LEMON_CIPHER_CAMELLIA_H

#include "../definitions.h"

#include <stddef.h>

boole cipher_camellia__crypt(const uint8 key[32], const uint8 iv[16], uint8 *data, uint64 size);

#endif
