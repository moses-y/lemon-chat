// this file checks login messages, establishes the encrypted connection and answers keepalive requests

#include "client_msg.h"
#include "../../crypto/keys_session.h"
#include "../../crypto/ciphers.h"
#include <string.h>
#include "../../core/channel.h"
#include "../../core/client_session.h"
#include "../../crypto/auth_rsa.h"
#include "../../core/identity_store.h"
#include "../../core/permissions.h"
#include "../../core/channel_groups.h"
#include "../../core/administration.h"
#include "../../core/login_admission.h"
#include "../../crypto/auth_handshake.h"
#include "../../crypto/crypto_metadata.h"
#include "../server/server_msg.h"
#include "../../core/server_logs.h"
#include "../../core/video_channel.h"
#include "../../base.h"
#include "../../util.h"
#include "../../memory_manager.h"
#include "../../clib/clib.h"
#include "../../../third-party/rxi-log/log.h"
#include "../../../third-party/zhicheng/base64.h"
#include "../../crypto/dh_parameters.h"
#include "../../../third-party/libtom/libtommath/tommath.h"
#include "../../ip_tools.h"

// local structs
typedef struct pending_login_t
{
    uint64 client_id;
    ws_cli_conn_t *socket;
} pending_login_t;

// static function declarations
static void _client_msg_connection_internal__get_public_key_and_verification_string_and_dh_public_mix(cJSON *json_root, char **out_public_key, char **out_verification_string, char **out_dh_mix);
static boole _client_msg_connection_internal__is_public_key_info_message_valid(cJSON *json_root, uint64 client_id);
static boole _client_msg_connection_internal__login_connection_is_valid(void *argument);
static boole _client_msg_connection_internal__is_public_key_challenge_response_valid(cJSON *json_root, uint64 client_id);
static char *_client_msg_connection_internal__get_challenge_string(cJSON *json_root);
static boole _client_msg_connection_internal__is_username_free_at_login(cstring candidate_username, uint64 client_index);
static boole _client_msg_connection_internal__try_apply_chosen_username(cJSON *json_root, uint64 client_index);
static void _client_msg_connection_internal__write_username_letters(uint64 number, char *out_letters, uint64 out_letters_size);
static boole _client_msg_connection_internal__try_apply_saved_username(uint64 client_index);

/**
 * @brief updates the client's keepalive timestamp and sends a reply
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @attention this function takes the clients write lock
 *
 * @return void
 */
