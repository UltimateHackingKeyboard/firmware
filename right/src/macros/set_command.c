#include "macros/set_command.h"
#include "attributes.h"
#include "chords.h"
#include "config_parser/parse_config.h"
#include "config_parser/parse_keymap.h"
#include "key_states.h"
#include "layer.h"
#include "ledmap.h"
#include "macros/core.h"
#include "macros/status_buffer.h"
#include "macros/shortcut_parser.h"
#include "macros/vars.h"
#include "macros/commands.h"
#include "module.h"
#include "secondary_role_driver.h"
#include "slot.h"
#include "timer.h"
#include "keymap.h"
#include "key_matrix.h"
#include "usb_report_updater.h"
#include "led_display.h"
#include "postponer.h"
#include "macro_recorder.h"
#include "str_utils.h"
#include "utils.h"
#include "layer_switcher.h"
#include "mouse_controller.h"
#include "mouse_keys.h"
#include "debug.h"
#include "caret_config.h"
#include "config_parser/parse_macro.h"
#include "slave_drivers/is31fl3xxx_driver.h"
#include <stdint.h>
#include "config_manager.h"
#include "led_manager.h"
#include "wormhole.h"

#ifdef __ZEPHYR__
#include "state_sync.h"
#include "bt_conn.h"
#include "bt_manager.h"
#else
#include "init_peripherals.h"
#endif

#if defined(__ZEPHYR__) && DEVICE_IS_KEYBOARD
#include "keyboard/battery_manager.h"
#endif

#if DEVICE_HAS_OLED
#include "keyboard/oled/oled.h"
#endif

typedef enum {
    SetCommandAction_Write,
    SetCommandAction_Read,
} set_command_action_t;

#define DEFINE_INT_LIMITS(LOWER_BOUND, UPPER_BOUND)            \
    bool useLimits = true;                                     \
    int32_t lowerBound = LOWER_BOUND;                          \
    int32_t upperBound = UPPER_BOUND;                          \

#define DEFINE_FLOAT_LIMITS(LOWER_BOUND, UPPER_BOUND)          \
    bool useLimits = true;                                     \
    float lowerBound = LOWER_BOUND;                            \
    float upperBound = UPPER_BOUND;                            \

#define DEFINE_NONE_LIMITS()                                   \
    bool useLimits = false;                                    \
    int32_t lowerBound = 0;                                    \
    int32_t upperBound = 0;                                    \


#define ASSIGN_NO_LIMITS(TPE, RET, RETPARAM, DST, SRC)         \
    if (action == SetCommandAction_Read) {                     \
        return RET(RETPARAM);                                  \
    }                                                          \
    TPE res = SRC;                                             \
    if (Macros_ParserError || Macros_DryRun) {                 \
        return noneVar();                                      \
    }                                                          \
    DST = res;                                                 \


#define ASSIGN_CUSTOM5(TPE, RET, RETPARAM, DST, SRC)     \
    if (action == SetCommandAction_Read) {                     \
        return RET(RETPARAM);                                  \
    }                                                          \
    TPE res = SRC;                                             \
    if (Macros_ParserError || Macros_DryRun) {                 \
        return noneVar();                                      \
    }                                                          \
    if (useLimits) {                                           \
        res = coalesce_ ## TPE(lowerBound, res, upperBound);  \
    }                                                          \
    DST = res;                                                 \

#define ASSIGN_INT_MUL(DST, M)                                 \
    if (action == SetCommandAction_Read) {                     \
        return intVar(DST/(M));                                \
    }                                                          \
    uint32_t res = Macros_ConsumeInt(ctx)*(M);           \
    if (Macros_ParserError || Macros_DryRun) {                 \
        return noneVar();                                      \
    }                                                          \
    if (useLimits) {                                           \
        res = coalesce_ ## int32_t(lowerBound, res, upperBound);   \
    }                                                          \
    DST = res;                                                 \

#define ASSIGN_INT2(DST, DST2)                                 \
    if (action == SetCommandAction_Read) {                     \
        return intVar(DST);                                    \
    }                                                          \
    int32_t res = Macros_ConsumeInt(ctx);               \
    if (Macros_ParserError || Macros_DryRun) {                 \
        return noneVar();                                      \
    }                                                          \
    if (useLimits) {                                           \
        res = coalesce_ ## int32_t(lowerBound, res, upperBound);   \
    }                                                          \
    DST = res;                                                 \
    DST2 = res;                                                \

#define ASSIGN_CUSTOM(TPE, RET, DST, SRC) ASSIGN_CUSTOM5(TPE, RET, DST, DST, SRC)
#define ASSIGN_ENUM(DST, SRC) ASSIGN_NO_LIMITS(uint8_t, intVar, DST, DST, SRC)
#define ASSIGN_FLOAT(DST) ASSIGN_CUSTOM(float, floatVar, DST, Macros_ConsumeFloat(ctx))
#define ASSIGN_BOOL(DST) ASSIGN_NO_LIMITS(bool, boolVar, DST, DST, Macros_ConsumeBool(ctx))
#define ASSIGN_INT(DST) ASSIGN_CUSTOM(int32_t, intVar, DST, Macros_ConsumeInt(ctx))

static macro_variable_t noneVar()
{
    return (macro_variable_t) { .asInt = 1, .type = MacroVariableType_None };
}

static macro_variable_t intVar(int32_t value)
{
    return (macro_variable_t) { .asInt = value, .type = MacroVariableType_Int };
}

static macro_variable_t floatVar(float value)
{
    return (macro_variable_t) { .asFloat = value, .type = MacroVariableType_Float };
}

static macro_variable_t boolVar(bool value)
{
    // sanitize the bool and prevent compiler from optimizing it away
    uint8_t raw;
    __builtin_memcpy(&raw, &value, 1);
    return (macro_variable_t) { .asBool = raw != 0, .type = MacroVariableType_Bool };
}

static int32_t coalesce_int32_t(int32_t lowerBound, int32_t val, int32_t upperBound) {
    if (val < lowerBound) {
        return lowerBound;
    } else if (val > upperBound) {
        return upperBound;
    } else {
        return val;
    }
}

