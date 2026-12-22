// this file encrypts and decrypts buffers with Camellia

#include "cipher_camellia.h"
#include "../clib/clib.h"
#include "ciphers.h"
#include "mbedtls/camellia.h"
#include <string.h>

/**
 * @brief encrypts or decrypts data in place with Camellia CTR
 *
 * @param const ubyte[32] key -> 256 bit key. Must not be NULL_POINTER
 * @param const ubyte[16] iv -> initial counter. Must not be NULL_POINTER
 * @param ubyte* data -> buffer to update. Must not be NULL_POINTER
 * @param uint64 size -> number of bytes in data
 *
 * @return boole -> TRUE on success, otherwise FALSE
 */
boole cipher_camellia__crypt(const ubyte key[32], const ubyte iv[16], ubyte *data, uint64 size)
{
    mbedtls_camellia_context context = { 0 };
    ubyte counter[16] = { 0 };
    ubyte stream[16] = { 0 };
    size_t offset = 0;
    boole status = FALSE;

    // check the size
    if (size > SIZE_MAX)
    {
        return FALSE;
    }

    // apply the cipher
    clib__copy_memory(iv, counter, sizeof(counter), sizeof(counter));
    mbedtls_camellia_init(&context);
    status = mbedtls_camellia_setkey_enc(&context, key, 256) == 0 && mbedtls_camellia_crypt_ctr(&context, size, &offset, counter, stream, data, data) == 0;

    // clear the cipher state
    mbedtls_camellia_free(&context);
    ciphers__clear(counter, sizeof(counter));
    ciphers__clear(stream, sizeof(stream));
    return status;
}