void client_msg__connection__process_connection_check(cJSON *json_root, uint64 sender_client_id)
{
    // lock the clients
    clib__write_lock(&g_clients_global_rwlock_guard);

    // store time, send answer
    if (base__is_current_client_request(sender_client_id) == TRUE && g_clients_array[sender_client_id].is_authenticated == TRUE)
    {
        g_clients_array[sender_client_id].timestamp_last_maintain_connection_message_received = util__get_timestamp_ms();
        server_msg__connection__send_connection_check_response_to_single_client(&g_clients_array[sender_client_id]);
    }

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief validates the login and exchanges keys before sending an encrypted challenge
 *
 * @param cJSON* json_root -> parsed login message. the caller keeps it alive until this function returns
 * @param uint64 sender_client_id -> the client slot assigned to this connection
 * @param ws_cli_conn_t* socket -> the original socket that received this login message
 *
 * @attention keep the request alive until this function rechecks the socket after working outside the clients lock
 *
 * @return void
 */
void client_msg__connection__process_public_key_info(cJSON *json_root, uint64 sender_client_id, ws_cli_conn_t *socket)
{
    cJSON *mix = NULL_POINTER;
    uint64 started_ms = 0;
    uint64 crypto_started_ms = 0;
    uint64 crypto_finished_ms = 0;
    uint64 client_key_bits = 0;
    uint64 media_send_counter = 0;
    boole is_too_weak = FALSE;
    boole is_unusable = FALSE;
    mp_err mp_status = 0;
    size_t mp_written = 0;
    boole is_bignums_initialized = FALSE;

    started_ms = util__get_timestamp_ms();

    // close the connection unless login succeeds
    boole is_failed = TRUE;
    // leave a reassigned slot untouched
    boole is_slot_changed = FALSE;
    boole has_login_slot = FALSE;
    boole is_minimum_rsa_key_bits_announced = FALSE;
    uint64 minimum_rsa_key_bits = 0;
    pending_login_t pending = { sender_client_id, socket };
    int64 crypto_version = 0;
    lemon_session_policy crypto_policy = { 0 };
    char crypto_nonce[33] = { 0 };
    uint8 crypto_secret[32] = { 0 };
    uint8 crypto_transcript[32] = { 0 };
    crypto_session_keys_t negotiated_session = { 0 };
    cJSON *crypto_reply = NULL_POINTER;
    cJSON *crypto_mixes = NULL_POINTER;
    cJSON *message = NULL_POINTER;
    uint64 exchange = 0;
    uint64 exchange_count = 1;

    message = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    // data extracted from JSON
    char *public_key = NULL_POINTER;
    char *verification_string = NULL_POINTER;
    char *dh_received_public_mix_from_client = NULL_POINTER;

    // prepare the Diffie Hellman values
    mp_int bignum_modulus;
    mp_int bignum_server_exponent;
    mp_int bignum_client_public_mix;
    mp_int bignum_shared_secret;
    mp_int bignum_generator;
    mp_int bignum_server_public_mix;
    mp_int bignum_modulus_minus_one;

    // the results of the arithmetic, computed without a lock and stored into the slot under the second lock
    char *shared_secret_string = NULL_POINTER;
    char *dh_public_mix_from_server_string_for_client = NULL_POINTER;
    char *challenge_string = NULL_POINTER;
    char *challenge_value_for_client = NULL_POINTER;
    char exponent_bits[DH_EXPONENT_BITS + 1] = { 0 };
    uint8 exponent_random_bytes[DH_EXPONENT_BITS / 8] = { 0 };
    uint64 i = 0;

    // validate the login before taking the lock
    if (_client_msg_connection_internal__is_public_key_info_message_valid(json_root, sender_client_id) == FALSE)
    {
        DBG_AUTHENTICATION log_info("[auth] client %llu: invalid message structure", sender_client_id);
        goto _label_client_msg__process_public_key_info_end;
    }

    // check the verification string
    _client_msg_connection_internal__get_public_key_and_verification_string_and_dh_public_mix(json_root, &public_key, &verification_string, &dh_received_public_mix_from_client);
    if (clib__is_string_equal(verification_string, "welcome") == FALSE)
    {
        goto _label_client_msg__process_public_key_info_end;
    }

    // remember that this connection is waiting before releasing the client lock
    // its queue wait has a separate deadline from the time allowed for login
    clib__write_lock(&g_clients_global_rwlock_guard);

    // check the client slot
    if (base__is_current_client_request(sender_client_id) == FALSE || sender_client_id >= (uint64)g_server_settings.max_client_count || g_clients_array[sender_client_id].is_existing == FALSE || g_clients_array[sender_client_id].p_ws_connection != socket || g_clients_array[sender_client_id].is_authenticated == TRUE || g_clients_array[sender_client_id].is_public_key_challenge_sent == TRUE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // read the crypto version
    crypto_version = auth_handshake__prepare(&g_clients_array[sender_client_id], message);
    if (crypto_version == 2)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }
    if (crypto_version < 0)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        goto _label_client_msg__process_public_key_info_end;
    }
    if (crypto_version == 1)
    {
        crypto_policy = g_clients_array[sender_client_id].crypto_policy;
        clib__copy_memory(g_clients_array[sender_client_id].crypto_policy_nonce, crypto_nonce, sizeof(crypto_nonce), sizeof(crypto_nonce));
        exchange_count = crypto_policy.exchanges;
    }

    // check last action time
    if (started_ms < g_clients_array[sender_client_id].timestamp_last_action + TIMESTAMP_LAST_ACTION_COOLDOWN_MS)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // set the waiting flag
    g_clients_array[sender_client_id].timestamp_last_action = started_ms;
    g_clients_array[sender_client_id].is_waiting_for_login_slot = TRUE;
    clib__unlock(&g_clients_global_rwlock_guard);

    // release the clients lock while waiting and recheck the socket before storing keys
    has_login_slot = login_admission__acquire(_client_msg_connection_internal__login_connection_is_valid, &pending, 60000);
    if (has_login_slot == FALSE)
    {
        goto _label_client_msg__process_public_key_info_end;
    }

    // check the slot again
    clib__write_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE || g_clients_array[sender_client_id].is_existing == FALSE || g_clients_array[sender_client_id].p_ws_connection != socket || g_clients_array[sender_client_id].is_authenticated == TRUE || g_clients_array[sender_client_id].is_public_key_challenge_sent == TRUE || ws_get_state(socket) != WS_STATE_OPEN)
    {
        is_slot_changed = TRUE;
        clib__unlock(&g_clients_global_rwlock_guard);
        goto _label_client_msg__process_public_key_info_end;
    }

    // store time, read settings
    g_clients_array[sender_client_id].is_waiting_for_login_slot = FALSE;
    g_clients_array[sender_client_id].timestamp_connected = util__get_timestamp_ms();
    minimum_rsa_key_bits = (uint64)g_server_settings.minimum_rsa_key_bits;
    is_minimum_rsa_key_bits_announced = g_server_settings.is_minimum_rsa_key_bits_announced;
    clib__unlock(&g_clients_global_rwlock_guard);

    // store the start time
    crypto_started_ms = util__get_timestamp_ms();

    // validate the RSA key after admission and outside the clients lock
    // accept a modulus one bit below the requested size
    {
        // read the key size
        client_key_bits = auth_rsa__get_public_key_bit_length(public_key);
        is_too_weak = (client_key_bits < minimum_rsa_key_bits - 1) ? TRUE : FALSE;
        is_unusable = (client_key_bits == 0 || client_key_bits > 8192) ? TRUE : FALSE;

        // refuse weak or unusable
        if (is_too_weak == TRUE || is_unusable == TRUE)
        {
            DBG_AUTHENTICATION log_info("[auth] client %llu: public key is %llu bits, minimum is %llu, dropping", sender_client_id, client_key_bits, minimum_rsa_key_bits);

            // announce the minimum size only for a valid weak key when configured
            if (is_too_weak == TRUE && is_unusable == FALSE && is_minimum_rsa_key_bits_announced == TRUE)
            {
                clib__read_lock(&g_clients_global_rwlock_guard);
                if (base__is_current_client_request(sender_client_id) == TRUE && g_clients_array[sender_client_id].is_existing == TRUE && g_clients_array[sender_client_id].p_ws_connection == socket)
                {
                    server_msg__connection__send_rsa_key_too_weak_to_single_client(&g_clients_array[sender_client_id]);
                }
                clib__unlock(&g_clients_global_rwlock_guard);
            }

            goto _label_client_msg__process_public_key_info_end;
        }
    }

    // compute the shared secret and server public mix outside the clients lock
    mp_status = mp_init_multi(&bignum_modulus, &bignum_server_exponent, &bignum_client_public_mix, &bignum_shared_secret, &bignum_generator, &bignum_server_public_mix, &bignum_modulus_minus_one, (mp_int *)NULL_POINTER);
    if (mp_status != MP_OKAY)
    {
        DBG_AUTHENTICATION log_info("[auth] client %llu: failed to initialize DH bignums", sender_client_id);
        goto _label_client_msg__process_public_key_info_end;
    }
    is_bignums_initialized = TRUE;

    // load the shared prime modulus
    mp_status = mp_read_radix(&bignum_modulus, DH_MODULUS_STR, 10);
    if (mp_status != MP_OKAY)
    {
        DBG_AUTHENTICATION log_info("[auth] client %llu: failed to parse DH modulus", sender_client_id);
        goto _label_client_msg__process_public_key_info_end;
    }

    // create the string buffers
    shared_secret_string = (char *)memorymanager__allocate(SHARED_SECRET_LENGTH, MEMALLOC_DHPROCESS);
    dh_public_mix_from_server_string_for_client = (char *)memorymanager__allocate(SHARED_SECRET_LENGTH, MEMALLOC_DHPROCESS);
    if (shared_secret_string == NULL_POINTER || dh_public_mix_from_server_string_for_client == NULL_POINTER)
    {
        goto _label_client_msg__process_public_key_info_end;
    }

    // start reply and transcript
    if (crypto_version == 1)
    {
        crypto_reply = cJSON_CreateObject();
        crypto_mixes = cJSON_AddArrayToObject(crypto_reply, "dh_public_mixes");
        if (crypto_mixes == NULL_POINTER || !keys_session__begin_transcript(crypto_transcript, &crypto_policy, crypto_nonce, public_key))
        {
            goto _label_client_msg__process_public_key_info_end;
        }
    }

    // run each key exchange
    for (exchange = 0; exchange < exchange_count; exchange++)
    {
        // read the client mix
        if (crypto_version == 1)
        {
            dh_received_public_mix_from_client = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(message, "dh_public_mixes"), (int32)exchange)->valuestring;
        }

        // generate the exponent with a secure RNG and set its top bit for the full length
        if (util__fill_secure_random_bytes(exponent_random_bytes, sizeof(exponent_random_bytes)) == FALSE)
        {
            DBG_AUTHENTICATION log_info("[auth] client %llu: failed to generate DH exponent randomness", sender_client_id);
            goto _label_client_msg__process_public_key_info_end;
        }

        // build the exponent bits
        clib__null_memory(exponent_bits, sizeof(exponent_bits));
        exponent_bits[0] = '1';
        for (i = 1; i < DH_EXPONENT_BITS; i++)
        {
            exponent_bits[i] = (((exponent_random_bytes[i / 8] >> (7 - (i % 8))) & 1) == 0) ? '0' : '1';
        }
        exponent_bits[DH_EXPONENT_BITS] = '\0';

        // convert bits to number
        mp_status = mp_read_radix(&bignum_server_exponent, exponent_bits, 2);
        if (mp_status != MP_OKAY)
        {
            DBG_AUTHENTICATION log_info("[auth] client %llu: failed to create DH exponent", sender_client_id);
            goto _label_client_msg__process_public_key_info_end;
        }
        DBG_AUTHENTICATION log_info("[auth] client %llu: generated DH exponent", sender_client_id);

        // read the client's decimal public value
        mp_status = mp_read_radix(&bignum_client_public_mix, (char *)dh_received_public_mix_from_client, 10);
        if (mp_status != MP_OKAY)
        {
            DBG_AUTHENTICATION log_info("[auth] client %llu: failed to parse client's DH public mix", sender_client_id);
            goto _label_client_msg__process_public_key_info_end;
        }

        // require the client public mix to lie between 2 and p minus 2
        // this excludes values that force a predictable shared secret
        mp_status = mp_sub_d(&bignum_modulus, 1uL, &bignum_modulus_minus_one);
        if (mp_status != MP_OKAY)
        {
            DBG_AUTHENTICATION log_info("[auth] client %llu: failed to compute p-1 for DH validation", sender_client_id);
            goto _label_client_msg__process_public_key_info_end;
        }

        // check the mix range
        if (mp_cmp_d(&bignum_client_public_mix, 1uL) != MP_GT || mp_cmp(&bignum_client_public_mix, &bignum_modulus_minus_one) != MP_LT)
        {
            DBG_AUTHENTICATION log_info("[auth] client %llu: rejected degenerate DH public mix (not in [2, p-2])", sender_client_id);
            goto _label_client_msg__process_public_key_info_end;
        }

        // calculate the shared secret
        mp_status = mp_exptmod(&bignum_client_public_mix, &bignum_server_exponent, &bignum_modulus, &bignum_shared_secret);
        if (mp_status != MP_OKAY)
        {
            DBG_AUTHENTICATION log_info("[auth] client %llu: mp_exptmod failed for shared secret", sender_client_id);
            goto _label_client_msg__process_public_key_info_end;
        }

        // convert secret to string
        clib__null_memory(shared_secret_string, SHARED_SECRET_LENGTH);
        mp_status = mp_to_radix(&bignum_shared_secret, shared_secret_string, SHARED_SECRET_LENGTH, &mp_written, 10);
        if (mp_status != MP_OKAY)
        {
            DBG_AUTHENTICATION log_info("[auth] client %llu: failed to convert shared secret to string", sender_client_id);
            goto _label_client_msg__process_public_key_info_end;
        }

        // calculate the server's public value
        mp_set_i64(&bignum_generator, 2);
        mp_status = mp_exptmod(&bignum_generator, &bignum_server_exponent, &bignum_modulus, &bignum_server_public_mix);
        if (mp_status != MP_OKAY)
        {
            DBG_AUTHENTICATION log_info("[auth] client %llu: mp_exptmod failed for server public mix", sender_client_id);
            goto _label_client_msg__process_public_key_info_end;
        }

        // convert mix to string
        mp_status = mp_to_radix(&bignum_server_public_mix, dh_public_mix_from_server_string_for_client, SHARED_SECRET_LENGTH, &mp_written, 10);
        if (mp_status != MP_OKAY)
        {
            DBG_AUTHENTICATION log_info("[auth] client %llu: failed to convert server public mix to string", sender_client_id);
            goto _label_client_msg__process_public_key_info_end;
        }
        DBG_AUTHENTICATION log_info("[auth] client %llu: server public mix computed", sender_client_id);

        // add mix to reply
        if (crypto_version == 1)
        {
            mix = cJSON_CreateString(dh_public_mix_from_server_string_for_client);
            if (mix == NULL_POINTER || !cJSON_AddItemToArray(crypto_mixes, mix))
            {
                cJSON_Delete(mix);
                goto _label_client_msg__process_public_key_info_end;
            }

            // update secret and transcript
            if (!keys_session__mix(crypto_secret, (uint8 *)shared_secret_string, strlen(shared_secret_string)) || !keys_session__mix(crypto_transcript, (uint8 *)dh_received_public_mix_from_client, strlen(dh_received_public_mix_from_client)) || !keys_session__mix(crypto_transcript, (uint8 *)dh_public_mix_from_server_string_for_client, strlen(dh_public_mix_from_server_string_for_client)))
            {
                goto _label_client_msg__process_public_key_info_end;
            }
        }
    }

    // create the session keys
    if (crypto_version == 1 && !auth_handshake__finish(&crypto_policy, crypto_secret, crypto_transcript, &negotiated_session, crypto_reply))
    {
        goto _label_client_msg__process_public_key_info_end;
    }

    // encrypt a random challenge with the client public key outside the clients lock
    challenge_string = (char *)memorymanager__allocate(128, MEMALLOC_TYPE_CHALLENGE);
    if (challenge_string == NULL_POINTER || util__fill_block_of_data_with_ascii_characters(challenge_string, CHALLENGE_STRING_SIZE) == FALSE)
    {
        DBG_AUTHENTICATION log_info("[auth] client %llu: failed to generate RSA challenge randomness", sender_client_id);
        goto _label_client_msg__process_public_key_info_end;
    }
    DBG_AUTHENTICATION log_info("[auth] client %llu: generated %d-byte challenge", sender_client_id, CHALLENGE_STRING_SIZE);

    // encrypt the challenge
    challenge_value_for_client = auth_rsa__encrypt_string_with_public_key(public_key, (uint8 *)challenge_string, (uint64)clib__utf8_string_length(challenge_string));
    if (challenge_value_for_client == NULL_POINTER || challenge_value_for_client[0] == 0)
    {
        DBG_AUTHENTICATION log_info("[auth] client %llu: the challenge could not be encrypted with the client's key", sender_client_id);
        goto _label_client_msg__process_public_key_info_end;
    }

    // recheck connection ownership under the write lock before storing keys and challenge
    crypto_finished_ms = util__get_timestamp_ms();
    clib__write_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE || g_clients_array[sender_client_id].is_existing == FALSE || g_clients_array[sender_client_id].p_ws_connection != socket || g_clients_array[sender_client_id].is_authenticated == TRUE || g_clients_array[sender_client_id].is_public_key_challenge_sent == TRUE || ws_get_state(socket) != WS_STATE_OPEN)
    {
        DBG_AUTHENTICATION log_info("[auth] client %llu: the slot changed hands during the key exchange, nothing stored", sender_client_id);
        is_slot_changed = TRUE;
        clib__unlock(&g_clients_global_rwlock_guard);
        goto _label_client_msg__process_public_key_info_end;
    }

    // store key and secret
    clib__string_copy(g_clients_array[sender_client_id].public_key, sizeof(g_clients_array[sender_client_id].public_key), public_key);
    clib__null_memory(g_clients_array[sender_client_id].dh_shared_secret, SHARED_SECRET_LENGTH);
    if (crypto_version == 0)
    {
        clib__string_copy(g_clients_array[sender_client_id].dh_shared_secret, sizeof(g_clients_array[sender_client_id].dh_shared_secret), shared_secret_string);
    }
    else
    {
        g_clients_array[sender_client_id].session_keys = negotiated_session;
    }
    g_clients_array[sender_client_id].is_dh_shared_secret_agreed_upon = TRUE;

    // create metadata and media keys with a random starting media packet number
    // session takeover must move these keys and the packet number together
    if ((crypto_version == 0 && !crypto_metadata__derive_session_keys(shared_secret_string, &g_clients_array[sender_client_id].session_keys)) || !util__fill_secure_random_bytes((uint8 *)&media_send_counter, sizeof(media_send_counter)))
    {
        crypto_metadata__clear_session_keys(&g_clients_array[sender_client_id].session_keys);
        clib__unlock(&g_clients_global_rwlock_guard);
        goto _label_client_msg__process_public_key_info_end;
    }

    // store the media counter
    atomic_init(&g_clients_array[sender_client_id].media_send_counter, media_send_counter);
    DBG_AUTHENTICATION log_info("[auth] client %llu: shared secret computed and stored", sender_client_id);

    // send server's DH public mix + encrypted challenge to client, keep the plaintext challenge for the answer
    server_msg__connection__send_public_key_challenge_to_single_client(&g_clients_array[sender_client_id], challenge_value_for_client, crypto_version == 1 ? cJSON_GetArrayItem(crypto_mixes, 0)->valuestring : dh_public_mix_from_server_string_for_client, crypto_reply);
    clib__copy_memory(challenge_string, &g_clients_array[sender_client_id].challenge_string[0], CHALLENGE_STRING_SIZE, 128);
    g_clients_array[sender_client_id].is_public_key_challenge_sent = TRUE;
    is_failed = FALSE;
    clib__unlock(&g_clients_global_rwlock_guard);
    DBG_AUTHENTICATION log_info("[auth] client %llu: challenge stored, waiting for response", sender_client_id);

