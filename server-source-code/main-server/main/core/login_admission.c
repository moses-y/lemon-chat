// this file limits the number of simultaneous logins

#include "login_admission.h"
#include <errno.h>
#include <pthread.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

// local defines
#ifdef _WIN32
#define LOCAL_DEFINE__SIGNAL_WAITER(event) SetEvent(event)
#define LOCAL_DEFINE__RELEASE_WAITER(event) CloseHandle(event)
#else
#define LOCAL_DEFINE__SIGNAL_WAITER(event) pthread_cond_signal(&(event))
#define LOCAL_DEFINE__RELEASE_WAITER(event) pthread_cond_destroy(&(event))
#endif

// local structs
typedef struct login_waiter_t
{
    struct login_waiter_t *previous;
    struct login_waiter_t *next;
#ifdef _WIN32
    HANDLE ready;
#else
    pthread_cond_t ready;
#endif
} login_waiter_t;

// static function declarations
static boole _login_admission_internal__now_ms(uint64 *milliseconds);
static void _login_admission_internal__wake_next(void);
static void _login_admission_internal__remove_waiter(login_waiter_t *waiter);

// file globals
static pthread_mutex_t g_login_mutex = PTHREAD_MUTEX_INITIALIZER;
static login_waiter_t *g_first_waiter = NULL_POINTER;
static login_waiter_t *g_last_waiter = NULL_POINTER;
static uint64 g_active_logins = 0;
static uint64 g_login_limit = 4;

/**
 * @brief changes the login limit without interrupting calculations already running
 *
 * @param uint64 limit -> simultaneous logins allowed, clamped to 1 through 64
 *
 * @return void
 */
void login_admission__set_limit(uint64 limit)
{
    // keep limit in range
    if (limit < 1)
    {
        limit = 1;
    }
    if (limit > 64)
    {
        limit = 64;
    }

    // store the limit
    pthread_mutex_lock(&g_login_mutex);
    g_login_limit = limit;
    _login_admission_internal__wake_next();
    pthread_mutex_unlock(&g_login_mutex);
    DBG_AUTHENTICATION printf("login limit set to %llu\n", limit);
}

/**
 * @brief waits in arrival order for a free login slot, using the connection's reader thread
 *
 * @param boole (*)(void*) connection_is_valid -> returns TRUE while the connection may log in
 * @param void* connection -> callback data, kept alive by the caller until this returns
 * @param uint64 timeout_ms -> maximum wait in milliseconds
 *
 * @attention call without the clients lock and release each acquired slot once even if key calculations fail
 *
 * @return boole -> TRUE when a slot was acquired, FALSE on cancellation, timeout or error
 */
