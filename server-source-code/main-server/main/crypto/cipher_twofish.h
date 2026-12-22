// this file declares the Twofish cipher function

#ifndef LEMON_CIPHER_TWOFISH_H
#define LEMON_CIPHER_TWOFISH_H

#include "../definitions.h"

#include <stddef.h>

boole cipher_twofish__crypt(const uint8 key[32], const uint8 iv[16], uint8 *data, uint64 size);

#endif
