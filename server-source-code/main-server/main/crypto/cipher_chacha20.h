// this file declares the ChaCha20 cipher function

#ifndef LEMON_CIPHER_CHACHA20_H
#define LEMON_CIPHER_CHACHA20_H

#include "../definitions.h"

#include <stddef.h>

boole cipher_chacha20__crypt(const uint8 key[32], const uint8 iv[16], uint8 *data, uint64 size);

#endif
