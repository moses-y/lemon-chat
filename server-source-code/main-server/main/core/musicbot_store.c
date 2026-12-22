// this file saves and restores music bots and their playlists

#include "musicbot_store.h"
#include "../../third-party/rxi-log/log.h"
#include "../crypto/ciphers.h"
#include "musicbot.h"
#include "server_settings.h"
#include "../base.h"
#include "../clib/clib.h"
#include "../crypto/crypto_storage.h"
#include "../memory_manager.h"
#include "../msg/server/server_msg.h"
#include "../util.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef WIN32
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

// local defines
// limit snapshot size before allocation
#define LOCAL_DEFINE__MUSICBOT_SNAPSHOT_MAX_BYTES ((uint64)1024 * 1024 * 1024)

// local structs
typedef struct musicbot_store_buffer
{
    uint8 *data;
    uint64 size;
    uint64 position;
    boole valid;
} musicbot_store_buffer_t;

// static function declarations
static boole _musicbot_store_internal__restore(const crypto_key_t *keys, uint64 count, boole import_legacy);
static boole _musicbot_store_internal__error(const char *text);
static boole _musicbot_store_internal__valid_name(const char *filename);
static boole _musicbot_store_internal__reference_may_exist(const char *filename);
static void _musicbot_store_internal__write(musicbot_store_buffer_t *buffer, const void *data, uint64 size);
static void _musicbot_store_internal__number(musicbot_store_buffer_t *buffer, uint64 value);
static void _musicbot_store_internal__string(musicbot_store_buffer_t *buffer, const char *text);
static boole _musicbot_store_internal__serialize(musicbot_store_buffer_t *buffer);
static uint64 _musicbot_store_internal__read_number(musicbot_store_buffer_t *buffer);
static boole _musicbot_store_internal__read_string(musicbot_store_buffer_t *buffer, char *output, uint64 capacity);
static boole _musicbot_store_internal__restore_payload(uint8 *data, uint64 size);

// file globals
static pthread_mutex_t g_musicbot_error_mutex = PTHREAD_MUTEX_INITIALIZER;
static char g_musicbot_store_error[256];
static boole g_musicbot_store_restored = FALSE;
static boole g_musicbot_store_recovery_pending = FALSE;
static boole g_musicbot_store_requires_keys = FALSE;
static boole g_musicbot_store_previous_requires_keys = FALSE;
static boole g_musicbot_store_can_import = FALSE;

/**
 * @brief clears and removes a snapshot file
 *
 * @param const char* filename -> generated basename or an empty string
 *
 * @attention the function refuses links and files that are not regular files
 *
 * @return boole -> TRUE when absent or successfully cleared
 */
boole musicbot_store__remove_file(const char *filename)
{
    FILE *file = NULL_POINTER;
    uint8 zeros[16384] = { 0 };
    int64 length = 0;
    uint64 remaining_bytes = 0;
    uint64 amount = 0;
    boole success = FALSE;
    int32 descriptor = -1; // native descriptor passed to fdopen
#ifdef WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
    BY_HANDLE_FILE_INFORMATION information = { 0 };
    FILE_DISPOSITION_INFO disposition = { TRUE };
    DWORD open_error = 0;
#else
    struct stat information = { 0 };
    struct stat current = { 0 };
#endif

    // nothing to remove
    if (filename[0] == 0)
    {
        return TRUE;
    }

    // refuse invalid name
    if (!_musicbot_store_internal__valid_name(filename))
    {
        return _musicbot_store_internal__error("The snapshot filename is invalid; no file was deleted.");
    }

    // open only this regular file
#ifdef WIN32
    handle = CreateFileA(filename, GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ, NULL_POINTER, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL_POINTER);
    if (handle == INVALID_HANDLE_VALUE)
    {
        open_error = GetLastError();
        return open_error == ERROR_FILE_NOT_FOUND || _musicbot_store_internal__error("The saved music could not be opened for overwriting. Check file permissions and try Clear from disk again.");
    }

    // check the file type
    if (GetFileType(handle) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle, &information) || (information.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0 || information.nNumberOfLinks != 1)
    {
        CloseHandle(handle);
        return _musicbot_store_internal__error("The saved music path is not a regular file with one link. No file was overwritten or deleted.");
    }

    // open a file stream
    descriptor = _open_osfhandle((intptr_t)handle, _O_RDWR | _O_BINARY);
    if (descriptor < 0)
    {
        CloseHandle(handle);
    }
    else
    {
        file = _fdopen(descriptor, "r+b");
        if (file == NULL_POINTER)
        {
            _close(descriptor);
        }
    }
#else
    // open the file
    descriptor = open(filename, O_RDWR | O_NOFOLLOW | O_NONBLOCK);
    if (descriptor < 0)
    {
        return errno == ENOENT || _musicbot_store_internal__error("The saved music could not be opened for overwriting. Check file permissions and try Clear from disk again.");
    }

    // check the file type
    if (fstat(descriptor, &information) != 0 || !S_ISREG(information.st_mode) || information.st_nlink != 1)
    {
        close(descriptor);
        return _musicbot_store_internal__error("The saved music path is not a regular file with one link. No file was overwritten or deleted.");
    }

    // open a file stream
    file = fdopen(descriptor, "r+b");
    if (file == NULL_POINTER)
    {
        close(descriptor);
    }
#endif

    DBG_MUSIC_BOT log_info("%s", "music snapshot removal failed");

    // report the failure
    if (file == NULL_POINTER)
    {
        return _musicbot_store_internal__error("The saved music could not be opened for overwriting. No file was deleted.");
    }

    // overwrite saved bytes
    if (fseek(file, 0, SEEK_END) == 0)
    {
        length = ftell(file);
        success = length >= 0 && fseek(file, 0, SEEK_SET) == 0;
    }
    remaining_bytes = success ? (uint64)length : 0;
    while (success && remaining_bytes != 0)
    {
        amount = remaining_bytes < sizeof(zeros) ? remaining_bytes : sizeof(zeros);
        success = fwrite(zeros, 1, amount, file) == amount;
        remaining_bytes -= amount;
    }

    // flush before deleting
    success = success && fflush(file) == 0;
    success = success && PLATFORM_FILE_SYNC(file) == 0;
    if (!success)
    {
        fclose(file);
        return _musicbot_store_internal__error("The saved music could not be fully overwritten and flushed. The file was not deleted; try Clear from disk again.");
    }

    // remove the opened file
#ifdef WIN32
    success = SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition)) != 0;