boole login_admission__acquire(boole (*connection_is_valid)(void *), void *connection, uint64 timeout_ms)
{
    login_waiter_t waiter = { 0 };
    uint64 started_ms = 0;
    uint64 now_ms = 0;
    boole acquired = FALSE;
#ifndef _WIN32
    struct timespec wake_time = { 0 };
#ifndef __APPLE__
    pthread_condattr_t attributes;
#endif
#endif
    uint64 elapsed_ms = 0;
    uint64 wait_ms = 0;
    int64 wait_status = 0;
    boole valid = FALSE;

    // check arguments and clock
    if (connection_is_valid == NULL_POINTER || timeout_ms == 0 || !_login_admission_internal__now_ms(&started_ms))
    {
        return FALSE;
    }

    // initialize the wake signal
#ifdef _WIN32
    waiter.ready = CreateEventW(NULL_POINTER, FALSE, FALSE, NULL_POINTER);
    if (waiter.ready == NULL_POINTER)
    {
        return FALSE;
    }
#elif defined(__APPLE__)
    if (pthread_cond_init(&waiter.ready, NULL_POINTER) != 0)
    {
        return FALSE;
    }
#else
    if (pthread_condattr_init(&attributes) != 0)
    {
        return FALSE;
    }
    wait_status = pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    if (wait_status == 0)
    {
        wait_status = pthread_cond_init(&waiter.ready, &attributes);
    }
    pthread_condattr_destroy(&attributes);
    if (wait_status != 0)
    {
        return FALSE;
    }
#endif

    // keep one waiter on each reader stack and wake only the next reader
    pthread_mutex_lock(&g_login_mutex);
    waiter.previous = g_last_waiter;
    waiter.next = NULL;
    if (g_last_waiter != NULL)
    {
        g_last_waiter->next = &waiter;
    }
    else
    {
        g_first_waiter = &waiter;
    }
    g_last_waiter = &waiter;

    // wait for a slot
    for (;;)
    {
        // release this mutex before the client check to preserve lock order
        pthread_mutex_unlock(&g_login_mutex);
        valid = connection_is_valid(connection);
        pthread_mutex_lock(&g_login_mutex);

        // check connection and timeout
        if (!_login_admission_internal__now_ms(&now_ms))
        {
            break;
        }
        elapsed_ms = now_ms - started_ms;
        if (valid == FALSE || elapsed_ms >= timeout_ms)
        {
            break;
        }

        // take a free slot
        if (g_first_waiter == &waiter && g_active_logins < g_login_limit)
        {
            g_active_logins++;
            acquired = TRUE;
            break;
        }

        // check for disconnects each second and measure elapsed time to avoid overflow
        wait_ms = timeout_ms - elapsed_ms;
        if (wait_ms > 1000)
        {
            wait_ms = 1000;
        }

        // wait on elapsed time
#ifdef _WIN32
        pthread_mutex_unlock(&g_login_mutex);
        wait_status = WaitForSingleObject(waiter.ready, (DWORD)wait_ms);
        pthread_mutex_lock(&g_login_mutex);
        if (wait_status != WAIT_OBJECT_0 && wait_status != WAIT_TIMEOUT)
        {
            break;
        }
#else
#ifdef __APPLE__
        wake_time.tv_sec = (time_t)(wait_ms / 1000);
        wake_time.tv_nsec = (long)(wait_ms % 1000) * 1000000L;
        wait_status = pthread_cond_timedwait_relative_np(&waiter.ready, &g_login_mutex, &wake_time);
#else
        if (clock_gettime(CLOCK_MONOTONIC, &wake_time) != 0)
        {
            break;
        }
        wake_time.tv_sec += (time_t)(wait_ms / 1000);
        wake_time.tv_nsec += (long)(wait_ms % 1000) * 1000000L;
        if (wake_time.tv_nsec >= 1000000000L)
        {
            wake_time.tv_sec++;
            wake_time.tv_nsec -= 1000000000L;
        }

        // wait for a signal
        wait_status = pthread_cond_timedwait(&waiter.ready, &g_login_mutex, &wake_time);
#endif
        if (wait_status != 0 && wait_status != ETIMEDOUT)
        {
            break;
        }
#endif
    }

    // remove the waiter
    _login_admission_internal__remove_waiter(&waiter);
    pthread_mutex_unlock(&g_login_mutex);
    LOCAL_DEFINE__RELEASE_WAITER(waiter.ready);
    DBG_AUTHENTICATION printf("queued login admitted %d\n", acquired);
    return acquired;
}

/**
 * @brief returns a login slot and wakes the next waiting connection if one may begin
 *
 * @attention call exactly once for each successful login_admission__acquire call
 *
 * @return void
 */
void login_admission__release(void)
{
    // free the login slot
    pthread_mutex_lock(&g_login_mutex);
    if (g_active_logins != 0)
    {
        g_active_logins--;
    }
    _login_admission_internal__wake_next();
    pthread_mutex_unlock(&g_login_mutex);
}

/**
 * @brief reads elapsed time without being affected by changes to the system clock
 *
 * @param uint64* milliseconds -> elapsed milliseconds
 *
 * @return boole -> TRUE when the clock is available
 */
static boole _login_admission_internal__now_ms(uint64 *milliseconds)
{
    struct timespec now = { 0 };

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
    {
        return FALSE;
    }
    *milliseconds = (uint64)now.tv_sec * 1000 + (uint64)now.tv_nsec / 1000000;
    return TRUE;
}

/**
 * @brief wakes the first waiting connection when another login can begin
 *
 * @attention the caller must hold g_login_mutex while checking the queue
 *
 * @return void
 */
static void _login_admission_internal__wake_next(void)
{
    if (g_first_waiter != NULL && g_active_logins < g_login_limit)
    {
        LOCAL_DEFINE__SIGNAL_WAITER(g_first_waiter->ready);
    }
}

/**
 * @brief removes a waiting connection and wakes the next one if a slot is free
 *
 * @param login_waiter_t* waiter -> the entry currently linked into the waiting list
 *
 * @attention the caller holds g_login_mutex and owns the entry
 *
 * @return void
 */
static void _login_admission_internal__remove_waiter(login_waiter_t *waiter)
{
    // remove from the list
    if (waiter->previous != NULL)
    {
        waiter->previous->next = waiter->next;
    }
    else
    {
        g_first_waiter = waiter->next;
    }
    if (waiter->next != NULL)
    {
        waiter->next->previous = waiter->previous;
    }
    else
    {
        g_last_waiter = waiter->previous;
    }

    // wake the next thread
    _login_admission_internal__wake_next();
}
