// this file starts the server and its background workers

#include "chat_websocket.h"
#include "core/identity_store.h"
#include "integrations/stunnel.h"
#include "integrations/tailscale.h"
#include "util.h"
#include "ip_tools.h"
#include "definitions.h"
#include "clib/clib.h"
#include "../third-party/dave-g-json/cJSON.h" // needed by base.h
#include "base.h"
#include "crypto/crypto_metadata.h"
#include "core/server_logs.h"
#include "../third-party/ITH-sha/sha256.h"
#include "../third-party/libviolet-0.5.4/src/options.h"
#include "../third-party/libviolet-0.5.4/src/utils.h"
#include "../third-party/rxi-log/log.h"
#include "memory_manager.h"
#include "core/audio_channel.h"
#include "audio_webrtc.h"
#include "audio_websocket.h"
#include "video_websocket.h"
#include "httpserver/http_server.h"
#include "first_time_setup.h"
#include "core/server_settings.h"
#include "core/login_admission.h"

#ifdef WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h> // SetConsoleMode, for enabling ANSI color on the Windows console
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

// static function declarations
static void _main_internal__print_browser_addresses(boole is_stunnel_started);
static void _main_internal__print_startup_summary(void);
static void _main_internal__log_handler(juice_log_level_t level, const char *message);
static void *_main_internal__start_stun_turn_listener_for_webrtc_datachannel(void *argument);
static void _main_internal__print_debug_information(void);
static void _main_internal__init_terminal(void);
static void _main_internal__log_lock(bool lock, void *udata);
static void _main_internal__print_banner(void);

// file globals
// default terminal markers
const char *g_mark_info = "[*]";
const char *g_mark_ok = "[+]";
const char *g_mark_off = "[-]";
const char *g_mark_warn = "[!]";
const char *g_mark_ask = "[?]";
static const char *g_color_banner = "";
static const char *g_color_reset = "";

static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER; // serializes console log output across threads

/**
 * @brief initializes the server and runs its listeners
 *
 * @return int32 -> EXIT_FAILURE if required startup fails
 */