#else
    success = lstat(filename, &current) == 0 && current.st_dev == information.st_dev && current.st_ino == information.st_ino && remove(filename) == 0;
#endif

    // close the file
    if (fclose(file) != 0)
    {
        success = FALSE;
    }

    // report the failure
    if (!success)
    {
        return _musicbot_store_internal__error("The saved music was overwritten, but clearing its file did not finish successfully. Check file permissions and try Clear from disk again.");
    }
    return TRUE;
}

/**
 * @brief copies the playlist while its song buffers are stable
 *
 * @param musicbot_snapshot_t* snapshot -> empty snapshot owned by this request
 *
 * @attention hold the clients lock and release the snapshot after staging
 *
 * @return boole -> TRUE when the playlist was copied or empty
 */
boole musicbot_store__capture(musicbot_snapshot_t *snapshot)
{
    musicbot_store_buffer_t buffer = { NULL_POINTER, LOCAL_DEFINE__MUSICBOT_SNAPSHOT_MAX_BYTES, 0, TRUE };
    uint8 random[16] = { 0 };
    uint64 index = 0;
    char *filename = NULL_POINTER;

    filename = snapshot->filename;
    // refuse pending snapshot
    if (g_server_settings.music_bot_snapshot_previous[0] != 0 || g_musicbot_store_recovery_pending)
    {
        return _musicbot_store_internal__error("Restore or delete the pending snapshot before saving a new one.");
    }

    // measure the snapshot size
    if (!_musicbot_store_internal__serialize(&buffer))
    {
        return FALSE;
    }

    // no bots to save
    if (buffer.position == sizeof(uint64))
    {
        // keep any earlier saved playlist
        if (g_server_settings.music_bot_snapshot[0] != 0)
        {
            return _musicbot_store_internal__error("There are no music bots in RAM to save. The saved copy was kept; choose Clear from disk to remove it.");
        }
        _musicbot_store_internal__error("");
        return TRUE;
    }

    // allocate the buffer
    buffer.size = buffer.position;
    buffer.position = 0;
    buffer.data = malloc(buffer.size);
    if (buffer.data == NULL_POINTER)
    {
        return _musicbot_store_internal__error("Not enough RAM to prepare the music snapshot.");
    }

    snapshot->data = buffer.data;
    snapshot->size = buffer.size;
    if (!_musicbot_store_internal__serialize(&buffer) || !util__fill_secure_random_bytes(random, sizeof(random)))
    {
        return _musicbot_store_internal__error("The music snapshot could not be prepared.");
    }

    DBG_MUSIC_BOT log_info("%s", "prepared a music snapshot");

    // build the file name
    strcpy(filename, "music-bots-");
    for (index = 0; index < sizeof(random); index++)
    {
        snprintf(filename + 11 + index * 2, 3, "%02x", random[index]);
    }
    strcpy(filename + 43, ".bin");
    return TRUE;
}

/**
 * @brief encrypts and writes the captured playlist outside the relay locks
 *
 * @param musicbot_snapshot_t* snapshot -> private copy of the playlist
 * @param server_settings_t* candidate -> proposed connection settings
 *
 * @return boole -> TRUE when the file is ready or no songs were present
 */
