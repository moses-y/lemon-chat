// this file declares the steps that start and finish a login challenge

#ifndef AUTH_HANDSHAKE_H
#define AUTH_HANDSHAKE_H
#include "../definitions.h"
#include "../../third-party/dave-g-json/cJSON.h"

int64 auth_handshake__prepare(client_t *client, cJSON *message);
boole auth_handshake__finish(const lemon_session_policy *policy, const uint8 secret[32], const uint8 transcript[32], crypto_session_keys_t *session, cJSON *reply);

#endif
