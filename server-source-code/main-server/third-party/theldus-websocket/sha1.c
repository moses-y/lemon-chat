// this file computes the SHA1 digest for the WebSocket handshake

#include "sha1.h"

// implements SHA-1 from FIPS PUB 180-1, published April 17, 1995
// the handshake uses the 20 byte digest

// static function declarations
static uint32 _sha1_internal__rotate_left(uint32 bits, uint32 word);

void SHA1PadMessage(SHA1Context *);
void SHA1ProcessMessageBlock(SHA1Context *);

/**
 * @brief initializes the context for a new SHA-1 digest
 *
 * @param SHA1Context* context -> SHA-1 context being updated
 *
 * @return int64 -> shaSuccess on success, or shaNull for a missing context
 */
int64 SHA1Reset(SHA1Context *context)
{
    if (!context)
    {
        return shaNull;
    }

    context->Length_Low = 0;
    context->Length_High = 0;
    context->Message_Block_Index = 0;

    // initialize the digest words
    context->Intermediate_Hash[0] = 0x67452301;
    context->Intermediate_Hash[1] = 0xEFCDAB89;
    context->Intermediate_Hash[2] = 0x98BADCFE;
    context->Intermediate_Hash[3] = 0x10325476;
    context->Intermediate_Hash[4] = 0xC3D2E1F0;

    context->Computed = 0;
    context->Corrupted = 0;

    return shaSuccess;
}

/**
 * @brief writes the completed SHA-1 digest to the output buffer
 *
 * @param SHA1Context* context -> SHA-1 context being updated
 * @param uint8* Message_Digest -> buffer for the 20 digest bytes
 *
 * @return int64 -> shaSuccess on success, or a SHA-1 error code
 */
int64 SHA1Result(SHA1Context *context, uint8 Message_Digest[SHA1HashSize])
{
    int64 i = 0;

    if (!context || !Message_Digest)
    {
        return shaNull;
    }

    if (context->Corrupted)
    {
        return context->Corrupted;
    }

    if (!context->Computed)
    {
        SHA1PadMessage(context);
        for (i = 0; i < 64; ++i)
        {
            // clear buffered message bytes
            context->Message_Block[i] = 0;
        }
        context->Length_Low = 0; // reset message length
        context->Length_High = 0;
        context->Computed = 1;
    }

    for (i = 0; i < SHA1HashSize; ++i)
    {
        Message_Digest[i] = context->Intermediate_Hash[i >> 2] >> 8 * (3 - (i & 0x03));
    }

    return shaSuccess;
}

/**
 * @brief adds bytes to the current SHA-1 digest
 *
 * @param SHA1Context* context -> SHA-1 context being updated
 * @param const uint8* message_array -> bytes to add to the digest
 * @param uint64 length -> number of input bytes
 *
 * @return int64 -> shaSuccess on success, or a SHA-1 error code
 */
int64 SHA1Input(SHA1Context *context, const uint8 *message_array, uint64 length)
{
    if (!length)
    {
        return shaSuccess;
    }

    if (!context || !message_array)
    {
        return shaNull;
    }

    if (length > SIZE_MAX)
    {
        return shaInputTooLong;
    }
    if (context->Computed)
    {
        context->Corrupted = shaStateError;

        return shaStateError;
    }

    if (context->Corrupted)
    {
        return context->Corrupted;
    }
    while (length-- && !context->Corrupted)
    {
        context->Message_Block[context->Message_Block_Index++] = (*message_array & 0xFF);

        context->Length_Low += 8;
        if (context->Length_Low == 0)
        {
            context->Length_High++;
            if (context->Length_High == 0)
            {
                // reject input length overflow
                context->Corrupted = 1;
            }
        }

        if (context->Message_Block_Index == 64)
        {
            SHA1ProcessMessageBlock(context);
        }

        message_array++;
    }

    return shaSuccess;
}

/**
 * @brief updates the digest using the current 64 byte message block
 *
 * @param SHA1Context* context -> SHA-1 context being updated
 *
 * @return void
 */
