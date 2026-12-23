#ifndef __TIMER_H__
#define __TIMER_H__

// Includes:
    #include <stdint.h>
    #include <stdbool.h>

// Macros:

    #define TIMER_INTERVAL_MSEC 1

// Functions:

    // wrap-around safe comparisons of absolute times; valid while a and b are less than ~24.8 days apart
    static inline bool Timer_IsBefore(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
    static inline uint32_t Timer_Max(uint32_t a, uint32_t b) { return Timer_IsBefore(a, b) ? b : a; }
    static inline uint32_t Timer_Min(uint32_t a, uint32_t b) { return Timer_IsBefore(a, b) ? a : b; }

#ifndef __ZEPHYR__
    void Timer_Init(void);
    uint32_t Timer_GetCurrentTimeMicros(void);
    void Timer_SetCurrentTimeMicros(uint32_t *time);

    // how many times Timer_GetCurrentTime has wrapped around since boot
    uint32_t Timer_GetWrapCount(void);
#endif
    // returns the current system uptime in milliseconds
    uint32_t Timer_GetCurrentTime(void);
    uint32_t Timer_GetElapsedTime(uint32_t *time);
    uint32_t Timer_GetElapsedTimeMicros(uint32_t *time);
    uint32_t Timer_GetElapsedTimeAndSetCurrent(uint32_t *time);
#ifndef __ZEPHYR__
    uint32_t Timer_GetElapsedTimeAndSetCurrentMicros(uint32_t *time);
    void Timer_Delay(uint32_t length);
#endif

    // testing aid: shifts Timer_GetCurrentTime so that it wraps around in msBeforeWrap
    void Timer_WarpToWrapAround(uint32_t msBeforeWrap);

#endif
