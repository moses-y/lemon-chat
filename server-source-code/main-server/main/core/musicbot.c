// this file manages music playback and song preparation

#include "../definitions.h"
#include "../crypto/ciphers.h"
#include "../../third-party/dave-g-json/cJSON.h"
#include "../../third-party/libopus-1.6.1/include/opus.h"
#include "../../third-party/rxi-log/log.h"
#define DR_MP3_IMPLEMENTATION
#include "../../third-party/dr_mp3/dr_mp3.h"
#include "../base.h"
#include "audio_channel.h"
#include "musicbot.h"
#include "client_session.h"
#include "permissions.h"
#include "../clib/clib.h"
#include "../memory_manager.h"
#include "../msg/server/server_msg.h"
#include "../util.h"

// static function declarations
static boole _musicbot_internal__start_song(client_t *bot, musicbot_prepared_song_t *prepared, uint64 *channel_id);
static void _musicbot_internal__clear_title(client_t *bot);
static boole _musicbot_internal__wait_for_playback(client_t *client, uint64 *playback_start_ms, int64 song_index, uint64 generation);
static boole _musicbot_internal__working_set_allowed(uint64 compressed, uint64 frames, uint64 rate, uint64 channels);
static void _musicbot_internal__prepare_song(client_t *music_bot_client, int64 song_index, musicbot_prepared_song_t *out_prepared);
static void *_musicbot_internal__prepare_thread(void *arg_void);
static void *_musicbot_internal__reaper_thread(void *arg_void);
static void _musicbot_internal__sleep(client_t *bot, uint64 milliseconds);
static boole _musicbot_internal__finish_preload(pthread_t thread, musicbot_prepare_arg_t **argument, int64 slot, musicbot_prepared_song_t *prepared);
static boole _musicbot_internal__song_matches(client_t *client, int64 song_index, uint64 generation);

// hold the clients and channels write locks during allocation and startup
/**
 * @brief reserves a bot slot and playback storage
 *
 * @param uint64 channel_id -> existing permanent channel for the bot
 * @param const char* name -> nonempty bot name below USERNAME_MAX_LENGTH
 *
 * @attention the caller must hold the clients and channels write locks
 *
 * @return client_t* -> new bot or NULL_POINTER when validation or allocation fails
 */
client_t *musicbot__allocate(uint64 channel_id, const char *name)
{
    int64 index = 0;
    uint64 generation = 0;
    client_t *bot = NULL_POINTER;

    // check channel and name
    if (channel_id >= g_server_settings.max_channel_count || !g_channel_array[channel_id].is_existing || g_channel_array[channel_id].is_temp_channel || name == NULL_POINTER || name[0] == 0 || strlen(name) >= USERNAME_MAX_LENGTH)
    {
        return NULL_POINTER;
    }
#ifndef MUSICBOT_DEBUG_ALLOW_MULTIPLE_BOTS_PER_CHANNEL
    // refuse a second bot
    if (g_channel_array[channel_id].is_music_bot_active_in_channel)
    {
        return NULL_POINTER;
    }
#endif

    // find a free slot
    index = client_session__get_new_index_for_client();
    if (index < 0)
    {
        return NULL_POINTER;
    }

    // start a fresh sequence after recreation or restore
    if (!util__fill_secure_random_bytes((uint8 *)&generation, sizeof(generation)))
    {
        DBG_MUSIC_BOT log_info("%s", "music playlist initialization failed");
        return NULL_POINTER;
    }

    // allocate songs and keys
    bot = &g_clients_array[index];
    bot->music_bot_client_extension.songs = (music_bot_single_song_data_t *)memorymanager__allocate(sizeof(music_bot_single_song_data_t) * MUSIC_BOT_MAX_FILE_COUNT, MEMALLOC_MUSICBOT_SONG);
    bot->music_bot_client_extension.audio_keys = calloc(1, sizeof(music_bot_audio_keys_t));
    if (bot->music_bot_client_extension.songs == NULL_POINTER || bot->music_bot_client_extension.audio_keys == NULL_POINTER || !util__fill_secure_random_bytes((uint8 *)bot->music_bot_client_extension.audio_keys, sizeof(music_bot_audio_keys_t)))
    {
        memorymanager__free((nuint)bot->music_bot_client_extension.songs);
        free(bot->music_bot_client_extension.audio_keys);
        memset(bot, 0, sizeof(*bot));
        return NULL_POINTER;
    }

    // fill the bot client
    bot->is_authenticated = TRUE;
    bot->is_existing = TRUE;
    bot->is_music_bot = TRUE;
    _musicbot_internal__clear_title(bot);
    bot->client_id = (uint64)index;
    bot->channel_id = channel_id;
    bot->timestamp_connected = util__get_timestamp_ms();
    bot->audio_state = AUDIO_STATE__PUSH_TO_TALK_ACTIVE;
    clib__string_copy(bot->username, sizeof(bot->username), (char *)name);

    // reset the control flags
    atomic_init(&bot->music_bot_client_extension.is_music_bot_running, FALSE);
    atomic_init(&bot->music_bot_client_extension.is_restore_pending, FALSE);
    atomic_init(&bot->music_bot_client_extension.is_playback_paused, FALSE);
    bot->music_bot_client_extension.next_song_generation = generation & INT64_MAX;

    // mark bot in channel
    g_channel_array[channel_id].is_music_bot_active_in_channel = TRUE;
    return bot;
}

/**
 * @brief starts playback for an allocated bot
 *
 * @param client_t* bot -> allocated bot with no running playback thread
 *
 * @return boole -> TRUE when the thread starts
 */
boole musicbot__start(client_t *bot)
{
    // start the bot thread
    atomic_store(&bot->music_bot_client_extension.is_music_bot_running, TRUE);
    if (pthread_create(&bot->music_bot_client_extension.music_bot_pthread_handle, NULL_POINTER, musicbot__threadstart, bot) != 0)
    {
        atomic_store(&bot->music_bot_client_extension.is_music_bot_running, FALSE);
        DBG_MUSIC_BOT log_info("%s", "music worker failed to start");
        return FALSE;
    }
    DBG_MUSIC_BOT log_info("%s", "music worker started");
    return TRUE;
}