boole musicbot_store__stage(musicbot_snapshot_t *snapshot, server_settings_t *candidate)
{
    int32 descriptor = -1;
    uint8 *encrypted = NULL_POINTER;
    uint64 encrypted_size = 0;
    FILE *file = NULL_POINTER;
    boole success = FALSE;
    char *filename = NULL_POINTER;

    filename = snapshot->filename;
    if (snapshot->data == NULL_POINTER)
    {
        return TRUE;
    }
    success = crypto_storage__seal(candidate->keys, candidate->keys_count, snapshot->data, snapshot->size, &encrypted, &encrypted_size);
    musicbot_store__release(snapshot);
    if (!success)
    {
        _musicbot_store_internal__error("The music snapshot could not be encrypted.");
        goto done;
    }
    success = FALSE;

    // create the new file
#ifdef WIN32
    descriptor = _open(filename, _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
    descriptor = open(filename, O_CREAT | O_EXCL | O_WRONLY, S_IRUSR | S_IWUSR);
#endif
    if (descriptor >= 0)
    {
        file = PLATFORM_FDOPEN(descriptor, "wb");
        if (file == NULL_POINTER)
        {
            PLATFORM_CLOSE_FD(descriptor);
        }
    }

    snapshot->created = descriptor >= 0;
    // write the snapshot file
    if (file != NULL_POINTER)
    {
        success = fwrite(encrypted, 1, encrypted_size, file) == encrypted_size && fflush(file) == 0;
        success = success && PLATFORM_FILE_SYNC(file) == 0;
        if (fclose(file) != 0)
        {
            success = FALSE;
        }
    }

    if (!success)
    {
        _musicbot_store_internal__error("The music snapshot could not be written. Songs remain in RAM.");
    }
    else
    {
        _musicbot_store_internal__error("");
    }
done:
    if (encrypted != NULL_POINTER)
    {
        ciphers__clear(encrypted, encrypted_size);
        free(encrypted);
    }
    DBG_MUSIC_BOT log_info("%s", "finished staging a music snapshot");

    return success;
}

/**
 * @brief releases the playlist copy while retaining the file name
 *
 * @param musicbot_snapshot_t* snapshot -> copy owned by this request
 *
 * @return void
 */
void musicbot_store__release(musicbot_snapshot_t *snapshot)
{
    if (snapshot->data != NULL_POINTER)
    {
        ciphers__clear(snapshot->data, snapshot->size);
        free(snapshot->data);
        snapshot->data = NULL_POINTER;
        snapshot->size = 0;
    }
}

// publish only after saving the snapshot reference
/**
 * @brief marks the committed playlist as already present in this server run
 *
 * @return void
 */
void musicbot_store__commit(void)
{
    // only a committed reference confirms the playlist is in memory
    DBG_MUSIC_BOT log_info("%s", "committed the playlist snapshot");

    g_musicbot_store_previous_requires_keys = g_musicbot_store_requires_keys;
    g_musicbot_store_requires_keys = g_server_settings.keys_count != 0;
    g_musicbot_store_can_import = FALSE;
    g_musicbot_store_restored = TRUE;
}

/**
 * @brief records the expected protection alongside each snapshot name
 *
 * @param cJSON* settings -> borrowed settings object to update
 * @param server_settings_t* candidate -> borrowed settings prepared for publication
 *
 * @attention keep the clients lock while reading the current snapshot references
 *
 * @return boole -> TRUE when both snapshot references were written
 */
boole musicbot_store__write_reference(cJSON *settings, server_settings_t *candidate)
{
    boole replacing = FALSE;
    boole requires_keys = FALSE;
    boole previous_requires_keys = FALSE;

    // keep existing protection settings
    replacing = clib__strcmp(candidate->music_bot_snapshot, g_server_settings.music_bot_snapshot) != 0;
    requires_keys = replacing ? candidate->keys_count != 0 : g_musicbot_store_requires_keys;
    previous_requires_keys = replacing ? g_musicbot_store_requires_keys : g_musicbot_store_previous_requires_keys;

    // replace both references
    util__json_delete_item_secure(settings, "music_bot_snapshot");
    util__json_delete_item_secure(settings, "music_bot_snapshot_previous");
    util__json_delete_item_secure(settings, "music_bot_snapshot_requires_keys");
    util__json_delete_item_secure(settings, "music_bot_snapshot_previous_requires_keys");
    return cJSON_AddStringToObject(settings, "music_bot_snapshot", candidate->music_bot_snapshot) && cJSON_AddStringToObject(settings, "music_bot_snapshot_previous", candidate->music_bot_snapshot_previous) && cJSON_AddBoolToObject(settings, "music_bot_snapshot_requires_keys", candidate->music_bot_snapshot[0] && requires_keys) && cJSON_AddBoolToObject(settings, "music_bot_snapshot_previous_requires_keys", candidate->music_bot_snapshot_previous[0] && previous_requires_keys);
}

/**
 * @brief loads saved snapshot references and attempts startup restoration
 *
 * @param cJSON* settings -> parsed server settings object
 *
 * @return void
 */
void musicbot_store__load_reference(cJSON *settings)
{
    char *filename = NULL_POINTER;
    char *previous = NULL_POINTER;
    cJSON *protection = NULL_POINTER;

    // read each saved policy
    protection = cJSON_GetObjectItemCaseSensitive(settings, "music_bot_snapshot_requires_keys");
    g_musicbot_store_requires_keys = protection != NULL_POINTER && !cJSON_IsFalse(protection);
    protection = cJSON_GetObjectItemCaseSensitive(settings, "music_bot_snapshot_previous_requires_keys");
    g_musicbot_store_previous_requires_keys = protection != NULL_POINTER && !cJSON_IsFalse(protection);
    g_musicbot_store_can_import = FALSE;

    previous = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(settings, "music_bot_snapshot_previous"));

    // store previous snapshot name
    if (previous != NULL_POINTER && _musicbot_store_internal__valid_name(previous))
    {
        clib__string_copy(g_server_settings.music_bot_snapshot_previous, sizeof(g_server_settings.music_bot_snapshot_previous), previous);
    }

    // read the snapshot name
    filename = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(settings, "music_bot_snapshot"));
    if (filename != NULL_POINTER && filename[0] != 0)
    {
        // refuse invalid name
        if (!_musicbot_store_internal__valid_name(filename))
        {
            _musicbot_store_internal__error("Invalid music snapshot reference in server_settings.json; no file was opened.");
            return;
        }

        // restore the music bots
        clib__string_copy(g_server_settings.music_bot_snapshot, sizeof(g_server_settings.music_bot_snapshot), filename);
        clib__write_lock(&g_clients_global_rwlock_guard);
        clib__write_lock(&g_channels_global_rwlock_guard);
        if (!_musicbot_store_internal__restore(g_server_settings.keys, g_server_settings.keys_count, FALSE))
        {
            fprintf(stderr, "%s\n", g_musicbot_store_error);
        }
        clib__unlock(&g_channels_global_rwlock_guard);
        clib__unlock(&g_clients_global_rwlock_guard);
    }

    // check previous reference
    if (g_server_settings.music_bot_snapshot_previous[0] != 0)
    {
        // drop only missing references
        if (!_musicbot_store_internal__reference_may_exist(g_server_settings.music_bot_snapshot_previous))
        {
            g_server_settings.music_bot_snapshot_previous[0] = 0;
        }
    }
}

