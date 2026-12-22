// this file imports Meek UI declarations with separate pointer sized aliases

#ifndef LEMON_DESKTOP_UI_HEADERS_H
#define LEMON_DESKTOP_UI_HEADERS_H

#include "clib.h"

#define nuint meek_ui_nuint
#define nint meek_ui_nint
#include "gui_api.h"
#include "gui.h"
#include "scene.h"
#include "platform.h"
#include "font.h"
#include "hot_reload.h"
#include "parser_style.h"

#undef nint
#undef nuint

// only Windows needs an explicit redraw
#ifdef _WIN32
#define DESKTOP_UI_REQUEST_RENDER() platform_win32__request_render()
#else
#define DESKTOP_UI_REQUEST_RENDER() ((void)0)
#endif

#endif