// release only unpublished slots with no active worker or upload
/**
 * @brief releases a bot with no running playback thread
 *
 * @param client_t* bot -> bot whose resources and client slot are released
 *
 * @attention the caller must hold the clients and channels write locks
 *
 * @return void
 */
void musicbot__free_unstarted(client_t *bot)
{
    uint64 song_index = 0;
    music_bot_single_song_data_t *song = NULL_POINTER;
    uint64 index = 0;
    uint64 channel_id = 0;

    channel_id = bot->channel_id;

    // free the song buffers
    for (song_index = 0; song_index < MUSIC_BOT_MAX_FILE_COUNT; song_index++)
    {
        song = &bot->music_bot_client_extension.songs[song_index];
        memorymanager__free((nuint)song->mp3_data_buffer);
    }
    memorymanager__free((nuint)bot->music_bot_client_extension.songs);

    // clear and free keys
    ciphers__clear(bot->music_bot_client_extension.audio_keys, sizeof(music_bot_audio_keys_t));
    free(bot->music_bot_client_extension.audio_keys);

    // clear the client slot
    memset(bot, 0, sizeof(*bot));

    // update the channel flag
    g_channel_array[channel_id].is_music_bot_active_in_channel = FALSE;
    for (index = 0; index < g_server_settings.max_client_count; index++)
    {
        if (g_clients_array[index].is_existing && g_clients_array[index].is_music_bot && g_clients_array[index].channel_id == channel_id)
        {
            g_channel_array[channel_id].is_music_bot_active_in_channel = TRUE;
        }
    }
}

/**
 * @brief stops playback and schedules bot cleanup
 *
 * @param client_t* music_bot_client -> the bot to delete
 *
 * @attention the caller must hold the clients write lock
 *
 * @return boole -> FALSE if cleanup could not start and can be retried
 */
boole musicbot__begin_delete(client_t *music_bot_client)
{
    // start cleanup first
    if (util__start_detached_thread(_musicbot_internal__reaper_thread, music_bot_client) == FALSE)
    {
        DBG_MUSIC_BOT log_info("%s", "music cleanup could not start");
        return FALSE;
    }

    // clear the running flag
    music_bot_client->music_bot_client_extension.is_music_bot_running = FALSE;

    // hide the bot while reserving its slot for cleanup
    music_bot_client->is_existing = FALSE;

    DBG_MUSIC_BOT log_info("%s", "music cleanup requested");
    return TRUE;
}

/**
 * @brief removes a song and releases its audio data
 *
 * @param client_t* music_bot -> the client_t that represents the music bot
 * @param uint64 song_id -> index of the song slot to remove
 *
 * @attention the caller must hold the clients write lock
 *
 * @return void
 */
void musicbot__remove_song(client_t *music_bot, uint64 song_id)
{
    uint64 now_ms = 0;
    boole clear_buffered_audio = FALSE;

    // check the song slot
    if (song_id >= MUSIC_BOT_MAX_FILE_COUNT || music_bot->music_bot_client_extension.songs == NULL_POINTER || music_bot->music_bot_client_extension.songs[song_id].is_existing == FALSE)
    {
        return;
    }

    // check for buffered audio
    clear_buffered_audio = music_bot->music_bot_client_extension.songs[song_id].is_currently_playing;
    if (clear_buffered_audio)
    {
        _musicbot_internal__clear_title(music_bot);
    }
    else if (!music_bot->is_streaming_song && music_bot->music_bot_client_extension.songs[song_id].playback_buffered_until_ms != 0)
    {
        clear_buffered_audio = !util__get_monotonic_ms(&now_ms) || music_bot->music_bot_client_extension.songs[song_id].playback_buffered_until_ms > now_ms;
    }

    DBG_MUSIC_BOT log_info("%s", "removing a song from the playlist");

    // mark song as removed
    music_bot->music_bot_client_extension.songs[song_id].is_existing = FALSE;

    // free the MP3 buffer
    if (music_bot->music_bot_client_extension.songs[song_id].mp3_data_buffer != NULL_POINTER)
    {
        memorymanager__free((nuint)music_bot->music_bot_client_extension.songs[song_id].mp3_data_buffer);
        music_bot->music_bot_client_extension.songs[song_id].mp3_data_buffer = 0;
    }

    // null out single music_bot_single_song_data_t entry
    clib__null_memory((void *)&music_bot->music_bot_client_extension.songs[song_id], sizeof(music_bot_single_song_data_t));

    // decrease the song count
    if (music_bot->music_bot_client_extension.music_bot_songs_count > 0)
    {
        music_bot->music_bot_client_extension.music_bot_songs_count--;
    }

    // clear the last title
    if (clear_buffered_audio || music_bot->music_bot_client_extension.music_bot_songs_count == 0)
    {
        server_msg__musicbot__send_stop_song_stream_message_to_clients_in_same_channel(music_bot);
    }
}

/**
 * @brief reserves a song slot, validates the MP3 and sends the updated playlist
 *
 * @param musicbot_add_song_arg_struct_t* arg -> upload arguments and MP3 buffer whose ownership this function consumes
 *
 * @note the song owns the buffer on success. Failure frees it
 *
 * @return void
 */