/**
 * @brief restores or deletes a music snapshot on request
 *
 * @param cJSON* message -> admin request with the action and optional recovery keys
 *
 * @attention the caller must hold the clients write lock
 *
 * @return boole -> TRUE when the requested action succeeds
 */
boole musicbot_store__action(cJSON *message)
{
    server_settings_t recovery = { 0 };
    cJSON *supplied = NULL_POINTER;
    cJSON *wrapper = NULL_POINTER;
    boole success = FALSE;
    const crypto_key_t *keys = NULL_POINTER;
    uint64 count = 0;
    char *action = NULL_POINTER;

    action = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(message, "music_bot_snapshot_action"));

    // delete both snapshots
    if (action != NULL_POINTER && strcmp(action, "delete") == 0)
    {
        if (!musicbot_store__remove_file(g_server_settings.music_bot_snapshot) || !musicbot_store__remove_file(g_server_settings.music_bot_snapshot_previous))
        {
            return FALSE;
        }
        g_server_settings.music_bot_snapshot[0] = 0;
        g_server_settings.music_bot_snapshot_previous[0] = 0;
        g_musicbot_store_requires_keys = FALSE;
        g_musicbot_store_previous_requires_keys = FALSE;
        g_musicbot_store_can_import = FALSE;
        _musicbot_store_internal__error("");
        g_musicbot_store_recovery_pending = FALSE;
        return TRUE;
    }

    // import only on request
    if (action != NULL_POINTER && clib__strcmp(action, "import_legacy") == 0)
    {
        if (!g_musicbot_store_recovery_pending || !g_musicbot_store_can_import)
        {
            return _musicbot_store_internal__error("There is no older playlist awaiting import.");
        }
        clib__write_lock(&g_channels_global_rwlock_guard);
        success = _musicbot_store_internal__restore(NULL_POINTER, 0, TRUE);
        clib__unlock(&g_channels_global_rwlock_guard);
        return success;
    }

    // refuse unknown action
    if (action == NULL_POINTER || clib__strcmp(action, "restore") != 0)
    {
        return _musicbot_store_internal__error("Unknown music snapshot action.");
    }

    // prepare the keys
    supplied = cJSON_GetObjectItemCaseSensitive(message, "music_bot_snapshot_keys");
    wrapper = cJSON_CreateObject();
    keys = g_server_settings.keys;
    count = g_server_settings.keys_count;
    if (wrapper == NULL_POINTER)
    {
        return FALSE;
    }

    // use the supplied keys
    if (supplied != NULL_POINTER)
    {
        if (!cJSON_AddItemReferenceToObject(wrapper, "connection_passwords", supplied) || !settings__read_connection_encryption(wrapper, &recovery))
        {
            _musicbot_store_internal__error("Recovery keys must be valid typed passwords in their original order.");
            goto done;
        }
        if (recovery.keys_count != 0)
        {
            keys = recovery.keys;
            count = recovery.keys_count;
        }
    }

    // restore the music bots
    clib__write_lock(&g_channels_global_rwlock_guard);
    success = _musicbot_store_internal__restore(keys, count, FALSE);
    clib__unlock(&g_channels_global_rwlock_guard);
done:
    // clear the temporary keys
    ciphers__clear(&recovery, sizeof(recovery));
    cJSON_Delete(wrapper);
    return success;
}

/**
 * @brief adds snapshot availability and the latest error to a reply
 *
 * @param cJSON* message -> reply object receiving the status fields
 *
 * @return void
 */