static float coalesce_float(float lowerBound, float val, float upperBound) {
    if (val < lowerBound) {
        return lowerBound;
    } else if (val > upperBound) {
        return upperBound;
    } else {
        return val;
    }
}

static macro_variable_t moduleNavigationMode(parser_context_t* ctx, set_command_action_t action, module_configuration_t* module)
{
    CTX_COPY(layerCtx, *ctx);
    layer_id_t layerId = Macros_ConsumeLayerId(ctx);

    if (action == SetCommandAction_Read) {
        return intVar(module->navigationModes[layerId]);
    }

    navigation_mode_t modeId = ConsumeNavigationModeId(ctx);

    if (IS_MODIFIER_LAYER(layerId)) {
        Macros_ReportErrorPos(&layerCtx, "Navigation mode cannot be changed for modifier layers!");
        return noneVar();
    }

    if (Macros_ParserError) {
        return noneVar();
    }
    if (Macros_DryRun) {
        return noneVar();
    }

    module->navigationModes[layerId] = modeId;
    return noneVar();
}

static macro_variable_t moduleSpeed(parser_context_t* ctx, set_command_action_t action, module_configuration_t* module, uint8_t moduleId)
{
    if (ConsumeToken(ctx, "baseSpeed")) {
        DEFINE_FLOAT_LIMITS(0.0f, 1000.0f);
        ASSIGN_FLOAT(module->baseSpeed);
    }
    else if (ConsumeToken(ctx, "speed")) {
        DEFINE_FLOAT_LIMITS(0.0f, 1000.0f);
        ASSIGN_FLOAT(module->speed);
    }
    else if (ConsumeToken(ctx, "xceleration")) {
        DEFINE_FLOAT_LIMITS(0.0f, 1000.0f);
        ASSIGN_FLOAT(module->xceleration);
    }
    else if (ConsumeToken(ctx, "caretSpeedDivisor")) {
        DEFINE_FLOAT_LIMITS(1.0f, 1000.0f);
        ASSIGN_FLOAT(module->caretSpeedDivisor);
    }
    else if (ConsumeToken(ctx, "scrollSpeedDivisor")) {
        DEFINE_FLOAT_LIMITS(1.0f, 1000.0f);
        ASSIGN_FLOAT(module->scrollSpeedDivisor);
    }
    else if (ConsumeToken(ctx, "pinchZoomDivisor") && moduleId == ModuleId_TouchpadRight) {
        DEFINE_FLOAT_LIMITS(1.0f, 1000.0f);
        ASSIGN_FLOAT(module->pinchZoomSpeedDivisor);
    }
    else if (ConsumeToken(ctx, "pinchZoomMode") && moduleId == ModuleId_TouchpadRight) {
        DEFINE_NONE_LIMITS();
        ASSIGN_CUSTOM(int32_t, intVar, Cfg.TouchpadPinchZoomMode, ConsumeNavigationModeId(ctx));
    }
    else if (ConsumeToken(ctx, "axisLockSkew")) {
        DEFINE_FLOAT_LIMITS(0.0f, 1000.0f);
        ASSIGN_FLOAT(module->axisLockSkew);
    }
    else if (ConsumeToken(ctx, "axisLockFirstTickSkew")) {
        DEFINE_FLOAT_LIMITS(0.0f, 1000.0f);
        ASSIGN_FLOAT(module->axisLockFirstTickSkew);
    }
    else if (ConsumeToken(ctx, "cursorAxisLock")) {
        ASSIGN_BOOL(module->cursorAxisLock);
    }
    else if (ConsumeToken(ctx, "scrollAxisLock")) {
        ASSIGN_BOOL(module->scrollAxisLock);
    }
    else if (ConsumeToken(ctx, "caretAxisLock")) {
        ASSIGN_BOOL(module->caretAxisLock);
    }
    else if (ConsumeToken(ctx, "swapAxes")) {
        ASSIGN_BOOL(module->swapAxes);
    }
    else if (ConsumeToken(ctx, "angle")) {
        DEFINE_FLOAT_LIMITS(-180.0f, 180.0f);
        ASSIGN_FLOAT(module->angle);
    }
    else if (ConsumeToken(ctx, "invertScrollDirection")) {
        Macros_ReportWarn("Command deprecated. Please, replace invertScrollDirection by invertScrollDirectionY.", ConsumedToken(ctx), ConsumedToken(ctx));
        ASSIGN_BOOL(module->invertScrollDirectionY);
    }
    else if (ConsumeToken(ctx, "invertScrollDirectionY")) {
        ASSIGN_BOOL(module->invertScrollDirectionY);
    }
    else if (ConsumeToken(ctx, "invertScrollDirectionX")) {
        ASSIGN_BOOL(module->invertScrollDirectionX);
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }
    return noneVar();
}

static macro_variable_t module(parser_context_t* ctx, set_command_action_t action)
{
    module_id_t moduleId = ConsumeModuleId(ctx);
    module_configuration_t* module = GetModuleConfiguration(moduleId);

    ConsumeUntilDot(ctx);

    if (Macros_ParserError) {
        return noneVar();
    }

    if (ConsumeToken(ctx, "navigationMode")) {
        ConsumeUntilDot(ctx);
        return moduleNavigationMode(ctx, action, module);
    }
    else if (ConsumeToken(ctx, "holdContinuationTimeout") && moduleId == ModuleId_TouchpadRight) {
        DEFINE_INT_LIMITS(0, 65535);
        ASSIGN_INT(Cfg.HoldContinuationTimeout);
    }
    else if (ConsumeToken(ctx, "dragStyle") && moduleId == ModuleId_TouchpadRight) {
        DEFINE_NONE_LIMITS();
        ASSIGN_CUSTOM(int32_t, intVar, Cfg.TouchpadDragStyle, ConsumeTouchpadDragStyle(ctx));
    }
    else if (ConsumeToken(ctx, "doubleTapAndHold") && moduleId == ModuleId_TouchpadRight) {
        ConsumeUntilDot(ctx);
        if (ConsumeToken(ctx, "timeout")) {
            DEFINE_INT_LIMITS(0, 65535);
            ASSIGN_INT(Cfg.TouchpadDoubleTapAndHoldTimeout);
        }
        else {
            Macros_ReportErrorTok(ctx, "Parameter not recognized:");
        }
    }
    else {
        return moduleSpeed(ctx, action, module, moduleId);
    }
    return noneVar();
}