#ifdef __ANDROID__
int32 lemon_server_main(void)
#else
int32 main(void)
#endif
{
    boole allocation_failed = FALSE;
    boole tailscale_configured = FALSE;
    boole chat_threads_started = FALSE;
    boole setup_worker_started = FALSE;
    char input[50] = { 0 };
    char http_webroot_resolved[512] = { 0 };
    char client_html_path[640] = { 0 };
    FILE *client_html_file = NULL_POINTER;
    cJSON *startup_settings = NULL_POINTER;
#ifdef LEMON_PACKAGE_TARGET
    char server_directory[4096] = { 0 };

    // use the package directory
    util__get_executable_directory(server_directory, sizeof(server_directory));
#ifdef WIN32
    if (SetCurrentDirectoryA(server_directory) == 0)
#else
    if (chdir(server_directory) != 0)
#endif
    {
        fprintf(stderr, "Cannot open the server directory.\n");
        return EXIT_FAILURE;
    }
#endif

    // store the start time
    base__start_server_uptime();

    // flush complete lines
    setvbuf(stdout, NULL_POINTER, _IOLBF, 0);
    setvbuf(stderr, NULL_POINTER, _IOLBF, 0);

    // serialize log output
    log_set_lock(_main_internal__log_lock, NULL_POINTER);

    // set colors, print banner
    _main_internal__init_terminal();
    _main_internal__print_banner();
    DBG_CONNECTION_PROGRESS puts("Connection timing logs enabled; message contents and keys are not logged.");

    // print debug switches
    DBG_GENERAL
    {
        printf("%s", "Debug build\n");
        _main_internal__print_debug_information();
    }

    // run this so rand() gives random output every time
    srand(time(0));

    // create the locks
    clib__rwlock_init(&g_clients_global_rwlock_guard);
    clib__rwlock_init(&g_webrtc_peers_rwlock_guard);
    clib__rwlock_init(&g_channels_global_rwlock_guard);
    clib__rwlock_init(&g_groups_global_rwlock_guard);
    clib__rwlock_init(&g_icons_global_rwlock_guard);
    clib__rwlock_init(&g_bans_global_rwlock_guard);

    // initialize memory tracking
    memorymanager__init();

    // load the settings
    startup_settings = settings__load();
    login_admission__set_limit((uint64)g_server_settings.max_concurrent_logins);

    // check the channel count
    if (g_server_settings.max_channel_count < 1 || g_server_settings.max_channel_count > MAX_CHANNEL_COUNT || g_server_settings.max_channel_count > SIZE_MAX / sizeof(channel_t))
    {
        fprintf(stderr, "The configured channel array cannot be represented on this platform.\n");
        util__json_delete_secure(startup_settings);
        return EXIT_FAILURE;
    }

    // allocate the arrays
    g_clients_array = (client_t *)memorymanager__allocate(sizeof(client_t) * g_server_settings.max_client_count, MEMALLOC_CLIENTS_ARRAY);
    g_channel_array = (channel_t *)memorymanager__allocate(sizeof(channel_t) * g_server_settings.max_channel_count, MEMALLOC_CHANNELS_ARRAY);
    g_client_stored_data = (client_stored_data_t *)memorymanager__allocate(sizeof(client_stored_data_t) * MAX_CLIENT_STORED_DATA, MEMALLOC_CLIENT_STORED_DATA_ARRAY);
    g_icons_array = (icon_t *)memorymanager__allocate(sizeof(icon_t) * MAX_ICONS, MEMALLOC_CLIENT_STORED_DATA_ARRAY);
    g_groups_array = (group_t *)memorymanager__allocate(sizeof(group_t) * MAX_GROUPS, MEMALLOC_CLIENT_STORED_DATA_ARRAY);
    g_ban_array = (ban_entry_t *)memorymanager__allocate(sizeof(ban_entry_t) * MAX_BANS, MEMALLOC_BANS_ARRAY);

    // reserve offline message slots
    if (g_server_settings.is_offline_messaging_allowed == TRUE)
    {
        g_offline_messages = (offline_chat_message_t *)memorymanager__allocate(sizeof(offline_chat_message_t) * MAX_OFFLINE_MESSAGES, MEMALLOC_OFFLINE_MESSAGES_ARRAY);
    }

    // allocate the peers array
    g_webrtc_peers_array = (webrtc_peer_t *)memorymanager__allocate(sizeof(webrtc_peer_t) * g_server_settings.max_client_count, MEMALLOC_WEBRTC_PEERS);

    // check the allocations
    allocation_failed = g_clients_array == NULL_POINTER || g_channel_array == NULL_POINTER || g_client_stored_data == NULL_POINTER || g_icons_array == NULL_POINTER || g_groups_array == NULL_POINTER || g_ban_array == NULL_POINTER || g_webrtc_peers_array == NULL_POINTER || (g_server_settings.is_offline_messaging_allowed == TRUE && g_offline_messages == NULL_POINTER);
    if (allocation_failed || ws_init_client_slots((uint32)g_server_settings.max_client_count * WEBSOCKET_CONNECTIONS_PER_CLIENT) != 0)
    {
        // reserve all socket types
        fprintf(stderr, "Unable to reserve startup arrays. Reduce server_slots or max_channel_count in server_settings.json or provide more memory.\n");
        util__json_delete_secure(startup_settings);
        return EXIT_FAILURE;
    }

    // warn about audio settings
    if ((g_server_settings.is_voice_chat_active == TRUE || g_server_settings.is_music_bot_audio_active == TRUE) && g_server_settings.is_audio_over_websocket_allowed == FALSE && g_server_settings.is_audio_over_webrtc_allowed == FALSE)
    {
        printf("Warning: audio is enabled but no audio connection is allowed (is_audio_over_websocket_allowed and is_audio_over_webrtc_allowed are both false in server_settings.json); no client can send or receive audio.\n");
    }

    // load the stored state
    settings__init_channel_list();
    settings__init_groups_and_icons();
    if (!settings__load_persisted_state(startup_settings))
    {
        return EXIT_FAILURE;
    }
    startup_settings = NULL_POINTER;

    // create the default groups
    if (settings__ensure_default_groups() == FALSE && g_server_settings.is_permission_system_enabled == TRUE)
    {
        fprintf(stderr, "Cannot create the Guest group because all server group slots are in use.\n");
        return EXIT_FAILURE;
    }

    // prepare for HTTP changes

    {
        // choose the webroot folder
        if (g_server_settings.http_webroot[0] != 0)
        {
            clib__string_copy(http_webroot_resolved, sizeof(http_webroot_resolved), g_server_settings.http_webroot);
        }
        else
        {
            RUNTIME_NON_WINDOWS util__get_executable_directory(http_webroot_resolved, sizeof(http_webroot_resolved));
        }

        // use the working directory
        if (http_webroot_resolved[0] == 0)
        {
            http_webroot_resolved[0] = '.';
            http_webroot_resolved[1] = 0;
        }

        // check for client.html
        clib__string_format(client_html_path, sizeof(client_html_path), "%s/client.html", http_webroot_resolved);
        client_html_file = fopen(client_html_path, "rb");
        if (client_html_file != NULL_POINTER)
        {
            fclose(client_html_file);
            printf("%s %s%s\n", g_mark_ok, "http server: client.html available at ", client_html_path);
        }
        else if (g_server_settings.is_client_http_enabled)
        {
            printf("%s %s%s%s\n", g_mark_warn, "http server: client.html NOT found at ", client_html_path, " - copy client.html there or the browser will get 404");
        }
    }

    // renew before binding ports
    stunnel__renew_certificate_if_due();

    // launch the TLS tunnel
    stunnel__launch();
    stunnel__check_https_listener();

    // configure the Tailscale Funnel
    tailscale_configured = tailscale__configure();
    if (tailscale_configured == FALSE && g_server_settings.is_tailscale_funnel_enabled == TRUE)
    {
        printf("%s Funnel is not verified. Forwarded client IP headers will be ignored.\n", g_mark_warn);
    }

    // print the startup summary
    _main_internal__print_startup_summary();

    // limit console output
    RUNTIME_RELEASE log_set_quiet(true);

    // start the HTTP server
    http_server__set_https_redirect(g_server_settings.is_stunnel_enabled && g_server_settings.is_https_enabled, g_server_settings.https_port);
    http_server__initialize(g_server_settings.http_port, http_webroot_resolved);
    if (!http_server__set_mode(g_server_settings.is_client_http_enabled, g_server_settings.is_client_http_blank_when_disabled))
    {
        fprintf(stderr, "HTTP listener could not start; change its port or free the port before enabling it.\n");
    }

    // start the chat threads
    chat_threads_started = util__start_detached_thread(chat_websocket__listen_thread, NULL_POINTER);
    if (chat_threads_started == TRUE)
    {
        chat_threads_started = util__start_detached_thread(chat_websocket__check_connections_thread, NULL_POINTER);
    }
    if (chat_threads_started == FALSE)
    {
        fprintf(stderr, "Unable to start required chat workers.\n");
        return EXIT_FAILURE;
    }

    // start WebRTC independently
    setup_worker_started = util__start_detached_thread(_main_internal__start_stun_turn_listener_for_webrtc_datachannel, NULL_POINTER);
    if (setup_worker_started == FALSE)
    {
        fprintf(stderr, "Unable to start the WebRTC setup worker.\n");
        return EXIT_FAILURE;
    }

    // read input until closed
    for (;;)
    {
        clib__null_memory(input, sizeof(input));
        if (fgets(input, sizeof(input), stdin) == NULL_POINTER)
        {
            break;
        }
        clib__string_trim_newline(input, sizeof(input));
    }

    // log the closed input
    log_info("%s", "stdin closed, console input is off");

    // keep the process running
    for (;;)
    {
        sleep(3600);
    }

    return 0;
}

