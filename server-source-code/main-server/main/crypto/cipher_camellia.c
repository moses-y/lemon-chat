// this file implements the CAMELLIA cipher

#include "cipher_camellia.h"
#include "../clib/clib.h"
#include "ciphers.h"
#include "mbedtls/camellia.h"
#include <string.h>

/**
 * @brief encrypts or decrypts data in place with Camellia CTR
 *
 * @param const uint8[32] key -> 256 bit key. Must not be NULL
 * @param const uint8[16] iv -> initial counter. Must not be NULL
 * @param uint8* data -> buffer to update. Must not be NULL
 * @param uint64 size -> number of bytes in data
 *
 * @return boole -> 1 on success. 0 on failure
 */
boole cipher_camellia__crypt(const uint8 key[32], const uint8 iv[16], uint8 *data, uint64 size)
{
    mbedtls_camellia_context context = { 0 };
    uint8 counter[16] = { 0 };
    uint8 stream[16] = { 0 };
    size_t offset = 0; // Mbed TLS updates this through a size_t pointer
    boole succeeded = FALSE;

    // check the size
    if (size > SIZE_MAX)
    {
        return 0;
    }

    // apply the cipher
    clib__copy_memory(iv, counter, sizeof(counter), sizeof(counter));
    mbedtls_camellia_init(&context);
    succeeded = mbedtls_camellia_setkey_enc(&context, key, 256) == 0 && mbedtls_camellia_crypt_ctr(&context, size, &offset, counter, stream, data, data) == 0;

    // clear the cipher state
    mbedtls_camellia_free(&context);
    ciphers__clear(counter, sizeof(counter));
    ciphers__clear(stream, sizeof(stream));
    return succeeded;
}
