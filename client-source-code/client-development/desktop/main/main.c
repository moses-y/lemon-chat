// this file starts the desktop client, updates the window and releases resources

#include "platform/system.h"
#include "platform/hotkey.h"
#include "platform/memory.h"
#include "session/session.h"
#include "settings/settings.h"
#include "overlay_controller.h"
#include "ui/ui_headers.h"
#include "ui/ui_theme.h"
#include "ui/ui_window.h"
#include "third_party/log.h"

#ifdef LEMON_DESKTOP_STARTUP_CHECK
#include "../checks/startup_check.h"
#define LOCAL_DEFINE__HAS_STARTUP_CHECK TRUE
#else
#define LOCAL_DEFINE__HAS_STARTUP_CHECK FALSE
#endif

// static function declarations
static boole _main_internal__initialize(boole smoke, boole preview);
static void _main_internal__load_settings(boole smoke);
static void _main_internal__update(boole smoke);
static void _main_internal__shutdown(void);

// file globals
// the window reads its own copy of the session data
static desktop_session_t *g_session = NULL_POINTER;
static desktop_session_view_t g_session_view;
static desktop_settings_t g_settings;
static desktop_overlay_controller_t *g_overlay;

// track which resources need cleanup after a failed startup
static boole g_platform_initialized;
static boole g_ui_initialized;

/**
 * @brief opens the chat window, processes input until it closes, then releases application resources
 *
 * @param int argc -> command line argument count
 * @param char** argv -> command line options for preview and startup checks
 *
 * @return int -> zero on normal exit or a passed check. Nonzero on startup or check failure
 */
int main(int argc, char **argv)
{
    boole smoke = FALSE;
    boole preview = FALSE;
    int64 index = 0;
    int result = 1;

    // keep warnings and errors, without logging every mouse click or loaded image
    log_set_level(LOG_WARN);
    DBG_DESKTOP_LOG("Desktop debug logging enabled.");

    // read the arguments
    for (index = 1; index < argc; index++)
    {
        if (clib__strcmp(argv[index], "--smoke") == 0)
        {
            smoke = TRUE;
        }
        if (clib__strcmp(argv[index], "--demo") == 0)
        {
            preview = TRUE;
        }
    }

    // refuse unavailable checks
    if (smoke && !LOCAL_DEFINE__HAS_STARTUP_CHECK)
    {
        log_error("Startup checks are not included in this build.");
        return 1;
    }

    // run until window closes
    if (_main_internal__initialize(smoke, preview))
    {
        result = 0;
        while (platform__tick())
        {
            _main_internal__update(smoke);
#ifdef LEMON_DESKTOP_STARTUP_CHECK
            if (smoke && desktop_startup_check__tick(&g_session_view, &g_settings))
            {
                result = desktop_startup_check__result();
                break;
            }
#endif
        }
    }

    // release the resources
    _main_internal__shutdown();
    return result;
}

/**
 * @brief creates the native window, connection objects and controls in their required order
 *
 * @param boole smoke -> hide the window and leave real audio devices and saved settings alone
 * @param boole preview -> show example members instead of an empty disconnected channel tree
 *
 * @return boole -> TRUE when startup completed. FALSE requires the same shutdown as normal exit
 */
static boole _main_internal__initialize(boole smoke, boole preview)
{
    gui_app_config_t configuration = { 0 };

    // set the asset directory and enable Xlib threading before opening a display
    if (!desktop_system__asset_directory() || !desktop_hotkey__initialize())
    {
        log_error("Could not initialize the application directory or keyboard support.");
        return FALSE;
    }

    // create the window
    configuration.title = L"Lemon Chat";
    configuration.width = 960;
    configuration.height = 640;
    configuration.clear_color = scene__hex(0xffffff);
    configuration.hidden = smoke;
    if (!platform__init(&configuration))
    {
        log_error("Could not create the desktop window and renderer.");
        return FALSE;
    }
    g_platform_initialized = TRUE;

    // prepare the session and overlay without connecting
    g_session = desktop_session__create();
    g_overlay = desktop_overlay_controller__create();
    if (!g_session || !g_overlay)
    {
        log_error("Could not allocate the connection or game-overlay state.");
        return FALSE;
    }

    // allow cleanup even if layout loading fails
    g_ui_initialized = TRUE;
    if (!desktop_ui_window__initialize(g_session, &g_session_view, &g_settings, g_overlay, preview, !smoke))
    {
        log_error("Could not register input handlers or load the desktop controls.");
        return FALSE;
    }

    // load and apply settings
    _main_internal__load_settings(smoke);
    desktop_ui_window__apply_settings();
    DBG_DESKTOP_LOG("Desktop startup completed.");
    return TRUE;
}

