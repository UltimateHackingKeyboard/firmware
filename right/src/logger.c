#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "logger.h"
#include "config_manager.h"
#include "device.h"
#include "macros/status_buffer.h"
#include "macro_events.h"
#include "debug.h"
#include "usb_log_buffer.h"
#include "timer.h"
#include "utils.h"


#ifdef __ZEPHYR__
    #include "shell/shell_uhk.h"
    #include "nus_client.h"
    #include "nus_server.h"
    #include "messenger.h"
    #include "zephyr/device.h"
    #include <zephyr/kernel.h>
    #include <zephyr/drivers/gpio.h>
    #include <zephyr/arch/arch_interface.h>
    #include <zephyr/logging/log_ctrl.h>
    #include <zephyr/shell/shell.h>
    #include <zephyr/shell/shell_uart.h>
    #include "logger_priority.h"
    #if DEVICE_IS_KEYBOARD
        #include "keyboard/uart_bridge.h"
        #ifdef DEVICE_HAS_OLED
            #include "keyboard/oled/widgets/console_widget.h"
        #endif
    #endif
#endif

#define GREEN "\033[1m\033[32m"
#define YELLOW "\033[1m\033[33m"
#define RED "\033[1m\033[31m"
#define UNCOLOR "\033[0m"

#define MAX_LOG_LENGTH 128

#define EXPAND_STRING(BUFFER)  \
char BUFFER[MAX_LOG_LENGTH]; \
{ \
    va_list myargs; \
    va_start(myargs, fmt); \
    vsnprintf(BUFFER, MAX_LOG_LENGTH, fmt, myargs); \
    BUFFER[MAX_LOG_LENGTH-1] = '\0'; \
}

#ifdef __ZEPHYR__
// With the logging thread at high priority, thread-context producers wait for the deferred
// log buffer to drain instead of overflowing it (the buffer overwrites its oldest messages).
// ISR-context producers cannot wait and may still drop. Bounded, so a stalled log thread
// can't hang callers. Must not run inside a REENTRANCY_GUARD - it drops concurrent logs.
#define LOG_BACKPRESSURE_MAX_BUFFERED 8
#define LOG_BACKPRESSURE_MAX_WAIT_MS 50

static void uartLogBackpressure(void) {
    if ((Logger_PriorityHigh || Logger_PaceUart) && !k_is_in_isr()) {
        for (uint8_t i = 0; i < LOG_BACKPRESSURE_MAX_WAIT_MS && log_buffered_cnt() > LOG_BACKPRESSURE_MAX_BUFFERED; i++) {
            log_thread_trigger();
            k_msleep(1);
        }
    }
}
#endif

void Uart_LogConstant(const char* buffer) {
#ifdef __ZEPHYR__
    printk("%s", buffer);
#endif
}

void Uart_Log(const char *fmt, ...) {
#ifdef __ZEPHYR__
    EXPAND_STRING(buffer);

    uartLogBackpressure();
    Uart_LogConstant(buffer);
#endif
}

void Log(const char *fmt, ...) {
    EXPAND_STRING(buffer);

    LogConstantTo(DEVICE_ID, LogTarget_Uart, buffer);
}

// Hooks injected into the patched c2usb (usb/df/mac_diag.hpp). The log targets
// the error buffer too, so USB anomalies survive reboot in noinit memory.
void c2usb_log(const char *fmt, ...) {
    REENTRANCY_GUARD_BEGIN;
    EXPAND_STRING(buffer);

    LogConstantTo(DEVICE_ID, LogTarget_Uart | LogTarget_ErrorBuffer, buffer);

    REENTRANCY_GUARD_END;
}

#ifndef __ZEPHYR__
// on Zephyr the c2usb port provides its own k_uptime-based time source
uint32_t c2usb_diag_time_ms(void) {
    return Timer_GetCurrentTime();
}
#endif

// Weak fallback so the firmware also links against a plain upstream c2usb
// checkout (without the diagnostics patch); the patched c2usb's strong
// definition overrides this.
__attribute__((weak)) void c2usb_diag_dump(void) {
    c2usb_log("c2usb diag not available (unpatched c2usb build)\n");
}

void LogErr(const char *fmt, ...) {
    EXPAND_STRING(buffer);

    LogConstantTo(DEVICE_ID, LogTarget_Uart, RED "ERR: " UNCOLOR);
    LogConstantTo(DEVICE_ID, LogTarget_Uart, buffer);
}