void musicbot__add_song(musicbot_add_song_arg_struct_t *arg)
{
    boole decoder_initialized = FALSE;
    music_bot_single_song_data_t *song_in_loop = NULL_POINTER;
    drmp3 mp3;
    boole is_song_added_succesfully = FALSE;
    void *mp3_data_buffer1 = NULL_POINTER;
    int64 mp3_data_buffer_length1 = 0;
    uint64 i = 0;
    drmp3_uint64 frameCount = 0;
    uint64 seconds_length = 0;

    // find free song index
    for (i = 0; i < MUSIC_BOT_MAX_FILE_COUNT; i++)
    {
        // reset the counters
        frameCount = 0;
        seconds_length = 0;

        // check the bot and song slots under the clients lock

        clib__write_lock(&g_clients_global_rwlock_guard);

        // check bot and sender
        if (!(base__is_client_valid_musicbot(arg->music_bot->client_id) && arg->music_bot->music_bot_client_extension.next_song_generation < UINT64_MAX && permissions__is_allowed(&g_clients_array[arg->sender_client_id], PERMISSION_UPLOAD_MUSIC_TRACKS) && clib__strcmp(g_clients_array[arg->sender_client_id].public_key, arg->sender_identity) == 0))
        {
            memorymanager__free((nuint)arg->mp3_data_buffer);
            memorymanager__free((nuint)arg);
            clib__unlock(&g_clients_global_rwlock_guard);
            break;
        }

        // skip a used slot
        song_in_loop = &arg->music_bot->music_bot_client_extension.songs[i];
        if (song_in_loop->is_existing == TRUE || song_in_loop->is_being_uploaded == TRUE)
        {
            clib__unlock(&g_clients_global_rwlock_guard);
            continue;
        }

        // reserve the song slot
        song_in_loop->is_being_uploaded = TRUE; // so other thread won't start uploading to the same slot
        song_in_loop->mp3_data_buffer = arg->mp3_data_buffer;
        song_in_loop->mp3_data_buffer_length = arg->mp3_data_buffer_length;
        DBG_MUSIC_BOT log_info("%s", "checking the uploaded song");
        clib__string_copy(song_in_loop->song_name, sizeof(song_in_loop->song_name), arg->song_name);
        clib__null_memory((void *)&mp3, sizeof(drmp3));

        // decode MP3
        mp3_data_buffer1 = song_in_loop->mp3_data_buffer;
        mp3_data_buffer_length1 = song_in_loop->mp3_data_buffer_length;

        // unlock the clients
        clib__unlock(&g_clients_global_rwlock_guard);

        // release the write lock before measuring the song length

        // add is being_processed to song in loop so other song won't screw it

        decoder_initialized = drmp3_init_memory(&mp3, mp3_data_buffer1, mp3_data_buffer_length1, NULL_POINTER) != 0;
        frameCount = decoder_initialized ? drmp3_get_pcm_frame_count(&mp3) : 0;

        // reject invalid or oversized songs before preparation
        if (!decoder_initialized || !_musicbot_internal__working_set_allowed(mp3_data_buffer_length1, frameCount, mp3.sampleRate, mp3.channels))
        {
            DBG_MUSIC_BOT log_info("%s", "musicbot__add_song: undecodable mp3, rejecting song \n");

            // close the decoder
            if (decoder_initialized)
            {
                drmp3_uninit(&mp3);
            }

            // release the slot claimed above, it would stay burned otherwise
            clib__write_lock(&g_clients_global_rwlock_guard);
            if (base__is_client_valid_musicbot(arg->music_bot->client_id) == TRUE)
            {
                song_in_loop->is_being_uploaded = FALSE;
                song_in_loop->mp3_data_buffer = NULL_POINTER;
                song_in_loop->mp3_data_buffer_length = 0;
                clib__null_memory(song_in_loop->song_name, SONG_NAME_MAX_LENGTH);
            }
            clib__unlock(&g_clients_global_rwlock_guard);

            // free buffer and argument
            memorymanager__free((nuint)arg->mp3_data_buffer);
            memorymanager__free((nuint)arg);
            break;
        }

        // show short clips as one second
        seconds_length = frameCount < mp3.sampleRate ? 1 : frameCount / mp3.sampleRate;
        DBG_MUSIC_BOT log_info("%s", "music bot add song success");
        drmp3_uninit(&mp3);

        // do check here, again
        clib__write_lock(&g_clients_global_rwlock_guard);

        // check the bot again
        if (base__is_client_valid_musicbot(arg->music_bot->client_id) == FALSE)
        {
            memorymanager__free((nuint)arg->mp3_data_buffer);
            memorymanager__free((nuint)arg);
            clib__unlock(&g_clients_global_rwlock_guard);
            break;
        }

        // check the sender again
        if (!permissions__is_allowed(&g_clients_array[arg->sender_client_id], PERMISSION_UPLOAD_MUSIC_TRACKS) || clib__strcmp(g_clients_array[arg->sender_client_id].public_key, arg->sender_identity) != 0)
        {
            clib__memset(song_in_loop, 0, sizeof(*song_in_loop));
            memorymanager__free((nuint)arg->mp3_data_buffer);
            memorymanager__free((nuint)arg);
            clib__unlock(&g_clients_global_rwlock_guard);
            return;
        }

        // at this point read lock is still active
        song_in_loop = &arg->music_bot->music_bot_client_extension.songs[i];
        if (song_in_loop->is_existing == TRUE)
        {
            clib__unlock(&g_clients_global_rwlock_guard);
            continue;
        }

        // store the new song
        song_in_loop->generation = ++arg->music_bot->music_bot_client_extension.next_song_generation;
        song_in_loop->length_seconds = seconds_length;
        arg->music_bot->music_bot_client_extension.music_bot_songs_count++;
        song_in_loop->is_existing = TRUE;
        song_in_loop->is_being_uploaded = FALSE;

        // set the success flag
        is_song_added_succesfully = TRUE;

        // unlock the clients
        clib__unlock(&g_clients_global_rwlock_guard);

        break;
    }

    // no free slot found
    if (i == MUSIC_BOT_MAX_FILE_COUNT && is_song_added_succesfully == FALSE)
    {
        memorymanager__free((nuint)arg->mp3_data_buffer);
        memorymanager__free((nuint)arg);
        return;
    }

    // send the song list
    if (is_song_added_succesfully == TRUE)
    {
        clib__read_lock(&g_clients_global_rwlock_guard);

        // recheck the requester and bot after loading
        if (permissions__is_allowed(&g_clients_array[arg->sender_client_id], PERMISSION_UPLOAD_MUSIC_TRACKS) && clib__strcmp(g_clients_array[arg->sender_client_id].public_key, arg->sender_identity) == 0 && base__is_client_valid_musicbot(arg->music_bot->client_id) == TRUE)
        {
            server_msg__musicbot__send_song_list_to_single_client(&g_clients_array[arg->sender_client_id], arg->music_bot, NULL_POINTER);
        }

        clib__unlock(&g_clients_global_rwlock_guard);
        DBG_CLIENT_MESSAGE log_info("%s", "calling server_msg__musicbot__send_song_list_to_single_client");

        memorymanager__free((nuint)arg);
    }
}

/**
 * @brief plays the bot playlist as Opus frames in its channel
 *
 * @param void* argument -> client slot reserved for this bot
 *
 * @return void* -> NULL on exit or the reserved slot if a preload join failed
 */