_label_client_msg__process_public_key_info_end:
    // clear the secret data
    ciphers__clear(crypto_secret, sizeof(crypto_secret));
    ciphers__clear(crypto_transcript, sizeof(crypto_transcript));
    crypto_metadata__clear_session_keys(&negotiated_session);
    cJSON_Delete(crypto_reply);
    clib__null_memory(exponent_bits, sizeof(exponent_bits));
    clib__null_memory(exponent_random_bytes, sizeof(exponent_random_bytes));
    clib__null_memory(&media_send_counter, sizeof(media_send_counter));

    // log the exchange time
    if (crypto_finished_ms == 0)
    {
        crypto_finished_ms = util__get_timestamp_ms();
    }
    DBG_CONNECTION_PROGRESS log_info("[connection] key exchange client=%llu ready=%d total_ms=%llu crypto_ms=%llu", (uint64)sender_client_id, (int32)!is_failed, (uint64)(util__get_timestamp_ms() - started_ms), (uint64)(crypto_started_ms == 0 ? 0 : crypto_finished_ms - crypto_started_ms));

    // close a failed connection
    clib__write_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == TRUE && sender_client_id < (uint64)g_server_settings.max_client_count && g_clients_array[sender_client_id].is_existing == TRUE && g_clients_array[sender_client_id].p_ws_connection == socket)
    {
        g_clients_array[sender_client_id].is_waiting_for_login_slot = FALSE;
        if (is_failed == TRUE && is_slot_changed == FALSE)
        {
            client_session__close_websocket_connection(sender_client_id, FALSE);
        }
    }
    clib__unlock(&g_clients_global_rwlock_guard);

    // free the buffers
    if (shared_secret_string != NULL_POINTER)
    {
        clib__null_memory(shared_secret_string, SHARED_SECRET_LENGTH);
        memorymanager__free((nuint)shared_secret_string);
    }
    if (dh_public_mix_from_server_string_for_client != NULL_POINTER)
    {
        memorymanager__free((nuint)dh_public_mix_from_server_string_for_client);
    }
    if (challenge_string != NULL_POINTER)
    {
        memorymanager__free((nuint)challenge_string);
    }
    if (challenge_value_for_client != NULL_POINTER)
    {
        memorymanager__free((nuint)challenge_value_for_client);
    }

    // clear the DH bignums
    if (is_bignums_initialized == TRUE)
    {
        clib__null_memory(bignum_server_exponent.dp, (int64)bignum_server_exponent.alloc * sizeof(mp_digit));
        clib__null_memory(bignum_shared_secret.dp, (int64)bignum_shared_secret.alloc * sizeof(mp_digit));
        mp_clear_multi(&bignum_modulus, &bignum_server_exponent, &bignum_client_public_mix, &bignum_shared_secret, &bignum_generator, &bignum_server_public_mix, &bignum_modulus_minus_one, (mp_int *)NULL_POINTER);
    }

    // release the login slot
    if (has_login_slot == TRUE)
    {
        login_admission__release();
    }
}