static macro_variable_t secondaryRoleAdvanced(parser_context_t* ctx, set_command_action_t action)
{
    if (ConsumeToken(ctx, "timeout")) {
        DEFINE_INT_LIMITS(0, 65535);
        ASSIGN_INT(Cfg.SecondaryRoles_AdvancedStrategyTimeout);
    }
    else if (ConsumeToken(ctx, "timeoutAction")) {
        DEFINE_NONE_LIMITS();
        ASSIGN_CUSTOM(int32_t, intVar, Cfg.SecondaryRoles_AdvancedStrategyTimeoutAction, ConsumeSecondaryRoleTimeoutAction(ctx));
    }
    else if (ConsumeToken(ctx, "timeoutType")) {
        DEFINE_NONE_LIMITS();
        ASSIGN_CUSTOM(int32_t, intVar, Cfg.SecondaryRoles_AdvancedStrategyTimeoutType, ConsumeSecondaryRoleTimeoutType(ctx));
    }
    else if (ConsumeToken(ctx, "safetyMargin")) {
        DEFINE_INT_LIMITS(-32768, 32767);
        ASSIGN_INT(Cfg.SecondaryRoles_AdvancedStrategySafetyMargin);
    }
    else if (ConsumeToken(ctx, "triggerByRelease")) {
        DEFINE_NONE_LIMITS();
        ASSIGN_CUSTOM(int32_t, intVar, Cfg.SecondaryRoles_AdvancedStrategyTriggeringEvent, ConsumeSecondaryRoleTriggerByRelease(ctx, Cfg.SecondaryRoles_AdvancedStrategyTriggeringEvent));
    }
    else if (ConsumeToken(ctx, "triggerByPress")) {
        DEFINE_NONE_LIMITS();
        ASSIGN_CUSTOM(int32_t, intVar, Cfg.SecondaryRoles_AdvancedStrategyTriggeringEvent, ConsumeSecondaryRoleTriggerByPress(ctx, Cfg.SecondaryRoles_AdvancedStrategyTriggeringEvent));
    }
    else if (ConsumeToken(ctx, "triggeringEvent")) {
        DEFINE_NONE_LIMITS();
        ASSIGN_CUSTOM(int32_t, intVar, Cfg.SecondaryRoles_AdvancedStrategyTriggeringEvent, ConsumeSecondaryRoleTriggeringEvent(ctx));
    }
    else if (ConsumeToken(ctx, "triggerByMouse")) {
        ASSIGN_BOOL(Cfg.SecondaryRoles_AdvancedStrategyTriggerByMouse);
    }
    else if (ConsumeToken(ctx, "doubletapToPrimary")) {
        ASSIGN_BOOL(Cfg.SecondaryRoles_AdvancedStrategyDoubletapToPrimary);
    }
    else if (ConsumeToken(ctx, "doubletapTime")) {
        Macros_ReportErrorPos(ctx, "Configuration variable has been merged with general doubletapTimeout, please use that variable instead");
        uint16_t dummy = Cfg.DoubletapTimeout;
        DEFINE_INT_LIMITS(0, 65535);
        ASSIGN_INT(dummy);
    }
    else if (ConsumeToken(ctx, "minimumHoldTime")) {
        DEFINE_INT_LIMITS(0, 255);
        ASSIGN_INT(Cfg.SecondaryRoles_AdvancedStrategyMinimumHoldTime);
    }
    else if (ConsumeToken(ctx, "acceptTriggersFromSameHalf")) {
        ASSIGN_BOOL(Cfg.SecondaryRoles_AdvancedStrategyAcceptTriggersFromSameHalf);
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }
    return noneVar();
}

static macro_variable_t secondaryRoles(parser_context_t* ctx, set_command_action_t action)
{
    if (ConsumeToken(ctx, "defaultStrategy")) {
        DEFINE_NONE_LIMITS();
        ASSIGN_CUSTOM(int32_t, intVar, Cfg.SecondaryRoles_Strategy, ConsumeSecondaryRoleStrategy(ctx));
    }
    else if (ConsumeToken(ctx, "advanced")) {
        ConsumeUntilDot(ctx);
        return secondaryRoleAdvanced(ctx, action);
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }
    return noneVar();
}

static macro_variable_t bluetooth(parser_context_t* ctx, set_command_action_t action)
{
    if (ConsumeToken(ctx, "enabled")) {
        bool newBtEnabled = Cfg.Bt_Enabled;
        ASSIGN_BOOL(newBtEnabled);
#if DEVICE_IS_UHK80_RIGHT
        Bt_SetEnabled(newBtEnabled);
#endif
    } else if (ConsumeToken(ctx, "peripheralConnectionCount")) {
#ifdef __ZEPHYR__
        DEFINE_INT_LIMITS(1, PERIPHERAL_CONNECTION_COUNT);
#else
        DEFINE_INT_LIMITS(1, 1);
#endif
        ASSIGN_INT(Cfg.Bt_MaxPeripheralConnections);
    } else if (ConsumeToken(ctx, "minAdvertisingDelay")) {
        DEFINE_INT_LIMITS(0, 5000);
        ASSIGN_INT(Cfg.Bt_MinAdvertisingDelay);
    } else if (ConsumeToken(ctx, "alwaysAdvertise")) {
        ASSIGN_BOOL(Cfg.Bt_AlwaysAdvertise);
#ifdef __ZEPHYR__
        BtManager_StartScanningAndAdvertisingAsync(false, "set_command - alwaysAdvertise changed");
#endif
    } else if (ConsumeToken(ctx, "keepConnectionsAlive")) {
        ASSIGN_BOOL(Cfg.Bt_KeepConnectionsAlive);
    } else if (ConsumeToken(ctx, "directedAdvertisingAllowed")) {
        ASSIGN_BOOL(Cfg.Bt_DirectedAdvertisingAllowed);
#ifdef __ZEPHYR__
        BtManager_StartScanningAndAdvertisingAsync(false, "set_command - directedAdvertisingAllowed changed");
#endif
    } else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }
    return noneVar();
}

