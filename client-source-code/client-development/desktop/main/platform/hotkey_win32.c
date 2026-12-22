// this file reads the push to talk key state on Windows

#include "platform/memory.h"
#include "clib.h"
#include <windows.h>
#include <stdlib.h>
#include "platform/hotkey.h"

// local structs
struct desktop_hotkey_t
{
    boole available;
};

/**
 * @brief prepares the platform key adapter before the GUI starts
 *
 * @return boole -> TRUE. Windows key state polling needs no initialization
 */
boole desktop_hotkey__initialize(void)
{
    return TRUE;
}

/**
 * @brief creates a polling context for the user's chosen global push to talk key
 *
 * @return desktop_hotkey_t* -> owned context, or NULL_POINTER on allocation failure
 */
desktop_hotkey_t *desktop_hotkey__create(void)
{
    return calloc(1, sizeof(desktop_hotkey_t));
}

/**
 * @brief releases a push to talk context after its polling worker stops
 *
 * @param desktop_hotkey_t* hotkey -> owned context, or NULL_POINTER
 *
 * @return void
 */
void desktop_hotkey__destroy(desktop_hotkey_t *hotkey)
{
    desktop_memory__erase(hotkey, sizeof(*hotkey));
    free(hotkey);
}

/**
 * @brief reads the selected key on the input desktop, independently of window focus
 *
 * @param desktop_hotkey_t* hotkey -> initialized polling context
 * @param int64 key -> printable ASCII key or legacy F key number
 *
 * @return boole -> TRUE while the key is held. Never consumes the key
 */
boole desktop_hotkey__down(desktop_hotkey_t *hotkey, int64 key)
{
    int code = 0;

    // check arguments
    if (!hotkey || desktop_hotkey__index(key) < 0)
    {
        return FALSE;
    }

    // read the key state
    code = (int)(key >= 1 && key <= 12 ? VK_F1 + key - 1 : key);
    return (GetAsyncKeyState(code) & 0x8000) != 0;
}