void *musicbot__threadstart(void *argument)
{
    uint64 channel_snapshot = 0;
    uint64 next_offset = 0;
    boole song_exists = FALSE;
    int64 song_index = 0;
    const int64 frame_size = 960; // samples per frame, 20 ms @ 48 kHz
    musicbot_prepared_song_t prepared_song = { 0 }; // the song currently being streamed
    musicbot_prepare_arg_t *preload_arg = NULL_POINTER; // in-flight preparation of the next song
    pthread_t preload_thread = 0;
    boole playlist_empty = FALSE;
    boole played = FALSE;
    int64 preload_song_index = 0;
    OpusEncoder *opus_encoder = NULL_POINTER;
    int32 opus_error = 0; // opus_encoder_create writes an int through this
    uint8 opus_packet[2048] = { 0 }; // holds one encoded frame
    opus_int16 frame_samples[960 * 2] = { 0 }; // exactly frame_size samples, up to 2 channels
    int64 encoded_byte_count = 0;
    uint64 streamed_song_length_seconds = 0;

    // keep the 16 bit sequence across songs and wrap it on send
    uint64 song_stream_sequence_number = 0;
    uint64 timestamp_started_playing = 0;
    uint64 timestamp_stopped_playing = 0;
    uint64 remaining_play_ms = 0;

    // keep the same playback lead across songs
    uint64 song_playback_start_ms = 0;
    uint64 previous_song_end_playback_ms = 0;
    uint64 frames_done = 0;
    uint64 pacing_target_ms = 0;
    uint64 pacing_now_ms = 0;
    boole interrupted = FALSE;
    drmp3_uint64 available_samples = 0;

    // compare audio duration with elapsed playback time
    uint64 probe_song_start = 0;
    uint64 probe_frames_sent = 0;
    uint64 probe_elapsed = 0;
    uint64 probe_audio_ms = 0;
    drmp3_uint64 frame_offset = 0;
    client_t *music_bot_client = NULL_POINTER;

    music_bot_client = (client_t *)argument;

    // keep workers behind the gate until restoration can no longer roll back
    while (atomic_load(&music_bot_client->music_bot_client_extension.is_restore_pending))
    {
        if (!atomic_load(&music_bot_client->music_bot_client_extension.is_music_bot_running))
        {
            return NULL_POINTER;
        }
        util__sleep_for_milliseconds(10);
    }

    // clear the prepared song
    clib__null_memory((void *)&prepared_song, sizeof(musicbot_prepared_song_t));

    // repeat the song list
    while (music_bot_client->music_bot_client_extension.is_music_bot_running == TRUE)
    {
        // discard an empty playlist
        clib__read_lock(&g_clients_global_rwlock_guard);
        playlist_empty = music_bot_client->music_bot_client_extension.music_bot_songs_count == 0;
        clib__unlock(&g_clients_global_rwlock_guard);
        if (playlist_empty)
        {
            if (!_musicbot_internal__finish_preload(preload_thread, &preload_arg, -1, NULL_POINTER))
            {
                return music_bot_client;
            }
            previous_song_end_playback_ms = 0;
            _musicbot_internal__sleep(music_bot_client, 500);
            continue;
        }

        // play every song
        played = FALSE;
        for (song_index = 0; song_index < MUSIC_BOT_MAX_FILE_COUNT; song_index++)
        {
            // stop promptly if the bot was shut down (e.g. deleted) while looping
            if (music_bot_client->music_bot_client_extension.is_music_bot_running == FALSE)
            {
                break;
            }

            // skip empty song slots
            clib__read_lock(&g_clients_global_rwlock_guard);
            song_exists = music_bot_client->music_bot_client_extension.songs[song_index].is_existing;
            clib__unlock(&g_clients_global_rwlock_guard);
            if (song_exists == FALSE)
            {
                continue;
            }

            // collect the next song
            if (!_musicbot_internal__finish_preload(preload_thread, &preload_arg, song_index, &prepared_song))
            {
                return music_bot_client;
            }
            if (!prepared_song.is_valid)
            {
                _musicbot_internal__prepare_song(music_bot_client, song_index, &prepared_song);
            }

            if (prepared_song.is_valid == FALSE)
            {
                clib__null_memory((void *)&prepared_song, sizeof(musicbot_prepared_song_t));
                continue;
            }

            DBG_MUSIC_BOT log_info("%s %llu %s", "seconds length is ->", prepared_song.song_length_seconds, "\n");

            // start preparing the NEXT song in the rotation while this one streams
            preload_song_index = -1;
            clib__read_lock(&g_clients_global_rwlock_guard);
            for (next_offset = 1; next_offset <= MUSIC_BOT_MAX_FILE_COUNT; next_offset++)
            {
                if (music_bot_client->music_bot_client_extension.songs[(song_index + next_offset) % MUSIC_BOT_MAX_FILE_COUNT].is_existing)
                {
                    preload_song_index = (song_index + next_offset) % MUSIC_BOT_MAX_FILE_COUNT;
                    break;
                }
            }
            clib__unlock(&g_clients_global_rwlock_guard);

            // start the preload thread
            if (preload_song_index >= 0)
            {
                preload_arg = (musicbot_prepare_arg_t *)memorymanager__allocate(sizeof(musicbot_prepare_arg_t), MEMALLOC_MUSICBOT_SONG);
                if (preload_arg != NULL_POINTER)
                {
                    clib__null_memory(preload_arg, sizeof(*preload_arg));
                    preload_arg->music_bot_client = music_bot_client;
                    preload_arg->song_index = preload_song_index;
                    if (pthread_create(&preload_thread, NULL_POINTER, _musicbot_internal__prepare_thread, preload_arg) != 0)
                    {
                        memorymanager__free((nuint)preload_arg);
                        preload_arg = NULL_POINTER;
                    }
                }
            }

            // encode music at 160 kbps with full complexity
            opus_error = 0;
            opus_encoder = opus_encoder_create(48000, (int32)prepared_song.channels, OPUS_APPLICATION_AUDIO, &opus_error);
            if (opus_error != OPUS_OK)
            {
                log_info("%s", "opus_encoder_create failed \n");
                memorymanager__free((nuint)prepared_song.pcm_int16);
                clib__null_memory((void *)&prepared_song, sizeof(musicbot_prepared_song_t));
                continue;
            }

            // set bitrate and complexity
            opus_encoder_ctl(opus_encoder, OPUS_SET_BITRATE(160000));
            opus_encoder_ctl(opus_encoder, OPUS_SET_COMPLEXITY(10));

            // announce the song, then stream it frame by frame
            clib__null_memory(opus_packet, sizeof(opus_packet));
            if (!util__get_monotonic_ms(&timestamp_started_playing))
            {
                opus_encoder_destroy(opus_encoder);
                memorymanager__free((nuint)prepared_song.pcm_int16);
                clib__null_memory(&prepared_song, sizeof(prepared_song));
                _musicbot_internal__sleep(music_bot_client, 100);
                continue;
            }

            // continue on the same playback clock unless playback paused
            if (previous_song_end_playback_ms > timestamp_started_playing)
            {
                song_playback_start_ms = previous_song_end_playback_ms;
            }
            else
            {
                song_playback_start_ms = timestamp_started_playing;
            }

            // reset the frame count
            frames_done = 0;

            // reset the stop reason
            interrupted = FALSE;

            // reset the debug counters
            DBG_MUSIC_BOT
            {
                probe_song_start = timestamp_started_playing;
                probe_frames_sent = 0;
            }

            // send every frame
            for (frame_offset = 0; frame_offset < prepared_song.frame_count; frame_offset += frame_size)
            {
                // wait while paused
                if (_musicbot_internal__wait_for_playback(music_bot_client, &song_playback_start_ms, song_index, prepared_song.generation) == FALSE)
                {
                    interrupted = TRUE;
                    break;
                }

                // announce the first frame
                if (frame_offset == 0 && !_musicbot_internal__start_song(music_bot_client, &prepared_song, &channel_snapshot))
                {
                    interrupted = TRUE;
                    break;
                }

                // pad the final frame with zeroes
                clib__null_memory(frame_samples, sizeof(frame_samples));

                // count the samples left
                available_samples = prepared_song.frame_count - frame_offset;
                if (available_samples > frame_size)
                {
                    available_samples = frame_size;
                }

                // copy the samples
                clib__copy_memory((void *)(prepared_song.pcm_int16 + frame_offset * prepared_song.channels), (void *)frame_samples, available_samples * prepared_song.channels * sizeof(opus_int16), available_samples * prepared_song.channels * sizeof(opus_int16));

                // encode the frame
                encoded_byte_count = opus_encode(opus_encoder, frame_samples, frame_size, opus_packet, sizeof(opus_packet));
                if (encoded_byte_count < 0)
                {
                    DBG_MUSIC_BOT log_info("%s", "opus_encode failed \n");
                    interrupted = TRUE;
                    break;
                }

                // send the frame
                audio_channel__send_music_bot_data(music_bot_client->client_id, channel_snapshot, song_stream_sequence_number, opus_packet, encoded_byte_count, song_index, prepared_song.generation);
                song_stream_sequence_number = (song_stream_sequence_number + 1) & 0xffff;
                DBG_MUSIC_BOT probe_frames_sent++;

                // pace frames at 20 ms intervals after the initial lead
                // sleep only when ahead of the playback clock
                played = TRUE;
                frames_done = (frame_offset / frame_size) + 1;
                pacing_target_ms = song_playback_start_ms + frames_done * 20;
                if (!util__get_monotonic_ms(&pacing_now_ms))
                {
                    interrupted = TRUE;
                    break;
                }
                if (pacing_target_ms > pacing_now_ms + MUSIC_BOT_LEAD_MS)
                {
                    _musicbot_internal__sleep(music_bot_client, pacing_target_ms - MUSIC_BOT_LEAD_MS - pacing_now_ms);
                }
            }

            // compare playback time
            DBG_MUSIC_BOT
            {
                probe_elapsed = util__get_monotonic_ms(&pacing_now_ms) && pacing_now_ms >= probe_song_start ? pacing_now_ms - probe_song_start : 0;
                probe_audio_ms = probe_frames_sent * 20;
                log_info("%s %llu %s %llu %s %llu %s %s %s", "MUSICBOT PACING frames", probe_frames_sent, "audio_ms", probe_audio_ms, "wall_ms", probe_elapsed, "status", probe_elapsed > probe_audio_ms ? "behind" : "ok", "\n");
            }

            // stop only this generation
            clib__write_lock(&g_clients_global_rwlock_guard);
            if (music_bot_client->music_bot_client_extension.songs[song_index].generation == prepared_song.generation && music_bot_client->music_bot_client_extension.songs[song_index].is_currently_playing)
            {
                interrupted = interrupted || music_bot_client->music_bot_client_extension.songs[song_index].is_skip_requested;
                music_bot_client->music_bot_client_extension.songs[song_index].is_skip_requested = FALSE;
                _musicbot_internal__clear_title(music_bot_client);
                music_bot_client->music_bot_client_extension.songs[song_index].is_currently_playing = FALSE;
                music_bot_client->music_bot_client_extension.songs[song_index].playback_buffered_until_ms = interrupted ? 0 : song_playback_start_ms + frames_done * 20;

                // let finished audio drain
                if (interrupted && music_bot_client->is_existing)
                {
                    server_msg__musicbot__send_stop_song_stream_message_to_clients_in_same_channel(music_bot_client);
                }
            }
            clib__unlock(&g_clients_global_rwlock_guard);

            // release this song's buffers and encoder
            streamed_song_length_seconds = prepared_song.song_length_seconds;
            memorymanager__free((nuint)prepared_song.pcm_int16);
            clib__null_memory((void *)&prepared_song, sizeof(musicbot_prepared_song_t));
            opus_encoder_destroy(opus_encoder);
            opus_encoder = NULL_POINTER;

            // keep the lead across songs and check for deletion while waiting
            previous_song_end_playback_ms = interrupted ? 0 : song_playback_start_ms + frames_done * 20;
            if (interrupted == FALSE && util__get_monotonic_ms(&timestamp_stopped_playing))
            {
                if (previous_song_end_playback_ms > timestamp_stopped_playing + MUSIC_BOT_LEAD_MS)
                {
                    remaining_play_ms = previous_song_end_playback_ms - MUSIC_BOT_LEAD_MS - timestamp_stopped_playing;
                    DBG_MUSIC_BOT log_info("%s %llu %s %llu %s", "song of", streamed_song_length_seconds, "s done, sleeping for ->", remaining_play_ms, "ms \n");

                    _musicbot_internal__sleep(music_bot_client, remaining_play_ms);
                }
            }
        }
        if (!played)
        {
            _musicbot_internal__sleep(music_bot_client, 500);
        }
    }

    // release any remaining preload
    if (!_musicbot_internal__finish_preload(preload_thread, &preload_arg, -1, NULL_POINTER))
    {
        return music_bot_client;
    }
    return NULL_POINTER;
}