static macro_variable_t mouseKeys(parser_context_t* ctx, set_command_action_t action)
{
    mouse_kinetic_state_t* state = &Cfg.MouseMoveState;

    if (ConsumeToken(ctx, "move")) {
        state = &Cfg.MouseMoveState;
    } else if (ConsumeToken(ctx, "scroll")) {
        state = &Cfg.MouseScrollState;
    } else {
        Macros_ReportErrorPos(ctx, "Scroll or move expected!");
        return noneVar();
    }

    ConsumeUntilDot(ctx);

    if (ConsumeToken(ctx, "initialSpeed")) {
        DEFINE_INT_LIMITS(0, 255);
        ASSIGN_INT_MUL(state->initialSpeed, 1.0f/state->intMultiplier);
    }
    else if (ConsumeToken(ctx, "baseSpeed")) {
        DEFINE_INT_LIMITS(0, 255);
        ASSIGN_INT_MUL(state->baseSpeed, 1.0f/state->intMultiplier);
    }
    else if (ConsumeToken(ctx, "initialAcceleration")) {
        DEFINE_INT_LIMITS(0, 255);
        ASSIGN_INT_MUL(state->acceleration, 1.0f/state->intMultiplier);
    }
    else if (ConsumeToken(ctx, "deceleratedSpeed")) {
        DEFINE_INT_LIMITS(0, 255);
        ASSIGN_INT_MUL(state->deceleratedSpeed, 1.0f/state->intMultiplier);
    }
    else if (ConsumeToken(ctx, "acceleratedSpeed")) {
        DEFINE_INT_LIMITS(0, 255);
        ASSIGN_INT_MUL(state->acceleratedSpeed, 1.0f/state->intMultiplier);
    }
    else if (ConsumeToken(ctx, "axisSkew")) {
        DEFINE_FLOAT_LIMITS(0.001f, 1000.0f);
        ASSIGN_FLOAT(state->axisSkew);
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }
    return noneVar();
}

static macro_variable_t stickyModifiers(parser_context_t* ctx, set_command_action_t action)
{
    if (ConsumeToken(ctx, "never")) {
        ASSIGN_ENUM(Cfg.StickyModifierStrategy, Stick_Never);
    }
    else if (ConsumeToken(ctx, "smart")) {
        ASSIGN_ENUM(Cfg.StickyModifierStrategy, Stick_Smart);
    }
    else if (ConsumeToken(ctx, "always")) {
        ASSIGN_ENUM(Cfg.StickyModifierStrategy, Stick_Always);
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }
    return noneVar();
}

static macro_variable_t macroEngineScheduler(parser_context_t* ctx, set_command_action_t action)
{
    if (ConsumeToken(ctx, "preemptive")) {
        ASSIGN_ENUM(Cfg.Macros_Scheduler, Scheduler_Preemptive);
    }
    else if (ConsumeToken(ctx, "blocking")) {
        ASSIGN_ENUM(Cfg.Macros_Scheduler, Scheduler_Blocking);
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }
    return noneVar();
}

static macro_variable_t macroEngine(parser_context_t* ctx, set_command_action_t action)
{
    if (ConsumeToken(ctx, "scheduler")) {
        return macroEngineScheduler(ctx, action);
    }
    else if (ConsumeToken(ctx, "batchSize")) {
        DEFINE_INT_LIMITS(0, 255);
        ASSIGN_INT(Cfg.Macros_MaxBatchSize);
    }
    else if (ConsumeToken(ctx, "extendedCommands")) {
        Macros_ConsumeInt(ctx);
        /* this option was removed -> accept the command & do nothing */
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }
    return noneVar();
}

static macro_variable_t backlightStrategy(parser_context_t* ctx, set_command_action_t action)
{
    if (action == SetCommandAction_Read) {
        return intVar(Cfg.BacklightingMode);
    }

    backlighting_mode_t res = 0;

    if (ConsumeToken(ctx, "functional")) {
        res = BacklightingMode_Functional;
    }
    else if (ConsumeToken(ctx, "constantRgb")) {
        res = BacklightingMode_ConstantRGB;
    }
    else if (ConsumeToken(ctx, "off")) {
        res = BacklightingMode_LightNone;
    }
    else if (ConsumeToken(ctx, "perKeyRgb")) {
        if (PerKeyRgbPresent) {
            res = BacklightingMode_PerKeyRgb;
        } else {
            Macros_ReportError("Cannot set perKeyRgb mode when perKeyRgb maps are not available. Please, consult Agent's led section...", ConsumedToken(ctx), ConsumedToken(ctx));
        }
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }

    if (Macros_ParserError) {
        return noneVar();
    }
    if (Macros_DryRun) {
        return noneVar();
    }

    Ledmap_SetLedBacklightingMode(res);
    return noneVar();
}

static macro_variable_t keyRgb(parser_context_t* ctx, set_command_action_t action)
{
    layer_id_t layerId = Macros_ConsumeLayerId(ctx);

    ConsumeUntilDot(ctx);

    uint16_t keyId = Macros_TryConsumeKeyId(ctx);

    if (keyId == 255) {
        Macros_ReportErrorPos(ctx, "Failed to decode keyid!");
        return noneVar();
    }

    if (action == SetCommandAction_Read) {
        Macros_ReportError("Reading RGB values not supported!", ConsumedToken(ctx), ConsumedToken(ctx));
        return noneVar();
    }

    rgb_t rgb;
    rgb.red = Macros_ConsumeInt(ctx);
    rgb.green = Macros_ConsumeInt(ctx);
    rgb.blue = Macros_ConsumeInt(ctx);

    if (Macros_ParserError) {
        return noneVar();
    }
    if (Macros_DryRun) {
        return noneVar();
    }

    uint8_t slotIdx = keyId/64;
    uint8_t inSlotIdx = keyId%64;

    CurrentKeymap[layerId][slotIdx][inSlotIdx].colorOverridden = true;
    CurrentKeymap[layerId][slotIdx][inSlotIdx].color = rgb;

#ifdef __ZEPHYR__
    if (slotIdx != SlotId_RightKeyboardHalf) {
        StateSync_UpdateLayer(layerId, true);
    }
#endif
    EventVector_Set(EventVector_LedMapUpdateNeeded);
    return noneVar();
}