/**
 * @brief prints the available browser addresses
 *
 * @param boole is_stunnel_started -> whether the bundled TLS program was launched
 *
 * @return void
 */
static void _main_internal__print_browser_addresses(boole is_stunnel_started)
{
    char addresses[16][IPV4_ADDRESS_STRING_LENGTH] = { 0 };
    uint64 count = 0;
    uint64 index = 0;

    // HTTP server is off
    if (g_server_settings.is_client_http_enabled == FALSE)
    {
        printf("  %s  browser page       hosted separately\n", g_mark_info);
        return;
    }

    // print the HTTPS address
    if (g_server_settings.is_stunnel_enabled == TRUE && g_server_settings.is_https_enabled == TRUE)
    {
        if (is_stunnel_started == FALSE)
        {
            printf("  %s  browser page       HTTPS listener unavailable\n", g_mark_warn);
        }
        else if (g_server_settings.stunnel_domain[0] == 0)
        {
            printf("  %s  browser page       HTTPS domain not configured\n", g_mark_warn);
        }
        else if (g_server_settings.https_port == 443)
        {
            printf("  %s  open in browser    https://%s/\n", g_mark_info, g_server_settings.stunnel_domain);
        }
        else
        {
            printf("  %s  open in browser    https://%s:%lld/\n", g_mark_info, g_server_settings.stunnel_domain, g_server_settings.https_port);
        }
        return;
    }

    // print the HTTP addresses
    printf("  %s  browser (this PC)  http://127.0.0.1:%lld/\n", g_mark_info, g_server_settings.http_port);
    count = ip_tools__get_local_ipv4_addresses(addresses, sizeof(addresses) / sizeof(addresses[0]));
    for (index = 0; index < count; index++)
    {
        printf("  %s  browser (network)  http://%s:%lld/\n", g_mark_info, addresses[index], g_server_settings.http_port);
    }

    // print the public address
    if (g_server_settings.is_tailscale_funnel_enabled == TRUE)
    {
        tailscale__print_addresses();
    }
    else if (g_server_settings.is_external_wss_enabled == TRUE)
    {
        printf("  %s  public page        use your tunnel's HTTPS address\n", g_mark_info);
    }
}

