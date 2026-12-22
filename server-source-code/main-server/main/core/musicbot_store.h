// this file declares playlist snapshot and restore operations

#ifndef MUSICBOT_STORE_H
#define MUSICBOT_STORE_H

#include "../definitions.h"
#include "../../third-party/dave-g-json/cJSON.h"

typedef struct musicbot_snapshot_t
{
    uint8 *data;
    uint64 size;
    char filename[64];
    boole created;
} musicbot_snapshot_t;

boole musicbot_store__capture(musicbot_snapshot_t *snapshot);
boole musicbot_store__stage(musicbot_snapshot_t *snapshot, server_settings_t *candidate);
void musicbot_store__release(musicbot_snapshot_t *snapshot);
void musicbot_store__commit(void);
boole musicbot_store__remove_file(const char *filename);
boole musicbot_store__write_reference(cJSON *settings, server_settings_t *candidate);
boole musicbot_store__action(cJSON *message);
void musicbot_store__write_status(cJSON *message);
void musicbot_store__load_reference(cJSON *settings);

#endif
