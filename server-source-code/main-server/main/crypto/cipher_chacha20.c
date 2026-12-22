// this file implements the CHACHA20 cipher

#include "cipher_chacha20.h"
#include "../clib/clib.h"
#include "ciphers.h"
#include "mbedtls/chacha20.h"
#include <string.h>

/**
 * @brief encrypts or decrypts data in place with ChaCha20
 *
 * @param const uint8[32] key -> 256 bit key. Must not be NULL
 * @param const uint8[16] iv -> full protocol IV used to derive the subkey. Must not be NULL
 * @param uint8* data -> buffer to update. Must not be NULL
 * @param uint64 size -> number of bytes in data
 *
 * @return boole -> 1 on success. 0 on failure
 */
boole cipher_chacha20__crypt(const uint8 key[32], const uint8 iv[16], uint8 *data, uint64 size)
{
    // derive a subkey from the full IV so no IV bits are discarded
    static const uint8 domain[] = "lemonchat-chacha20-iv-v2";
    uint8 input[sizeof(domain) - 1 + 16] = { 0 };
    uint8 subkey[32] = { 0 };
    uint8 nonce[12] = { 0 };
    boole succeeded = FALSE;

    // join domain and IV
    clib__copy_memory(domain, input, sizeof(domain) - 1, sizeof(input));
    clib__copy_memory(iv, input + sizeof(domain) - 1, 16, sizeof(input) - (sizeof(domain) - 1));

    // encrypt with a subkey
    succeeded = size <= UINT32_MAX && ciphers__hmac(key, input, sizeof(input), subkey) && mbedtls_chacha20_crypt(subkey, nonce, 0, size, data, data) == 0;

    // clear the buffers
    ciphers__clear(subkey, sizeof(subkey));
    ciphers__clear(input, sizeof(input));
    return succeeded;
}