static macro_variable_t constantRgb(parser_context_t* ctx, set_command_action_t action)
{
    if (ConsumeToken(ctx, "rgb")) {
        if (action == SetCommandAction_Read) {
            Macros_ReportError("Reading RGB values not supported!", ConsumedToken(ctx), ConsumedToken(ctx));
            return noneVar();
        }

        rgb_t rgb;
        rgb.red = Macros_ConsumeInt(ctx);
        rgb.green = Macros_ConsumeInt(ctx);
        rgb.blue = Macros_ConsumeInt(ctx);

        if (Macros_DryRun) {
            return noneVar();
        }

        Cfg.LedMap_ConstantRGB = rgb;
        Ledmap_SetLedBacklightingMode(BacklightingMode_ConstantRGB);

        return noneVar();
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
        return noneVar();
    }
}

static macro_variable_t leds(parser_context_t* ctx, set_command_action_t action)
{
    if (ConsumeToken(ctx, "fadeTimeout")) {
        if (action == SetCommandAction_Read) {
            Macros_ReportError("Reading global fade timeout is not supported!", ConsumedToken(ctx), ConsumedToken(ctx));
            return noneVar();
        }

        uint32_t res = Macros_ConsumeInt(ctx)*1000;

        if (Macros_ParserError || Macros_DryRun) {
            return noneVar();
        }

        Cfg.KeyBacklightFadeOutTimeout = res;
        Cfg.KeyBacklightFadeOutBatteryTimeout = res;
        Cfg.DisplayFadeOutTimeout = res;
        Cfg.DisplayFadeOutBatteryTimeout = res;
    } else if (ConsumeToken(ctx, "keyBacklightFadeTimeout")) {
        DEFINE_NONE_LIMITS();
        ASSIGN_INT_MUL(Cfg.KeyBacklightFadeOutTimeout, 1000);
    } else if (ConsumeToken(ctx, "displayFadeTimeout")) {
        DEFINE_NONE_LIMITS();
        ASSIGN_INT_MUL(Cfg.DisplayFadeOutTimeout, 1000);
    } else if (ConsumeToken(ctx, "keyBacklightFadeBatteryTimeout")) {
        DEFINE_NONE_LIMITS();
        ASSIGN_INT_MUL(Cfg.KeyBacklightFadeOutBatteryTimeout, 1000);
    } else if (ConsumeToken(ctx, "displayFadeBatteryTimeout")) {
        DEFINE_NONE_LIMITS();
        ASSIGN_INT_MUL(Cfg.DisplayFadeOutBatteryTimeout, 1000);
    } else if (ConsumeToken(ctx, "brightness")) {
        DEFINE_FLOAT_LIMITS(1.0f/256.0f, 255.0f);
        ASSIGN_FLOAT(Cfg.LedBrightnessMultiplier);
    } else if (ConsumeToken(ctx, "enabled")) {
        ASSIGN_BOOL(Cfg.LedsEnabled);
    } else if (ConsumeToken(ctx, "alwaysOn")) {
        ASSIGN_BOOL(Cfg.LedsAlwaysOn);
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }

    EventVector_Set(EventVector_LedManagerFullUpdateNeeded);
    return noneVar();
}

static macro_variable_t chargeLimit(parser_context_t* ctx, set_command_action_t action) {
    if (action == SetCommandAction_Read) {
        return boolVar(Cfg.BatteryStationaryMode);
    }

    bool res = Cfg.BatteryStationaryMode;
    if (ConsumeToken(ctx, "full")) {
        res = false;
    }
    else if (ConsumeToken(ctx, "optimizeHealth")) {
        res = true;
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }

    if (Macros_ParserError || Macros_DryRun) {
        return noneVar();
    }

    Cfg.BatteryStationaryMode = res;

#if defined(__ZEPHYR__) && DEVICE_IS_KEYBOARD
        StateSync_UpdateProperty(StateSyncPropertyId_BatteryStationaryMode, &Cfg.BatteryStationaryMode);
#endif
    return noneVar();
}

static macro_variable_t battery(parser_context_t* ctx, set_command_action_t action)
{
    if (ConsumeToken(ctx, "chargeLimit")) {
        return chargeLimit(ctx, action);
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }

    return noneVar();
}

static macro_variable_t backlight(parser_context_t* ctx, set_command_action_t action)
{
    if (ConsumeToken(ctx, "strategy")) {
        return backlightStrategy(ctx, action);
    }
    else if (ConsumeToken(ctx, "constantRgb")) {
        ConsumeUntilDot(ctx);
        return constantRgb(ctx, action);
    }
    else if (ConsumeToken(ctx, "keyRgb")) {
        ConsumeUntilDot(ctx);
        return keyRgb(ctx, action);
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }
    return noneVar();
}

static key_action_t parseKeyAction(parser_context_t* ctx)
{
    key_action_t action = { .type = KeyActionType_None };

    if (ConsumeToken(ctx, "macro")) {
        const char* end = TokEnd(ctx->at, ctx->end);
        uint8_t macroIndex = FindMacroIndexByName(ctx->at, end, true);

        action.type = KeyActionType_PlayMacro;
        action.playMacro.macroId = macroIndex;

        ctx->at = end;
        ConsumeWhite(ctx);
    }
    else if (ConsumeToken(ctx, "keystroke")) {
        const char* end = TokEnd(ctx->at, ctx->end);
        MacroShortcutParser_Parse(ctx->at, end, MacroSubAction_Press, NULL, &action);

        ctx->at = end;
        ConsumeWhite(ctx);
    }
    else if (ConsumeToken(ctx, "none")) {
        action.type = KeyActionType_None;
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }

    return action;
}


