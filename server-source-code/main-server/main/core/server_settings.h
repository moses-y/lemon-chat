// this file declares server settings loading and saving

#ifndef SERVER_SETTINGS_H
#define SERVER_SETTINGS_H

#include "../definitions.h"
#include "../../third-party/dave-g-json/cJSON.h"

// readers and writers must accept the same maximum serialized document size
#define SERVER_SETTINGS_MAX_FILE_BYTES (64ULL * 1024 * 1024)

typedef struct settings_save_t
{
    cJSON *document;
    uint64 revision;
    boole published;
    char temporary[1024];
} settings_save_t;

boole settings__begin_save(settings_save_t *save);
boole settings__capture_save(settings_save_t *save, server_settings_t *candidate);
boole settings__stage_save(settings_save_t *save);
boole settings__publish_save(settings_save_t *save);
void settings__discard_save(settings_save_t *save);
boole settings__last_save_directory_sync_failed(void);
boole settings__is_picture_scope_valid(cJSON *value);
void settings__read_attachment_receive_policy(cJSON *message, server_settings_t *destination);
void settings__init_channel_list(void);
boole settings__load_persisted_state(cJSON *json_root);
void settings__init_groups_and_icons(void);
boole settings__ensure_default_groups(void);
void settings__read_wireguard_fields(cJSON *json_root);
cJSON *settings__load(void);
boole settings__read_connection_encryption(cJSON *message, server_settings_t *destination);
void settings__refresh_client_config(void);
boole settings__write_file_atomically(char *path, char *contents);
boole settings__save_server_settings_to_file(void);
void settings__save_initial(char plaintext_keys[][256], uint64 keys_count);

#endif