/**
 * @brief prints service status and ports at startup
 *
 * @return void
 */
static void _main_internal__print_startup_summary(void)
{
    boole is_stunnel_started = FALSE;
    int64 certificate_days_left = -1;
#ifndef WIN32
    struct stat certificate_file_info = { 0 };
#endif

    is_stunnel_started = stunnel__was_started();
#ifndef WIN32
    // estimate expiry from file age
    if (is_stunnel_started == TRUE && clib__strncmp(g_server_settings.stunnel_cert_fullchain, "/etc/letsencrypt/live/", 22) == 0 && stat(g_server_settings.stunnel_cert_fullchain, &certificate_file_info) == 0)
    {
        certificate_days_left = 90 - (((int64)time(NULL_POINTER) - (int64)certificate_file_info.st_mtime) / 86400);
        if (certificate_days_left < 0)
        {
            certificate_days_left = 0;
        }
    }
#endif

    // print the title
    printf("\n");
    printf("  %s%s%s\n", g_color_banner, "lemon-chat is running - services and ports", g_color_reset);
    printf("\n");

    // the websocket listener is always running
    printf("  %s  %-18s port %lld\n", g_mark_ok, "websocket (ws)", g_server_settings.websocket_port);

    // allow external TLS
    if (g_server_settings.is_tailscale_funnel_enabled == TRUE)
    {
        if (tailscale__is_ready() == TRUE)
        {
            printf("  %s  %-18s port %lld (Tailscale Funnel)\n", g_mark_ok, "websocket (wss)", g_server_settings.wss_port);
        }
        else
        {
            printf("  %s  %-18s Funnel setup incomplete\n", g_mark_warn, "websocket (wss)");
        }
    }
    else if (g_server_settings.is_external_wss_enabled == TRUE)
    {
        printf("  %s  %-18s configured public port %lld (external program)\n", g_mark_info, "websocket (wss)", g_server_settings.wss_port);
    }
    else if (is_stunnel_started == TRUE)
    {
        printf("  %s  %-18s port %lld (stunnel -> ws %lld)\n", g_mark_ok, "websocket (wss)", g_server_settings.wss_port, g_server_settings.websocket_port);
    }
    else if (g_server_settings.is_stunnel_enabled == TRUE)
    {
        printf("  %s  %-18s not running\n", g_mark_warn, "websocket (wss)");
    }
    else
    {
        printf("  %s  %-18s not enabled\n", g_mark_off, "websocket (wss)");
    }

    // show the WebRTC port
    printf("  %s  %-18s port 3478 (udp)\n", g_mark_ok, "webrtc + stun/turn");

    // print the WireGuard mode
    if (g_server_settings.is_wireguard_mode_active == TRUE)
    {
        printf("  %s  %-18s on, public address %s, udp %lld-%lld forwarded by the router\n", g_mark_ok, "wireguard mode", g_server_settings.webrtc_public_address, (int64)g_server_settings.webrtc_port_range_begin, (int64)g_server_settings.webrtc_port_range_end);
    }

    // optional bundled http server that serves the client
    if (g_server_settings.is_client_http_enabled == TRUE)
    {
        printf("  %s  %-18s port %lld\n", g_mark_ok, "http server", g_server_settings.http_port);
    }
    else
    {
        printf("  %s  %-18s not enabled\n", g_mark_off, "http server");
    }

    // report stunnel separately
    if (is_stunnel_started == TRUE)
    {
        printf("  %s  %-18s started\n", g_mark_ok, "stunnel");

        if (certificate_days_left >= 0 && certificate_days_left < 30)
        {
            printf("  %s  %-18s about %lld days of validity left, but the renewal on this start did not succeed - check the certbot output above\n", g_mark_warn, "certificate", certificate_days_left);
        }
        else if (certificate_days_left >= 0)
        {
            printf("  %s  %-18s about %lld days of validity left (renews on server start once under 30)\n", g_mark_ok, "certificate", certificate_days_left);
        }
    }
    else if (g_server_settings.is_stunnel_enabled == TRUE)
    {
        printf("  %s  %-18s not running\n", g_mark_warn, "stunnel");
    }
    else
    {
        printf("  %s  %-18s not enabled\n", g_mark_off, "stunnel");
    }

    // print the HTTPS state
    if (g_server_settings.is_client_http_enabled == TRUE && g_server_settings.is_stunnel_enabled == TRUE && g_server_settings.is_https_enabled == TRUE)
    {
        if (stunnel__https_is_ready())
        {
            printf("  %s  %-18s port %lld (https -> http %lld)\n", g_mark_ok, "https (page)", g_server_settings.https_port, g_server_settings.http_port);
        }
        else
        {
            printf("  %s  %-18s not running\n", g_mark_warn, "https (page)");
        }
    }

    // print the ready message
    printf("\n");
    printf("  ============================================================\n");
    printf("  %s%s%s\n", g_color_banner, " your chat server is ready", g_color_reset);
    printf("  ============================================================\n");
    _main_internal__print_browser_addresses(stunnel__https_is_ready());

    if (g_server_settings.is_admin_password_login_enabled && g_server_settings.is_admin_password_initial)
    {
        printf("   Sign in with the administrator password you chose during setup.\n");
    }
    printf("  ============================================================\n");
    printf("\n");
}