void SHA1ProcessMessageBlock(SHA1Context *context)
{
    const uint32 K[] = { 0x5A827999, 0x6ED9EBA1, 0x8F1BBCDC, 0xCA62C1D6 };
    int64 t = 0;
    uint32 temp = 0; // temporary round result
    uint32 W[80] = { 0 }; // message schedule words
    uint32 A = 0;
    uint32 B = 0;
    uint32 C = 0;
    uint32 D = 0;
    uint32 E = 0; // working hash words

    // decode network order words
    for (t = 0; t < 16; t++)
    {
        W[t] = (uint32)context->Message_Block[t * 4] << 24;
        W[t] |= (uint32)context->Message_Block[t * 4 + 1] << 16;
        W[t] |= (uint32)context->Message_Block[t * 4 + 2] << 8;
        W[t] |= (uint32)context->Message_Block[t * 4 + 3];
    }

    for (t = 16; t < 80; t++)
    {
        W[t] = _sha1_internal__rotate_left(1, W[t - 3] ^ W[t - 8] ^ W[t - 14] ^ W[t - 16]);
    }

    A = context->Intermediate_Hash[0];
    B = context->Intermediate_Hash[1];
    C = context->Intermediate_Hash[2];
    D = context->Intermediate_Hash[3];
    E = context->Intermediate_Hash[4];

    for (t = 0; t < 20; t++)
    {
        temp = _sha1_internal__rotate_left(5, A) + ((B & C) | ((~B) & D)) + E + W[t] + K[0];
        E = D;
        D = C;
        C = _sha1_internal__rotate_left(30, B);

        B = A;
        A = temp;
    }

    for (t = 20; t < 40; t++)
    {
        temp = _sha1_internal__rotate_left(5, A) + (B ^ C ^ D) + E + W[t] + K[1];
        E = D;
        D = C;
        C = _sha1_internal__rotate_left(30, B);
        B = A;
        A = temp;
    }

    for (t = 40; t < 60; t++)
    {
        temp = _sha1_internal__rotate_left(5, A) + ((B & C) | (B & D) | (C & D)) + E + W[t] + K[2];
        E = D;
        D = C;
        C = _sha1_internal__rotate_left(30, B);
        B = A;
        A = temp;
    }

    for (t = 60; t < 80; t++)
    {
        temp = _sha1_internal__rotate_left(5, A) + (B ^ C ^ D) + E + W[t] + K[3];
        E = D;
        D = C;
        C = _sha1_internal__rotate_left(30, B);
        B = A;
        A = temp;
    }

    // accumulate the block digest
    context->Intermediate_Hash[0] += A;
    context->Intermediate_Hash[1] += B;
    context->Intermediate_Hash[2] += C;
    context->Intermediate_Hash[3] += D;
    context->Intermediate_Hash[4] += E;

    context->Message_Block_Index = 0;
}

/**
 * @brief pads the last block and appends the original bit count
 *
 * @param SHA1Context* context -> SHA-1 context being updated
 *
 * @return void
 */
void SHA1PadMessage(SHA1Context *context)
{
    // reserve eight length bytes
    if (context->Message_Block_Index > 55)
    {
        context->Message_Block[context->Message_Block_Index++] = 0x80;
        while (context->Message_Block_Index < 64)
        {
            context->Message_Block[context->Message_Block_Index++] = 0;
        }

        SHA1ProcessMessageBlock(context);

        while (context->Message_Block_Index < 56)
        {
            context->Message_Block[context->Message_Block_Index++] = 0;
        }
    }
    else
    {
        context->Message_Block[context->Message_Block_Index++] = 0x80;
        while (context->Message_Block_Index < 56)
        {
            context->Message_Block[context->Message_Block_Index++] = 0;
        }
    }

    // append network order bit count
    context->Message_Block[56] = context->Length_High >> 24;
    context->Message_Block[57] = context->Length_High >> 16;
    context->Message_Block[58] = context->Length_High >> 8;
    context->Message_Block[59] = context->Length_High;
    context->Message_Block[60] = context->Length_Low >> 24;
    context->Message_Block[61] = context->Length_Low >> 16;
    context->Message_Block[62] = context->Length_Low >> 8;
    context->Message_Block[63] = context->Length_Low;

    SHA1ProcessMessageBlock(context);
}

/**
 * @brief rotates a digest word to the left
 *
 * @param uint32 bits -> number of positions from 1 through 31
 * @param uint32 word -> digest word to rotate
 *
 * @return uint32 -> rotated word
 */
static uint32 _sha1_internal__rotate_left(uint32 bits, uint32 word)
{
    return (word << bits) | (word >> (32 - bits));
}
