// this file declares the Trivium cipher function

#ifndef LEMON_CIPHER_TRIVIUM_H
#define LEMON_CIPHER_TRIVIUM_H

#include "../definitions.h"

#include <stddef.h>

boole cipher_trivium__crypt(const uint8 *key, uint64 key_size, uint8 *data, uint64 size);

#endif