/**
 * @brief announces a song when playback can start
 *
 * @param client_t* bot -> music bot playing the song
 * @param musicbot_prepared_song_t* prepared -> decoded song and its slot generation
 * @param uint64* channel_id -> receives the playback channel
 *
 * @return boole -> TRUE when the same song still occupies its slot
 */
static boole _musicbot_internal__start_song(client_t *bot, musicbot_prepared_song_t *prepared, uint64 *channel_id)
{
    music_bot_single_song_data_t *song = NULL_POINTER;

    // check the prepared song
    clib__write_lock(&g_clients_global_rwlock_guard);
    song = &bot->music_bot_client_extension.songs[prepared->song_index];
    if (!bot->music_bot_client_extension.is_music_bot_running || !song->is_existing || song->generation != prepared->generation)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return FALSE;
    }

    // publish the current title
    song->is_currently_playing = TRUE;
    song->playback_buffered_until_ms = 0;
    *channel_id = bot->channel_id;
    bot->is_streaming_song = TRUE;
    clib__string_copy(bot->song_name, sizeof(bot->song_name), prepared->song_name);
    DBG_MUSIC_BOT log_info("%s", "music playback started");
    server_msg__musicbot__send_start_song_stream_message_to_clients_in_same_channel(bot);
    clib__unlock(&g_clients_global_rwlock_guard);
    return TRUE;
}