/**
 * @brief prints WebRTC log messages
 *
 * @param juice_log_level_t level -> severity level of the log message
 * @param const char* message -> the log message text to print
 *
 * @return void
 */
static void _main_internal__log_handler(juice_log_level_t level, const char *message)
{
#ifndef WIN32
    FILE *file = NULL_POINTER;
    time_t t = 0;
    struct tm lt = { 0 };
    char buffer[32] = { 0 };

    // format the timestamp
    file = stdout;
    t = time(NULL_POINTER);
    if (localtime_r(&t, &lt) == NULL_POINTER || strftime(buffer, 32, "%Y-%m-%d %H:%M:%S", &lt) == 0)
    {
        buffer[0] = '\0';
    }

    // print the log line
    fprintf(file, "%s %-7s %s\n", buffer, log_level_to_string(level), message);
    fflush(file);
#endif

    // write to the log
    DBG_VIOLET log_info("%s %s %s", "[violet]", message, "\n");
}

/**
 * @brief starts the WebRTC setup listener
 *
 * @param void* argument -> unused thread argument
 *
 * @return void* -> NULL_POINTER after starting the listener or if startup fails
 */
static void *_main_internal__start_stun_turn_listener_for_webrtc_datachannel(void *argument)
{
    violet_options_t vopts = { 0 };
    char *argv[] = { "violet", "--log-level=fatal", 0 };
    juice_server_t *server = NULL_POINTER;

    (void)argument;

    // set the default options
    violet_options_init(&vopts);

    if (violet_options_from_arg(2, argv, &vopts) < 0)
    {
        printf("%s", "[important] !violet_options_from_arg error \n");
        goto error;
    }

    // set the log settings
    juice_set_log_handler(_main_internal__log_handler);
    juice_set_log_level(vopts.log_level);

    // set the port
    vopts.config.port = 3478;

    // create the STUN server
    server = juice_server_create(&vopts.config);
    if (server == NULL_POINTER)
    {
        fprintf(stderr, "Server initialization failed\n");
        goto error;
    }

error:

    // violet_options_destroy(&vopts);
    return NULL_POINTER;
}