void musicbot_store__write_status(cJSON *message)
{
    // report available recovery actions
    cJSON_AddBoolToObject(message, "music_bot_snapshot_can_import", g_musicbot_store_can_import && g_musicbot_store_recovery_pending);
    cJSON_AddBoolToObject(message, "music_bot_snapshot_present", g_server_settings.music_bot_snapshot[0] != 0 || g_server_settings.music_bot_snapshot_previous[0] != 0);
    cJSON_AddBoolToObject(message, "music_bot_snapshot_can_restore", !g_musicbot_store_restored && g_musicbot_store_recovery_pending && g_server_settings.music_bot_snapshot[0] != 0);
    pthread_mutex_lock(&g_musicbot_error_mutex);
    cJSON_AddStringToObject(message, "music_bot_snapshot_error", g_musicbot_store_error);
    pthread_mutex_unlock(&g_musicbot_error_mutex);
}

/**
 * @brief decrypts and restores the saved music snapshot
 *
 * @param const crypto_key_t* keys -> ordered snapshot decryption keys
 * @param uint64 count -> number of keys
 * @param boole import_legacy -> TRUE only after an administrator chooses to import an older playlist
 *
 * @attention the caller must hold the clients and channels write locks
 *
 * @note a failed snapshot stays available for recovery
 *
 * @return boole -> TRUE when restored or a missing reference was safely cleared
 */
static boole _musicbot_store_internal__restore(const crypto_key_t *keys, uint64 count, boole import_legacy)
{
    FILE *file = NULL_POINTER;
    boole previous_may_exist = FALSE;
    int64 length = 0;
    uint8 *file_data = NULL_POINTER;
    uint8 *data = NULL_POINTER;
    uint64 size = 0;
    uint64 file_size = 0;
    boole success = FALSE;

    // refuse second restore
    if (g_musicbot_store_restored)
    {
        return _musicbot_store_internal__error("The saved songs are already in RAM and cannot be restored twice during this server run.");
    }

    // check the snapshot name
    if (!_musicbot_store_internal__valid_name(g_server_settings.music_bot_snapshot))
    {
        return _musicbot_store_internal__error("There is no valid saved music snapshot to restore.");
    }

    // keep the snapshot pending
    g_musicbot_store_recovery_pending = TRUE;
    if (import_legacy && (!g_musicbot_store_can_import || g_musicbot_store_requires_keys || count != 0))
    {
        return _musicbot_store_internal__error("This playlist cannot be imported without its original keys.");
    }

    // open the snapshot file
    file = fopen(g_server_settings.music_bot_snapshot, "rb");

    // opening the file failed
    if (file == NULL_POINTER)
    {
        if (errno == ENOENT)
        {
            // keep the previous snapshot for recovery without replaying it automatically
            if (_musicbot_store_internal__valid_name(g_server_settings.music_bot_snapshot_previous))
            {
                previous_may_exist = _musicbot_store_internal__reference_may_exist(g_server_settings.music_bot_snapshot_previous);
                if (previous_may_exist)
                {
                    clib__string_copy(g_server_settings.music_bot_snapshot, sizeof(g_server_settings.music_bot_snapshot), g_server_settings.music_bot_snapshot_previous);
                    g_server_settings.music_bot_snapshot_previous[0] = 0;
                    g_musicbot_store_requires_keys = g_musicbot_store_previous_requires_keys;
                    g_musicbot_store_previous_requires_keys = FALSE;
                    g_musicbot_store_can_import = FALSE;
                    return _musicbot_store_internal__error("The current music snapshot is missing. A previous snapshot was kept for recovery. Restore it explicitly to recover that playlist, or choose Clear from disk.");
                }
            }

            // clear the reference
            g_server_settings.music_bot_snapshot[0] = 0;
            g_musicbot_store_requires_keys = FALSE;
            g_musicbot_store_can_import = FALSE;
            _musicbot_store_internal__error("");
            g_musicbot_store_recovery_pending = FALSE;
            return TRUE;
        }

        // report other errors
        return _musicbot_store_internal__error("The saved music snapshot could not be opened. Check permissions, then retry or choose Clear from disk.");
    }
    // the 1 GiB limit fits a signed 32 bit file position
    if (fseek(file, 0, SEEK_END) == 0)
    {
        length = ftell(file);
        if (length > 0 && (uint64)length <= LOCAL_DEFINE__MUSICBOT_SNAPSHOT_MAX_BYTES + 256 && fseek(file, 0, SEEK_SET) == 0)
        {
            file_size = (uint64)length;
            file_data = malloc(file_size);
            success = file_data != NULL_POINTER && fread(file_data, 1, file_size, file) == file_size;
        }
    }
    fclose(file);

    // report read failure
    if (!success)
    {
        _musicbot_store_internal__error("The snapshot could not be read or is too large. It has been kept on disk.");
        goto done;
    }

    // check the saved policy
    success = FALSE;
    if (g_musicbot_store_requires_keys && count == 0)
    {
        _musicbot_store_internal__error("This playlist requires the original connection keys.");
        goto done;
    }
    if (!import_legacy && (g_server_settings.keys_count != 0 || count != 0) && crypto_storage__has_checksum_header(file_data, file_size))
    {
        g_musicbot_store_can_import = !g_musicbot_store_requires_keys;
        if (g_musicbot_store_can_import)
        {
            _musicbot_store_internal__error("An older playlist without password protection needs your approval before import.");
        }
        else
        {
            _musicbot_store_internal__error("This playlist does not match the protection recorded when it was saved.");
        }
        goto done;
    }

    // verify before restoring
    if (!crypto_storage__open(keys, count, file_data, file_size, &data, &size))
    {
        _musicbot_store_internal__error("Music restoration failed: wrong keys or a damaged snapshot. Supply the original keys, or choose Clear from disk.");
        goto done;
    }

    // restore the bots
    if (!_musicbot_store_internal__restore_payload(data, size))
    {
        _musicbot_store_internal__error("Music restoration failed: invalid playlist, missing/occupied channel, insufficient slots or RAM. The snapshot was kept; fix the problem and retry, or choose Clear from disk.");
        goto done;
    }

    // record the success
    g_musicbot_store_requires_keys = count != 0;
    g_musicbot_store_can_import = FALSE;
    g_musicbot_store_restored = TRUE;
    _musicbot_store_internal__error("");
    g_musicbot_store_recovery_pending = FALSE;
    success = TRUE;
done:
    // free the file data
    if (file_data != NULL_POINTER)
    {
        ciphers__clear(file_data, file_size);
        free(file_data);
    }
    DBG_MUSIC_BOT log_info("music snapshot restored %d", success);
    return success;
}

