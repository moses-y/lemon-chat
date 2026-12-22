// this file declares the SHA1 state and hashing functions

// field names follow FIPS PUB 180-1

#ifndef _SHA1_H_
#define _SHA1_H_

#define SHA1HashSize 20

enum
{
    shaSuccess = 0,
    shaNull,
    shaInputTooLong,
    shaStateError // input after digest finalization
};

#define LEMON_INTEGER_TYPES_ONLY
#include "../../main/definitions.h"
#undef LEMON_INTEGER_TYPES_ONLY
#include <stdint.h>

typedef struct SHA1Context
{
    uint32 Intermediate_Hash[SHA1HashSize / 4];

    // two 32 bit words store the total length in bits
    uint32 Length_Low;
    uint32 Length_High;

    int64 Message_Block_Index;
    uint8 Message_Block[64];

    int64 Computed; // digest already finalized
    int64 Corrupted; // previous error code
} SHA1Context;

int64 SHA1Reset(SHA1Context *);
int64 SHA1Input(SHA1Context *, const uint8 *, uint64);
int64 SHA1Result(SHA1Context *, uint8 Message_Digest[SHA1HashSize]);

#endif
