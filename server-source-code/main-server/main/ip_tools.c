// this file lists local addresses and looks up country codes

#ifdef _WIN32
#include <winsock2.h>
#include <iphlpapi.h>
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#endif

#include "definitions.h"
#include "../third-party/libmaxminddb-1.12.2/include/maxminddb.h"
#include "ip_tools.h"
#include "clib/clib.h"
#include "../third-party/rxi-log/log.h"
#include <stdio.h>
#include <string.h>

// static function declarations
static uint64 _ip_tools_internal__add_local_ipv4(struct sockaddr *address, char addresses[][IPV4_ADDRESS_STRING_LENGTH], uint64 count, uint64 capacity);

// file globals
#ifdef DEBUG_ASSIGN_RANDOM_COUNTRY_CODE
static const char g_debug_iso_codes[][3] = { "US", "GB", "DE", "FR", "JP", "BR", "CA", "AU", "IN", "IT", "ES", "NL", "SE", "PL", "RU", "CN", "KR", "MX", "ZA", "TR" };
static pthread_mutex_t g_debug_iso_mutex = PTHREAD_MUTEX_INITIALIZER;
static int64 g_debug_iso_index = 0;
#endif

/**
 * @brief lists this machine's IPv4 addresses on active network interfaces without a DNS lookup
 *
 * @param char[][IPV4_ADDRESS_STRING_LENGTH] addresses -> receives addresses for startup links
 * @param uint64 capacity -> number of entries that fit in the output list
 *
 * @return uint64 -> number written, or zero if none could be found
 */
uint64 ip_tools__get_local_ipv4_addresses(char addresses[][IPV4_ADDRESS_STRING_LENGTH], uint64 capacity)
{
    uint64 count = 0;
#ifdef _WIN32
    IP_ADAPTER_ADDRESSES *adapters = NULL_POINTER;
    IP_ADAPTER_ADDRESSES *adapter = NULL_POINTER;
    IP_ADAPTER_UNICAST_ADDRESS *address = NULL_POINTER;
    ULONG size = 15000; // GetAdaptersAddresses writes an ULONG
    uint64 result = ERROR_BUFFER_OVERFLOW;
    uint64 attempt = 0;
#else
    struct ifaddrs *interfaces = NULL_POINTER;
    struct ifaddrs *interface = NULL_POINTER;
#endif

    // check arguments
    if (addresses == NULL_POINTER || capacity == 0 || capacity > SIZE_MAX / sizeof(addresses[0]))
    {
        return 0;
    }
#ifdef _WIN32
    // read the adapter list
    for (attempt = 0; attempt < 3; attempt++)
    {
        // allocate the buffer
        adapters = malloc(size);
        if (adapters == NULL_POINTER)
        {
            return 0;
        }

        // fill the buffer
        result = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL_POINTER, adapters, &size);
        if (result != ERROR_BUFFER_OVERFLOW)
        {
            break;
        }

        // free before next attempt
        free(adapters);
        adapters = NULL_POINTER;
    }

    // add the adapter addresses
    if (result == NO_ERROR)
    {
        for (adapter = adapters; adapter != NULL_POINTER && count < capacity; adapter = adapter->Next)
        {
            // skip inactive adapters
            if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
            {
                continue;
            }

            // add the valid addresses
            for (address = adapter->FirstUnicastAddress; address != NULL_POINTER && count < capacity; address = address->Next)
            {
                if (address->DadState == IpDadStatePreferred || address->DadState == IpDadStateDeprecated)
                {
                    count = _ip_tools_internal__add_local_ipv4(address->Address.lpSockaddr, addresses, count, capacity);
                }
            }
        }
    }

    // free the adapter list
    free(adapters);
#else
    // read the interface list
    if (getifaddrs(&interfaces) != 0)
    {
        return 0;
    }

    // add active interface addresses
    for (interface = interfaces; interface != NULL_POINTER && count < capacity; interface = interface->ifa_next)
    {
        if ((interface->ifa_flags & IFF_UP) != 0 && (interface->ifa_flags & IFF_LOOPBACK) == 0)
        {
            count = _ip_tools_internal__add_local_ipv4(interface->ifa_addr, addresses, count, capacity);
        }
    }

    // free the interface list
    freeifaddrs(interfaces);
#endif
    return count;
}

/**
 * @brief appends text and grows the buffer when needed
 *
 * @param StringBuffer* sb -> buffer whose contents and length are updated
 * @param const char* str -> string ending in a zero byte to append
 *
 * @attention the legacy dump callback leaves a null buffer on failure
 *
 * @return void
 */
void append_to_string_buffer(StringBuffer *sb, const char *str)
{
    int64 capacity = 0;
    char *resized = NULL_POINTER;
    int64 str_len = 0;
    int64 new_length = 0;
    int64 limit = 0;

    // ignore failed dumps
    if (sb->buffer == NULL_POINTER)
    {
        return;
    }

    // measure the input
    str_len = clib__strlen(str);
    limit = SIZE_MAX < (uint64)INT64_MAX ? (int64)SIZE_MAX : INT64_MAX;

    // reserve the terminator
    if (str_len < 0 || sb->length >= (uint64)limit || str_len > limit - 1 - (int64)sb->length)
    {
        free_string_buffer(sb);
        return;
    }
    new_length = (int64)sb->length + str_len;

    // grow the buffer
    if ((uint64)new_length >= sb->capacity)
    {
        capacity = new_length < limit / 2 ? (new_length + 1) * 2 : new_length + 1;
        resized = (char *)realloc(sb->buffer, capacity);
        if (resized == NULL_POINTER)
        {
            DBG_IP_TOOLS printf("%s", "Memory allocation failed \n");
            free_string_buffer(sb);
            return;
        }
        sb->buffer = resized;
        sb->capacity = capacity;
    }

    // append at current length
    if (clib__string_copy_n(sb->buffer + sb->length, sb->capacity - sb->length, str, str_len) == FALSE)
    {
        free_string_buffer(sb);
        return;
    }
    sb->length = new_length;
}