/**
 * @brief processes public key challenge response from client
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__connection__process_public_key_challenge_response(cJSON *json_root, uint64 sender_client_id)
{
    char *received_challenge_string = NULL_POINTER;
    channel_t *resumed_channel = NULL_POINTER;
    client_t *current_client = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_fast_reconnect = NULL_POINTER;
    // check whether the client requested its existing session
    boole is_fast_reconnect = FALSE;
    // track whether this connection adopted an existing session
    boole is_resumed_session = FALSE;
    int64 adopted_index = -1;
    uint64 connected_count = 0;
    uint64 slot = 0;

    if (_client_msg_connection_internal__is_public_key_challenge_response_valid(json_root, sender_client_id) == FALSE)
    {
        clib__write_lock(&g_clients_global_rwlock_guard);
        if (base__is_current_client_request(sender_client_id) == TRUE)
        {
            client_session__close_websocket_connection(sender_client_id, FALSE);
        }
        clib__unlock(&g_clients_global_rwlock_guard);
        DBG_AUTHENTICATION log_info("%s %llu %s", "client_msg__connection__process_public_key_challenge_response deleting client because challenge response not valid: client index ", sender_client_id, " \n");
        return;
    }

    // lock the clients
    clib__write_lock(&g_clients_global_rwlock_guard);

    // check the client slot
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // verify the returned random challenge to prove ownership of the private key
    current_client = &g_clients_array[sender_client_id];
    if (current_client->is_public_key_challenge_sent == FALSE)
    {
        client_session__close_websocket_connection(sender_client_id, FALSE);
        DBG_AUTHENTICATION log_info("%s %llu %s", "client_msg__connection__process_public_key_challenge_response deleting client because !current_client->is_public_key_challenge_sent : client index ", sender_client_id, " \n");
        goto _label_client_msg__process_public_key_challenge_response_end;
    }

    // compare the key
    received_challenge_string = _client_msg_connection_internal__get_challenge_string(json_root);

    // challenge answer is correct
    if (clib__is_string_equal(g_clients_array[sender_client_id].challenge_string, received_challenge_string) == TRUE)
    {
        DBG_AUTHENTICATION log_info("%s %llu %s", "client_msg__connection__process_public_key_challenge_response challenge response string match : client index ", sender_client_id, " \n");

        // mark client as authenticated
        current_client->channel_id = 0;
        // discard votes tied to the previous channel
        current_client->has_pending_maintainer_reset_vote = FALSE;
        current_client->is_admin = FALSE;
        current_client->is_authenticated = TRUE;
        ws_set_incoming_limit(current_client->p_ws_connection, g_server_settings.websocket_message_max_length);
        current_client->timestamp_last_maintain_connection_message_received = util__get_timestamp_ms();

        // check identity bans after the client proves ownership
        if (server_admin__is_identity_banned(current_client->public_key) == TRUE)
        {
            log_info("%s %s %s", "join refused: banned identity (ip", current_client->ip_address, ") \n");
            server_logs__join_refused("banned identity", current_client->ip_address);
            client_session__close_websocket_connection(sender_client_id, FALSE);
            goto _label_client_msg__process_public_key_challenge_response_end;
        }

        // resolve the country once
        if (g_server_settings.is_display_country_flags_active || g_server_settings.is_country_blocking_active)
        {
            ip_tools__load_country_code(current_client->ip_address, current_client->country_iso_code);
        }

        // preserve unknown country policy
        if (g_server_settings.is_country_blocking_active)
        {
            // refuse a blocked country
            if (server_admin__is_country_blocked(current_client->country_iso_code) == TRUE)
            {
                // close the connection without revealing the reason
                log_info("%s %s %s %s %s", "join refused: country", current_client->country_iso_code, "is blocked (ip", current_client->ip_address, ") \n");
                server_logs__join_refused_country(current_client->country_iso_code, current_client->ip_address);
                client_session__close_websocket_connection(sender_client_id, FALSE);
                goto _label_client_msg__process_public_key_challenge_response_end;
            }
        }

        // resume the verified identity's active session when requested
        json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
        json_fast_reconnect = cJSON_GetObjectItemCaseSensitive(json_message_object, "fast_reconnect");
        is_fast_reconnect = (boole)(cJSON_IsBool(json_fast_reconnect) && cJSON_IsTrue(json_fast_reconnect));

        // resume the open session
        if (is_fast_reconnect == TRUE && g_server_settings.is_fast_reconnect_allowed == TRUE)
        {
            adopted_index = client_session__adopt_socket_into_existing_session(sender_client_id, current_client->public_key);
        }

        // use the resumed session
        if (adopted_index >= 0)
        {
            // use the adopted session after removing the temporary slot
            is_resumed_session = TRUE;
            sender_client_id = (uint64)adopted_index;
            current_client = &g_clients_array[sender_client_id];
        }

        // when takeover is allowed, replace the old session and perform a fresh channel join
        // otherwise refuse an identity that is already online
        if (g_server_settings.is_identity_takeover_allowed == TRUE)
        {
            client_session__disconnect_other_clients_with_same_public_key(sender_client_id, current_client->public_key);
        }
        else if (is_resumed_session == FALSE && client_session__is_there_another_authenticated_client_with_same_public_key(sender_client_id, current_client->public_key) == TRUE)
        {
            log_info("%s %s %s", "join refused: this identity is already connected (ip", current_client->ip_address, ") \n");
            server_logs__join_refused("identity already connected", current_client->ip_address);
            client_session__close_websocket_connection(sender_client_id, FALSE);
            goto _label_client_msg__process_public_key_challenge_response_end;
        }

        // check admission and assign a name only for new logins
        if (is_resumed_session == FALSE)
        {
            // check the shared IP limit after removing this identity's previous session
            if (g_server_settings.is_same_ip_address_allowed == FALSE)
            {
                if (client_session__is_there_another_authenticated_client_with_same_ip_address(sender_client_id, current_client->ip_address, current_client->public_key) == TRUE)
                {
                    log_info("%s %s %s", "join refused: another identity is already connected from ip", current_client->ip_address, "\n");
                    server_logs__join_refused("same ip already connected", current_client->ip_address);
                    client_session__close_websocket_connection(sender_client_id, FALSE);
                    goto _label_client_msg__process_public_key_challenge_response_end;
                }
            }

            // use the requested name when it is available, then the name saved with the identity
            if (_client_msg_connection_internal__try_apply_chosen_username(json_root, sender_client_id) == FALSE && _client_msg_connection_internal__try_apply_saved_username(sender_client_id) == FALSE)
            {
                if (client_session__assign_username_for_newly_joined_client(sender_client_id, g_server_settings.default_client_name) == FALSE)
                {
                    client_session__close_websocket_connection(sender_client_id, FALSE);
                    DBG_AUTHENTICATION log_info("%s %llu %s", "client_msg__connection__process_public_key_challenge_response deleting client client_session__assign_username_for_newly_joined_client returned false : client index ", sender_client_id, " \n");
                    goto _label_client_msg__process_public_key_challenge_response_end;
                }
            }
        }

        // lock channels, icons and groups
        clib__write_lock(&g_channels_global_rwlock_guard);
        clib__read_lock(&g_icons_global_rwlock_guard);
        clib__read_lock(&g_groups_global_rwlock_guard);

        // finish the login
        if (base__is_client_valid(current_client->client_id) == TRUE)
        {
            // a resumed session already carries its groups, avatar and stored key: nothing to restore
            if (is_resumed_session == FALSE)
            {
                // restore saved groups before announcing the client
                // the groups read lock and clients write lock protect this update
                if (g_server_settings.is_identity_storage_enabled == TRUE)
                {
                    DBG_IDENTITIES log_info("%s %llu %s", "identities: enabled -> restoring groups for authenticated client_id", current_client->client_id, "\n");
                    identity_store__restore_identity_groups(current_client);
                    if (!current_client->is_authenticated)
                    {
                        clib__unlock(&g_groups_global_rwlock_guard);
                        clib__unlock(&g_icons_global_rwlock_guard);
                        clib__unlock(&g_channels_global_rwlock_guard);
                        goto _label_client_msg__process_public_key_challenge_response_end;
                    }
                }
                else
                {
                    DBG_IDENTITIES log_info("%s", "identities: DISABLED on this server (is_identity_storage_enabled=false) -> no groups will be restored on connect \n");
                }

                // restore saved avatars independently of group membership
                if (g_server_settings.is_avatar_upload_allowed == TRUE)
                {
                    identity_store__restore_identity_avatar(current_client);
                }
            }

            // update groups and rights
            permissions__refresh_guest_membership(current_client);
            channel_groups__refresh_locked(current_client);

            // check the reserved slots
            if (!is_resumed_session && (g_server_settings.is_permission_system_enabled) != FALSE && g_server_settings.reserved_slots > 0 && !permissions__is_allowed_in_groups(current_client, PERMISSION_USE_RESERVED_SLOTS))
            {
                // count connected clients
                for (slot = 0; slot < g_server_settings.max_client_count; slot++)
                {
                    if (g_clients_array[slot].is_existing && g_clients_array[slot].is_authenticated)
                    {
                        connected_count++;
                    }
                }

                // only reserved slots remain
                if (connected_count > g_server_settings.max_client_count - g_server_settings.reserved_slots)
                {
                    server_msg__administration__send_access_denied_to_single_client(current_client, "Only reserved slots are available.");
                    clib__unlock(&g_groups_global_rwlock_guard);
                    clib__unlock(&g_icons_global_rwlock_guard);
                    clib__unlock(&g_channels_global_rwlock_guard);
                    client_session__close_websocket_connection(sender_client_id, FALSE);
                    goto _label_client_msg__process_public_key_challenge_response_end;
                }
            }

            // update the identity store
            identity_store__sync_client_identity_in_store(current_client);
            identity_store__update_offline_public_key(current_client);

            // log join or reconnect
            if (is_resumed_session == TRUE)
            {
                // announced before the lists, so the client applies them as a refresh, not a first build
                server_logs__fast_reconnect(current_client);
                server_msg__connection__send_fast_reconnect_ok_to_single_client(current_client);
            }
            else
            {
                // the join is complete and the username has been checked for duplicates
                server_logs__client_joined(current_client);
            }

            // send status and lists
            server_msg__connection__send_authentication_status_to_single_client(current_client);
            server_msg__channel__send_list_to_single_client(current_client);
            server_msg__administration__send_admin_status_to_single_client(current_client);
            server_msg__connection__send_client_list_to_single_client(current_client);

            // later changes of what this client may see are compared with the rights used for these lists
            channel__remember_sent_view(current_client);

            // send icons, groups, emojis
            server_msg__administration__send_icon_list_to_single_client(current_client);
            server_msg__administration__send_group_list_to_single_client(current_client);
            server_msg__audio__send_active_microphone_usage_for_current_channel_to_single_client(current_client, current_client->channel_id);
            server_msg__emojis__send_list(current_client);

            // a resumed session never left, so the others get no connect broadcast
            if (is_resumed_session == FALSE)
            {
                server_msg__connection__send_client_connect_message_to_all_clients(current_client);

                // ask the streamer about a new arrival and keep existing consent on resume
                video_channel__process_client_joined_channel(current_client);
            }

            // deliver offline messages after the client list identifies their senders
            if (g_server_settings.is_offline_messaging_allowed == TRUE && permissions__is_allowed_in_groups(current_client, PERMISSION_RECEIVE_OFFLINE_MESSAGES) == TRUE && current_client->public_key[0] != 0)
            {
                server_msg__chat__send_queued_offline_messages_to_single_client(current_client);
            }

            // make the first arrival in the root channel its maintainer
            if (is_resumed_session == FALSE)
            {
                channel__welcome_client(current_client);
            }
            else if (current_client->is_idle == FALSE)
            {
                // announce the maintainer again and request fresh keys on resume
                resumed_channel = &g_channel_array[current_client->channel_id];
                server_msg__channel__send_maintainer_id_to_clients_in_same_channel(resumed_channel, resumed_channel->maintainer_id);
            }

            // unlock groups, icons and channels
            clib__unlock(&g_groups_global_rwlock_guard);
            clib__unlock(&g_icons_global_rwlock_guard);
            clib__unlock(&g_channels_global_rwlock_guard);

            // send the server info
            server_msg__server_settings__send_info_to_single_client(current_client, FALSE, (boole)(g_server_settings.server_banner != NULL_POINTER));
        }
    }
    else
    {
        // wrong answer, close connection
        DBG_AUTHENTICATION log_info("%s", " challenge string not equal \n");
        server_logs__join_refused("challenge response mismatch", current_client->ip_address);
        client_session__close_websocket_connection(sender_client_id, FALSE);
    }

_label_client_msg__process_public_key_challenge_response_end:
    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief reads the public key, verification string and Diffie Hellman public value from a validated request
 *
 * @param cJSON* json_root -> the parsed client request
 * @param char** out_public_key -> receives a pointer to the client's public key string
 * @param char** out_verification_string -> receives a pointer to the verification string
 * @param char** out_dh_mix -> receives a pointer to the client's dh public mix string
 *
 * @attention validate all required fields before reading the request
 *
 * @return void
 */