/**
 * @brief stores a snapshot error for the admin status reply
 *
 * @param const char* text -> error text to copy
 *
 * @return boole -> FALSE
 */
static boole _musicbot_store_internal__error(const char *text)
{
    pthread_mutex_lock(&g_musicbot_error_mutex);
    snprintf(g_musicbot_store_error, sizeof(g_musicbot_store_error), "%s", text);
    pthread_mutex_unlock(&g_musicbot_error_mutex);
    return FALSE;
}

/**
 * @brief accepts only generated snapshot basenames
 *
 * @param const char* filename -> filename to check
 *
 * @return boole -> TRUE for the expected prefix, hexadecimal token and suffix
 */
static boole _musicbot_store_internal__valid_name(const char *filename)
{
    uint64 index = 0;

    // check prefix and suffix
    if (filename == NULL_POINTER || strlen(filename) != 47 || memcmp(filename, "music-bots-", 11) != 0 || strcmp(filename + 43, ".bin") != 0)
    {
        return FALSE;
    }

    // check the hex digits
    for (index = 11; index < 43; index++)
    {
        if (strchr("0123456789abcdef", filename[index]) == NULL_POINTER)
        {
            return FALSE;
        }
    }
    return TRUE;
}

/**
 * @brief distinguishes a missing snapshot path from an unreadable one
 *
 * @param const char* filename -> snapshot path to inspect
 *
 * @return boole -> FALSE only when the filesystem reports the path is absent
 */
static boole _musicbot_store_internal__reference_may_exist(const char *filename)
{
#ifdef WIN32
    return GetFileAttributesA(filename) != INVALID_FILE_ATTRIBUTES || GetLastError() != ERROR_FILE_NOT_FOUND;
#else
    struct stat information = { 0 };

    return lstat(filename, &information) == 0 || errno != ENOENT;
#endif
}

/**
 * @brief appends or measures snapshot bytes within the buffer limit
 *
 * @param musicbot_store_buffer_t* buffer -> buffer position and validity to update
 * @param const void* data -> source bytes when the buffer has storage
 * @param uint64 size -> byte count to append
 *
 * @return void
 */
static void _musicbot_store_internal__write(musicbot_store_buffer_t *buffer, const void *data, uint64 size)
{
    // check the free space
    if (!buffer->valid || size > buffer->size - buffer->position)
    {
        buffer->valid = FALSE;
        return;
    }

    // copy the bytes
    if (buffer->data != NULL_POINTER)
    {
        clib__copy_memory(data, buffer->data + buffer->position, size, buffer->size - buffer->position);
    }
    buffer->position += size;
}

/**
 * @brief writes an unsigned value as eight little endian bytes
 *
 * @param musicbot_store_buffer_t* buffer -> destination snapshot buffer
 * @param uint64 value -> value to encode
 *
 * @return void
 */
static void _musicbot_store_internal__number(musicbot_store_buffer_t *buffer, uint64 value)
{
    uint64 index = 0;
    uint8 bytes[8] = { 0 };

    // write as eight bytes
    for (index = 0; index < 8; index++)
    {
        bytes[index] = (uint8)(value >> (8 * index));
    }
    _musicbot_store_internal__write(buffer, bytes, sizeof(bytes));
}

/**
 * @brief writes a byte length followed by string content
 *
 * @param musicbot_store_buffer_t* buffer -> destination snapshot buffer
 * @param const char* text -> terminated source string
 *
 * @return void
 */
static void _musicbot_store_internal__string(musicbot_store_buffer_t *buffer, const char *text)
{
    uint64 size = 0;

    size = strlen(text);

    _musicbot_store_internal__number(buffer, size);
    _musicbot_store_internal__write(buffer, text, size);
}

