// this file encrypts and decrypts buffers with Trivium

#include "cipher_trivium.h"
#include "ciphers.h"

// static function declarations
static uint _cipher_trivium_internal__next_word(uint state[10]);

/**
 * @brief applies the Trivium keystream derived from the supplied key
 *
 * @param const ubyte* key -> source key bytes
 * @param uint64 key_size -> source key byte count
 * @param ubyte* data -> buffer to transform in place
 * @param uint64 size -> buffer byte count
 *
 * @attention reusing a key repeats the keystream
 *
 * @return boole -> TRUE when the key digest and transformation succeed
 */
boole cipher_trivium__crypt(const ubyte *key, uint64 key_size, ubyte *data, uint64 size)
{
    int64 setup_index = 0;
    int64 round = 0;
    uint64 index = 0;
    ubyte digest[32] = { 0 };
    uint state[10] = { 0 };
    uint word = 0;

    // hash the key
    if (key == NULL_POINTER || data == NULL_POINTER || !ciphers__sha256(key, key_size, digest))
    {
        ciphers__clear(digest, sizeof(digest));
        return FALSE;
    }

    // use ten digest bytes and the fixed legacy IV
    for (setup_index = 0; setup_index < 10; setup_index++)
    {
        state[setup_index / 4] |= (uint)digest[setup_index] << ((setup_index % 4) * 8);
        state[3 + setup_index / 4] |= (uint)(setup_index + 1) << ((setup_index % 4) * 8);
    }
    state[9] = 0x7000;

    // run the setup rounds
    for (round = 0; round < 36; round++)
    {
        _cipher_trivium_internal__next_word(state);
    }

    // XOR data with keystream
    for (index = 0; index < size; index++)
    {
        if (index % 4 == 0)
        {
            word = _cipher_trivium_internal__next_word(state);
        }
        data[index] ^= (ubyte)word;
        word >>= 8;
    }

    // clear the cipher state
    ciphers__clear(digest, sizeof(digest));
    ciphers__clear(state, sizeof(state));
    ciphers__clear(&word, sizeof(word));
    return TRUE;
}

/**
 * @brief advances the Trivium registers by one output word
 *
 * @param uint[10] state -> ten words holding the mutable cipher state
 *
 * @return uint -> next 32 keystream bits
 */
static uint _cipher_trivium_internal__next_word(uint state[10])
{
    uint first = 0;
    uint second = 0;
    uint third = 0;
    uint output = 0;

    first = ((state[2] << 30) | (state[1] >> 2)) ^ ((state[2] << 3) | (state[1] >> 29));
    second = ((state[5] << 27) | (state[4] >> 5)) ^ ((state[5] << 12) | (state[4] >> 20));
    third = ((state[8] << 30) | (state[7] >> 2)) ^ ((state[9] << 17) | (state[8] >> 15));
    output = first ^ second ^ third;

    // calculate the feedback words
    first ^= (((state[2] << 5) | (state[1] >> 27)) & ((state[2] << 4) | (state[1] >> 28))) ^ ((state[5] << 18) | (state[4] >> 14));
    second ^= (((state[5] << 14) | (state[4] >> 18)) & ((state[5] << 13) | (state[4] >> 19))) ^ ((state[8] << 9) | (state[7] >> 23));
    third ^= (((state[9] << 19) | (state[8] >> 13)) & ((state[9] << 18) | (state[8] >> 14))) ^ ((state[2] << 27) | (state[1] >> 5));

    // shift the registers
    state[2] = state[1];
    state[1] = state[0];
    state[0] = third;
    state[5] = state[4];
    state[4] = state[3];
    state[3] = first;
    state[9] = state[8];
    state[8] = state[7];
    state[7] = state[6];
    state[6] = second;
    return output;
}