static void _client_msg_connection_internal__get_public_key_and_verification_string_and_dh_public_mix(cJSON *json_root, char **out_public_key, char **out_verification_string, char **out_dh_mix)
{
    cJSON *public_key_json = NULL_POINTER;
    cJSON *verification_string_json = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    cJSON *dh_public_mix_json = NULL_POINTER;

    // read the message object
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    // read the three fields
    public_key_json = cJSON_GetObjectItemCaseSensitive(json_message_object, "value");
    verification_string_json = cJSON_GetObjectItemCaseSensitive(json_message_object, "verification_string");
    dh_public_mix_json = cJSON_GetObjectItemCaseSensitive(json_message_object, "dh_public_mix");

    // set the output pointers
    *out_verification_string = verification_string_json->valuestring;
    *out_public_key = public_key_json->valuestring;
    *out_dh_mix = dh_public_mix_json->valuestring;
}

/**
 * @brief checks the request fields and values
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 client_id -> id of the client
 *
 * @return boole -> TRUE when the request fields are valid, otherwise FALSE
 */
static boole _client_msg_connection_internal__is_public_key_info_message_valid(cJSON *json_root, uint64 client_id)
{
    uint64 public_key_string_length = 0;
    cJSON *json_message_type = NULL_POINTER;
    cJSON *json_message_value = NULL_POINTER;
    cJSON *verification_string = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    uint64 length = 0;
    uint64 maximum_length = 0;
    uint64 digit = 0;

    // read the message object
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    if (json_message_object == 0)
    {
        // no object is not present under key "message", not valid
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " json_message_object is null\n");
        return FALSE;
    }

    // message must be object
    if (cJSON_IsObject(json_message_object) == FALSE)
    {
        // message key exists but it does not store object in it, not valid
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsObject(json_message_object) == false\n");
        return FALSE;
    }

    // json_message_object exists, continue validating received json
    json_message_type = cJSON_GetObjectItemCaseSensitive(json_message_object, "type");
    if (cJSON_IsString(json_message_type) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsString(json_message_type) \n");
        return FALSE;
    }

    // refuse a null type
    if (json_message_type->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " json_message_type->valuestring == NULL \n");
        return FALSE;
    }

    // refuse an empty type
    if (clib__utf8_string_length(json_message_type->valuestring) == 0)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " clib__utf8_string_length(json_message_type->valuestring) \n");
        return FALSE;
    }

    // check the type name
    if (clib__is_string_equal(json_message_type->valuestring, "public_key_info") == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, "clib__is_string_equal(json_message_type->valuestring, \"public_key_info\") \n");
        return FALSE;
    }

    // type is verified, continue validating received json
    json_message_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "value");

    // value must be string
    if (cJSON_IsString(json_message_value) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " json_message_type != string \n");
        return FALSE;
    }

    // refuse a null value
    if (json_message_value->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " json_message_value->valuestring == NULL \n");
        return FALSE;
    }

    // check the base64 modulus length for supported RSA sizes
    // the exact bit length is checked after admission
    {
        public_key_string_length = clib__utf8_string_length(json_message_value->valuestring);

        if (public_key_string_length < PUBLIC_KEY_STRING_MIN_LENGTH || public_key_string_length > PUBLIC_KEY_STRING_MAX_LENGTH || (public_key_string_length % 4) != 0)
        {
            DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " public key string length is not a valid base64 modulus \n");
            return FALSE;
        }
    }

    // it's verified that json contains client's public key, continue json validation
    verification_string = cJSON_GetObjectItemCaseSensitive(json_message_object, "verification_string");
    if (cJSON_IsString(verification_string) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " json_message_type != string \n");
        return FALSE;
    }

    // refuse null verification string
    if (verification_string->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " verification_string->valuestring == NULL \n");
        return FALSE;
    }

    // refuse empty verification string
    if (clib__utf8_string_length(verification_string->valuestring) == 0)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " clib__utf8_string_length(verification_string->valuestring) \n");
        return FALSE;
    }

    // it's verified that json contains verification_string, continue json validation
    verification_string = cJSON_GetObjectItemCaseSensitive(json_message_object, "dh_public_mix");
    if (cJSON_IsString(verification_string) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " dh_public_mix != string \n");
        return FALSE;
    }

    // refuse null DH mix
    if (verification_string->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " dh_public_mix->valuestring == NULL \n");
        return FALSE;
    }

    // a DH public value is a decimal number smaller than the known prime
    // check its size and digits before parsing it as a large integer
    {
        length = clib__strlen(verification_string->valuestring);
        maximum_length = sizeof(DH_MODULUS_STR) - 1;

        if (length == 0 || length > maximum_length)
        {
            return FALSE;
        }
        for (digit = 0; digit < length; digit++)
        {
            if (verification_string->valuestring[digit] < '0' || verification_string->valuestring[digit] > '9')
            {
                return FALSE;
            }
        }
    }

    // it's verified that json contains dh_public_mix, json appears to be valid
    return TRUE;
}

