// this file reads selected files and saves attachments to new paths

#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "attachments/attachment_file.h"
#include <stdlib.h>
#include "mbedtls/platform_util.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#endif

// local defines
#ifdef _WIN32
#define LOCAL_DEFINE__IS_FILE_OPEN(file) ((file) != INVALID_HANDLE_VALUE)
#define LOCAL_DEFINE__FLUSH_FILE(file) (FlushFileBuffers(file) != 0)
#define LOCAL_DEFINE__CLOSE_FILE CloseHandle
#define LOCAL_DEFINE__ERASE_WIDE_PATH(path) mbedtls_platform_zeroize((path), sizeof(path))
#else
#define LOCAL_DEFINE__IS_FILE_OPEN(file) ((file) >= 0)
#define LOCAL_DEFINE__FLUSH_FILE(file) (fsync(file) == 0)
#define LOCAL_DEFINE__CLOSE_FILE close
#define LOCAL_DEFINE__ERASE_WIDE_PATH(path) ((void)0)
#endif

/**
 * @brief reads a regular file within the requested size limit
 *
 * @param const char* path -> user selected path encoded in UTF8
 * @param uint64 limit -> maximum accepted byte count
 * @param uint64* size -> receives the exact count on success
 *
 * @return ubyte* -> owned bytes to release with free, or NULL_POINTER
 */
ubyte *desktop_attachment_file__read(const char *path, uint64 limit, uint64 *size)
{
    ubyte *bytes = NULL_POINTER;
    uint64 length = 0;
    uint64 offset = 0;
#ifdef _WIN32
    wchar_t wide[32768] = { 0 };
    HANDLE file = INVALID_HANDLE_VALUE;
    LARGE_INTEGER measured = { 0 };
    DWORD received = 0;
    DWORD chunk = 0;
#else
    int file = -1;
    struct stat measured = { 0 };
    ssize_t received = 0;
#endif

    // check the size pointer
    if (!size)
    {
        return NULL_POINTER;
    }
    *size = 0;

    // check path and limit
    if (!path || !path[0] || !limit)
    {
        return NULL_POINTER;
    }
#ifdef _WIN32
    // convert the path
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 32768))
    {
        goto label_finished;
    }

    // open and measure file
    file = CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ, NULL_POINTER, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL_POINTER);
    if (file == INVALID_HANDLE_VALUE || GetFileType(file) != FILE_TYPE_DISK || !GetFileSizeEx(file, &measured) || measured.QuadPart <= 0)
    {
        goto label_finished;
    }
    length = (uint64)measured.QuadPart;
#else
    // open and measure file
    file = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (file < 0 || fstat(file, &measured) || !S_ISREG(measured.st_mode) || measured.st_size <= 0)
    {
        goto label_finished;
    }
    length = (uint64)measured.st_size;
#endif

    // check the file size
    if (length > limit || length > SIZE_MAX || length > INT64_MAX)
    {
        goto label_finished;
    }

    // read the whole file
    bytes = calloc(1, length);
    while (bytes && offset < length)
    {
#ifdef _WIN32
        // read one chunk
        chunk = (DWORD)(length - offset > 65536 ? 65536 : length - offset);
        if (!ReadFile(file, bytes + offset, chunk, &received, NULL_POINTER) || !received)
        {
            break;
        }
#else
        // read one chunk
        received = read(file, bytes + offset, length - offset > 65536 ? 65536 : length - offset);
        if (received < 0 && errno == EINTR)
        {
            continue;
        }
        if (received <= 0)
        {
            break;
        }
#endif

        // count the read bytes
        offset += (uint64)received;
    }
label_finished:
    LOCAL_DEFINE__ERASE_WIDE_PATH(wide);
    if (LOCAL_DEFINE__IS_FILE_OPEN(file))
    {
        LOCAL_DEFINE__CLOSE_FILE(file);
    }

    // refuse a partial read
    if (!bytes || offset != length)
    {
        if (bytes)
        {
            mbedtls_platform_zeroize(bytes, length);
        }
        free(bytes);
        return NULL_POINTER;
    }

    DBG_DESKTOP_LOG("Attachment file read complete");

    // store the size
    *size = length;
    return bytes;
}

/**
 * @brief writes an attachment to a new file without overwriting an existing file
 *
 * @param const char* path -> user selected destination encoded in UTF8
 * @param const ubyte* bytes -> borrowed completed attachment
 * @param uint64 size -> byte count
 *
 * @return boole -> TRUE when every byte was written
 */