/**
 * @brief returns the current buffer contents
 *
 * @param const StringBuffer* sb -> buffer to read
 *
 * @attention the pointer can change on the next append
 *
 * @return const char* -> text owned by the buffer
 */
const char *get_string_from_buffer(const StringBuffer *sb)
{
    return sb->buffer;
}

/**
 * @brief releases the text owned by the buffer
 *
 * @param StringBuffer* sb -> buffer to release
 *
 * @attention initialize the buffer again before reuse
 *
 * @return void
 */
void free_string_buffer(StringBuffer *sb)
{
    free(sb->buffer);
    sb->buffer = NULL_POINTER;
    sb->length = 0;
    sb->capacity = 0;
}

/**
 * @brief allocates an empty string buffer
 *
 * @param StringBuffer* sb -> buffer to initialize
 *
 * @attention a null buffer indicates allocation failure
 *
 * @return void
 */
void init_string_buffer(StringBuffer *sb)
{
    // set capacity and length
    sb->capacity = INITIAL_CAPACITY;
    sb->length = 0;

    // allocate the buffer
    sb->buffer = (char *)malloc(sb->capacity);
    if (sb->buffer == NULL_POINTER)
    {
        // handle memory allocation failure
        DBG_IP_TOOLS log_info("country dump allocation failed");
        sb->capacity = 0;
        return;
    }
    sb->buffer[0] = '\0'; // empty string to start with
}

/**
 * @brief reads the two letter country code directly from the country database
 *
 * @param char* address -> borrowed IP address
 * @param char* code -> caller buffer for two letters and a terminator
 *
 * @return boole -> TRUE for a known country, FALSE when the code is unavailable
 */
boole ip_tools__load_country_code(char *address, char *code)
{
#ifdef DEBUG_ASSIGN_RANDOM_COUNTRY_CODE
    int64 index = 0;
    int64 code_count = sizeof(g_debug_iso_codes) / sizeof(g_debug_iso_codes[0]);
#else
    MMDB_s database = { 0 };
    MMDB_lookup_result_s match = { 0 };
    MMDB_entry_data_s field = { 0 };
    int32 address_error = 0;
    int32 database_error = 0;
    boole found = FALSE;
#endif

    // default to unknown
    if (code == NULL_POINTER)
    {
        return FALSE;
    }
    clib__null_memory(code, 3);
    if (address == NULL_POINTER || address[0] == 0)
    {
        return FALSE;
    }

#ifdef DEBUG_ASSIGN_RANDOM_COUNTRY_CODE
    // advance the shared index
    pthread_mutex_lock(&g_debug_iso_mutex);
    index = g_debug_iso_index;
    g_debug_iso_index = (index + 1) % code_count;
    pthread_mutex_unlock(&g_debug_iso_mutex);

    // copy the test code
    clib__memcpy(code, g_debug_iso_codes[index], sizeof(g_debug_iso_codes[index]));
    return TRUE;
#else
    // open the database
    if (MMDB_open("dbip-country-lite-2025-06.mmdb", MMDB_MODE_MMAP, &database) != MMDB_SUCCESS)
    {
        DBG_IP_TOOLS log_info("country database unavailable");
        return FALSE;
    }

    // copy the mapped field
    match = MMDB_lookup_string(&database, address, &address_error, &database_error);
    if (!address_error && database_error == MMDB_SUCCESS && match.found_entry && MMDB_get_value(&match.entry, &field, "country", "iso_code", (char *)NULL_POINTER) == MMDB_SUCCESS && field.has_data && field.type == MMDB_DATA_TYPE_UTF8_STRING && field.data_size == 2 && field.utf8_string != NULL_POINTER)
    {
        clib__memcpy(code, field.utf8_string, 2);
        found = TRUE;
    }

    // release mapped data
    MMDB_close(&database);
    return found;
#endif
}

/**
 * @brief adds one IPv4 address, skipping duplicates, loopback and unusable addresses
 *
 * @param struct sockaddr* address -> address supplied by the operating system
 * @param char[][IPV4_ADDRESS_STRING_LENGTH] addresses -> output list
 * @param uint64 count -> entries already written
 * @param uint64 capacity -> number of entries that fit in the list
 *
 * @return uint64 -> updated number of entries
 */
static uint64 _ip_tools_internal__add_local_ipv4(struct sockaddr *address, char addresses[][IPV4_ADDRESS_STRING_LENGTH], uint64 count, uint64 capacity)
{
    uint8 *bytes = NULL_POINTER;
    char text[IPV4_ADDRESS_STRING_LENGTH] = { 0 };
    uint64 index = 0;

    // check address and capacity
    if (address == NULL_POINTER || address->sa_family != AF_INET || count >= capacity)
    {
        return count;
    }

    // skip unusable addresses
    bytes = (uint8 *)&((struct sockaddr_in *)address)->sin_addr;
    if (bytes[0] == 0 || bytes[0] == 127 || bytes[0] >= 224 || (bytes[0] == 169 && bytes[1] == 254))
    {
        return count;
    }

    // skip a duplicate address
    clib__string_format(text, sizeof(text), "%u.%u.%u.%u", (uint32)bytes[0], (uint32)bytes[1], (uint32)bytes[2], (uint32)bytes[3]);
    for (index = 0; index < count; index++)
    {
        if (clib__strcmp(addresses[index], text) == 0)
        {
            return count;
        }
    }

    // add the address
    clib__string_copy(addresses[count], sizeof(addresses[count]), text);
    return count + 1;
}
