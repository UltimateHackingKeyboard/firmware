#include "host_connection.h"
#include "event_scheduler.h"
#include "macros/status_buffer.h"
#include "str_utils.h"
#include "macros/string_reader.h"
#include "timer.h"

#ifdef __ZEPHYR__
#include "bt_conn.h"
#include "connections.h"
#include "logger.h"
#include "keyboard/oled/widgets/widget_store.h"
#include "stubs.h"
#include "debug.h"
#include "bt_pair.h"
#include "bt_manager.h"
#include "usb_commands/usb_command_get_new_pairings.h"


#define HOST_CONNECTION_SELECT_TIMEOUT 30000

host_connection_t HostConnections[HOST_CONNECTION_COUNT_MAX] = {
    [HOST_CONNECTION_COUNT_MAX - 2] = {
        .type = HostConnectionType_NewBtHid,
        .name = (string_segment_t){ .start = "Ble Template", .end = NULL },
        .switchover = true,
    },
    [HOST_CONNECTION_COUNT_MAX - 1] = {
        .type = HostConnectionType_UsbHidRight,
        .name = (string_segment_t){ .start = "USB Device (Backup)", .end = NULL },
        .switchover = true,
    },
};

host_known_t HostConnections_LookupBleAddress(const bt_addr_le_t *address, uint8_t *outConnectionId) {
    if (outConnectionId) {
        *outConnectionId = ConnectionId_Invalid;
    }

    for (int i = 0; i < HOST_CONNECTION_COUNT_MAX; i++) {
        host_connection_type_t type = HostConnections[i].type;
        switch (type) {
            case HostConnectionType_Empty:
            case HostConnectionType_UsbHidRight:
            case HostConnectionType_UsbHidLeft:
            case HostConnectionType_Count:
            case HostConnectionType_NewBtHid:
                break;
            case HostConnectionType_UnregisteredBtHid:
                if (BtAddrEq(address, &HostConnections[i].bleAddress)) {
                    if (outConnectionId) {
                        *outConnectionId = ConnectionId_HostConnectionFirst + i;
                    }
                    return HostKnown_Unregistered;
                }
                break;
            case HostConnectionType_Dongle:
            case HostConnectionType_BtHid:
                if (BtAddrEq(address, &HostConnections[i].bleAddress)) {
                    if (outConnectionId) {
                        *outConnectionId = ConnectionId_HostConnectionFirst + i;
                    }
                    return HostKnown_Registered;
                }
                break;
        }
    }

    // Don't count new ble connections
    // Do check devices that are paired via settings - left, right, dongle
    for (int peerIdx = 0; peerIdx < PeerIdFirstHost; peerIdx++) {
        if (BtAddrEq(address, &Peers[peerIdx].addr)) {
            return HostKnown_Registered;
        }
    }

    return HostKnown_Unknown;
}

host_known_t HostConnections_IsKnownBleAddress(const bt_addr_le_t *address) {
    return HostConnections_LookupBleAddress(address, NULL);
}

host_connection_t* HostConnection(uint8_t connectionId) {
    if (connectionId < ConnectionId_HostConnectionFirst || connectionId > ConnectionId_HostConnectionLast) {
        return NULL;
    }

    return &HostConnections[connectionId - ConnectionId_HostConnectionFirst];
}

static void selectConnection(uint8_t connectionId) {
    // Explicit user selection: adopt as Current (even if not connected yet).
    Connections_HandleSwitchover(connectionId, true);
    if (!Connections_IsReady(connectionId)) {
        BtConn_ReserveConnections();
    }
    Connections_ReportState(connectionId);
    LastSelectedHostConnectionId = connectionId;
}

void HostConnection_SetSelectedConnection(uint8_t connectionId) {
    selectConnection(connectionId);
}