/**
 * @brief clears the bot title shown in client lists
 *
 * @param client_t* bot -> bot with no active song
 *
 * @attention the caller must hold the clients write lock
 *
 * @return void
 */
static void _musicbot_internal__clear_title(client_t *bot)
{
    bot->is_streaming_song = FALSE;
    clib__null_memory(bot->song_name, sizeof(bot->song_name));
}

/**
 * @brief waits while playback is paused and keeps the playback clock current
 *
 * @param client_t* client -> music bot whose controls are atomic
 * @param uint64* playback_start_ms -> clock adjusted by the time spent paused
 * @param int64 song_index -> playlist slot currently being played
 * @param uint64 generation -> expected generation of that slot
 *
 * @return boole -> TRUE if the same song may continue and no skip is pending, otherwise FALSE
 */
static boole _musicbot_internal__wait_for_playback(client_t *client, uint64 *playback_start_ms, int64 song_index, uint64 generation)
{
    uint64 pause_start = 0;
    uint64 pause_end = 0;

    // wait while paused
    if (atomic_load(&client->music_bot_client_extension.is_playback_paused))
    {
        if (!util__get_monotonic_ms(&pause_start))
        {
            return FALSE;
        }
        while (atomic_load(&client->music_bot_client_extension.is_playback_paused) && _musicbot_internal__song_matches(client, song_index, generation))
        {
            util__sleep_for_milliseconds(50);
        }
        if (!util__get_monotonic_ms(&pause_end))
        {
            return FALSE;
        }
        if (pause_end > pause_start)
        {
            *playback_start_ms += pause_end - pause_start;
        }
    }

    // check song and skip
    return _musicbot_internal__song_matches(client, song_index, generation);
}

/**
 * @brief checks audio dimensions and estimated decoding memory
 *
 * @param uint64 compressed -> compressed file bytes
 * @param uint64 frames -> decoded frames per channel
 * @param uint64 rate -> input sample rate
 * @param uint64 channels -> audio channel count
 *
 * @return boole -> TRUE when dimensions and working memory fit the limits
 */
static boole _musicbot_internal__working_set_allowed(uint64 compressed, uint64 frames, uint64 rate, uint64 channels)
{
    uint64 resampled = 0;
    uint64 working = 0;

    // check the limits
    if (compressed > 256ULL * 1024 * 1024 || rate < 8000 || rate > 192000 || channels < 1 || channels > 2 || frames == 0 || frames >= rate * 1001)
    {
        return FALSE;
    }

    // calculate the needed memory
    resampled = frames * 48000 / rate;
    working = compressed + frames * channels * sizeof(float) + resampled * channels * sizeof(opus_int16);
    if (rate != 48000)
    {
        working += resampled * channels * sizeof(float);
    }
    return resampled != 0 && working <= 256ULL * 1024 * 1024;
}

/**
 * @brief decodes an MP3 into 48 kHz PCM for the Opus encoder
 *
 * @param client_t* music_bot_client -> the bot whose song slot to prepare
 * @param int64 song_index -> index of the song slot to prepare
 * @param musicbot_prepared_song_t* out_prepared -> receives the decoded audio and its validity flag
 *
 * @note runs on the bot or preload thread, decoding a private copy taken under the clients lock
 *
 * @return void
 */