/**
 * @brief lists enabled debug categories
 *
 * @return void
 */
static void _main_internal__print_debug_information(void)
{
    // list enabled categories
    DBG_CONNECTION_PROGRESS printf("DBG_CONNECTION_PROGRESS active\n");
    DBG_THELDUS_WEBSOCKET printf("DBG_THELDUS_WEBSOCKET active\n");
    DBG_DLLMAIN printf("DBG_DLLMAIN active\n");
    DBG_CLIENT_MESSAGE printf("DBG_CLIENT_MESSAGE active\n");
    DBG_CLIENT_MESSAGE_MAIN_FUNCTION printf("DBG_CLIENT_MESSAGE_MAIN_FUNCTION active\n");
    DBG_AUTHENTICATION printf("DBG_AUTHENTICATION active\n");
    DBG_ENCRYPTION printf("DBG_ENCRYPTION active\n");
    DBG_SERVER_MESSAGE printf("DBG_SERVER_MESSAGE active\n");
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE printf("DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE active\n");
    DBG_CLOSE_CONNECTION printf("DBG_CLOSE_CONNECTION active\n");
    DBG_ONMESSAGE printf("DBG_ONMESSAGE active\n");
    DBG_MEMORY_MANAGER printf("DBG_MEMORY_MANAGER active\n");
    DBG_CONNECTION_CHECK_THREAD printf("DBG_CONNECTION_CHECK_THREAD active\n");
    DBG_CLIENT_DISCONNECT printf("DBG_CLIENT_DISCONNECT active\n");
    DBG_AUDIO_WEBRTC printf("DBG_AUDIO_WEBRTC active\n");
    DBG_VIOLET printf("DBG_VIOLET active\n");
    DBG_DBG_MEMORY_ALLOCATIONS printf("DBG_DBG_MEMORY_ALLOCATIONS active\n");
    DBG_IP_TOOLS printf("DBG_IP_TOOLS active\n");
    DBG_FILE_UPLOAD printf("DBG_FILE_UPLOAD active\n");
    DBG_MUSIC_BOT printf("DBG_MUSIC_BOT active\n");
    DBG_RWLOCKS printf("DBG_RWLOCKS active\n");
    DBG_IDENTITIES printf("DBG_IDENTITIES active\n");
    DBG_VIDEO_CHANNEL printf("DBG_VIDEO_CHANNEL active\n");
    DBG_AUDIO_CHANNEL printf("DBG_AUDIO_CHANNEL active\n");
    DBG_AUDIO_WEBSOCKET printf("DBG_AUDIO_WEBSOCKET active\n");
    DBG_MEDIA_AUTH printf("DBG_MEDIA_AUTH active\n");
    DBG_VIDEO_WEBSOCKET printf("DBG_VIDEO_WEBSOCKET active\n");
    DBG_VIDEO_WEBRTC printf("DBG_VIDEO_WEBRTC active\n");
    DBG_HTTP_SERVER printf("DBG_HTTP_SERVER active\n");
    DBG_URL_PREVIEW printf("DBG_URL_PREVIEW active\n");
    DBG_SETTINGS printf("DBG_SETTINGS active\n");
    DBG_FIRST_TIME_SETUP printf("DBG_FIRST_TIME_SETUP active\n");
    DBG_SERVER_LOGS printf("DBG_SERVER_LOGS active\n");
    DBG_UTIL printf("DBG_UTIL active\n");
}

