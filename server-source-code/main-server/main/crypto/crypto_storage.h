// this file declares the functions that encrypt and decrypt stored data

#ifndef CRYPTO_STORAGE_H
#define CRYPTO_STORAGE_H

#include "../definitions.h"

boole crypto_storage__seal(const crypto_key_t *keys, uint64 count, const uint8 *data, uint64 size, uint8 **output, uint64 *output_size);
boole crypto_storage__has_checksum_header(const uint8 *file, uint64 file_size);
boole crypto_storage__open(const crypto_key_t *keys, uint64 count, uint8 *file, uint64 file_size, uint8 **data, uint64 *size);

#endif
