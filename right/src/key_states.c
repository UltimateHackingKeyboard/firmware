#include "key_states.h"

key_state_t KeyStates[SLOT_COUNT][MAX_KEY_COUNT_PER_MODULE];

uint8_t KeyState_GetPressedKeyCount(void)
{
    uint8_t pressedKeyCount = 0;
    for (uint8_t slotId = 0; slotId < SLOT_COUNT; slotId++) {
        for (uint8_t keyId = 0; keyId < MAX_KEY_COUNT_PER_MODULE; keyId++) {
            if (KeyState_Active(&KeyStates[slotId][keyId]) && pressedKeyCount < 255) {
                pressedKeyCount++;
            }
        }
    }
    return pressedKeyCount;
}