/**
 * @brief serializes the active bots and their playlists
 *
 * @param musicbot_store_buffer_t* buffer -> output buffer or measurement state
 *
 * @attention the caller must keep clients and channels locked during serialization
 *
 * @return boole -> TRUE when serialization fits and no upload is pending
 */
static boole _musicbot_store_internal__serialize(musicbot_store_buffer_t *buffer)
{
    uint64 count_index = 0;
    client_t *count_bot = NULL_POINTER;
    uint64 index = 0;
    client_t *bot = NULL_POINTER;
    uint64 count_slot = 0;
    music_bot_single_song_data_t *count_song = NULL_POINTER;
    uint64 slot = 0;
    music_bot_single_song_data_t *song = NULL_POINTER;
    uint64 count = 0;

    // count the music bots
    for (count_index = 0; count_index < g_server_settings.max_client_count; count_index++)
    {
        count_bot = &g_clients_array[count_index];
        if (count_bot->is_existing && count_bot->is_music_bot)
        {
            if (count_bot->music_bot_client_extension.pending_song_uploads != 0)
            {
                return _musicbot_store_internal__error("A music upload is still in progress. Wait for it to finish, then save again.");
            }
            count++;
        }
    }

    // write the bot count
    _musicbot_store_internal__number(buffer, count);

    // write every bot
    for (index = 0; index < g_server_settings.max_client_count; index++)
    {
        // skip other clients
        bot = &g_clients_array[index];
        if (!bot->is_existing || !bot->is_music_bot)
        {
            continue;
        }

        // write the bot fields
        _musicbot_store_internal__number(buffer, bot->channel_id);
        _musicbot_store_internal__string(buffer, bot->username);
        _musicbot_store_internal__number(buffer, atomic_load(&bot->music_bot_client_extension.is_playback_paused));

        // count the songs
        count = 0;
        for (count_slot = 0; count_slot < MUSIC_BOT_MAX_FILE_COUNT; count_slot++)
        {
            count_song = &bot->music_bot_client_extension.songs[count_slot];
            if (count_song->is_existing && !count_song->is_this_song_scheduled_for_deletion)
            {
                count++;
            }
        }

        // write the song count
        _musicbot_store_internal__number(buffer, count);

        // write every song
        for (slot = 0; slot < MUSIC_BOT_MAX_FILE_COUNT; slot++)
        {
            // skip songs not saved
            song = &bot->music_bot_client_extension.songs[slot];
            if (!song->is_existing || song->is_this_song_scheduled_for_deletion)
            {
                continue;
            }

            // write the song data
            _musicbot_store_internal__number(buffer, slot);
            _musicbot_store_internal__string(buffer, song->song_name);
            _musicbot_store_internal__number(buffer, song->length_seconds);
            _musicbot_store_internal__number(buffer, song->mp3_data_buffer_length);
            _musicbot_store_internal__write(buffer, song->mp3_data_buffer, song->mp3_data_buffer_length);
        }
    }

    // check the size limit
    return buffer->valid || _musicbot_store_internal__error("The music snapshot exceeds the 1 GiB limit.");
}

/**
 * @brief reads an unsigned value from eight little endian bytes
 *
 * @param musicbot_store_buffer_t* buffer -> input position and validity to update
 *
 * @return uint64 -> decoded value or zero with valid cleared when bytes are missing
 */
static uint64 _musicbot_store_internal__read_number(musicbot_store_buffer_t *buffer)
{
    uint64 index = 0;
    uint64 value = 0;

    // check remaining bytes
    if (!buffer->valid || buffer->size - buffer->position < 8)
    {
        buffer->valid = FALSE;
        return 0;
    }

    // read eight bytes
    for (index = 0; index < 8; index++)
    {
        value |= (uint64)buffer->data[buffer->position++] << (8 * index);
    }
    return value;
}

/**
 * @brief reads a nonempty length prefixed string without embedded zero bytes
 *
 * @param musicbot_store_buffer_t* buffer -> input buffer and position
 * @param char* output -> destination string buffer
 * @param uint64 capacity -> destination bytes including the terminator
 *
 * @return boole -> TRUE when a complete valid string was copied
 */
static boole _musicbot_store_internal__read_string(musicbot_store_buffer_t *buffer, char *output, uint64 capacity)
{
    uint64 size = 0;

    size = _musicbot_store_internal__read_number(buffer);

    // check size and content
    if (!buffer->valid || size == 0 || size >= capacity || size > buffer->size - buffer->position || memchr(buffer->data + buffer->position, 0, (uint64)size) != NULL_POINTER)
    {
        return FALSE;
    }

    // copy the text
    clib__copy_memory(buffer->data + buffer->position, output, size, capacity);
    output[size] = 0;
    buffer->position += (uint64)size;
    return TRUE;
}

/**
 * @brief restores all bots and playlists or rolls back the attempt
 *
 * @param uint8* data -> decrypted snapshot bytes
 * @param uint64 size -> snapshot byte count
 *
 * @attention the caller must hold the clients and channels write locks
 *
 * @return boole -> TRUE when every restored bot starts
 */