/**
 * @brief checks that the original connection still occupies its slot and awaits key exchange
 *
 * @param void* argument -> pending_login_t containing the client id and original socket
 *
 * @attention release the login queue mutex before this function takes the clients read lock
 *
 * @return boole -> TRUE when this connection may begin its login. FALSE otherwise
 */
static boole _client_msg_connection_internal__login_connection_is_valid(void *argument)
{
    pending_login_t *pending = NULL_POINTER;
    boole is_current_connection = FALSE;

    pending = argument;

    // check the connection state
    clib__read_lock(&g_clients_global_rwlock_guard);
    is_current_connection = ((((base__is_current_client_request(pending->client_id) == TRUE) && (pending->client_id < (uint64)g_server_settings.max_client_count)) && (g_clients_array[pending->client_id].is_existing == TRUE && g_clients_array[pending->client_id].p_ws_connection == pending->socket && g_clients_array[pending->client_id].is_authenticated == FALSE && g_clients_array[pending->client_id].is_public_key_challenge_sent == FALSE)) && (ws_get_state(pending->socket) == WS_STATE_OPEN)) && (base__is_server_ram_budget_reached() == FALSE);
    clib__unlock(&g_clients_global_rwlock_guard);
    return is_current_connection;
}

/**
 * @brief checks that the challenge response contains a message with a string value
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 client_id -> id of the client
 *
 * @return boole -> TRUE when the request fields are valid, otherwise FALSE
 */
