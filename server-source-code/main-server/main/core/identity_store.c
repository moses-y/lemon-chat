// this file stores identities, groups, avatars and offline messages

#include "../clib/clib_vector.h"
#include "identity_store.h"
#include "permissions.h"
#include "../definitions.h"
#include "../../third-party/dave-g-json/cJSON.h"
#include "../../third-party/rxi-log/log.h"
#include "../../third-party/eteran-cvector/cvector.h"
#include "../base.h"
#include "../memory_manager.h"
#include "../clib/clib.h"
#include "../util.h"
#include "../../third-party/zhicheng/base64.h"
#include "../../third-party/ITH-sha/sha256.h"

// file globals
uint64 g_offline_message_sequence_counter = 0;
offline_chat_message_t *g_offline_messages = NULL_POINTER;
pthread_mutex_t g_offline_messages_mutex = PTHREAD_MUTEX_INITIALIZER;
client_stored_data_t *g_client_stored_data;

// take the identity or offline message mutex last and release it before locking again
pthread_mutex_t g_client_stored_data_mutex = PTHREAD_MUTEX_INITIALIZER;

/**
 * @brief looks for the supplied key string in stored identity records
 *
 * @param char* public_key -> key string to compare with stored records
 *
 * @return boole -> TRUE if a matching record exists, otherwise FALSE
 */
boole identity_store__is_public_key_present_in_client_stored_data(char *public_key)
{
    boole result = FALSE;
    uint64 i = 0;

    // lock the identity store
    pthread_mutex_lock(&g_client_stored_data_mutex);

    // find the public key
    for (i = 0; i < MAX_CLIENT_STORED_DATA; i++)
    {
        if (clib__is_string_equal(g_client_stored_data[i].public_key, public_key) == TRUE)
        {
            DBG_IDENTITIES log_info("%s", "matched a stored identity");
            result = TRUE;
            break;
        }
    }

    // unlock the identity store
    pthread_mutex_unlock(&g_client_stored_data_mutex);

    return result;
}

/**
 * @brief copies the username that was saved with an identity when it was last connected
 *
 * @param const char* public_key -> the public key of the client that is logging in
 * @param char* out_username -> receives the saved username
 * @param uint64 out_username_size -> size of out_username in bytes
 *
 * @return boole -> TRUE when the identity is saved and has a username, FALSE otherwise, out_username is then empty
 */