static macro_variable_t navigationModeAction(parser_context_t* ctx, set_command_action_t action)
{
    navigation_mode_t navigationMode = NavigationMode_Caret;
    bool positive = true;
    caret_axis_t axis = CaretAxis_Horizontal;

    navigationMode = ConsumeNavigationModeId(ctx);

    ConsumeUntilDot(ctx);

    if (action == SetCommandAction_Read) {
        Macros_ReportErrorPos(ctx, "Reading actions is not supported!");
        return noneVar();
    }

    if(navigationMode < NavigationMode_RemappableFirst || navigationMode > NavigationMode_RemappableLast) {
        Macros_ReportError("Invalid or non-remapable navigation mode:", ConsumedToken(ctx), ConsumedToken(ctx));
    }

    if (Macros_ParserError) {
        return noneVar();
    }

    if (ConsumeToken(ctx, "left")) {
        axis = CaretAxis_Horizontal;
        positive = false;
    }
    else if (ConsumeToken(ctx, "up")) {
        axis = CaretAxis_Vertical;
        positive = true;
    }
    else if (ConsumeToken(ctx, "right")) {
        axis = CaretAxis_Horizontal;
        positive = true;
    }
    else if (ConsumeToken(ctx, "down")) {
        axis = CaretAxis_Vertical;
        positive = false;
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
        return noneVar();
    }

    key_action_t keyAction = parseKeyAction(ctx);

    if (Macros_ParserError) {
        return noneVar();
    }
    if (Macros_DryRun) {
        return noneVar();
    }

    SetModuleCaretConfiguration(navigationMode, axis, positive, keyAction);
    return noneVar();
}

static inline key_coordinates_t validateKeyId(uint8_t keyId, const char *at) {
    uint8_t slotIdx = keyId/64;
    uint8_t inSlotIdx = keyId%64;

    if(slotIdx > SLOT_COUNT || inSlotIdx > MAX_KEY_COUNT_PER_MODULE) {
        Macros_ReportErrorNum("Invalid key id:", keyId, at);
    }

    return (key_coordinates_t){.slotId = slotIdx, .inSlotId = inSlotIdx};
}

static macro_variable_t keymapAction(parser_context_t* ctx, set_command_action_t action)
{
    uint8_t layerId = Macros_ConsumeLayerId(ctx);
    CTX_COPY(keyIdPos, *ctx);

    ConsumeUntilDot(ctx);

    uint16_t keyId = Macros_TryConsumeKeyId(ctx);

    if (keyId == 255) {
        Macros_ReportErrorPos(ctx, "Failed to decode keyid!");
        return noneVar();
    }

    if (action == SetCommandAction_Read) {
        Macros_ReportErrorPos(ctx, "Reading actions is not supported!");
        return noneVar();
    }

    key_action_t keyAction = parseKeyAction(ctx);

    key_coordinates_t cords = validateKeyId(keyId, keyIdPos.at);

    if (Macros_ParserError) {
        return noneVar();
    }
    if (Macros_DryRun) {
        return noneVar();
    }

    key_action_t* actionSlot = &CurrentKeymap[layerId][cords.slotId][cords.inSlotId].action;

#ifdef __ZEPHYR__
    StateSync_UpdateLayer(layerId, true);
#endif

    *actionSlot = keyAction;
    return noneVar();
}

static macro_variable_t chordAction(parser_context_t* ctx, set_command_action_t action)
{
    bool hasLayer = TryConsumeDot(ctx);

    uint8_t layerId = hasLayer ? Macros_ConsumeLayerId(ctx) : LayerId_None;

    uint8_t keyCount = 0;
    uint8_t keys[MAX_CHORD_KEYS];
    const char *duplicatePos = NULL;
    do {
        const char *keyPos = ctx->at;
        keys[keyCount] = Macros_TryConsumeKeyId(ctx);

        if (keys[keyCount] == 255) break;

        validateKeyId(keys[keyCount], keyPos);
        if(duplicatePos == NULL) {
            for (int i = 0; i < keyCount; ++i) {
                if (keys[i] == keys[keyCount]) {
                    duplicatePos = keyPos;
                    break;
                }
            }
        }
    } while (++keyCount < MAX_CHORD_KEYS);

    if(duplicatePos != NULL) {
        Macros_ReportError("Cannot have duplicate keys in a chord!", duplicatePos, NULL);
    }

    if (keyCount < 2 || keyCount == MAX_CHORD_KEYS) {
        CTX_COPY(errorPos, *ctx);
        if (keyCount < 2 || Macros_TryConsumeKeyId(ctx) != 255) {
            while (Macros_TryConsumeKeyId(ctx) != 255) {}
            Macros_ReportErrorPos(&errorPos, "Invalid number of keys in chord.  Must be between 2 and 5.");
        }
    }

    if (action == SetCommandAction_Read) {
        Macros_ReportErrorPos(ctx, "Reading actions is not supported!");
        return noneVar();
    }

    key_action_t chordAction = parseKeyAction(ctx);

    if (Macros_ParserError || Macros_DryRun) {
        return noneVar();
    }

    if (!Chords_TryAddChord(layerId, keys, keyCount, &chordAction)) {
        Macros_ReportErrorPos(ctx, "Could not add chords, no more free chord slots.");
    }

    return noneVar();
}