static void selectNextConnection(int8_t direction, bool activeOnly) {
    for (int8_t i = CurrentHostConnectionId + direction; true; i += direction) {
        if (i > ConnectionId_HostConnectionLast) {
            i = ConnectionId_HostConnectionFirst;
        }
        if (i < ConnectionId_HostConnectionFirst) {
            i = ConnectionId_HostConnectionLast;
        }
        if (i == CurrentHostConnectionId) {
            return;
        }

        if (activeOnly) {
            if (Connections_IsReady(i)) {
                LastSelectedHostConnectionId = i;
                Connections_HandleSwitchover(i, true);
                break;
            }
        } else {
            bool isRegular = i <= ConnectionId_HostConnectionLastRegular;
            host_connection_t *hostConnection = HostConnection(i);
            bool isNonEmpty = hostConnection && hostConnection->type != HostConnectionType_Empty;

            if (isRegular && isNonEmpty) {
                selectConnection(i);
                break;
            }
        }
    }
}

void HostConnections_SelectNextConnection(void) {
    selectNextConnection(1, false);
}

void HostConnections_SelectPreviousConnection(void) {
    selectNextConnection(-1, false);
}

void HostConnections_SelectNextActiveConnection(void) {
    selectNextConnection(1, true);
}

void HostConnections_SelectPreviousActiveConnection(void) {
    selectNextConnection(-1, true);
}

void HostConnections_SelectLastConnection(void) {
    printk("SwitchHost last: last %d, current %d\n", LastHostConnectionId, CurrentHostConnectionId);
    if (LastHostConnectionId != ConnectionId_Invalid) {
        selectConnection(LastHostConnectionId);
    }
}

void HostConnections_SelectLastSelectedConnection(void) {
    if (LastSelectedHostConnectionId != ConnectionId_Invalid) {
        selectConnection(LastSelectedHostConnectionId);
    }
}

uint8_t HostConnections_NameToConnId(parser_context_t* ctx) {
    for (uint8_t i = ConnectionId_HostConnectionFirst; i <= ConnectionId_HostConnectionLast; i++) {
        if (Macros_CompareStringToken(ctx, HostConnection(i)->name)) {
            return i;
        }
    }

    return ConnectionId_Invalid;
}

void HostConnections_SelectByName(parser_context_t* ctx) {
    uint8_t connId = HostConnections_NameToConnId(ctx);

    if (connId != ConnectionId_Invalid) {
        selectConnection(connId);
    }
}

void HostConnections_SelectByHostConnIndex(uint8_t hostConnIndex) {
    uint8_t connId = ConnectionId_HostConnectionFirst + hostConnIndex;
    selectConnection(connId);
}

void HostConnections_ListKnownBleConnections() {
    printk("Known host connection ble addresses:\n");
    for (int i = 0; i < HOST_CONNECTION_COUNT_MAX; i++) {
        host_connection_type_t type = HostConnections[i].type;
        switch (type) {
            case HostConnectionType_Empty:
            case HostConnectionType_Count:
                break;
            case HostConnectionType_UsbHidRight:
            case HostConnectionType_UsbHidLeft:
                printk(" - %d '%.*s'\n", i, EXPAND_SEGMENT(HostConnections[i].name));
                break;
            case HostConnectionType_NewBtHid:
            case HostConnectionType_UnregisteredBtHid:
            case HostConnectionType_Dongle:
            case HostConnectionType_BtHid:
                printk(" - %d '%.*s': address: %s\n", i, EXPAND_SEGMENT(HostConnections[i].name), GetAddrString(&HostConnections[i].bleAddress));
                break;
        }
    }
}

void HostConnections_Reconnect() {
    connection_id_t connId = CurrentHostConnectionId;
    BtConn_DisconnectOne(connId);
}