static boole _musicbot_store_internal__restore_payload(uint8 *data, uint64 size)
{
    uint64 restore_index = 0;
    char name[USERNAME_MAX_LENGTH] = { 0 };
    uint64 channel = 0;
    uint64 paused = 0;
    uint64 songs = 0;
    client_t *bot = NULL_POINTER;
    uint64 track = 0;
    uint64 slot = 0;
    music_bot_single_song_data_t *song = NULL_POINTER;
    uint64 length = 0;
    uint64 stop_index = 0;
    uint64 join_index = 0;
    uint64 free_index = 0;
    uint64 index = 0;
    musicbot_store_buffer_t buffer = { data, size, 0, TRUE };
    uint64 count = 0;
    uint64 allocated = 0;
    uint64 started_count = 0;
    client_t **bots = NULL_POINTER;
    boole success = FALSE;

    count = _musicbot_store_internal__read_number(&buffer);

    // check the bot count
    if (!buffer.valid || count > g_server_settings.max_client_count)
    {
        return FALSE;
    }

    // allocate the bot list
    bots = calloc(count != 0 ? (uint64)count : 1, sizeof(*bots));
    if (bots == NULL_POINTER)
    {
        return FALSE;
    }

    // read every bot
    for (restore_index = 0; restore_index < count; restore_index++)
    {
        // read the bot fields
        clib__memset(name, 0, sizeof(name));
        channel = _musicbot_store_internal__read_number(&buffer);
        if (!_musicbot_store_internal__read_string(&buffer, name, sizeof(name)))
        {
            goto done;
        }
        paused = _musicbot_store_internal__read_number(&buffer);
        songs = _musicbot_store_internal__read_number(&buffer);
        if (!buffer.valid || paused > 1 || songs > MUSIC_BOT_MAX_FILE_COUNT)
        {
            goto done;
        }

        // create the bot
        bot = musicbot__allocate(channel, name);
        if (bot == NULL_POINTER)
        {
            goto done;
        }
        bots[allocated++] = bot;
        atomic_store(&bot->music_bot_client_extension.is_restore_pending, TRUE);
        atomic_store(&bot->music_bot_client_extension.is_playback_paused, (boole)paused);

        // read every song
        for (track = 0; track < songs; track++)
        {
            // read the slot number
            slot = _musicbot_store_internal__read_number(&buffer);
            if (!buffer.valid || slot >= MUSIC_BOT_MAX_FILE_COUNT)
            {
                goto done;
            }

            // read the song name
            song = &bot->music_bot_client_extension.songs[slot];
            if (song->is_existing || !_musicbot_store_internal__read_string(&buffer, song->song_name, sizeof(song->song_name)))
            {
                goto done;
            }

            // read and check lengths
            song->length_seconds = _musicbot_store_internal__read_number(&buffer);
            length = _musicbot_store_internal__read_number(&buffer);
            if (!buffer.valid || length == 0 || length > MAX_CLIENT_FILE_UPLOAD_LENGTH || length > buffer.size - buffer.position)
            {
                goto done;
            }

            // allocate the song buffer
            song->mp3_data_buffer = (uint8 *)memorymanager__allocate(length, MEMALLOC_MUSICBOT_SONG);
            if (song->mp3_data_buffer == NULL_POINTER)
            {
                goto done;
            }

            // copy the song data
            clib__copy_memory(buffer.data + buffer.position, song->mp3_data_buffer, length, length);
            buffer.position += (uint64)length;
            song->mp3_data_buffer_length = length;
            song->generation = ++bot->music_bot_client_extension.next_song_generation;
            song->is_existing = TRUE;
            bot->music_bot_client_extension.music_bot_songs_count++;
        }
    }

    // refuse extra bytes
    if (!buffer.valid || buffer.position != buffer.size)
    {
        goto done;
    }

    // start the bot threads
    for (; started_count < count; started_count++)
    {
        if (!musicbot__start(bots[started_count]))
        {
            goto done;
        }
    }
    success = TRUE;
done:
    // undo a failed restore
    if (!success)
    {
        // stop started bots
        for (stop_index = 0; stop_index < started_count; stop_index++)
        {
            atomic_store(&bots[stop_index]->music_bot_client_extension.is_music_bot_running, FALSE);
        }

        // wait for the threads
        for (join_index = 0; join_index < started_count; join_index++)
        {
            if (pthread_join(bots[join_index]->music_bot_client_extension.music_bot_pthread_handle, NULL_POINTER) != 0)
            {
                // reserve the worker slot
                bots[join_index]->is_existing = FALSE;
                bots[join_index] = NULL_POINTER;
                fprintf(stderr, "Music restore could not join a worker. Its slot remains reserved.\n");
            }
        }

        // free the bots
        for (free_index = 0; free_index < allocated; free_index++)
        {
            if (bots[free_index] != NULL_POINTER)
            {
                musicbot__free_unstarted(bots[free_index]);
            }
        }
    }
    else
    {
        // send connect messages
        for (index = 0; index < count; index++)
        {
            atomic_store(&bots[index]->music_bot_client_extension.is_restore_pending, FALSE);
            server_msg__connection__send_client_connect_message_to_all_clients(bots[index]);
        }
    }

    // free the bot list
    free(bots);
    return success;
}