/**
 * @brief enables colors for interactive terminals
 *
 * @return void
 */
static void _main_internal__init_terminal(void)
{
#ifdef WIN32
    HANDLE stdout_handle = 0;
    DWORD console_mode = 0;
#endif

    boole use_color = FALSE;

#ifdef WIN32
    {
        // read the output handle
        stdout_handle = GetStdHandle(STD_OUTPUT_HANDLE);
        console_mode = 0;

        // enable Windows console colors
        if (stdout_handle != INVALID_HANDLE_VALUE && GetConsoleMode(stdout_handle, &console_mode) != 0)
        {
            if (SetConsoleMode(stdout_handle, console_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0)
            {
                use_color = TRUE;
            }
        }
    }
#else
    // check for a terminal
    use_color = (isatty(1) != 0) ? TRUE : FALSE;
#endif

    // set the colored marks
    if (use_color == TRUE)
    {
        g_mark_info = "\033[1;36m[*]\033[0m"; // cyan
        g_mark_ok = "\033[1;32m[+]\033[0m"; // green
        g_mark_off = "\033[1;31m[-]\033[0m"; // red
        g_mark_warn = "\033[1;33m[!]\033[0m"; // yellow
        g_mark_ask = "\033[1;36m[?]\033[0m"; // cyan
        g_color_banner = "\033[1;33m"; // bold yellow
        g_color_reset = "\033[0m";
    }
}

/**
 * @brief serializes console log output
 *
 * @param bool lock -> TRUE to acquire the lock, FALSE to release it
 * @param void* udata -> unused
 *
 * @return void
 */
static void _main_internal__log_lock(bool lock, void *udata)
{
    (void)udata;

    // lock or unlock mutex
    if (lock)
    {
        pthread_mutex_lock(&g_log_mutex);
    }
    else
    {
        pthread_mutex_unlock(&g_log_mutex);
    }
}

/**
 * @brief prints the startup banner
 *
 * @return void
 */
static void _main_internal__print_banner(void)
{
    printf("\n");
    printf("%s%s%s\n", g_color_banner, "  Fresh-squeezed chat - light, private, yours.", g_color_reset);
    printf("\n");
}