static void allocateUnregisteredHidId(const bt_addr_le_t *addr, connection_id_t connectionId) {
    host_connection_t* hostConnection = HostConnection(connectionId);
    host_connection_t* newConnectionTemplate = HostConnection(Connections_GetNewBtHidConnectionId());

    ASSERT(newConnectionTemplate);
    if (!newConnectionTemplate) {
        return;
    }

    ASSERT(Connections[connectionId].peerId == PeerIdUnknown);
    ASSERT(Connections[connectionId].state == ConnectionState_Disconnected);

    Bt_NewPairedDevice = true;
    hostConnection->type = HostConnectionType_UnregisteredBtHid;
    hostConnection->bleAddress = *addr;
    hostConnection->switchover = newConnectionTemplate->switchover;
    hostConnection->name = newConnectionTemplate->name;
}

/*
 * - Try to find existing allocation by Connections_GetConnectionIdByBtAddr(addr);
 * - If the current (active) host connection is an empty slot, use that. This
 *   lets the user pick the slot: switch into an empty slot, then pair.
 * - If not, search for the first host connection slot of type Empty.
 * - If not found, return ConnectionId_Invalid.
 */
uint8_t HostConnections_AllocateConnectionIdForUnregisteredHid(const bt_addr_le_t *addr) {
    connection_id_t existingConnId = Connections_GetConnectionIdByHostAddr(addr);
    if (existingConnId != ConnectionId_Invalid) {
        return existingConnId;
    }

    if (Connections_IsHostConnection(CurrentHostConnectionId) && HostConnection(CurrentHostConnectionId)->type == HostConnectionType_Empty) {
        allocateUnregisteredHidId(addr, CurrentHostConnectionId);
        return CurrentHostConnectionId;
    }

    for (uint8_t connectionId = ConnectionId_HostConnectionFirst; connectionId <= ConnectionId_HostConnectionLast; connectionId++) {
        host_connection_t *hostConnection = HostConnection(connectionId);
        if (hostConnection->type == HostConnectionType_Empty) {
            allocateUnregisteredHidId(addr, connectionId);
            return connectionId;
        }
    }

    // TODO: free connections that are not bonded anymore?

    return ConnectionId_Invalid;
}

// Must run after every config application, including the factory fallback; otherwise bonded hosts
// that are not in the config have no slot and get disconnected as unknown.
void HostConnections_ApplyBonds(const char* reason) {
    BtPair_AllocateUnregisteredBonds();
    BtConn_UpdateHostConnectionPeerAllocations();
    UsbCommand_UpdateNewPairingsFlag();
    BtManager_StartScanningAndAdvertisingAsync(false, reason);
}


void HostConnections_ClearConnectionByConnId(uint8_t connectionId) {
    host_connection_t *hostConnection = HostConnection(connectionId);

    if (hostConnection->type == HostConnectionType_UnregisteredBtHid) {
        BtPair_Unpair(hostConnection->bleAddress);
        NotifyPrintf("Slot %d cleared.", connectionId - ConnectionId_HostConnectionFirst + 1);

        hostConnection->type = HostConnectionType_Empty;
        memset(&hostConnection->bleAddress, 0, sizeof(bt_addr_le_t));
        hostConnection->name = (string_segment_t){ .start = NULL, .end = NULL };
        hostConnection->switchover = false;
    }
    else if (hostConnection->type == HostConnectionType_BtHid) {
        BtPair_Unpair(hostConnection->bleAddress);
        NotifyPrintf("Ble slot %d unpaired.", connectionId - ConnectionId_HostConnectionFirst + 1);
    }
    else if (hostConnection->type == HostConnectionType_Dongle) {
        BtPair_Unpair(hostConnection->bleAddress);
        NotifyPrintf("Dongle slot %d unpaired.", connectionId - ConnectionId_HostConnectionFirst + 1);
    }
    else if (hostConnection->type == HostConnectionType_Empty) {
        NotifyPrintf("Slot %d is empty.", connectionId - ConnectionId_HostConnectionFirst + 1);
    }
    else {
        NotifyPrintf("Unpairing %d not allowed.", connectionId - ConnectionId_HostConnectionFirst + 1);
    }
}

#endif


