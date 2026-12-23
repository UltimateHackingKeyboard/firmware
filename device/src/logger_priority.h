#ifndef __LOGGER_PRIORITY_H__
#define __LOGGER_PRIORITY_H__

// Includes:

    #include <inttypes.h>
    #include <stdbool.h>
    #include <zephyr/kernel.h>

// Macros:

// Typedefs:

// Variables:

// Functions:

    // True while the logging thread runs at high priority (see Logger_SetPriority).
    extern bool Logger_PriorityHigh;

    // True while a shell command dumps more than the deferred log buffer holds; uart logging then waits for it to drain.
    extern bool Logger_PaceUart;

    void Logger_SetPriority(bool high);

#endif // __MAIN_H__