static macro_variable_t modLayerTriggers(parser_context_t* ctx, set_command_action_t action)
{
    uint8_t layerId = Macros_ConsumeLayerId(ctx);
    uint8_t left = 0;
    uint8_t right = 0;

    switch (layerId) {
    case LayerId_Shift:
        left = HID_KEYBOARD_MODIFIER_LEFTSHIFT ;
        right = HID_KEYBOARD_MODIFIER_RIGHTSHIFT ;
        break;
    case LayerId_Ctrl:
        left = HID_KEYBOARD_MODIFIER_LEFTCTRL ;
        right = HID_KEYBOARD_MODIFIER_RIGHTCTRL ;
        break;
    case LayerId_Alt:
        left = HID_KEYBOARD_MODIFIER_LEFTALT ;
        right = HID_KEYBOARD_MODIFIER_RIGHTALT ;
        break;
    case LayerId_Gui:
        left = HID_KEYBOARD_MODIFIER_LEFTGUI ;
        right = HID_KEYBOARD_MODIFIER_RIGHTGUI ;
        break;
    default:
        Macros_ReportError("This layer does not allow modifier triggers:", ConsumedToken(ctx), ConsumedToken(ctx));
        return noneVar();
    }

    if (action == SetCommandAction_Read) {
        return intVar(Cfg.LayerConfig[layerId].modifierLayerMask);
    }

    uint8_t mask = 0;

    if (ConsumeToken(ctx, "left")) {
        mask = left;
    }
    else if (ConsumeToken(ctx, "right")) {
        mask = right;
    }
    else if (ConsumeToken(ctx, "both")) {
        mask = left | right;
    }
    else {
        Macros_ReportErrorTok(ctx, "Specifier not recognized:");
    }

    if (Macros_ParserError) {
        return noneVar();
    }
    if (Macros_DryRun) {
        return noneVar();
    }

    Cfg.LayerConfig[layerId].modifierLayerMask = mask;
    return noneVar();
}

static macro_variable_t uiStyle(parser_context_t* ctx, set_command_action_t action) {
    if (action == SetCommandAction_Read) {
        return intVar(Cfg.UiStyle);
    }

    ui_style_t res = 0;

    if (ConsumeToken(ctx, "classic")) {
        res = UiStyle_Classic;
    }
    else if (ConsumeToken(ctx, "alternative")) {
        res = UiStyle_Alternative;
    }
    else {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }

    if (Macros_ParserError) {
        return noneVar();
    }
    if (Macros_DryRun) {
        return noneVar();
    }

    Cfg.UiStyle = res;

    #if DEVICE_HAS_OLED
    // force full redraw of current screen
    Oled_ForceRender();
    #endif
    return noneVar();
}

static macro_variable_t setMaxVoltage(parser_context_t* ctx, set_command_action_t action) {
#if defined(__ZEPHYR__) && DEVICE_IS_KEYBOARD
    uint32_t voltage = BatteryManager_StandardUse.maxVoltage;
#else
    uint32_t voltage = 4000;
#endif

    DEFINE_INT_LIMITS(0, 65535);
    ASSIGN_INT(voltage);

#if defined(__ZEPHYR__) && DEVICE_IS_KEYBOARD
    BatteryManager_SetMaxCharge(voltage);
#endif
    return noneVar();
}

static macro_variable_t logSinks(parser_context_t* ctx, set_command_action_t action)
{
    if (ConsumeToken(ctx, "usb")) {
        ASSIGN_BOOL(WormCfg->LogUsbSinkEnabled);
    }
    else if (ConsumeToken(ctx, "oled")) {
        ASSIGN_BOOL(WormCfg->LogOledSinkEnabled);
    }
    else if (action == SetCommandAction_Write) {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }
    return noneVar();
}

static macro_variable_t logCommand(parser_context_t* ctx, set_command_action_t action)
{
    if (ConsumeToken(ctx, "sink") || ConsumeToken(ctx, "sinks")) {
        ConsumeUntilDot(ctx);
        return logSinks(ctx, action);
    }
    else if (action == SetCommandAction_Write) {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }
    return noneVar();
}

