// this file erases sensitive memory before release

#include "platform/memory.h"

/**
 * @brief clears an owned buffer through volatile stores so release time wiping survives optimization
 *
 * @param void* buffer -> writable allocation or stack buffer. NULL_POINTER is accepted
 * @param uint64 capacity -> full known byte capacity, never an inferred string length
 *
 * @return void
 */
void desktop_memory__erase(void *buffer, uint64 capacity)
{
    volatile ubyte *bytes = NULL_POINTER;
    uint64 index = 0;

    bytes = buffer;

    // set bytes to zero
    if (bytes)
    {
        for (index = 0; index < capacity; index++)
        {
            bytes[index] = 0;
        }
    }
}
