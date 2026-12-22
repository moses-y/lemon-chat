// this file declares local address discovery and country code lookup

#ifndef IP_TOOLS_H
#define IP_TOOLS_H

#include "definitions.h"

uint64 ip_tools__get_local_ipv4_addresses(char addresses[][IPV4_ADDRESS_STRING_LENGTH], uint64 capacity);
boole ip_tools__load_country_code(char *address, char *code);

#endif