boole identity_store__read_identity_username(const char *public_key, char *out_username, uint64 out_username_size)
{
    char identity_hash[BASE64_ENCODE_OUT_SIZE(32)] = { 0 };
    uint64 i = 0;
    boole is_found = FALSE;

    // check arguments
    if (public_key == NULL_POINTER || public_key[0] == 0 || out_username == NULL_POINTER || out_username_size == 0)
    {
        return FALSE;
    }

    // hash the key
    out_username[0] = 0;
    util__hash_password_to_base64(public_key, identity_hash, sizeof(identity_hash));

    // find the identity
    pthread_mutex_lock(&g_client_stored_data_mutex);
    for (i = 0; i < MAX_CLIENT_STORED_DATA; i++)
    {
        if (clib__is_string_equal(g_client_stored_data[i].public_key, identity_hash) == TRUE)
        {
            if (g_client_stored_data[i].username[0] != 0)
            {
                clib__string_copy(out_username, out_username_size, g_client_stored_data[i].username);
                is_found = TRUE;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_client_stored_data_mutex);

    return is_found;
}

/**
 * @brief restores saved groups and admin access for a returning client
 *
 * @param client_t* client -> the freshly authenticated client whose groups should be restored
 *
 * @attention check that identity storage is enabled and hold the clients write lock and groups read lock
 *
 * @note this function takes g_client_stored_data_mutex after the other locks
 *
 * @return void
 */
void identity_store__restore_identity_groups(client_t *client)
{
    char identity_hash[BASE64_ENCODE_OUT_SIZE(32)] = { 0 };
    uint64 i = 0;
    uint64 t = 0;
    uint64 group_id = 0;
    boole match_found = FALSE;
    uint64 restored_count = 0;

    // check the client
    if (client == NULL_POINTER)
    {
        DBG_IDENTITIES log_info("%s", "restore_identity_groups: client is NULL, nothing to restore \n");
        return;
    }

    // hash the public key
    util__hash_password_to_base64(client->public_key, identity_hash, sizeof(identity_hash));

    DBG_IDENTITIES log_info("%s", "checking stored groups");

    // lock the identity store
    pthread_mutex_lock(&g_client_stored_data_mutex);

    // find the identity
    for (i = 0; i < MAX_CLIENT_STORED_DATA; i++)
    {
        // skip empty slots
        if (g_client_stored_data[i].public_key[0] == 0)
        {
            continue;
        }

        // skip other identities
        if (clib__is_string_equal(g_client_stored_data[i].public_key, identity_hash) == FALSE)
        {
            continue;
        }

        // reserve space for groups
        if (g_client_stored_data[i].group_id_count > MAX_GROUPS_FOR_SINGLE_CLIENT || !clib__int_vector_reserve(&client->group_ids, cvector_size(client->group_ids) + MAX_GROUPS_FOR_SINGLE_CLIENT))
        {
            // restore all groups together to preserve restrictions
            pthread_mutex_unlock(&g_client_stored_data_mutex);
            client->is_authenticated = FALSE;
            ws_abort_client(client->p_ws_connection);
            return;
        }

        // set the found flag
        match_found = TRUE;
        DBG_IDENTITIES log_info("%s %llu %s %llu %s", "restore_identity_groups: MATCH in store slot", i, "with", (uint64)g_client_stored_data[i].group_id_count, "stored group ids \n");

        // restore the groups
        for (t = 0; t < g_client_stored_data[i].group_id_count; t++)
        {
            group_id = g_client_stored_data[i].group_ids[t];

            // guest is assigned from the current memberships after restoration
            if (group_id == g_guest_group_id || group_id >= MAX_GROUPS || g_groups_array[group_id].is_existing == FALSE)
            {
                DBG_IDENTITIES log_info("%s %llu %s", "restore_identity_groups: skipping stored group id", group_id, "- it no longer exists on the server \n");
                continue;
            }

            // add the group
            cvector_push_back(client->group_ids, (int32)group_id);
            restored_count++;
            DBG_IDENTITIES log_info("%s %llu %s", "restore_identity_groups: restored group id", group_id, "\n");

            // set the admin flag
            if (group_id == ADMIN_GROUP_ID && g_server_settings.is_permission_system_enabled == TRUE)
            {
                client->is_admin = TRUE;
                DBG_IDENTITIES log_info("%s", "restore_identity_groups: admin group restored -> client re-granted admin \n");
            }
        }

        break;
    }

    // unlock the identity store
    pthread_mutex_unlock(&g_client_stored_data_mutex);

    // log the result
    if (match_found == FALSE)
    {
        DBG_IDENTITIES log_info("%s", "no stored groups found for this identity");
    }
    else
    {
        DBG_IDENTITIES log_info("%s %llu %s", "restore_identity_groups: done, restored", restored_count, "group(s) \n");
    }
}

/**
 * @brief restores the saved avatar independently of group restoration
 *
 * @param client_t* client -> the just authenticated client
 *
 * @attention the caller holds the clients lock while the avatar is replaced
 *
 * @note this function takes g_client_stored_data_mutex after the other locks
 *
 * @return void
 */
void identity_store__restore_identity_avatar(client_t *client)
{
    char identity_hash[BASE64_ENCODE_OUT_SIZE(32)] = { 0 };
    uint64 i = 0;
    uint64 avatar_len = 0;

    // check the client
    if (client == NULL_POINTER || client->public_key[0] == 0)
    {
        return;
    }

    // hash the public key
    util__hash_password_to_base64(client->public_key, identity_hash, sizeof(identity_hash));

    // lock the identity store
    pthread_mutex_lock(&g_client_stored_data_mutex);

    // find the identity
    for (i = 0; i < MAX_CLIENT_STORED_DATA; i++)
    {
        if (clib__is_string_equal(g_client_stored_data[i].public_key, identity_hash) == TRUE)
        {
            if (g_client_stored_data[i].base64_avatar[0] != 0)
            {
                // read the avatar length
                avatar_len = clib__utf8_string_length(&g_client_stored_data[i].base64_avatar[0]);

                // free the old avatar
                if (client->base64_avatar != NULL_POINTER)
                {
                    memorymanager__free((nuint)client->base64_avatar);
                    client->base64_avatar = NULL_POINTER;
                }

                // copy the saved avatar
                client->base64_avatar = (char *)memorymanager__allocate(avatar_len + 1, MEMALLOC_AVATAR);
                if (client->base64_avatar != NULL_POINTER)
                {
                    clib__copy_memory(&g_client_stored_data[i].base64_avatar[0], client->base64_avatar, avatar_len, avatar_len);
                    DBG_IDENTITIES log_info("%s %llu %s", "restore_identity_avatar: restored avatar for client_id", client->client_id, "\n");
                }
            }
            break;
        }
    }

    // unlock the identity store
    pthread_mutex_unlock(&g_client_stored_data_mutex);
}

/**
 * @brief saves connected clients' groups and offline messaging keys in memory
 *
 * @attention the caller holds the clients and groups locks
 *
 * @return void
 */
void identity_store__snapshot_connected_clients_into_identity_store(void)
{
    uint64 i = 0;

    // save every client
    for (i = 0; i < (uint64)g_server_settings.max_client_count; i++)
    {
        identity_store__sync_client_identity_in_store(&g_clients_array[i]);
        identity_store__update_offline_public_key(&g_clients_array[i]);
    }
}

/**
 * @brief updates the client's stored groups for the next reconnect
 *
 * @param client_t* client -> the client whose groups just changed
 *
 * @attention the caller holds the clients lock while the group list is read
 *
 * @note this function takes g_client_stored_data_mutex after the other locks
 *
 * @note disabled storage skips updates and empty entries survive only with an avatar or offline key
 *
 * @return void
 */
void identity_store__sync_client_identity_in_store(client_t *client)
{
    char identity_hash[BASE64_ENCODE_OUT_SIZE(32)] = { 0 };
    uint64 group_count = 0;
    uint64 t = 0;
    uint64 j = 0;
    int64 slot = 0;

    // check the setting
    if (g_server_settings.is_identity_storage_enabled == FALSE)
    {
        return;
    }

    // check the client
    if (client == NULL_POINTER)
    {
        return;
    }

    // check the client state
    if (client->is_existing == FALSE || client->is_authenticated == FALSE || client->is_music_bot == TRUE)
    {
        return;
    }

    // check the public key
    if (client->public_key[0] == 0)
    {
        return; // no key yet -> nothing to key the identity on
    }

    // hash the public key
    util__hash_password_to_base64(client->public_key, identity_hash, sizeof(identity_hash));

    // count the groups
    for (t = 0; t < cvector_size(client->group_ids); t++)
    {
        if ((uint64)client->group_ids[t] != g_guest_group_id)
        {
            group_count++;
        }
    }

    // lock the identity store
    pthread_mutex_lock(&g_client_stored_data_mutex);

    // find this identity's existing slot (if any)
    slot = -1;
    for (j = 0; j < MAX_CLIENT_STORED_DATA; j++)
    {
        if (clib__is_string_equal(g_client_stored_data[j].public_key, identity_hash) == TRUE)
        {
            slot = (int64)j;
            break;
        }
    }

    // remove entry without data
    if (group_count == 0 && (slot == -1 || (g_client_stored_data[slot].base64_avatar[0] == 0 && g_client_stored_data[slot].raw_public_key[0] == 0)))
    {
        if (slot != -1)
        {
            clib__null_memory(&g_client_stored_data[slot], sizeof(client_stored_data_t));
        }
        pthread_mutex_unlock(&g_client_stored_data_mutex);
        return;
    }

    // use a free slot for the new identity
    if (slot == -1)
    {
        for (j = 0; j < MAX_CLIENT_STORED_DATA; j++)
        {
            if (g_client_stored_data[j].public_key[0] == 0)
            {
                slot = (int64)j;
                break;
            }
        }
    }

    // the store is full
    if (slot == -1)
    {
        DBG_IDENTITIES log_info("%s %llu %s", "sync_identity: identity store FULL, cannot store client_id", client->client_id, "\n");
        pthread_mutex_unlock(&g_client_stored_data_mutex);
        return;
    }

    // keep the saved avatar when updating groups
    clib__null_memory(&g_client_stored_data[slot].public_key[0], MAX_PUBLIC_KEY_LENGTH);
    clib__null_memory(&g_client_stored_data[slot].username[0], USERNAME_MAX_LENGTH);
    clib__null_memory(&g_client_stored_data[slot].group_ids[0], sizeof(g_client_stored_data[slot].group_ids));
    clib__string_copy(g_client_stored_data[slot].public_key, sizeof(g_client_stored_data[slot].public_key), identity_hash);

    // save the username without the letter that is added while another client uses the name
    clib__string_copy(g_client_stored_data[slot].username, sizeof(g_client_stored_data[slot].username), client->preferred_username[0] != 0 ? client->preferred_username : client->username);

    // copy the groups
    g_client_stored_data[slot].group_id_count = 0;
    for (t = 0; t < cvector_size(client->group_ids) && g_client_stored_data[slot].group_id_count < MAX_GROUPS_FOR_SINGLE_CLIENT; t++)
    {
        if ((uint64)client->group_ids[t] == g_guest_group_id)
        {
            continue;
        }
        g_client_stored_data[slot].group_ids[g_client_stored_data[slot].group_id_count] = (uint64)client->group_ids[t];
        g_client_stored_data[slot].group_id_count++;
    }

    DBG_IDENTITIES log_info("%s", "updated the stored identity groups");

    // unlock the identity store
    pthread_mutex_unlock(&g_client_stored_data_mutex);
}

/**
 * @brief removes the identity from memory and leaves the disk copy until the next settings save
 *
 * @param char* identity_hash -> the base64 hash identifying the identity to drop
 *
 * @attention the caller must update any connected client separately
 *
 * @note this function takes g_client_stored_data_mutex after the other locks
 *
 * @return boole -> TRUE if a matching entry was found and cleared
 */
boole identity_store__delete_identity_from_store_by_hash(char *identity_hash)
{
    uint64 i = 0;
    boole found = FALSE;

    // check the identity hash
    if (identity_hash == NULL_POINTER || identity_hash[0] == 0)
    {
        return FALSE;
    }

    // lock the identity store
    pthread_mutex_lock(&g_client_stored_data_mutex);

    // clear the matching slot
    for (i = 0; i < MAX_CLIENT_STORED_DATA; i++)
    {
        if (clib__is_string_equal(g_client_stored_data[i].public_key, identity_hash) == TRUE)
        {
            clib__null_memory(&g_client_stored_data[i], sizeof(client_stored_data_t));
            found = TRUE;
            DBG_IDENTITIES log_info("%s", "removed the stored identity");
            break;
        }
    }

    // unlock the identity store
    pthread_mutex_unlock(&g_client_stored_data_mutex);

    return found;
}

/**
 * @brief stores or clears the avatar for an identity
 *
 * @param char* identity_hash -> base64(SHA256(public_key)) of the identity, the store's key
 * @param char* base64_avatar -> the base64 avatar to store, or NULL/empty to clear it
 *
 * @note this function takes g_client_stored_data_mutex after the other locks
 *
 * @note A null or empty avatar clears it and removes the entry if no groups or offline messaging key remain
 *
 * @return void
 */
void identity_store__set_identity_avatar_by_hash(char *identity_hash, char *base64_avatar)
{
    uint64 i = 0;
    int64 slot = -1;
    boole clearing = FALSE;

    // check the identity hash
    if (identity_hash == NULL_POINTER || identity_hash[0] == 0)
    {
        return;
    }

    // choose store or clear
    clearing = (boole)(base64_avatar == NULL_POINTER || base64_avatar[0] == 0);

    // lock the identity store
    pthread_mutex_lock(&g_client_stored_data_mutex);

    // find the identity
    for (i = 0; i < MAX_CLIENT_STORED_DATA; i++)
    {
        if (clib__is_string_equal(g_client_stored_data[i].public_key, identity_hash) == TRUE)
        {
            slot = (int64)i;
            break;
        }
    }

    // create missing entry
    if (slot == -1)
    {
        // nothing to clear
        if (clearing == TRUE)
        {
            pthread_mutex_unlock(&g_client_stored_data_mutex);
            return; // nothing stored to clear
        }

        // find a free slot
        for (i = 0; i < MAX_CLIENT_STORED_DATA; i++)
        {
            if (g_client_stored_data[i].public_key[0] == 0)
            {
                slot = (int64)i;
                break;
            }
        }

        // the store is full
        if (slot == -1)
        {
            DBG_IDENTITIES log_info("%s", "set_identity_avatar: identity store FULL, cannot store avatar \n");
            pthread_mutex_unlock(&g_client_stored_data_mutex);
            return;
        }

        // store the identity hash
        clib__null_memory(&g_client_stored_data[slot], sizeof(client_stored_data_t));
        clib__string_copy(g_client_stored_data[slot].public_key, sizeof(g_client_stored_data[slot].public_key), identity_hash);
    }

    // clear the old avatar
    clib__null_memory(&g_client_stored_data[slot].base64_avatar[0], MAX_CLIENT_AVATAR_LENGTH);

    // store a given avatar
    if (clearing == FALSE)
    {
        clib__string_copy(g_client_stored_data[slot].base64_avatar, sizeof(g_client_stored_data[slot].base64_avatar), base64_avatar);
    }
    else if (g_client_stored_data[slot].group_id_count == 0 && g_client_stored_data[slot].raw_public_key[0] == 0)
    {
        // drop the empty identity
        clib__null_memory(&g_client_stored_data[slot], sizeof(client_stored_data_t));
    }

    // unlock the identity store
    pthread_mutex_unlock(&g_client_stored_data_mutex);
}

/**
 * @brief records the last visit in Unix seconds when identity and visit tracking are enabled
 *
 * @param char* identity_hash -> base64 hash of the client's public key
 *
 * @return void
 */
void identity_store__touch_identity_last_seen_by_hash(char *identity_hash)
{
    uint64 i = 0;

    // check the settings
    if (g_server_settings.is_identity_storage_enabled == FALSE || g_server_settings.is_last_seen_enabled == FALSE)
    {
        return;
    }

    // check the identity hash
    if (identity_hash == NULL_POINTER || identity_hash[0] == 0)
    {
        return;
    }

    // lock the identity store
    pthread_mutex_lock(&g_client_stored_data_mutex);

    // update last seen time
    for (i = 0; i < MAX_CLIENT_STORED_DATA; i++)
    {
        if (clib__is_string_equal(g_client_stored_data[i].public_key, identity_hash) == TRUE)
        {
            g_client_stored_data[i].last_seen_unix_seconds = (int64)time(NULL_POINTER);
            break;
        }
    }

    // unlock the identity store
    pthread_mutex_unlock(&g_client_stored_data_mutex);
}

/**
 * @brief stores the public key for offline messaging when both features are enabled
 *
 * @param char* identity_hash -> base64 hash of the public key (the store's key)
 * @param char* raw_public_key -> the public key itself
 *
 * @return void
 */
void identity_store__store_identity_raw_public_key(char *identity_hash, char *raw_public_key)
{
    uint64 i = 0;
    int64 slot = -1;

    // check the settings
    if (g_server_settings.is_identity_storage_enabled == FALSE || g_server_settings.is_offline_messaging_allowed == FALSE)
    {
        return;
    }

    // check arguments
    if (!(identity_hash != NULL_POINTER && identity_hash[0] != 0) || !(raw_public_key != NULL_POINTER && raw_public_key[0] != 0))
    {
        return;
    }

    // refuse long key
    if (clib__utf8_string_length(raw_public_key) >= MAX_PUBLIC_KEY_LENGTH)
    {
        return;
    }

    // lock the identity store
    pthread_mutex_lock(&g_client_stored_data_mutex);

    // find the identity
    for (i = 0; i < MAX_CLIENT_STORED_DATA; i++)
    {
        if (clib__is_string_equal(g_client_stored_data[i].public_key, identity_hash) == TRUE)
        {
            slot = (int64)i;
            break;
        }
    }

    // create missing entry
    if (slot == -1)
    {
        // find a free slot
        for (i = 0; i < MAX_CLIENT_STORED_DATA; i++)
        {
            if (g_client_stored_data[i].public_key[0] == 0)
            {
                slot = (int64)i;
                break;
            }
        }

        // the store is full
        if (slot == -1)
        {
            DBG_IDENTITIES log_info("%s", "store_identity_raw_public_key: identity store FULL \n");
            pthread_mutex_unlock(&g_client_stored_data_mutex);
            return;
        }

        // store the identity hash
        clib__null_memory(&g_client_stored_data[slot], sizeof(client_stored_data_t));
        clib__string_copy(g_client_stored_data[slot].public_key, sizeof(g_client_stored_data[slot].public_key), identity_hash);
    }

    // store the public key
    clib__null_memory(&g_client_stored_data[slot].raw_public_key[0], MAX_PUBLIC_KEY_LENGTH);
    clib__string_copy(g_client_stored_data[slot].raw_public_key, sizeof(g_client_stored_data[slot].raw_public_key), raw_public_key);

    // unlock the identity store
    pthread_mutex_unlock(&g_client_stored_data_mutex);
}

/**
 * @brief removes the public key used to send offline messages to this identity
 *
 * @param char* identity_hash -> identity whose saved public key is removed
 *
 * @return void
 */
void identity_store__clear_identity_raw_public_key(char *identity_hash)
{
    uint64 i = 0;

    // check the identity hash
    if (identity_hash == NULL_POINTER || identity_hash[0] == 0)
    {
        return;
    }

    // lock the identity store
    pthread_mutex_lock(&g_client_stored_data_mutex);

    // clear the saved key
    for (i = 0; i < MAX_CLIENT_STORED_DATA; i++)
    {
        if (clib__is_string_equal(g_client_stored_data[i].public_key, identity_hash) == TRUE)
        {
            clib__null_memory(&g_client_stored_data[i].raw_public_key[0], MAX_PUBLIC_KEY_LENGTH);
            break;
        }
    }

    // unlock the identity store
    pthread_mutex_unlock(&g_client_stored_data_mutex);
}

/**
 * @brief queues an encrypted message for an offline recipient
 *
 * @param char* recipient_identity_hash -> recipient identity
 * @param char* sender_identity_hash -> who sent it
 * @param char* sender_name -> the sender's name, for display on delivery
 * @param char* base64_encrypted_message -> borrowed ciphertext copied into the inbox on success
 *
 * @note this function takes g_offline_messages_mutex after the other locks
 *
 * @return boole -> TRUE when the message was queued
 */
boole identity_store__queue_offline_message(char *recipient_identity_hash, char *sender_identity_hash, char *sender_name, char *base64_encrypted_message)
{
    uint64 i = 0;
    int64 message_length_bytes = 0;
    offline_chat_message_t replacement = { 0 };
    offline_chat_message_t *slot = NULL_POINTER;
    uint64 messages_for_recipient = 0;
    int64 free_slot = -1;
    int64 oldest_slot = -1;
    uint64 oldest_sequence_number = 0;
    char *message_copy = NULL_POINTER;

    // check arguments
    if (g_offline_messages == NULL_POINTER || recipient_identity_hash == NULL_POINTER || base64_encrypted_message == NULL_POINTER)
    {
        return FALSE;
    }

    // check message length
    message_length_bytes = clib__string_length(base64_encrypted_message, MAX_OFFLINE_MESSAGE_LENGTH);
    if (message_length_bytes <= 0)
    {
        DBG_IDENTITIES log_info("%s", "queue_offline_message: empty or oversize message dropped \n");
        return FALSE;
    }

    // prepare the sender details
    if (!clib__string_copy(replacement.recipient_identity_hash, sizeof(replacement.recipient_identity_hash), recipient_identity_hash) || !clib__string_copy(replacement.sender_identity_hash, sizeof(replacement.sender_identity_hash), sender_identity_hash) || !clib__string_copy(replacement.sender_name, sizeof(replacement.sender_name), sender_name))
    {
        return FALSE;
    }

    // lock the offline messages
    pthread_mutex_lock(&g_offline_messages_mutex);

    // find a free slot and the oldest message for this recipient
    for (i = 0; i < MAX_OFFLINE_MESSAGES; i++)
    {
        if (g_offline_messages[i].is_used == FALSE)
        {
            if (free_slot == -1)
            {
                free_slot = (int64)i;
            }
            continue;
        }

        if (clib__is_string_equal(&g_offline_messages[i].recipient_identity_hash[0], recipient_identity_hash) == TRUE)
        {
            messages_for_recipient++;

            if (oldest_slot == -1 || g_offline_messages[i].sequence_number < oldest_sequence_number)
            {
                oldest_slot = (int64)i;
                oldest_sequence_number = g_offline_messages[i].sequence_number;
            }
        }
    }

    // replace the oldest message when the recipient reaches the limit
    if (messages_for_recipient >= MAX_OFFLINE_MESSAGES_PER_IDENTITY && oldest_slot != -1)
    {
        free_slot = oldest_slot;
    }

    // refuse when full
    if (free_slot == -1)
    {
        DBG_IDENTITIES log_info("%s", "queue_offline_message: queue FULL, message refused \n");
        pthread_mutex_unlock(&g_offline_messages_mutex);
        return FALSE;
    }

    // prepare before replacing
    message_copy = (char *)memorymanager__allocate((uint64)message_length_bytes + 1, MEMALLOC_OFFLINE_MESSAGE);
    if (message_copy == NULL_POINTER)
    {
        pthread_mutex_unlock(&g_offline_messages_mutex);
        return FALSE;
    }

    // copy including terminator
    clib__copy_memory(base64_encrypted_message, message_copy, message_length_bytes + 1, message_length_bytes + 1);
    replacement.is_used = TRUE;
    replacement.base64_encrypted_message = message_copy;
    replacement.message_length = (uint64)message_length_bytes;
    replacement.queued_unix_seconds = (int64)time(NULL_POINTER);
    replacement.sequence_number = ++g_offline_message_sequence_counter;

    // commit the replacement
    slot = &g_offline_messages[free_slot];
    if (slot->is_used)
    {
        memorymanager__free((nuint)slot->base64_encrypted_message);
    }
    *slot = replacement;
    clib__null_memory(&replacement, sizeof(replacement));

    DBG_IDENTITIES log_info("%s %llu %s", "queue_offline_message: queued as sequence", g_offline_messages[free_slot].sequence_number, "\n");

    // unlock the offline messages
    pthread_mutex_unlock(&g_offline_messages_mutex);

    return TRUE;
}

/**
 * @brief releases all messages queued for an identity after delivery or deletion
 *
 * @param char* identity_hash -> whose messages to drop
 *
 * @note this function takes g_offline_messages_mutex after the other locks
 *
 * @return void
 */
void identity_store__free_offline_messages_for_identity(char *identity_hash)
{
    uint64 i = 0;

    // check arguments
    if (g_offline_messages == NULL_POINTER || identity_hash == NULL_POINTER || identity_hash[0] == 0)
    {
        return;
    }

    // lock the offline messages
    pthread_mutex_lock(&g_offline_messages_mutex);

    DBG_IDENTITIES log_info("%s", "clearing queued offline messages");

    // free matching messages
    for (i = 0; i < MAX_OFFLINE_MESSAGES; i++)
    {
        if (g_offline_messages[i].is_used == TRUE && clib__is_string_equal(&g_offline_messages[i].recipient_identity_hash[0], identity_hash) == TRUE)
        {
            if (g_offline_messages[i].base64_encrypted_message != NULL_POINTER)
            {
                memorymanager__free((nuint)g_offline_messages[i].base64_encrypted_message);
            }
            clib__null_memory(&g_offline_messages[i], sizeof(offline_chat_message_t));
        }
    }

    // unlock the offline messages
    pthread_mutex_unlock(&g_offline_messages_mutex);
}

/**
 * @brief copies the saved avatar and reserves one byte for the string terminator
 *
 * @param char* identity_hash -> base64(SHA256(public_key)) of the identity to look up
 * @param char* out_buffer -> receives the stored base64 avatar, emptied first
 * @param uint64 out_buffer_size -> size of out_buffer in bytes, including the null terminator
 *
 * @note this function takes g_client_stored_data_mutex after the other locks
 *
 * @return boole -> TRUE only if the identity was found and held a nonempty avatar
 */
boole identity_store__get_identity_avatar_by_hash(char *identity_hash, char *out_buffer, uint64 out_buffer_size)
{
    uint64 i = 0;
    boole found = FALSE;

    // check arguments
    if (!(identity_hash != NULL_POINTER && identity_hash[0] != 0) || !(out_buffer != NULL_POINTER && out_buffer_size != 0))
    {
        return FALSE;
    }

    // clear the output buffer
    out_buffer[0] = 0;

    // lock the identity store
    pthread_mutex_lock(&g_client_stored_data_mutex);

    // copy the saved avatar
    for (i = 0; i < MAX_CLIENT_STORED_DATA; i++)
    {
        if (clib__is_string_equal(g_client_stored_data[i].public_key, identity_hash) == TRUE)
        {
            if (g_client_stored_data[i].base64_avatar[0] != 0)
            {
                found = clib__string_copy(out_buffer, out_buffer_size, g_client_stored_data[i].base64_avatar);
            }
            break;
        }
    }

    // unlock the identity store
    pthread_mutex_unlock(&g_client_stored_data_mutex);

    return found;
}

/**
 * @brief updates a stored group assignment for a connected or offline user
 *
 * @param char* identity_hash -> base64 hash of the identity to modify
 * @param uint64 group_id -> the group id to add or remove
 * @param boole add -> TRUE to add the group, FALSE to remove it
 *
 * @attention the caller must update any connected client separately
 *
 * @note this function takes g_client_stored_data_mutex after the other locks
 *
 * @note an entry without groups, an avatar or an offline key is removed
 *
 * @return boole -> TRUE only when group membership changed
 */
boole identity_store__modify_identity_group_in_store(char *identity_hash, uint64 group_id, boole add)
{
    uint64 i = 0;
    uint64 t = 0;
    boole changed = FALSE;
    boole has_group = FALSE;
    uint64 group_index = 0;

    // check arguments
    if (identity_hash == NULL_POINTER || identity_hash[0] == 0 || group_id == g_guest_group_id)
    {
        return FALSE;
    }

    // lock the identity store
    pthread_mutex_lock(&g_client_stored_data_mutex);

    // find the identity
    for (i = 0; i < MAX_CLIENT_STORED_DATA; i++)
    {
        // skip other identities
        if (clib__is_string_equal(g_client_stored_data[i].public_key, identity_hash) == FALSE)
        {
            continue;
        }

        // find the group
        for (t = 0; t < g_client_stored_data[i].group_id_count; t++)
        {
            if (g_client_stored_data[i].group_ids[t] == group_id)
            {
                has_group = TRUE;
                group_index = t;
                break;
            }
        }

        // add or remove group
        if (add == TRUE)
        {
            if (has_group == FALSE && g_client_stored_data[i].group_id_count < MAX_GROUPS_FOR_SINGLE_CLIENT)
            {
                g_client_stored_data[i].group_ids[g_client_stored_data[i].group_id_count] = group_id;
                g_client_stored_data[i].group_id_count++;
                changed = TRUE;
            }
        }
        else
        {
            if (has_group == TRUE)
            {
                // remove the group id
                for (t = group_index; (t + 1) < g_client_stored_data[i].group_id_count; t++)
                {
                    g_client_stored_data[i].group_ids[t] = g_client_stored_data[i].group_ids[t + 1];
                }
                g_client_stored_data[i].group_id_count--;
                changed = TRUE;

                // an identity with no groups left is dropped entirely, like everywhere else
                if (g_client_stored_data[i].group_id_count == 0 && g_client_stored_data[i].raw_public_key[0] == 0 && g_client_stored_data[i].base64_avatar[0] == 0)
                {
                    clib__null_memory(&g_client_stored_data[i], sizeof(client_stored_data_t));
                }
            }
        }

        DBG_IDENTITIES log_info("Stored group membership changed=%d", changed);

        break;
    }

    // unlock the identity store
    pthread_mutex_unlock(&g_client_stored_data_mutex);

    return changed;
}

/**
 * @brief removes a deleted group from saved memberships before its id can be reused
 *
 * @param uint64 group_id -> group being deleted
 *
 * @return void
 */
void identity_store__remove_group_from_all_identities(uint64 group_id)
{
    uint64 i = 0;
    uint64 source = 0;
    uint64 destination = 0;
    client_stored_data_t *identity = NULL_POINTER;

    DBG_IDENTITIES log_info("%s", "removing a deleted group from saved identities");

    // remove from every identity
    pthread_mutex_lock(&g_client_stored_data_mutex);
    for (i = 0; i < MAX_CLIENT_STORED_DATA; i++)
    {
        identity = &g_client_stored_data[i];
        destination = 0;
        for (source = 0; source < identity->group_id_count; source++)
        {
            if (identity->group_ids[source] != group_id)
            {
                identity->group_ids[destination++] = identity->group_ids[source];
            }
        }
        identity->group_id_count = destination;
    }
    pthread_mutex_unlock(&g_client_stored_data_mutex);
}

/**
 * @brief saves an offline messaging key only when the user's groups allow offline delivery
 *
 * @param client_t* client -> connected user whose saved key is updated
 *
 * @attention the caller holds the clients and groups locks
 *
 * @return void
 */
void identity_store__update_offline_public_key(client_t *client)
{
    char identity_hash[IDENTITY_HASH_MAX_LENGTH] = { 0 };

    // check the client
    if (client == NULL_POINTER || client->is_existing == FALSE || client->is_authenticated == FALSE || client->is_music_bot == TRUE || client->public_key[0] == 0)
    {
        return;
    }

    // hash the public key
    util__hash_password_to_base64(client->public_key, identity_hash, sizeof(identity_hash));

    // store or clear key
    if (g_server_settings.is_offline_messaging_allowed == TRUE && permissions__is_allowed_in_groups(client, PERMISSION_RECEIVE_OFFLINE_MESSAGES) == TRUE)
    {
        identity_store__store_identity_raw_public_key(identity_hash, client->public_key);
        identity_store__sync_client_identity_in_store(client);
    }
    else
    {
        identity_store__clear_identity_raw_public_key(identity_hash);
    }
}