static void _musicbot_internal__prepare_song(client_t *music_bot_client, int64 song_index, musicbot_prepared_song_t *out_prepared)
{
    drmp3 mp3_decoder;
    music_bot_single_song_data_t *song = NULL_POINTER;
    uint8 *mp3_copy = NULL_POINTER;
    uint64 mp3_copy_length = 0;
    drmp3_uint64 decoded_frame_count = 0;
    float *decoded_pcm = NULL_POINTER;
    drmp3_uint64 resampled_frame_count = 0;
    float *resampled_pcm = NULL_POINTER;
    const int64 opus_sample_rate = 48000;
    double source_sample_position = 0;
    drmp3_uint64 source_index = 0;
    double interpolation_fraction = 0;
    drmp3_uint64 resample_index = 0;
    drmp3_uint64 sample_index = 0;
    drmp3_uint64 last_frame_index = 0;
    drmp3_uint64 index_previous = 0;
    drmp3_uint64 index_next = 0;
    drmp3_uint64 index_after_next = 0;
    float tap0 = 0;
    float tap1 = 0;
    float tap2 = 0;
    float tap3 = 0;
    float sample = 0;
    uint64 channel = 0;

    // reset the result
    clib__null_memory((void *)out_prepared, sizeof(musicbot_prepared_song_t));
    out_prepared->song_index = song_index;

    // copy the song under the clients read lock so removal cannot free the decoder input
    clib__read_lock(&g_clients_global_rwlock_guard);

    // check index and bot
    if (song_index < 0 || song_index >= MUSIC_BOT_MAX_FILE_COUNT || !music_bot_client->music_bot_client_extension.is_music_bot_running)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // find the song slot
    song = &music_bot_client->music_bot_client_extension.songs[song_index];

    // check the song data
    if (song->is_existing == FALSE || song->mp3_data_buffer == NULL_POINTER || song->mp3_data_buffer_length == 0)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // prepare the song copy
    out_prepared->generation = song->generation;
    clib__string_copy(out_prepared->song_name, sizeof(out_prepared->song_name), song->song_name);
    mp3_copy_length = song->mp3_data_buffer_length;
    mp3_copy = (uint8 *)memorymanager__allocate(mp3_copy_length, MEMALLOC_MUSICBOT_SONG);

    // check the allocation
    if (mp3_copy == NULL_POINTER)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // copy the MP3 data
    clib__copy_memory((void *)song->mp3_data_buffer, (void *)mp3_copy, mp3_copy_length, mp3_copy_length);

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);

    // decode the whole mp3 into float PCM
    clib__null_memory((void *)&mp3_decoder, sizeof(drmp3));
    if (!drmp3_init_memory(&mp3_decoder, mp3_copy, mp3_copy_length, NULL_POINTER))
    {
        memorymanager__free((nuint)mp3_copy);
        return;
    }

    // count the frames
    decoded_frame_count = drmp3_get_pcm_frame_count(&mp3_decoder);

    // match the upload limits
    if (!_musicbot_internal__working_set_allowed(mp3_copy_length, decoded_frame_count, mp3_decoder.sampleRate, mp3_decoder.channels))
    {
        goto prepare_song_cleanup;
    }

    // round only for display
    out_prepared->channels = mp3_decoder.channels;
    out_prepared->song_length_seconds = decoded_frame_count < mp3_decoder.sampleRate ? 1 : decoded_frame_count / mp3_decoder.sampleRate;

    // decode all frames
    decoded_pcm = (float *)memorymanager__allocate(decoded_frame_count * mp3_decoder.channels * sizeof(float), MEMALLOC_MUSICBOT_SONG);
    if (decoded_pcm == NULL_POINTER)
    {
        goto prepare_song_cleanup;
    }
    if (drmp3_read_pcm_frames_f32(&mp3_decoder, decoded_frame_count, decoded_pcm) != decoded_frame_count)
    {
        goto prepare_song_cleanup;
    }

    // resample to 48 kHz with cubic interpolation
    resampled_pcm = decoded_pcm;
    resampled_frame_count = decoded_frame_count;

    // resample to 48 kHz
    if (mp3_decoder.sampleRate != opus_sample_rate)
    {
        // allocate the resampled buffer
        resampled_frame_count = (drmp3_uint64)(decoded_frame_count * (double)opus_sample_rate / mp3_decoder.sampleRate);
        resampled_pcm = (float *)memorymanager__allocate(resampled_frame_count * mp3_decoder.channels * sizeof(float), MEMALLOC_MUSICBOT_SONG);
        if (resampled_pcm == NULL_POINTER)
        {
            goto prepare_song_cleanup;
        }

        // store the last index
        last_frame_index = decoded_frame_count - 1;

        // calculate each new frame
        for (resample_index = 0; resample_index < resampled_frame_count; resample_index++)
        {
            // find the source position
            source_sample_position = resample_index * ((double)mp3_decoder.sampleRate / opus_sample_rate);
            source_index = (drmp3_uint64)source_sample_position;

            if (source_index > last_frame_index)
            {
                source_index = last_frame_index;
            }

            // calculate the fraction
            interpolation_fraction = source_sample_position - source_index;

            // find the neighbor frames
            index_previous = source_index > 0 ? source_index - 1 : 0;
            index_next = source_index < last_frame_index ? source_index + 1 : last_frame_index;
            index_after_next = source_index + 2 <= last_frame_index ? source_index + 2 : last_frame_index;

            // interpolate each channel
            for (channel = 0; channel < mp3_decoder.channels; channel++)
            {
                tap0 = decoded_pcm[index_previous * mp3_decoder.channels + channel];
                tap1 = decoded_pcm[source_index * mp3_decoder.channels + channel];
                tap2 = decoded_pcm[index_next * mp3_decoder.channels + channel];
                tap3 = decoded_pcm[index_after_next * mp3_decoder.channels + channel];

                resampled_pcm[resample_index * mp3_decoder.channels + channel] = (float)(tap1 + 0.5 * interpolation_fraction * (tap2 - tap0 + interpolation_fraction * (2.0 * tap0 - 5.0 * tap1 + 4.0 * tap2 - tap3 + interpolation_fraction * (3.0 * (tap1 - tap2) + tap3 - tap0))));
            }
        }
    }

    // convert the float PCM to clipped int16, which is what Opus encodes
    out_prepared->pcm_int16 = (opus_int16 *)memorymanager__allocate(resampled_frame_count * mp3_decoder.channels * sizeof(opus_int16), MEMALLOC_MUSICBOT_SONG);
    if (out_prepared->pcm_int16 == NULL_POINTER)
    {
        goto prepare_song_cleanup;
    }

    // convert every sample
    for (sample_index = 0; sample_index < resampled_frame_count * mp3_decoder.channels; sample_index++)
    {
        sample = resampled_pcm[sample_index];
        if (sample > 1.0f)
        {
            sample = 1.0f;
        }
        if (sample < -1.0f)
        {
            sample = -1.0f;
        }
        out_prepared->pcm_int16[sample_index] = (opus_int16)(sample * 32767.0f);
    }

    // mark result as valid
    out_prepared->frame_count = resampled_frame_count;
    out_prepared->is_valid = TRUE;

