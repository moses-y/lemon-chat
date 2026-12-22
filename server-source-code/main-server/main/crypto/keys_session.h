// this file declares session key derivation and encryption functions

#ifndef LEMON_KEYS_SESSION_H
#define LEMON_KEYS_SESSION_H

#include "../definitions.h"

#include "ciphers.h"

boole keys_session__derive(const uint8 secret[32], const uint8 transcript[32], int64 type, uint64 count, int64 random_type, lemon_session_keys *output);
boole keys_session__crypt(const lemon_session_keys *session, boole server_to_client, boole encrypt, const uint8 iv[16], uint8 *data, uint64 size);
boole keys_session__random_probe(const uint8 secret[32], const uint8 transcript[32], int64 type, const uint8 iv[16], uint8 data[32]);
boole keys_session__random_probe_tag(const uint8 secret[32], const uint8 transcript[32], const uint8 plaintext[32], uint8 tag[32]);
boole keys_session__begin_transcript(uint8 transcript[32], const lemon_session_policy *policy, const char *nonce, const char *public_key);

boole keys_session__hkdf(const uint8 input[32], const uint8 salt[32], const char *purpose, uint8 output[32]);
boole keys_session__mix(uint8 state[32], const uint8 *data, uint64 size);

#endif
