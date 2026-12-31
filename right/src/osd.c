#include "osd.h"
#include <stdbool.h>
#include "config_manager.h"
#include "layer.h"
#include "layer_switcher.h"
#include "usb_report_updater.h"

/**
 * Tells the host which single layer or modifier is being held without interruption, so that
 * it can show the corresponding layer. The hold delay is measured by the host.
 *
 * The hooks only maintain the two variables below. The state is resolved when the host asks.
 */

// Some strategies don't decide the role until another key is pressed, so an undecided role counts as a trigger too.
static secondary_role_t pendingSecondaryRole = 0;

// Some other input came since the trigger appeared.
static bool interrupted = false;

void Osd_SignalInterrupt(void)
{
    interrupted = true;
}

void Osd_SetPendingSecondaryRole(secondary_role_t role)
{
    pendingSecondaryRole = role;
}

// The key that activates the trigger signals an interrupt too, so this has to be called after the key was processed.
void Osd_UpdateTrigger(void)
{
    static bool wasTriggered = false;

    bool isTriggered = InputModifiers != 0 || ActiveLayerHeld || pendingSecondaryRole != 0;
    if (isTriggered && !wasTriggered) {
        interrupted = false;
    }
    wasTriggered = isTriggered;
}

static layer_id_t findModifierLayer(uint8_t modifiers)
{
    layer_id_t res = LayerId_None;
    for (layer_id_t layerId = LayerId_Shift; layerId <= LayerId_Gui && res == LayerId_None; layerId++) {
        const layer_config_t *cfg = &Cfg.LayerConfig[layerId];
        uint8_t overlap = cfg->modifierLayerMask & modifiers;
        bool isMatch = overlap != 0 && (!cfg->exactModifierMatch || overlap == cfg->modifierLayerMask);
        if (cfg->layerIsDefined && isMatch) {
            res = layerId;
        }
    }
    return res;
}

static uint8_t resolveModifiers(uint8_t modifiers)
{
    bool isSingleModifier = (modifiers & (modifiers - 1)) == 0;
    layer_id_t modifierLayer = findModifierLayer(modifiers);

    if (!isSingleModifier) {
        return OsdState_Canceled;
    } else if (modifierLayer != LayerId_None) {
        return OsdState_LayerFirst + modifierLayer;
    } else {
        return OsdState_ModifierFirst + __builtin_ctz(modifiers);
    }
}

uint8_t Osd_GetState(void)
{
    // read just once, the main loop may change them meanwhile
    secondary_role_t role = pendingSecondaryRole;
    layer_id_t layer = ActiveLayer;
    bool layerHeld = ActiveLayerHeld;
    uint8_t modifiers = InputModifiersPrevious;

    if (IS_SECONDARY_ROLE_MODIFIER(role)) {
        modifiers |= SECONDARY_ROLE_MODIFIER_TO_HID_MODIFIER(role);
    }

    // a modifier layer that is active because of its modifier is resolved from the modifier
    bool isLayerHeld = layerHeld && (!IS_MODIFIER_LAYER(layer) || modifiers == 0);
    bool isLayerPending = IS_SECONDARY_ROLE_LAYER_SWITCHER(role);
    bool isLayerToggled = layer != LayerId_Base && !layerHeld;
    bool isTriggered = isLayerHeld || (!isLayerToggled && (isLayerPending || modifiers != 0));

    if (!isTriggered) {
        return OsdState_Idle;
    } else if (interrupted) {
        return OsdState_Canceled;
    } else if (isLayerHeld) {
        return OsdState_LayerFirst + layer;
    } else if (isLayerPending) {
        return OsdState_LayerFirst + SECONDARY_ROLE_LAYER_TO_LAYER_ID(role);
    } else {
        return resolveModifiers(modifiers);
    }
}