boole desktop_attachment_file__save(const char *path, const ubyte *bytes, uint64 size)
{
    uint64 offset = 0;
    boole complete = FALSE;
#ifdef _WIN32
    wchar_t wide[32768] = { 0 };
    HANDLE file = INVALID_HANDLE_VALUE;
    DWORD written = 0;
    DWORD chunk = 0;
#else
    int file = -1;
    ssize_t written = 0;
#endif

    // check arguments
    if (!path || !path[0] || !bytes || !size)
    {
        return FALSE;
    }
#ifdef _WIN32
    // convert the path
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 32768))
    {
        LOCAL_DEFINE__ERASE_WIDE_PATH(wide);
        return FALSE;
    }

    // create a new file
    file = CreateFileW(wide, GENERIC_WRITE, 0, NULL_POINTER, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL_POINTER);
    LOCAL_DEFINE__ERASE_WIDE_PATH(wide);
    if (file == INVALID_HANDLE_VALUE)
    {
        return FALSE;
    }

    // check the file type
    if (GetFileType(file) != FILE_TYPE_DISK)
    {
        LOCAL_DEFINE__CLOSE_FILE(file);
        LOCAL_DEFINE__ERASE_WIDE_PATH(wide);
        return FALSE;
    }
#else
    // create a new file
    file = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (file < 0)
    {
        return FALSE;
    }
#endif

    // write all bytes
    while (offset < size)
    {
#ifdef _WIN32
        // write one chunk
        chunk = (DWORD)(size - offset > 65536 ? 65536 : size - offset);
        if (!WriteFile(file, bytes + offset, chunk, &written, NULL_POINTER) || !written)
        {
            break;
        }
#else
        // write one chunk
        written = write(file, bytes + offset, size - offset > 65536 ? 65536 : size - offset);
        if (written < 0 && errno == EINTR)
        {
            continue;
        }
        if (written <= 0)
        {
            break;
        }
#endif

        // count the written bytes
        offset += (uint64)written;
    }

    // flush and close file
    complete = offset == size && LOCAL_DEFINE__FLUSH_FILE(file);
    LOCAL_DEFINE__CLOSE_FILE(file);
    DBG_DESKTOP_LOG(complete ? "Attachment saved" : "Attachment write failed");

    return complete;
}

/**
 * @brief extracts the file name and replaces unsupported characters
 *
 * @param char* name -> destination
 * @param uint64 capacity -> actual destination capacity
 * @param const char* source -> local path or untrusted remote name
 *
 * @return void
 */
void desktop_attachment_file__name(char *name, uint64 capacity, const char *source)
{
    const char *start = NULL_POINTER;
    int64 index = 0;
    int64 length = 0;

    start = source;

    // check the destination
    if (!name || !capacity)
    {
        return;
    }

    // clear the name
    clib__null_memory(name, capacity);

    // build the display name
    if (source)
    {
        // find the last separator
        for (index = 0; source[index]; index++)
        {
            if (source[index] == '/' || source[index] == '\\')
            {
                start = source + index + 1;
            }
        }

        // limit the name length
        length = clib__strlen(start);
        if ((uint64)length >= capacity)
        {
            length = (int64)capacity - 1;
            while (length && ((ubyte)start[length] & 0xc0) == 0x80)
            {
                length--;
            }
        }

        // copy the name
        clib__string_copy_n(name, capacity, start, length);

        // replace forbidden characters
        for (index = 0; index < length; index++)
        {
            if ((ubyte)name[index] < 32 || clib__strchr(":*?\"<>|", name[index]))
            {
                name[index] = '_';
            }
        }

        // remove trailing dots, spaces
        while (length && (name[length - 1] == '.' || name[length - 1] == ' '))
        {
            name[--length] = 0;
        }
    }

    // use the default name
    if (!name[0])
    {
        clib__string_copy(name, capacity, "attachment");
    }
}

/**
 * @brief supplies the initial file picker directory without changing the process working directory
 *
 * @param char* path -> destination
 * @param uint64 capacity -> actual destination capacity
 *
 * @return boole -> TRUE when copied
 */
boole desktop_attachment_file__home(char *path, uint64 capacity)
{
#ifdef _WIN32
    wchar_t wide[32768] = { 0 };
    DWORD length = 0;
    boole copied = FALSE;

    length = GetEnvironmentVariableW(L"USERPROFILE", wide, 32768);

    // convert the home path
    copied = length && length < 32768 && capacity <= 2147483647 && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, path, (int)capacity, NULL_POINTER, NULL_POINTER) > 0;
    LOCAL_DEFINE__ERASE_WIDE_PATH(wide);
    return copied;
#else
    const char *home = NULL_POINTER;

    home = getenv("HOME");

    return clib__string_copy(path, capacity, home ? home : "/");
#endif
}