prepare_song_cleanup:
    // free the work buffers
    if (resampled_pcm != decoded_pcm)
    {
        memorymanager__free((nuint)resampled_pcm);
    }
    memorymanager__free((nuint)decoded_pcm);
    drmp3_uninit(&mp3_decoder);
    memorymanager__free((nuint)mp3_copy);
}

/**
 * @brief prepares the next song during playback
 *
 * @param void* arg_void -> preload request owned by the bot thread
 *
 * @return void* -> NULL_POINTER
 */
static void *_musicbot_internal__prepare_thread(void *arg_void)
{
    musicbot_prepare_arg_t *arg = NULL_POINTER;

    arg = (musicbot_prepare_arg_t *)arg_void;

    _musicbot_internal__prepare_song(arg->music_bot_client, arg->song_index, &arg->result);

    return NULL_POINTER;
}

/**
 * @brief waits for playback to end before releasing the bot slot
 *
 * @param void* arg_void -> the music bot's client_t (slot stays reserved until this thread nulls it)
 *
 * @attention the bot slot stays reserved if joining a worker fails
 *
 * @return void* -> NULL_POINTER
 */
static void *_musicbot_internal__reaper_thread(void *arg_void)
{
    client_t *music_bot_client = NULL_POINTER;
    music_bot_single_song_data_t *single_song = NULL_POINTER;
    uint64 song_slot_index = 0;
    void *result = NULL_POINTER;

    music_bot_client = (client_t *)arg_void;

    // wait for both workers
    if (pthread_join(music_bot_client->music_bot_client_extension.music_bot_pthread_handle, &result) != 0 || result != NULL_POINTER)
    {
        log_error("%s", "Music worker join failed. The bot slot remains reserved.");
        return NULL_POINTER;
    }

    // wait until every upload releases the song table
    for (;;)
    {
        clib__write_lock(&g_clients_global_rwlock_guard);
        if (music_bot_client->music_bot_client_extension.pending_song_uploads == 0)
        {
            break;
        }
        clib__unlock(&g_clients_global_rwlock_guard);
        util__sleep_for_milliseconds(10);
    }

    // free the song buffers
    for (song_slot_index = 0; song_slot_index < MUSIC_BOT_MAX_FILE_COUNT; song_slot_index++)
    {
        single_song = &music_bot_client->music_bot_client_extension.songs[song_slot_index];

        if (single_song->is_existing == TRUE && single_song->mp3_data_buffer != NULL_POINTER)
        {
            memorymanager__free((nuint)single_song->mp3_data_buffer);
        }
    }

    // free table and keys
    memorymanager__free((nuint)music_bot_client->music_bot_client_extension.songs);
    if (music_bot_client->music_bot_client_extension.audio_keys != NULL_POINTER)
    {
        clib__null_memory(music_bot_client->music_bot_client_extension.audio_keys, sizeof(music_bot_audio_keys_t));
        free(music_bot_client->music_bot_client_extension.audio_keys);
    }

    // clear the client slot
    audio_channel__clear_local_mutes(music_bot_client);
    clib__null_memory((void *)music_bot_client, sizeof(client_t));

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);

    DBG_MUSIC_BOT log_info("%s", "music bot slot released");
    return NULL_POINTER;
}

/**
 * @brief waits in short intervals so deletion can stop playback
 *
 * @param client_t* bot -> bot playing the song
 * @param uint64 milliseconds -> requested wait
 *
 * @return void
 */
static void _musicbot_internal__sleep(client_t *bot, uint64 milliseconds)
{
    uint64 slice = 0;

    while (milliseconds != 0 && atomic_load(&bot->music_bot_client_extension.is_music_bot_running))
    {
        slice = milliseconds > 100 ? 100 : milliseconds;
        util__sleep_for_milliseconds(slice);
        milliseconds -= slice;
    }
}

/**
 * @brief joins the preload worker and keeps only a matching song
 *
 * @param pthread_t thread -> worker that decoded the song
 * @param musicbot_prepare_arg_t** argument -> owned preload or an empty slot
 * @param int64 slot -> requested playlist index
 * @param musicbot_prepared_song_t* prepared -> receives matching audio or NULL to discard
 *
 * @return boole -> FALSE if the worker could still be running
 */
static boole _musicbot_internal__finish_preload(pthread_t thread, musicbot_prepare_arg_t **argument, int64 slot, musicbot_prepared_song_t *prepared)
{
    musicbot_prepare_arg_t *preload = NULL_POINTER;

    preload = *argument;
    if (preload == NULL_POINTER)
    {
        return TRUE;
    }
    if (pthread_join(thread, NULL_POINTER) != 0)
    {
        log_error("%s", "Music preload join failed.");
        return FALSE;
    }

    // transfer matching audio
    if (prepared != NULL_POINTER && preload->result.is_valid && preload->song_index == slot && _musicbot_internal__song_matches(preload->music_bot_client, slot, preload->result.generation))
    {
        *prepared = preload->result;
        preload->result.pcm_int16 = NULL_POINTER;
    }
    memorymanager__free((nuint)preload->result.pcm_int16);
    memorymanager__free((nuint)preload);
    *argument = NULL_POINTER;
    return TRUE;
}

/**
 * @brief checks that prepared audio still belongs to the occupied playlist slot
 *
 * @param client_t* client -> music bot owning the playlist
 * @param int64 song_index -> playlist slot that produced the audio
 * @param uint64 generation -> expected slot generation
 *
 * @return boole -> TRUE if this song is still queued and has no pending skip
 */
static boole _musicbot_internal__song_matches(client_t *client, int64 song_index, uint64 generation)
{
    boole matches = FALSE;
    music_bot_single_song_data_t *song = NULL_POINTER;

    // check the active playlist
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (song_index >= 0 && song_index < MUSIC_BOT_MAX_FILE_COUNT && client->music_bot_client_extension.is_music_bot_running && client->music_bot_client_extension.songs != NULL_POINTER)
    {
        song = &client->music_bot_client_extension.songs[song_index];
        matches = song->is_existing && song->generation == generation && !song->is_skip_requested;
    }
    clib__unlock(&g_clients_global_rwlock_guard);
    return matches;
}