static macro_variable_t root(parser_context_t* ctx, set_command_action_t action)
{
    if (ConsumeToken(ctx, "module")) {
        ConsumeUntilDot(ctx);
        return module(ctx, action);
    }
    else if (ConsumeToken(ctx, "secondaryRole")) {
        ConsumeUntilDot(ctx);
        return secondaryRoles(ctx, action);
    }
    else if (ConsumeToken(ctx, "bluetooth")) {
        ConsumeUntilDot(ctx);
        return bluetooth(ctx, action);
    }
    else if (ConsumeToken(ctx, "mouseKeys")) {
        ConsumeUntilDot(ctx);
        return mouseKeys(ctx, action);
    }
    else if (ConsumeToken(ctx, "keymapAction")) {
        ConsumeUntilDot(ctx);
        return keymapAction(ctx, action);
    }
    else if (ConsumeToken(ctx, "chord")) {
        return chordAction(ctx, action);
    }
    else if (ConsumeToken(ctx, "navigationModeAction")) {
        ConsumeUntilDot(ctx);
        return navigationModeAction(ctx, action);
    }
    else if (ConsumeToken(ctx, "macroEngine")) {
        ConsumeUntilDot(ctx);
        return macroEngine(ctx, action);
    }
    else if (ConsumeToken(ctx, "backlight")) {
        ConsumeUntilDot(ctx);
        return backlight(ctx, action);
    }
    else if (ConsumeToken(ctx, "battery")) {
        ConsumeUntilDot(ctx);
        return battery(ctx, action);
    }
    else if (ConsumeToken(ctx, "leds")) {
        ConsumeUntilDot(ctx);
        return leds(ctx, action);
    }
    else if (ConsumeToken(ctx, "modifierLayerTriggers")) {
        ConsumeUntilDot(ctx);
        return modLayerTriggers(ctx, action);
    }
    else if (ConsumeToken(ctx, "maxVoltage")) {
        return setMaxVoltage(ctx, action);
    }
    else if (ConsumeToken(ctx, "diagonalSpeedCompensation")) {
        ASSIGN_BOOL(Cfg.DiagonalSpeedCompensation);
    }
    else if (ConsumeToken(ctx, "simulateLowResScrolling")) {
        ASSIGN_BOOL(Cfg.SimulateLowResScrolling);
    }
    else if (ConsumeToken(ctx, "devMode")) {
        ASSIGN_BOOL(Cfg.DevMode);
        WormCfg->devMode = Cfg.DevMode;
    }
    else if (ConsumeToken(ctx, "log")) {
        ConsumeUntilDot(ctx);
        return logCommand(ctx, action);
    }
    else if (ConsumeToken(ctx, "stickyModifiers")) {
        return stickyModifiers(ctx, action);
    }
    else if (ConsumeToken(ctx, "debounceDelay")) {
        DEFINE_INT_LIMITS(0, 255);
        ASSIGN_INT2(Cfg.DebounceTimePress, Cfg.DebounceTimeRelease);
    }
    else if (ConsumeToken(ctx, "keystrokeDelay")) {

        DEFINE_INT_LIMITS(0, 65535);
        ASSIGN_INT(Cfg.KeystrokeDelay);
    }
    else if (
            ConsumeToken(ctx, "doubletapTimeout")  // new name
            || (ConsumeToken(ctx, "doubletapDelay")) // deprecated alias - old name
            ) {
        DEFINE_INT_LIMITS(0, 65535);
        ASSIGN_INT(Cfg.DoubletapTimeout);
    }
    else if ( ConsumeToken(ctx, "holdTimeout")) {
        DEFINE_INT_LIMITS(0, 65535);
        ASSIGN_INT(Cfg.HoldTimeout);
    }
    else if ( ConsumeToken(ctx, "mouseActiveTimeout")) {
        DEFINE_INT_LIMITS(0, 65535);
        ASSIGN_INT(Cfg.MouseActiveTimeout);
    }
    else if (ConsumeToken(ctx, "autoRepeatDelay")) {
        DEFINE_INT_LIMITS(0, 65535);
        ASSIGN_INT(Cfg.AutoRepeatInitialDelay);
    }
    else if (ConsumeToken(ctx, "autoRepeatRate")) {
        DEFINE_INT_LIMITS(0, 65535);
        ASSIGN_INT(Cfg.AutoRepeatDelayRate);
    }
    else if (ConsumeToken(ctx, "oneShotTimeout")) {
        DEFINE_INT_LIMITS(0, 65535);
        ASSIGN_INT(Cfg.Macros_OneShotTimeout);
    }
    else if (ConsumeToken(ctx, "chordingDelay")) {
        DEFINE_INT_LIMITS(0, 255);
        ASSIGN_INT(Cfg.ChordingDelay);
    }
    else if (ConsumeToken(ctx, "chordTimeout")) {
        DEFINE_INT_LIMITS(0, 255);
        ASSIGN_INT(Cfg.Chords_Timeout);    
    }
    else if (ConsumeToken(ctx, "chordPriorIdleTime")) {
        DEFINE_INT_LIMITS(0, 65535);
        ASSIGN_INT(Cfg.Chords_MinimumIdleTime);
    }
    else if (ConsumeToken(ctx, "chordLifetime")) {
        if (ConsumeToken(ctx, "leadingKey")) {
            DEFINE_NONE_LIMITS();
            ASSIGN_CUSTOM(int32_t, intVar, Cfg.Chords_ApplicationType, ChordApplicationType_LeadingKey);
        }
        else if (ConsumeToken(ctx, "allKeys")) {
            DEFINE_NONE_LIMITS();
            ASSIGN_CUSTOM(int32_t, intVar, Cfg.Chords_ApplicationType, ChordApplicationType_AllKeys);
        }
        else {
            Macros_ReportError("Parameter not recognized:", ctx->at, ctx->end);
        }
    }
    else if (ConsumeToken(ctx, "autoShiftDelay")) {
        DEFINE_INT_LIMITS(0, 65535);
        ASSIGN_INT(Cfg.AutoShiftDelay);
    }
    else if (ConsumeToken(ctx, "uiStyle")) {
        return uiStyle(ctx, action);
    }
    else if (ConsumeToken(ctx, "i2cBaudRate")) {
        if (action == SetCommandAction_Read) {
            return intVar(Cfg.I2cBaudRate);
        }

        uint32_t baudRate = Macros_ConsumeInt(ctx);
        if (Macros_DryRun) {
            return noneVar();
        }
        Cfg.I2cBaudRate = baudRate;
#ifndef __ZEPHYR__
        ChangeI2cBaudRate(baudRate);
#endif
    }
    else if (ConsumeToken(ctx, "emergencyKey")) {
        ASSIGN_NO_LIMITS(key_state_t*, noneVar,, Cfg.EmergencyKey, Utils_KeyIdToKeyState(Macros_ConsumeInt(ctx)));
    }
    else if (ConsumeToken(ctx, "recoveryKey")) {
        if (action == SetCommandAction_Read) {
            return intVar(Cfg.RecoveryKey);
        }
        CTX_COPY(argCtx, *ctx);
        bool isNone = ConsumeToken(ctx, "none");
        uint8_t keyId = isNone ? 255 : Macros_TryConsumeKeyId(ctx);
        // 255 is also the parser's failure value; a numeric 255 is told apart by having consumed input
        bool decoded = isNone || (ctx->at != argCtx.at && !Macros_ParserError);
        if (!decoded) {
            Macros_ReportErrorPos(ctx, "Failed to decode keyId.");
            return noneVar();
        }
        if (keyId != 255 && keyId >= MAX_KEY_COUNT_PER_MODULE) {
            Macros_ReportErrorTok(&argCtx, "recoveryKey has to be bound in the right half (or none to disable):");
            return noneVar();
        }
        if (Macros_DryRun) {
            return noneVar();
        }
        Cfg.RecoveryKey = keyId;
    }
    else if (action == SetCommandAction_Write) {
        Macros_ReportErrorTok(ctx, "Parameter not recognized:");
    }
    return noneVar();
}

macro_result_t Macro_ProcessSetCommand(parser_context_t* ctx)
{
    root(ctx, SetCommandAction_Write);
    return MacroResult_Finished;
}

macro_variable_t Macro_TryReadConfigVal(parser_context_t* ctx)
{
    macro_variable_t res = root(ctx, SetCommandAction_Read);
    return res;
}
