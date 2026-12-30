#ifndef __OSD_H__
#define __OSD_H__

// Includes:

    #include <stdint.h>
    #include "secondary_role_driver.h"

// Typedefs:

    // Wire format of the GetDeviceState OSD byte.
    typedef enum {
        OsdState_Idle = 0x00,
        OsdState_Canceled = 0x01,

        // + index of the modifier's bit in the HID modifier mask
        OsdState_ModifierFirst = 0x10,

        // + layer_id_t
        OsdState_LayerFirst = 0x20,
    } osd_state_t;

// Functions:

    void Osd_SignalInterrupt(void);
    void Osd_SetPendingSecondaryRole(secondary_role_t role);
    void Osd_UpdateTrigger(void);

    uint8_t Osd_GetState(void);

#endif