void LogWrn(const char *fmt, ...) {
    EXPAND_STRING(buffer);

    LogConstantTo(DEVICE_ID, LogTarget_Uart, YELLOW "WRN: " UNCOLOR);
    LogConstantTo(DEVICE_ID, LogTarget_Uart, buffer);
}

void LogInf(const char *fmt, ...) {
    EXPAND_STRING(buffer);

    LogConstantTo(DEVICE_ID, LogTarget_Uart, "INF: ");
    LogConstantTo(DEVICE_ID, LogTarget_Uart, buffer);
}

void LogU(const char *fmt, ...) {
    EXPAND_STRING(buffer);

    LogConstantTo(DEVICE_ID, LogTarget_Uart, buffer);
}

void LogUO(const char *fmt, ...) {
    EXPAND_STRING(buffer);

    LogConstantTo(DEVICE_ID, LogTarget_Uart | LogTarget_Oled, buffer);
}

void LogUS(const char *fmt, ...) {
    EXPAND_STRING(buffer);

    LogConstantTo(DEVICE_ID, LogTarget_Uart | LogTarget_ErrorBuffer, buffer);
}

void LogS(const char *fmt, ...) {
    EXPAND_STRING(buffer);

    LogConstantTo(DEVICE_ID, LogTarget_ErrorBuffer, buffer);
}

void LogO(const char *fmt, ...) {
    EXPAND_STRING(buffer);

    LogConstantTo(DEVICE_ID, LogTarget_Oled, buffer);
}

void LogUOS(const char *fmt, ...) {
    EXPAND_STRING(buffer);

    LogConstantTo(DEVICE_ID, LogTarget_Uart | LogTarget_Oled | LogTarget_ErrorBuffer, buffer);
    MacroEvent_OnError();
}

void LogUSDO(const char *fmt, ...) {
    EXPAND_STRING(buffer);

    uint32_t logMask;

    if (DEBUG_MODE) {
        logMask = LogTarget_Uart | LogTarget_Oled | LogTarget_ErrorBuffer;
    } else {
        logMask = LogTarget_Uart | LogTarget_ErrorBuffer;
    }

    LogConstantTo(DEVICE_ID, logMask, buffer);
    MacroEvent_OnError();
}

void LogConstantTo(device_id_t deviceId, log_target_t logMask, const char* buffer) {
#ifdef __ZEPHYR__
    if ((logMask & LogTarget_Uart) && DEBUG_LOG_UART && (DEVICE_IS_UHK60 || DEVICE_ID == deviceId)) {
        uartLogBackpressure();
    }
#endif
    REENTRANCY_GUARD_BEGIN;
    if (DEVICE_IS_UHK60 || DEVICE_ID == deviceId) {
#if DEVICE_HAS_OLED
        if (logMask & LogTarget_Oled) {
            Oled_LogConstant(buffer);
        }
#endif
#ifdef __ZEPHYR__
        if ((logMask & LogTarget_Uart) && DEBUG_LOG_UART) {
            Uart_LogConstant(buffer);
        }
#else
        if (logMask & LogTarget_Uart) {
            UsbLogBuffer_Print((uint8_t*)buffer, strlen(buffer));
        }
#endif
        if (logMask & LogTarget_ErrorBuffer) {
            Macros_PrintConstant(buffer);
        }
    } else {
#ifdef __ZEPHYR__
        if (k_is_in_isr()) {
            printk("Cannot send log from ISR:\n    %s\n", buffer);
        } else {
            Messenger_Send2(deviceId, MessageId_Log, logMask, buffer, strlen(buffer)+1);
        }
#endif
    }
    REENTRANCY_GUARD_END;
}

void LogTo(device_id_t deviceId, log_target_t logMask, const char *fmt, ...) {
    EXPAND_STRING(buffer);

    LogConstantTo(deviceId, logMask, buffer);
}

#ifdef __ZEPHYR__

static void setLevel(const char* sourceName, uint32_t level) {
    int sourceId = log_source_id_get(sourceName);
    if (sourceId >= 0) {
        log_filter_set(NULL, 0, sourceId, level);
    }
}

void InitLogLevels() {
    Shell_WaitUntilInitialized();

    setLevel("hogp", LOG_LEVEL_INF);
    setLevel("udc", LOG_LEVEL_WRN);
    setLevel("udc_nrf", LOG_LEVEL_WRN);
    setLevel("c2usb", LOG_LEVEL_WRN);
    setLevel("Battery", LOG_LEVEL_WRN);
}

#endif