static boole _client_msg_connection_internal__is_public_key_challenge_response_valid(cJSON *json_root, uint64 client_id)
{
    cJSON *json_message_value = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;

    // check the message object
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    if (json_message_object == 0)
    {
        // no object is not present under key "message", not valid
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " json_message_object is null\n");
        return FALSE;
    }

    // value must be string
    json_message_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "value");

    if (cJSON_IsString(json_message_value) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " json_message_type != string \n");
        return FALSE;
    }

    // refuse a null value
    if (json_message_value->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " json_message_value->valuestring == NULL \n");
        return FALSE;
    }

    return TRUE;
}

/**
 * @brief reads the challenge string from a validated response
 *
 * @param cJSON* json_root -> the parsed client request
 *
 * @attention validate all required fields before reading the request
 *
 * @return char* -> challenge string owned by the parsed request
 */
static char *_client_msg_connection_internal__get_challenge_string(cJSON *json_root)
{
    cJSON *json_message_object = NULL_POINTER;
    cJSON *challenge_string = NULL_POINTER;
    char *result = NULL_POINTER;

    // read the message object
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    // find the value field
    challenge_string = cJSON_GetObjectItemCaseSensitive(json_message_object, "value");

    // return its string
    result = challenge_string->valuestring;

    return result;
}

/**
 * @brief tells whether a username is free for this client to take while it is logging in
 *
 * @param cstring candidate_username -> the name being tried
 * @param uint64 client_index -> the client that wants it
 *
 * @return boole -> TRUE when nobody else connected uses it
 */
