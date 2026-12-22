// this file selects the socket headers for the WebSocket server and handshake

#ifndef LEMON_WS_PLATFORM_H
#define LEMON_WS_PLATFORM_H

// select the system interfaces
#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#elif !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

#endif