/**
 * @brief loads the user's preferences, or supplies isolated defaults for the startup check
 *
 * @param boole smoke -> use defaults without reading the saved identity or connection details
 *
 * @return void
 */
static void _main_internal__load_settings(boole smoke)
{
    // load saved settings
    if (!smoke)
    {
        desktop_settings__load(&g_settings);
        return;
    }

    // keep the startup check independent of saved settings and audio devices
    g_settings.audio_volume = 100;
    g_settings.microphone_gain = 100;
    g_settings.push_to_talk_key = DESKTOP_HOTKEY_DEFAULT;
    g_settings.activation_threshold = -45;
    g_settings.voice_bitrate = 64;
}

/**
 * @brief copies received state into the window and supplies channel members to the game overlay
 *
 * @param boole smoke -> use a fixed preview time so captured indicators are repeatable
 *
 * @return void
 */
static void _main_internal__update(boole smoke)
{
    boole changed = FALSE;
    desktop_overlay_snapshot_t snapshot = { 0 };
    char overlay_status[256] = { 0 };

    // restore control settings after a layout reload
    if (hot_reload__tick())
    {
        desktop_ui_window__reload();
    }

    // release the session and attachment locks before updating controls
    changed = desktop_session__view(g_session, &g_session_view);
    changed |= desktop_attachments__view(desktop_session__attachments(g_session), &g_session_view.attachments);
    desktop_ui_window__update(changed);

    // send only channel and member display data to the overlay
    desktop_overlay_controller__status(g_overlay, overlay_status, sizeof(overlay_status));

    // build the overlay snapshot
    if (desktop_ui_window__preview())
    {
        desktop_overlay_data__preview(&snapshot, smoke ? 1100 : desktop_system__milliseconds());
    }
    else
    {
        desktop_session__overlay(&g_session_view, &snapshot);
    }

    // send the snapshot
    desktop_overlay_controller__publish(g_overlay, &snapshot);
    desktop_ui_window__overlay(&snapshot, overlay_status);

    // erase the local copies
    desktop_memory__erase(&snapshot, sizeof(snapshot));
    desktop_memory__erase(overlay_status, sizeof(overlay_status));
}

/**
 * @brief stops game detection and connections, frees window resources, and clears retained data
 *
 * @return void
 */
static void _main_internal__shutdown(void)
{
    // wait for game detection to stop before releasing window data
    desktop_overlay_controller__destroy(g_overlay);
    g_overlay = NULL_POINTER;

    // free the UI resources
    if (g_ui_initialized)
    {
        // free textures and erase input buffers while the renderer is active
        desktop_ui_window__shutdown();
        g_ui_initialized = FALSE;
    }

    // stop the connection and audio workers before clearing their data
    desktop_session__destroy(g_session);
    g_session = NULL_POINTER;

    // close window and renderer
    if (g_platform_initialized)
    {
        hot_reload__shutdown();
        desktop_ui_theme__shutdown();
        platform__shutdown();
        g_platform_initialized = FALSE;
    }

    // erase the copied data
    desktop_session__view_release(&g_session_view);
    desktop_memory__erase(&g_session_view, sizeof(g_session_view));
    desktop_memory__erase(&g_settings, sizeof(g_settings));
    DBG_DESKTOP_LOG("Desktop shutdown completed.");
}
