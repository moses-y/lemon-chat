// this file declares the Serpent cipher function

#ifndef LEMON_CIPHER_SERPENT_H
#define LEMON_CIPHER_SERPENT_H

#include "../definitions.h"

#include <stddef.h>

boole cipher_serpent__crypt(const uint8 key[32], const uint8 iv[16], uint8 *data, uint64 size);

#endif