static boole _client_msg_connection_internal__is_username_free_at_login(cstring candidate_username, uint64 client_index)
{
    uint64 i = 0;

    // compare with every client
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        // skip unauthenticated clients
        if (g_clients_array[i].is_existing == FALSE || g_clients_array[i].is_authenticated == FALSE)
        {
            continue;
        }

        // skip the client itself
        if (i == client_index)
        {
            continue;
        }

        // skip same public key
        if (g_clients_array[client_index].public_key[0] != 0 && clib__is_string_equal(g_clients_array[i].public_key, g_clients_array[client_index].public_key) == TRUE)
        {
            continue;
        }

        // name is in use
        if (clib__is_string_equal(g_clients_array[i].username, candidate_username) == TRUE)
        {
            return FALSE;
        }
    }

    return TRUE;
}

/**
 * @brief tries the chosen name and numbered alternatives without taking another identity's name
 *
 * @param cJSON* json_root -> challenge response, optionally containing message.chosen_username
 * @param uint64 client_index -> client being authenticated
 *
 * @attention the caller holds the clients write lock
 *
 * @return boole -> TRUE when a name was applied, otherwise FALSE to use the default name
 */
static boole _client_msg_connection_internal__try_apply_chosen_username(cJSON *json_root, uint64 client_index)
{
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_chosen_username = NULL_POINTER;
    char candidate_username[USERNAME_MAX_LENGTH] = { 0 };
    char suffix_buffer[16] = { 0 };
    int64 chosen_length = 0;
    uint64 i = 0;

    // check the message object
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    if (json_message_object == 0)
    {
        return FALSE;
    }

    // check the username field
    json_chosen_username = cJSON_GetObjectItemCaseSensitive(json_message_object, "chosen_username");
    if (cJSON_IsString(json_chosen_username) == FALSE || json_chosen_username->valuestring == NULL_POINTER)
    {
        return FALSE;
    }

    // check the name length
    chosen_length = clib__utf8_string_length_check_max_length(json_chosen_username->valuestring, 50);
    if (chosen_length <= 0)
    {
        return FALSE;
    }

    // try the requested name before appending a number
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        // build the candidate name
        clib__null_memory(candidate_username, USERNAME_MAX_LENGTH);
        clib__null_memory(suffix_buffer, sizeof(suffix_buffer));
        clib__string_copy_n(candidate_username, sizeof(candidate_username), json_chosen_username->valuestring, chosen_length);

        // add the number suffix
        if (i > 0)
        {
            clib__string_format(suffix_buffer, sizeof(suffix_buffer), "%llu", (uint64)(i + 1));

            // a name that long has no room left for a number, so stop trying
            if ((chosen_length + (int64)clib__utf8_string_length(suffix_buffer)) > 50)
            {
                break;
            }

            if (!clib__string_append(candidate_username, sizeof(candidate_username), suffix_buffer))
            {
                break;
            }
        }

        // use a free name
        if (_client_msg_connection_internal__is_username_free_at_login(candidate_username, client_index) == TRUE)
        {
            clib__null_memory(g_clients_array[client_index].username, USERNAME_MAX_LENGTH);
            clib__string_copy(g_clients_array[client_index].username, sizeof(g_clients_array[client_index].username), candidate_username);
            DBG_AUTHENTICATION log_info("%s %llu %s %s %s", "client ", client_index, " connected with chosen username ", g_clients_array[client_index].username, "\n");
            return TRUE;
        }
    }

    // no free name found
    DBG_AUTHENTICATION log_info("%s %s %s", "chosen username ", json_chosen_username->valuestring, " and its numbered variants are all taken - falling back to an assigned name \n");
    return FALSE;
}

/**
 * @brief writes a username suffix starting with a through z and continuing with aa
 *
 * @param uint64 number -> which variant to write, counted from 0
 * @param char* out_letters -> receives the letters and an ending zero byte
 * @param uint64 out_letters_size -> size of out_letters in bytes, at least 2
 *
 * @return void
 */
static void _client_msg_connection_internal__write_username_letters(uint64 number, char *out_letters, uint64 out_letters_size)
{
    char reversed[16] = { 0 };
    uint64 length = 0;
    uint64 i = 0;

    // count in base 26 without a zero digit: after "z" comes "aa", not "ba"
    number++;
    while (number > 0 && length < sizeof(reversed))
    {
        number--;
        reversed[length] = (char)('a' + (number % 26));
        length++;
        number /= 26;
    }

    // write in order
    for (i = 0; i < length && i + 1 < out_letters_size; i++)
    {
        out_letters[i] = reversed[length - 1 - i];
    }
    out_letters[i] = 0;
}

/**
 * @brief restores a saved username, adding letters when another connected client uses it
 *
 * @param uint64 client_index -> client being authenticated
 *
 * @attention the caller holds the clients write lock
 *
 * @return boole -> TRUE when a name was applied. FALSE when the identity is not saved or has no saved name
 */
static boole _client_msg_connection_internal__try_apply_saved_username(uint64 client_index)
{
    client_t *client = NULL_POINTER;
    char saved_username[USERNAME_MAX_LENGTH] = { 0 };
    char candidate_username[USERNAME_MAX_LENGTH] = { 0 };
    char letters[16] = { 0 };
    uint64 i = 0;

    client = &g_clients_array[client_index];

    // no saved username
    if (g_server_settings.is_identity_storage_enabled == FALSE || identity_store__read_identity_username(client->public_key, saved_username, sizeof(saved_username)) == FALSE)
    {
        return FALSE;
    }

    // try the saved name before appending letters
    for (i = 0; i <= g_server_settings.max_client_count; i++)
    {
        // build the candidate
        clib__null_memory(candidate_username, sizeof(candidate_username));
        clib__string_copy(candidate_username, sizeof(candidate_username), saved_username);
        if (i > 0)
        {
            _client_msg_connection_internal__write_username_letters(i - 1, letters, sizeof(letters));

            // a name that long has no room left for the letters, so stop trying
            if (!clib__string_append(candidate_username, sizeof(candidate_username), letters))
            {
                break;
            }
        }

        // use a free name
        if (_client_msg_connection_internal__is_username_free_at_login(candidate_username, client_index) == TRUE)
        {
            clib__null_memory(client->username, USERNAME_MAX_LENGTH);
            clib__string_copy(client->username, sizeof(client->username), candidate_username);
            clib__null_memory(client->preferred_username, USERNAME_MAX_LENGTH);
            clib__string_copy(client->preferred_username, sizeof(client->preferred_username), saved_username);
            DBG_AUTHENTICATION log_info("%s %llu %s %s %s", "client ", client_index, " connected with saved username ", client->username, "\n");
            return TRUE;
        }
    }
    return FALSE;
}
