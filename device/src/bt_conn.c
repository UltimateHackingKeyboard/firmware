#include "atomicity.h"
#include "attributes.h"
#include "keyboard/oled/framebuffer.h"
#include "timer.h"
#include "zephyr/bluetooth/hci_types.h"
#include <stdio.h>
#include <sys/types.h>
#include <zephyr/settings/settings.h>
#include <zephyr/bluetooth/conn.h>
#ifdef CONFIG_BT_SCAN
#include <bluetooth/scan.h>
#endif
#include "bt_advertise.h"
#include "bt_conn.h"
#include "bt_scan.h"
#include "connections.h"
#include "device_state.h"
#include "keyboard/oled/screens/screen_manager.h"
#include "keyboard/oled/widgets/widget.h"
#include "event_scheduler.h"
#include "host_connection.h"
#include "power_mode.h"
#include "nus_client.h"
#include "nus_server.h"
#include "device.h"
#include "keyboard/oled/screens/pairing_screen.h"
#include "keyboard/oled/screens/screen_manager.h"
#include "keyboard/oled/widgets/widgets.h"
#include <zephyr/settings/settings.h>
#include "bt_pair.h"
#include "bt_manager.h"
#include "hid/transport.h"
#include <zephyr/bluetooth/addr.h>
#include "config_manager.h"
#include "zephyr/kernel.h"
#include <zephyr/bluetooth/gatt.h>
#include "stubs.h"
#include <zephyr/logging/log.h>
#include "trace.h"
#include "right/src/bt_defs.h"
#include "bt_health.h"
#include "macros/status_buffer.h"

LOG_MODULE_REGISTER(Bt, LOG_LEVEL_INF);

bool Bt_NewPairedDevice = false;

struct bt_conn *auth_conn;

#define BLE_KEY_LEN 16
#define BLE_ADDR_LEN 6

uint32_t Bt_LastConnectedTime = 0;

/*
 * Reason codes are named from the perspective of the party that receives them.
 *
 * BT_HCI_ERR_REMOTE_LOW_RESOURCES
 * - it is our resources that are low
 *
 * BT_HCI_ERR_LOCALHOST_TERM_CONN
 * - this is their decision
 * - we never send this.
 * - don't trust llms on it.
 * - if we actually use it, the connection will not actually disconnect
 *
 * BT_HCI_ERR_REMOTE_USER_TERM_CONN
 * - this is probably the right thing to send
 * - bond should remain valid
 *
 * BT_HCI_ERR_AUTH_FAIL
 * - permanent failure
 * - bond should be removed
 *
 * LLM says that according to the core spec, following disconnect reasons are valid:
 *
 * Code: 0x08 Zephyr Constant: BT_HCI_ERR_AUTH_FAIL Meaning: Authentication failure - signals permanent bond problem
 * Code: 0x13 Zephyr Constant: BT_HCI_ERR_REMOTE_USER_TERM_CONN Meaning: Standard disconnect - "I'm disconnecting you"
 * Code: 0x14 Zephyr Constant: BT_HCI_ERR_REMOTE_LOW_RESOURCES Meaning: Low resources - signals temporary resource issue
 * Code: 0x15 Zephyr Constant: BT_HCI_ERR_REMOTE_POWER_OFF Meaning: Power off - device is shutting down
 * Code: 0x1A Zephyr Constant: BT_HCI_ERR_UNSUPP_REMOTE_FEATURE Meaning: Unsupported feature
 * Code: 0x29 Zephyr Constant: BT_HCI_ERR_PAIRING_NOT_SUPPORTED Meaning: Pairing not supported
 * Code: 0x3B Zephyr Constant: BT_HCI_ERR_UNACCEPT_CONN_PARAM
 * */

#define BT_REASON_HID_GIVE_US_BREAK BT_HCI_ERR_REMOTE_USER_TERM_CONN
#define BT_REASON_NOT_SELECTED BT_HCI_ERR_REMOTE_USER_TERM_CONN
#define BT_REASON_TEMPORARY BT_HCI_ERR_REMOTE_USER_TERM_CONN
#define BT_REASON_PERMANENT BT_HCI_ERR_AUTH_FAIL
#define BT_REASON_UNSPECIFIED BT_HCI_ERR_REMOTE_USER_TERM_CONN

static void disconnectAllHids();
static void auth_cancel(struct bt_conn *conn);
static void watchSecurity(struct bt_conn* conn);
static void securityEstablished(struct bt_conn* conn);

// BLE APIs that allocate HCI/ATT buffers (data length update, MTU exchange,
// GATT discovery, security elevation) must not run directly in connection
// callbacks: those execute on the BT RX workqueue, and a blocking buffer
// allocation there can stall/deadlock the very thread that frees the buffers.
// We defer that work onto the system workqueue instead. Because scanning and
// advertising are mutually exclusive (see bt_manager.c) and separated by a
// rescheduling delay, connection callbacks are effectively serialized, so a
// single slot is sufficient; if it is ever occupied we refuse rather than
// clobber it.
typedef enum {
    BtFlow_Connected,
    BtFlow_AuthenticatedConnection,
} bt_flow_t;

static struct k_work btDeferredWork;
static struct bt_conn *btDeferredConn = NULL;
static bt_flow_t btDeferredAction;
static connection_id_t btDeferredConnectionId;
static connection_type_t btDeferredConnectionType;

static void scheduleBtFlow(struct bt_conn *conn, bt_flow_t action, connection_id_t connectionId, connection_type_t connectionType);

peer_t Peers[PeerCount] = {
    {
        .id = PeerIdUnknown,
        .name = "unknown",
        .connectionId = ConnectionId_Invalid,
    },
    {
        .id = PeerIdLeft,
        .name = "left",
        .connectionId = ConnectionId_NusServerLeft,
    },
    {
        .id = PeerIdRight,
        .name = "right",
#if DEVICE_IS_UHK_DONGLE
        .connectionId = ConnectionId_NusServerRight,
#elif DEVICE_IS_UHK80_LEFT
        .connectionId = ConnectionId_NusClientRight,
#endif
    },
};

peer_t *getPeerByAddr(const bt_addr_le_t *addr) {
    for (uint8_t i = PeerIdFirst; i < PeerCount; i++) {
        if (BtAddrEq(addr, &Peers[i].addr)) {
            return &Peers[i];
        }
    }

    return NULL;
}

peer_t *getPeerByConn(const struct bt_conn *conn) {
    for (uint8_t i = PeerIdFirst; i < PeerCount; i++) {
        if (conn == Peers[i].conn) {
            return &Peers[i];
        }
    }

    return NULL;
}

static void setAuthConn(struct bt_conn *conn) {
    DISABLE_IRQ();
    if (auth_conn == NULL) {
        auth_conn = conn;
    }
    ENABLE_IRQ();

    bt_conn_ref(auth_conn);
}

static struct bt_conn* unsetAuthConn(bool cancel_auth) {
    bool unref = true;

    if (auth_conn) {
        DISABLE_IRQ();
        struct bt_conn* conn = auth_conn;
        auth_conn = NULL;
        ENABLE_IRQ();

        if (conn) {
            if (cancel_auth) {
                struct bt_conn_info info;
                int err = bt_conn_get_info(conn, &info);
                if (err == 0 && info.state == BT_CONN_STATE_CONNECTED) {
                    bt_conn_auth_cancel(conn);
                }
            }
            if (unref) {
                Trace_Printc("bu8");
                bt_conn_unref(conn);
                Trace_Printc("bu9");
            }
        }

        return conn;
    }

    return NULL;
}

static void safeDisconnect(struct bt_conn *conn, int reason) {
    if (conn == auth_conn) {
        LOG_INF("Unauthenticating %s", GetPeerStringByConn(conn));
        unsetAuthConn(true);

        #if DEVICE_HAS_OLED
        if (InteractivePairingInProgress) {
            PairingScreen_Feedback("Pairing cancelled!");
        }
        #endif
    } else {
        struct bt_conn_info info;
        int err = bt_conn_get_info(conn, &info);
        if (err == 0 && info.state == BT_CONN_STATE_CONNECTED) {
            LOG_INF("Disconnecting %s", GetPeerStringByConn(conn));
            bt_conn_disconnect(conn, reason);
        }
    }
}

int8_t GetPeerIdByConn(const struct bt_conn *conn) {
    peer_t *peer = getPeerByConn(conn);
    int8_t peerId = peer ? peer->id : PeerIdUnknown;
    return peerId;
}

char* GetAddrString(const bt_addr_le_t *addr)
{
    static char addr_str[BT_ADDR_LE_STR_LEN]; // Length defined by Zephyr
    bt_addr_le_to_str(addr, addr_str, sizeof(addr_str));
    return addr_str;
}

char *GetPeerStringByAddr(const bt_addr_le_t *addr) {
    // determine address string
    char addrStr[BT_ADDR_STR_LEN];
    for (uint8_t i=0; i<BT_ADDR_SIZE; i++) {
        sprintf(&addrStr[i*3], "%02x:", addr->a.val[BT_ADDR_SIZE-1-i]);
    }
    addrStr[BT_ADDR_STR_LEN-1] = '\0';

    // determine peer name
    peer_t *peer = getPeerByAddr(addr);
    char peerName[PeerNameMaxLength];

    if (peer) {
        strcpy(peerName, peer->name);
    } else {
        strcpy(peerName, "n/a");
    }


    // determine user's host name
    #define MAX_HOST_NAME_LENGTH 16
    const char* unknown = "n/a";
    string_segment_t hostName = { .start = unknown, .end = unknown + strlen(unknown) };

    connection_id_t connId = ConnectionId_Invalid;
    if (peer) {
        connId = peer->connectionId;
    } else {
        connId = Connections_GetConnectionIdByHostAddr(addr);
    }

    host_connection_t *hostConnection = HostConnection(connId);
    if (hostConnection) {
        hostName = hostConnection->name;
    }

    // put it together
    static char peerString[PeerNameMaxLength + BT_ADDR_LE_STR_LEN + 6 + MAX_HOST_NAME_LENGTH];
    sprintf(peerString, "%s (%.*s, %s)", peerName, MIN(MAX_HOST_NAME_LENGTH, hostName.end - hostName.start), hostName.start, addrStr);

    return peerString;
}

char *GetPeerStringByConn(const struct bt_conn *conn) {
    const bt_addr_le_t *addr = bt_conn_get_dst(conn);
    return GetPeerStringByAddr(addr);
}

char *GetPeerStringByConnId(uint8_t connectionId) {
    uint8_t peerId = Connections[connectionId].peerId;
    if (peerId != PeerIdUnknown) {
        return GetPeerStringByConn(Peers[peerId].conn);
    } else {
        return "not-a-bt-peer";
    }
}

static struct bt_conn_le_data_len_param *data_len;

static void enableDataLengthExtension(struct bt_conn *conn) {
    data_len = BT_LE_DATA_LEN_PARAM_MAX;

    /**
     * Configures actual transmission length. Cap the payload to our reduced ACL
     * buffer (CONFIG_BT_BUF_ACL_TX_SIZE) rather than the DLE max of 251: we never
     * send larger packets and shorter PDUs mean lower latency.
     *
     * tx_max_time kept low to avoid scheduling conflicts between multiple links.
     * */
    data_len->tx_max_len = CONFIG_BT_BUF_ACL_TX_SIZE;
    data_len->tx_max_time = 2500;

    int err = bt_conn_le_data_len_update(conn, data_len);
    if (err) {
        LOG_INF("LE data length update failed: %d", err);
    }
}

#if DEVICE_IS_UHK80_RIGHT
static void mtuExchangeCallback(struct bt_conn *conn, uint8_t err, struct bt_gatt_exchange_params *params) {
    if (err) {
        LOG_WRN("MTU exchange failed for %s (err %u)", GetPeerStringByConn(conn), err);
    } else {
        LOG_INF("MTU exchange done for %s", GetPeerStringByConn(conn));
    }
}
#endif

static void requestMtuExchange(struct bt_conn *conn) {
#if DEVICE_IS_UHK80_RIGHT
    static struct bt_gatt_exchange_params exchange_params;
    exchange_params.func = mtuExchangeCallback;

    LOG_INF("MTU exchanging %s", GetPeerStringByConn(conn));

    int err = bt_gatt_exchange_mtu(conn, &exchange_params);
    if (err && err != -EALREADY) {
        LOG_WRN("MTU exchange request failed for %s (err %d)", GetPeerStringByConn(conn), err);
    }
#endif
}

static void setLatency(struct bt_conn* conn, const struct bt_le_conn_param* params) {
    int err = bt_conn_le_param_update(conn, params);
    if (err) {
        LOG_WRN("LE latencies update failed: %d", err);
    }
}

// A link without a valid packet for this long is dropped. Long enough to outlast brief radio outages, short
// enough to release keys held on a lost left half soon. Keep it below NUS_SLOT_TIMEOUT_MS and
// USB_SEMAPHORE_STALL_TIMEOUT, so that those tear down only links that are alive but stuck.
#define SUPERVISION_TIMEOUT 200 // *10ms

static void configureLatency(struct bt_conn *conn, latency_mode_t latencyMode) {
    switch (latencyMode) {
        case LatencyMode_NUS: {
                const struct bt_le_conn_param conn_params = BT_LE_CONN_PARAM_INIT(
                    6, 6,
                    4,
                    SUPERVISION_TIMEOUT
                );
                setLatency(conn, &conn_params);
             }
            break;
        case LatencyMode_BleHid: {
                // https://developer.apple.com/library/archive/qa/qa1931/_index.html
                // https://punchthrough.com/manage-ble-connection/
                // https://devzone.nordicsemi.com/f/nordic-q-a/28058/what-is-connection-parameters
                const struct bt_le_conn_param conn_params = BT_LE_CONN_PARAM_INIT(
                    6, 9, // keep it low, lowest allowed is 6 (7.5ms), lowest supported widely is 9 (11.25ms)
                    4, // - keeping it higher allows power saving on peripheral when there's nothing to send (keep it under 30 though)
                       // - with low values (0-ish), schedules of multiple connections will clash, meaning high jitter and latency for mouse
                       // - too high values (10) will make the central-to-peripheral throughput low, to the point of tripping the 128ms semaphores,
                       //   probably because a message is sent only once per 4*6 intervals, and one packet split across multiple events...
                    SUPERVISION_TIMEOUT
                );
                setLatency(conn, &conn_params);
             }
            break;
        case LatencyMode_Idle: {
                // i.e., at most 135ms windows
                const struct bt_le_conn_param conn_params = BT_LE_CONN_PARAM_INIT(
                    6, 12,
                    8,
                    SUPERVISION_TIMEOUT
                );
                setLatency(conn, &conn_params);
             }
            break;
    }
}

static latency_mode_t desiredLatencyMode(connection_id_t connectionId) {
    connection_type_t connectionType = Connections_Type(connectionId);
    if (connectionType != ConnectionType_BtHid && connectionType != ConnectionType_NusDongle) {
        // don't sleep right-left link
        return LatencyMode_NUS;
    }
    bool awake = CurrentPowerMode <= PowerMode_LastAwake;
    if (awake && connectionId == CurrentHostConnectionId) {
        return LatencyMode_BleHid;
    }
    return LatencyMode_Idle;
}

// Last mode actually applied per peer, so that the recompute is idempotent - every
// configureLatency triggers an on-air renegotiation. -1 = none yet.
static int8_t appliedLatencyMode[PeerCount];

static void applyDesiredLatency(struct bt_conn* conn, uint8_t peerId) {
    latency_mode_t mode = desiredLatencyMode(Peers[peerId].connectionId);
    appliedLatencyMode[peerId] = (int8_t)mode;
    configureLatency(conn, mode);
}

void BtConn_UpdateConnectionLatencies(void) {
    // Host switchover and power modes are a right-half concept.
    if (!DEVICE_IS_UHK80_RIGHT) {
        return;
    }
    for (uint8_t i = PeerIdFirst; i < PeerCount; i++) {
        if (Peers[i].conn == NULL) {
            appliedLatencyMode[i] = -1;
            continue;
        }
        latency_mode_t mode = desiredLatencyMode(Peers[i].connectionId);
        if ((int8_t)mode != appliedLatencyMode[i]) {
            appliedLatencyMode[i] = (int8_t)mode;
            configureLatency(Peers[i].conn, mode);
        }
    }
}

static void youAreNotWanted(struct bt_conn *conn) {
    static uint32_t lastAttemptTime = 0;
    static bt_addr_le_t lastAddr = {0};
    uint32_t currentTime = Timer_GetCurrentTime();

    if (currentTime - lastAttemptTime < 1000 && BtAddrEq(bt_conn_get_dst(conn), &lastAddr)) {
        LOG_WRN("Refusing connenction %s (this is not a selected connection)(this is repeated attempt!)", GetPeerStringByConn(conn));
        safeDisconnect(conn, BT_REASON_HID_GIVE_US_BREAK);
    } else {
        LOG_WRN("Refusing connenction %s (slots reserved for current connection (%d))", GetPeerStringByConn(conn), CurrentHostConnectionId);
        safeDisconnect(conn, BT_REASON_TEMPORARY);
    }
    LOG_INF("    Free peripheral slots: %d, Peripheral conn count: %d, oob pairing: %d",
        BtConn_UnusedPeripheralConnectionCount(),
        ACTUAL_PERIPHERAL_CONNECTION_COUNT,
        BtPair_OobPairingInProgress
   );

    lastAttemptTime = currentTime;
    lastAddr = *bt_conn_get_dst(conn);
}

ATTR_UNUSED static void youAreNotAuthenticated(struct bt_conn *conn) {
    LOG_WRN("Implement this!");
}

void BtConn_UpdateHostConnectionPeerAllocations() {
    //for each peer
    for (uint8_t peerId = PeerIdFirstHost; peerId <= PeerIdLastHost; peerId++) {
        struct bt_conn* conn = Peers[peerId].conn;
        if (conn) {
            connection_id_t currentId = Peers[peerId].connectionId;
            connection_id_t newId = Connections_GetConnectionIdByHostAddr(bt_conn_get_dst(conn));
            if (newId != ConnectionId_Invalid && newId != currentId) {
                Connections_MoveConnection(peerId, currentId, newId);
            } else if (newId == ConnectionId_Invalid) {
                LOG_WRN("No host connection found for peer %s, disconnecting", Peers[peerId].name);
                safeDisconnect(conn, BT_REASON_UNSPECIFIED);
            }
        }
    }
}

static uint8_t allocateHostPeer(uint8_t connectionType) {
    switch (connectionType) {
        case ConnectionType_NusLeft:
            return PeerIdLeft;
        case ConnectionType_NusRight:
            return PeerIdRight;
        default:
            for (uint8_t peerId = PeerIdFirstHost; peerId <= PeerIdLastHost; peerId++) {
                if (!Peers[peerId].conn) {
                    return peerId;
                }
            }
            break;
    }
    return PeerIdUnknown;
}

static uint8_t assignPeer(struct bt_conn* conn, uint8_t connectionId, uint8_t connectionType) {
    bt_addr_le_t addr = *bt_conn_get_dst(conn);

    // be idempotent
    for (uint8_t i = PeerIdFirst; i < PeerCount; i++) {
        if (Peers[i].conn == conn) {
            Peers[i].addr = addr;
            if (Peers[i].connectionId != connectionId) {
                Connections_MoveConnection(i, Peers[i].connectionId, connectionId);
            }
            return i;
        }
    }

    uint8_t peerId = allocateHostPeer(connectionType);

    if (peerId == PeerIdUnknown) {
        LOG_WRN("No peer slot available for connection %d", connectionId);
        safeDisconnect(conn, BT_REASON_UNSPECIFIED);
        return PeerIdUnknown;
    }

    Peers[peerId].conn = bt_conn_ref(conn);
    Peers[peerId].addr = addr;
    Peers[peerId].connectionId = connectionId;
    Connections[connectionId].peerId = peerId;
    Connections_SetState(connectionId, ConnectionState_Connected);

    return peerId;
}

void bt_foreach_list_current_connections(struct bt_conn *conn, void *data)
{
    int8_t peerId = GetPeerIdByConn(conn);
    if (peerId == PeerIdUnknown) {
        LogU("  - %s\n", GetPeerStringByConn(conn));
    } else {
        LogU("  - peer %d(%s), connection %d\n", peerId, GetPeerStringByConn(conn), Peers[peerId].connectionId);
    }
}

void BtConn_ListCurrentConnections() {
    LogU("Current connections:\n");
    bt_conn_foreach(BT_CONN_TYPE_LE, bt_foreach_list_current_connections, NULL);
}


static void bt_foreach_print_bond(const struct bt_bond_info *info, void *user_data)
{
    LogU(" - %s\n", GetAddrString(&info->addr));
}

void BtConn_ListAllBonds() {
    LogU("All bonds:\n");
    bt_foreach_bond(BT_ID_DEFAULT, bt_foreach_print_bond, NULL);
}

static bool shouldReserveForCurrentConnection() {
    connection_type_t connType = Connections_Type(CurrentHostConnectionId);
    bool isBluetoothConnection = connType == ConnectionType_BtHid || connType == ConnectionType_NusDongle;

    return DEVICE_IS_UHK80_RIGHT && Connections_GetState(CurrentHostConnectionId) == ConnectionState_Disconnected && isBluetoothConnection;
}

// If last available slot is reserved for the current connection, refuse other connections
static bool isWanted(struct bt_conn *conn, connection_id_t connectionId, connection_type_t connectionType) {
    const bt_addr_le_t* addr = bt_conn_get_dst(conn);

    bool isSelectedConnection = BtAddrEq(addr, &HostConnection(CurrentHostConnectionId)->bleAddress);
    bool isSelectedSlotEmpty = Connections_Type(CurrentHostConnectionId) == ConnectionType_Empty;
    bool isPeerConnection = connectionType == ConnectionType_NusLeft || connectionType == ConnectionType_NusRight;
    bool isOobPairingPeer = BtPair_OobPairingInProgress && BtAddrEq(addr, &BtPair_GetRemoteOob()->addr);
    bool weHaveSlotToSpare = BtConn_UnusedPeripheralConnectionCount() > 1 || !shouldReserveForCurrentConnection();

    bool result = false;
    if (Cfg.Bt_AlwaysAdvertise) {
        result = isPeerConnection || isSelectedConnection || isSelectedSlotEmpty || isOobPairingPeer || weHaveSlotToSpare;
    } else {
        result = isPeerConnection || isSelectedConnection || isSelectedSlotEmpty || isOobPairingPeer;
    }

    if (!result) {
        LOG_INF("    Not wanted: haveSlot: %d, isSelected: %d (selected %d, this %d (%d)), isPeer: %d, isEmptySlot: %d, isOobPeer: %d", weHaveSlotToSpare, isSelectedConnection, CurrentHostConnectionId, connectionId, connectionType, isPeerConnection, isSelectedSlotEmpty, isOobPairingPeer);
    }
    return result;
}

static void connectNus(struct bt_conn *conn, connection_id_t connectionId, connection_type_t connectionType) {
    uint8_t peerId = assignPeer(conn, connectionId, connectionType);

    LOG_DBG("connected to %s", GetPeerStringByConn(conn));

    applyDesiredLatency(conn, peerId);
    enableDataLengthExtension(conn);

    bool isRightClient = DEVICE_IS_UHK80_RIGHT && peerId == PeerIdLeft;
    bool isDongleClient = DEVICE_IS_UHK_DONGLE && peerId == PeerIdRight;
    if ( isRightClient || isDongleClient ) {
        LOG_INF("Initiating NUS connection with %s", GetPeerStringByConn(conn));
        NusClient_Connect(conn);
    }
}

static void connectHid(struct bt_conn *conn, connection_id_t connectionId, connection_type_t connectionType) {
    uint8_t peerId = assignPeer(conn, connectionId, connectionType);

    applyDesiredLatency(conn, peerId);

    // Assume that HOGP is ready
    LOG_INF("Established HID connection with %s", GetPeerStringByConn(conn));
    if (Connections[connectionId].state == ConnectionState_Disconnected) {
        Connections_SetState(connectionId, ConnectionState_Connected);
    }
    BtManager_StartScanningAndAdvertisingAsync(false, "connectHid");

    EventScheduler_Reschedule(Timer_GetCurrentTime() + 10*1000, EventSchedulerEvent_KickHid, "HID health kick");
}

#define BT_UUID_NUS_VAL BT_UUID_128_ENCODE(0x6e400001, 0xb5a3, 0xf393, 0xe0a9, 0xe50e24dcca9e)
#define BT_UUID_NUS BT_UUID_DECLARE_128(BT_UUID_NUS_VAL)

ATTR_UNUSED static uint8_t discover_func(struct bt_conn *conn, const struct bt_gatt_attr *attr, struct bt_gatt_discover_params *params)
{
    if (!attr) {
        LOG_DBG("Service discovery completed, connection wasn't matched.");
        // TODO: consider setting a timer to disconnect the connection if neither auth nor security is Established
        return BT_GATT_ITER_STOP;
    }

    if (attr->user_data) {
        struct bt_gatt_service_val *service_val = (struct bt_gatt_service_val *)attr->user_data;
        if (service_val && service_val->uuid) {
            if (service_val->uuid->type == BT_UUID_TYPE_128 && !bt_uuid_cmp(service_val->uuid, BT_UUID_NUS)) {
                bool isPairedConnection = false;
                if (BtPair_OobPairingInProgress) {
                    const bt_addr_le_t* addr = bt_conn_get_dst(conn);
                    struct bt_le_oob* oob = BtPair_GetRemoteOob();
                    isPairedConnection = BtAddrEq(addr, &oob->addr);
                }

                if (!isPairedConnection && DEVICE_IS_UHK80_RIGHT) {
                    LOG_INF("Unknown NUS trying to connect. Refusing!");
                    safeDisconnect(conn, BT_REASON_PERMANENT);
                }
                return BT_GATT_ITER_STOP;
            }
        }
    }

    return BT_GATT_ITER_CONTINUE;
}

// check if the connection is NUS. If yes, disconnect it.
// Otherwise, assume that this is anonymous ble hid connection, and
// it to (try to) increase its security.
static void connectUnknown(struct bt_conn *conn) {
#if DEVICE_IS_UHK80_RIGHT || DEVICE_IS_UHK_DONGLE
    int err;

    LOG_DBG("Bt connected to unknown. Starting discovery.");
    static struct bt_gatt_discover_params discover_params;
    discover_params.uuid = NULL;  // Will discover all services
    discover_params.start_handle = 0x0001;
    discover_params.end_handle = 0xFFFF;
    discover_params.func = discover_func;
    discover_params.type = BT_GATT_DISCOVER_PRIMARY;

    err = bt_gatt_discover(conn, &discover_params);
    if (err) {
        LOG_WRN("Service discovery failed (err %u)", err);
        Bt_HandleError("bt_gatt_discover", err);
        return;
    }
#endif
}

static void connectedCallback(struct bt_conn *conn, uint8_t err) {
    BT_TRACE_AND_ASSERT("bc1");

    LOG_DBG("Connected cb");
    Bt_LastConnectedTime = Timer_GetCurrentTime();

    if (err) {
        LOG_WRN("Failed to connect (in connected cb) to %s, err %u", GetPeerStringByConn(conn), err);
        BtManager_StartScanningAndAdvertisingAsync(true, "connected with error");
        return;
    }

    // The buffer-allocating setup (data length, MTU, security) is deferred off
    // the BT RX workqueue. See submitDeferredBtWork / handleConnectedDeferred.
    scheduleBtFlow(conn, BtFlow_Connected, ConnectionId_Invalid, ConnectionType_Unknown);

    return;
}

// Resolved by address, since security failures happen before a peer is assigned.
static peer_t* getUhkPeerByAddr(const bt_addr_le_t* addr) {
    peer_t* result = NULL;
    for (uint8_t peerId = PeerIdFirst; peerId < PeerIdFirstHost; peerId++) {
        if (BtAddrEq(addr, &Peers[peerId].addr)) {
            result = &Peers[peerId];
        }
    }
    return result;
}

void BtConn_SetBondBroken(const bt_addr_le_t* addr, bool broken) {
    peer_t* peer = getUhkPeerByAddr(addr);
    if (peer && peer->bondBroken != broken) {
        peer->bondBroken = broken;
        DongleLeds_SetAuthorizationFailed(broken);
    }
}

bool BtConn_IsBondBroken(const bt_addr_le_t* addr) {
    peer_t* peer = getUhkPeerByAddr(addr);
    return peer && peer->bondBroken;
}

bool BtConn_AnyBondBroken(void) {
    bool result = false;
    for (uint8_t peerId = PeerIdFirst; peerId < PeerIdFirstHost; peerId++) {
        result |= Peers[peerId].bondBroken;
    }
    return result;
}

static void setPeerBondBroken(struct bt_conn *conn, bool broken) {
    BtConn_SetBondBroken(bt_conn_get_dst(conn), broken);
}

static void disconnected(struct bt_conn *conn, uint8_t reason) {
    BT_TRACE_AND_ASSERT("bc2");
    int8_t peerId = GetPeerIdByConn(conn);
    connection_type_t connectionType = Connections_Type(Peers[peerId].connectionId);

    ARG_UNUSED(peerId);

    LOG_INF("Disconnected from %s, reason %u", GetPeerStringByConn(conn), reason);

    bool rejectedForSecurityReasons = reason == BT_HCI_ERR_AUTH_FAIL
        || reason == BT_HCI_ERR_PIN_OR_KEY_MISSING
        || reason == BT_HCI_ERR_INSUFFICIENT_SECURITY;
    if (rejectedForSecurityReasons) {
        setPeerBondBroken(conn, true);
    }

    securityEstablished(conn);

    if (DEVICE_IS_UHK80_LEFT && peerId == PeerIdRight) {
        NusServer_Disconnected();
    }
    if (DEVICE_IS_UHK80_RIGHT && connectionType == ConnectionType_NusDongle) {
        NusServer_Disconnected();
    }
    if (DEVICE_IS_UHK80_RIGHT && peerId == PeerIdLeft) {
        NusClient_Disconnected();
    }
    if (DEVICE_IS_UHK_DONGLE && peerId == PeerIdRight) {
        NusClient_Disconnected();
    }

    if (peerId != PeerIdUnknown) {
        Connections_SetState(Peers[peerId].connectionId, ConnectionState_Disconnected);
        Trace_Printc("bu2");
        bt_conn_unref(Peers[peerId].conn);
        Peers[peerId].conn = NULL;
        Connections[Peers[peerId].connectionId].peerId = PeerIdUnknown;
        if (peerId >= PeerIdFirstHost) {
            Peers[peerId].connectionId = ConnectionId_Invalid;
            memset(&Peers[peerId].addr, 0, sizeof(bt_addr_le_t));
        }
    }

    BtManager_StartScanningAndAdvertisingAsync(true, "disconnected");

    if (conn == auth_conn) {
        Trace_Printc("bu3");
        unsetAuthConn(false);
    }
}

void Bt_SetConnectionConfigured(struct bt_conn* conn) {
    uint8_t peerId = GetPeerIdByConn(conn);
    if (Connections[Peers[peerId].connectionId].state != ConnectionState_Ready) {
        Connections_SetStateAsync(Peers[peerId].connectionId, ConnectionState_Ready);
        BtManager_StartScanningAndAdvertisingAsync(false, "SetConnectionConfigured");
    }
}

static bool isUhkDeviceConnection(connection_type_t connectionType) {
    switch (connectionType) {
        case ConnectionType_NusLeft:
        case ConnectionType_NusRight:
        case ConnectionType_NusDongle:
            return true;
        default:
            return false;
    }
}

static void authenticatedConnectionFlow(struct bt_conn *conn, connection_id_t connectionId, connection_type_t connectionType) {
    // in case we don't have free connection slots and this is not the current connection, then refuse
    if (!isWanted(conn, connectionId, connectionType)) {
        LOG_WRN("Refusing authenticated connenction %d (slots reserved for connection (%d))", connectionId, CurrentHostConnectionId);
        youAreNotWanted(conn);
        return;
    }

    switch (connectionType) {
        case ConnectionType_NusLeft:
        case ConnectionType_NusRight:
        case ConnectionType_NusDongle:
            connectNus(conn, connectionId, connectionType);
            break;
        case ConnectionType_BtHid:
            connectHid(conn, connectionId, connectionType);
            break;
        case ConnectionType_Unknown:
        default:
            LOG_ERR("Authenticated connection is not known. Disconnecting %s", GetPeerStringByConn(conn));
            safeDisconnect(conn, BT_HCI_ERR_AUTH_FAIL);
            BtManager_StartScanningAndAdvertisingAsync(true, "authenticatedConnection - is unknown");
            break;
    }
}

// Runs on the system workqueue; performs the buffer-allocating setup that used
// to live at the top of connected().
static void connectedFlow(struct bt_conn *conn) {
    // Without this, linux pairing fails, because tiny 27 byte packets
    // exhaust acl buffers easily
    enableDataLengthExtension(conn);
    if (!DEBUG_STRESS_GATT) {
        requestMtuExchange(conn);
    }

    const bt_addr_le_t * addr = bt_conn_get_dst(conn);
    connection_id_t connectionId = Connections_GetConnectionIdByHostAddr(addr);
    connection_type_t connectionType = Connections_Type(connectionId);

    LOG_INF("Connected %s, %d %d", GetPeerStringByConn(conn), connectionId, connectionType);

    if (connectionId == ConnectionId_Invalid) {
        connectUnknown(conn);
        BtManager_StartScanningAndAdvertisingAsync(true, "connected - invalid connection");
    } else {
        if (isWanted(conn, connectionId, connectionType)) {
            bt_conn_set_security(conn, BT_SECURITY_L4);
            watchSecurity(conn);
            // advertising/scanning needs to be started only after peers are assigned :-/
        } else {
            youAreNotWanted(conn);
            BtManager_StartScanningAndAdvertisingAsync(true, "connected - they are not wanted");
        }
    }
}


static void btDeferredWorkHandler(struct k_work *work) {
    struct bt_conn *conn = btDeferredConn;
    bt_flow_t action = btDeferredAction;
    connection_id_t connectionId = btDeferredConnectionId;
    connection_type_t connectionType = btDeferredConnectionType;

    switch (action) {
        case BtFlow_Connected:
            connectedFlow(conn);
            break;
        case BtFlow_AuthenticatedConnection:
            authenticatedConnectionFlow(conn, connectionId, connectionType);
            break;
    }

    btDeferredConn = NULL;
    bt_conn_unref(conn);
}

static void scheduleBtFlow(struct bt_conn *conn, bt_flow_t action, connection_id_t connectionId, connection_type_t connectionType) {
    bool accepted = false;
    DISABLE_IRQ();
    if (btDeferredConn == NULL) {
        btDeferredConn = conn;
        accepted = true;
    }
    ENABLE_IRQ();

    if (!accepted) {
        if (action == btDeferredAction && BtAddrEq(bt_conn_get_dst(conn), bt_conn_get_dst(btDeferredConn))) {
            LOG_DBG("Already scheduled equivalent action %d for %s, ignoring", action, GetPeerStringByConn(conn));
            return;
        } else {
            LOG_ERR("BT deferred work slot busy, dropping action %d for %s", action, GetPeerStringByConn(conn));
            return;
        }
    }

    bt_conn_ref(conn);
    btDeferredAction = action;
    btDeferredConnectionId = connectionId;
    btDeferredConnectionType = connectionType;
    k_work_submit(&btDeferredWork);
}

// A peer can connect, ignore our security request and simply sit there. It can read
// nothing (every characteristic requires authentication) but it holds a peripheral slot
// and keeps the radio busy, and no callback ever tells us: no pairing starts, so
// pairing_failed does not fire, and no security change happens, so security_changed does
// not either. The stack will not time it out for us - bt_conn_set_security only emits an
// SMP Security Request, and smp_send_security_req deliberately does not arm the SMP timer
// ("SMP timer is not restarted for SecRequest"). So we have to watch it ourselves.
#define SECURITY_ESTABLISHMENT_TIMEOUT 30000

static struct bt_conn* pendingSecurityConns[PeerCount];
static uint32_t pendingSecurityDeadlines[PeerCount];

static void watchSecurity(struct bt_conn* conn) {
    for (uint8_t i = 0; i < PeerCount; i++) {
        if (pendingSecurityConns[i] == NULL || pendingSecurityConns[i] == conn) {
            pendingSecurityConns[i] = conn;
            pendingSecurityDeadlines[i] = Timer_GetCurrentTime() + SECURITY_ESTABLISHMENT_TIMEOUT;
            EventScheduler_Reschedule(pendingSecurityDeadlines[i], EventSchedulerEvent_CheckConnectionSecurity, "security establishment timeout");
            return;
        }
    }
}

static void securityEstablished(struct bt_conn* conn) {
    for (uint8_t i = 0; i < PeerCount; i++) {
        if (pendingSecurityConns[i] == conn) {
            pendingSecurityConns[i] = NULL;
        }
    }
}

void BtConn_CheckConnectionSecurity(void) {
    uint32_t now = Timer_GetCurrentTime();

    for (uint8_t i = 0; i < PeerCount; i++) {
        struct bt_conn* conn = pendingSecurityConns[i];
        if (conn == NULL) {
            continue;
        }

        struct bt_conn_info info;
        if (bt_conn_get_info(conn, &info) != 0 || info.state != BT_CONN_STATE_CONNECTED) {
            pendingSecurityConns[i] = NULL;
            continue;
        }

        if (info.security.level >= BT_SECURITY_L4) {
            pendingSecurityConns[i] = NULL;
            continue;
        }

        if (!Timer_IsBefore(now, pendingSecurityDeadlines[i])) {
            LOG_WRN("No security established within timeout - disconnecting %s", GetPeerStringByConn(conn));
            pendingSecurityConns[i] = NULL;
            setPeerBondBroken(conn, true);
            bt_conn_disconnect(conn, BT_REASON_TEMPORARY);
        } else {
            EventScheduler_Reschedule(pendingSecurityDeadlines[i], EventSchedulerEvent_CheckConnectionSecurity, "security establishment timeout");
        }
    }
}

// Distinguishes "our bond is no good, re-pair me" from a security procedure that merely did
// not get to finish. The latter is normal: the right half advertises while filtering for a
// specific host, accepts our link, then drops it (BT_REASON_NOT_SELECTED) - the aborted SMP
// exchange surfaces as UNSPECIFIED, which says nothing about our bond. Only errors that are
// an actual verdict on our keys mark the bond as broken.
static bool isAuthorizationFailure(enum bt_security_err err) {
    switch (err) {
        case BT_SECURITY_ERR_AUTH_FAIL:
        case BT_SECURITY_ERR_PIN_OR_KEY_MISSING:
        case BT_SECURITY_ERR_OOB_NOT_AVAILABLE:
        case BT_SECURITY_ERR_AUTH_REQUIREMENT:
        case BT_SECURITY_ERR_PAIR_NOT_SUPPORTED:
        case BT_SECURITY_ERR_PAIR_NOT_ALLOWED:
        case BT_SECURITY_ERR_KEY_REJECTED:
            return true;
        case BT_SECURITY_ERR_SUCCESS:
        case BT_SECURITY_ERR_INVALID_PARAM:
        case BT_SECURITY_ERR_UNSPECIFIED:
        default:
            return false;
    }
}

static void securityChanged(struct bt_conn *conn, bt_security_t level, enum bt_security_err err) {
    BT_TRACE_AND_ASSERT("bc3");

    // Report only - do NOT disconnect here. This fires on every security failure, including
    // bonded reconnects where no pairing was attempted (smp.c:3112), and it runs just before
    // smp_pairing_complete's automatic bt_smp_start_security retry. Disconnecting here
    // suppresses that retry, so transient failures that used to self-heal become full
    // reconnect cycles. Enforcement belongs to CONFIG_BT_SMP_SC_ONLY plus the attribute
    // permissions; a genuinely failed pairing is dropped in pairing_failed instead.
    if (err || level < BT_SECURITY_L4) {
        LOG_WRN("Bt security not established: %s, level %u, err %d", GetPeerStringByConn(conn), level, err);
        if (isAuthorizationFailure(err)) {
            setPeerBondBroken(conn, true);
        }
        return;
    }

    securityEstablished(conn);
    setPeerBondBroken(conn, false);


    // Ignore connection that is being paired. At this point, the central is
    // probably talking to us via an anonymous address, and it will yet change.
    if (conn == auth_conn) {
        LOG_DBG("Bt connection secured: %s, level %u. It is auth_conn, so ignoring.", GetPeerStringByConn(conn), level);
        return;
    }

    const bt_addr_le_t *addr = bt_conn_get_dst(conn);
    connection_id_t connectionId = Connections_GetConnectionIdByHostAddr(addr);
    connection_type_t connectionType = Connections_Type(connectionId);
    scheduleBtFlow(conn, BtFlow_AuthenticatedConnection, connectionId, connectionType);
}

__attribute__((unused)) static void infoLatencyParamsUpdated(struct bt_conn* conn, uint16_t interval, uint16_t latency, uint16_t timeout)
{
    LOG_DBG("%s conn params: interval=%u ms, latency=%u, timeout=%u ms", GetPeerStringByConn(conn), interval * 5 / 4, latency, timeout * 10);

    int8_t peerId = GetPeerIdByConn(conn);
    connection_id_t connectionId = Peers[peerId].connectionId;
    connection_type_t connectionType = Connections_Type(connectionId);

    if (connectionType == ConnectionType_BtHid || connectionType == ConnectionType_NusDongle) {
        uint32_t intervalMs = (interval * 5 + 3) / 4;
        if (intervalMs < 1) {
            intervalMs = 1;
        }
        Peers[peerId].bleReportIntervalMs = intervalMs;
    }

    // Re-force our interval if the peer negotiated a long one - unless a long one is what
    // we asked for, in which case accept whatever was granted rather than fight over it.
    latency_mode_t mode = desiredLatencyMode(connectionId);
    if (mode != LatencyMode_Idle && interval > 10) {
        appliedLatencyMode[peerId] = (int8_t)mode;
        configureLatency(conn, mode);
    }
}

uint32_t BtConn_GetReportIntervalMs(connection_id_t connectionId) {
    uint8_t peerId = Connections[connectionId].peerId;
    uint32_t intervalMs = Peers[peerId].bleReportIntervalMs;
    return intervalMs != 0 ? intervalMs : 11;
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
    .connected = connectedCallback,
    .disconnected = disconnected,
    .security_changed = securityChanged,
    .le_param_updated = infoLatencyParamsUpdated,
};

// Auth callbacks

static void auth_passkey_entry(struct bt_conn *conn) {
    if (auth_conn) {
        Trace_Printc("bu4");
        unsetAuthConn(true);
    }

    Trace_Printc("br1");
    setAuthConn(conn);

    LOG_INF("Received passkey pairing inquiry.");

    if (!auth_conn) {
        LOG_INF("Returning: no auth conn");
        return;
    }


    connection_id_t connectionId = Connections_GetConnectionIdByHostAddr(bt_conn_get_dst(conn));
    bool isUhkPeerByAddr = isUhkDeviceConnection(Connections_Type(connectionId));

    int8_t peerId = GetPeerIdByConn(conn);
    connection_type_t connectionType = Connections_Type(Peers[peerId].connectionId);
    bool isUhkPeer = isUhkDeviceConnection(connectionType);
    if (isUhkPeer || isUhkPeerByAddr || BtPair_OobPairingInProgress) {
        LOG_INF("refusing passkey authentification for %s", GetPeerStringByConn(conn));
        bt_conn_auth_cancel(conn);
        return;
    }

#if DEVICE_HAS_OLED
    PairingScreen_AskForPassword();
#endif

    LOG_INF("Type `uhk passkey xxxxxx` to pair, or `uhk passkey -1` to reject");
}

static void auth_cancel(struct bt_conn *conn) {
    LOG_INF("Pairing cancelled: peer %s", GetPeerStringByConn(conn));

    if (auth_conn) {
        Trace_Printc("bu5");
        unsetAuthConn(false);
    }

    PairingScreen_Feedback("Pairing canceled!");
}

static void auth_oob_data_request(struct bt_conn *conn, struct bt_conn_oob_info *oob_info) {
    int err;
    struct bt_conn_info info;

    err = bt_conn_get_info(conn, &info);
    if (err) {
        return;
    }


    struct bt_le_oob* oobLocal = BtPair_GetLocalOob();
    struct bt_le_oob* oobRemote = BtPair_GetRemoteOob();

    if (memcmp(info.le.remote->a.val, oobRemote->addr.a.val, sizeof(info.le.remote->a.val))) {
        LOG_WRN("Addresses not matching! Cancelling authentication");
        bt_conn_auth_cancel(conn);
        return;
    }

    LOG_INF("Pairing OOB data requested!");

    bt_le_oob_set_sc_data(conn, &oobLocal->le_sc_data, &oobRemote->le_sc_data);
}

static struct bt_conn_auth_cb conn_auth_callbacks = {
    .passkey_entry = auth_passkey_entry,
    .oob_data_request = auth_oob_data_request,
    .cancel = auth_cancel,
};

// Auth info callbacks

static void pairing_complete(struct bt_conn *conn, bool bonded) {
    LOG_WRN("Pairing completed: %s, bonded %d", GetPeerStringByConn(conn), bonded);

    bt_addr_le_t addr = *bt_conn_get_dst(conn);
    Bt_LastConnectedTime = Timer_GetCurrentTime();

    if (BtPair_OobPairingInProgress) {
        BtPair_EndPairing(true, "Successfuly bonded!");

        // Disconnect it so that the connection is established only after it is identified as a host connection
        bt_conn_disconnect(conn, BT_REASON_TEMPORARY);
    } else {
        BtPair_EndPairing(true, "Successfuly bonded!");

        connection_id_t connectionId = Connections_GetConnectionIdByBtAddr(&addr);
        connection_type_t connectionType = Connections_Type(connectionId);

        if (connectionId == ConnectionId_Invalid) {
            connectionId = HostConnections_AllocateConnectionIdForUnregisteredHid(&addr);
            connectionType = ConnectionType_BtHid;
            Bt_NewPairedDevice = true;

            if (connectionId == ConnectionId_Invalid) {
                LOG_WRN("No connection slot available for newly paired device %s", GetPeerStringByConn(conn));
                NotifyPrintf("No slot available!");
                safeDisconnect(conn, BT_REASON_UNSPECIFIED);
                return;
            }
        }

        HostConnection_SetSelectedConnection(connectionId);

        LOG_INF("Pairing complete, passing connection %d to authenticatedConnection handler. Current conn is %d", connectionId, CurrentHostConnectionId);

        // we have to connect from here, because central changes its address *after* setting security
        scheduleBtFlow(conn, BtFlow_AuthenticatedConnection, connectionId, connectionType);
    }

    if (auth_conn) {
        Trace_Printc("bu6");
        unsetAuthConn(false);
        PairingScreen_Feedback("Pairing succeeded!");
    }

    BtManager_StartScanningAndAdvertisingAsync(false, "pairing_complete");
}

static void bt_foreach_conn_cb(struct bt_conn *conn, void *user_data) {
    safeDisconnect(conn, BT_REASON_NOT_SELECTED);
    // gpt says you should unref here. Don't believe it!
}

void BtConn_DisconnectAll() {
    BT_TRACE_AND_ASSERT("bc4");
    bt_conn_foreach(BT_CONN_TYPE_LE, bt_foreach_conn_cb, NULL);
}

void BtConn_DisconnectOne(connection_id_t connectionId) {
    uint8_t peerId = Connections[connectionId].peerId;

    if (peerId == PeerIdUnknown) { return; }

    struct bt_conn *conn = Peers[peerId].conn;

    if (!conn) { return; }

    safeDisconnect(conn, BT_REASON_NOT_SELECTED);
}

void BtConn_DisconnectOneByConn(struct bt_conn *conn) {
    safeDisconnect(conn, BT_REASON_NOT_SELECTED);
}

void BtConn_KickHid(void) {
#if DEVICE_IS_UHK80_RIGHT
     LOG_INF("Kicking HID connections to check if HOGP is healthy.");
    if (HOGP_HealthCheck()) {
        LOG_ERR("BtConn_KickHid: HOGP health check failed. Please, remove the connection and try pairing again?\n");
        // disconnectAllHids();
    } else {
        LOG_INF("BtConn_KickHid: the connection looks fine.\n");
    }
#endif
}

static void bt_foreach_conn_cb_disconnect_unidentified(struct bt_conn *conn, void *user_data) {
    peer_t* peer = getPeerByConn(conn);
    if (!peer) {
        LOG_INF("     disconnecting unassigned connection %s", GetPeerStringByConn(conn));
        safeDisconnect(conn, BT_REASON_NOT_SELECTED);
    }
}

void BtConn_DisconnectAllUnidentified() {
    BT_TRACE_AND_ASSERT("bc5");
    bt_conn_foreach(BT_CONN_TYPE_LE, bt_foreach_conn_cb_disconnect_unidentified, NULL);
}


static void pairing_failed(struct bt_conn *conn, enum bt_security_err reason) {
    if (isAuthorizationFailure(reason)) {
        setPeerBondBroken(conn, true);
    }

    if (!auth_conn) {
        return;
    }

    if (auth_conn == conn) {
        Trace_Printc("bu7");
        LOG_WRN("Pairing of auth conn failed because of %d", reason);
        unsetAuthConn(true);
        PairingScreen_Feedback("Pairing failed!");
    }

    LOG_WRN("Pairing failed: %s, reason %d - disconnecting", GetPeerStringByConn(conn), reason);

    // Unlike security_changed, this only fires when a pairing procedure was actually
    // underway (guarded by SMP_FLAG_PAIRING), so it cannot catch a bonded reconnect that
    // merely failed to encrypt. A pairing that failed will not succeed by itself - with
    // SC_ONLY the peer has been told why - so drop the link rather than leave it parked
    // at the aggressive interval. PIN_OR_KEY_MISSING means our bond is stale and every
    // retry fails identically, so report that as permanent.
    uint8_t disconnectReason = reason == BT_SECURITY_ERR_PIN_OR_KEY_MISSING
        ? BT_REASON_PERMANENT
        : BT_REASON_TEMPORARY;
    bt_conn_disconnect(conn, disconnectReason);
}


static struct bt_conn_auth_info_cb conn_auth_info_callbacks = {
    .pairing_complete = pairing_complete,
    .pairing_failed = pairing_failed,
};

void BtConn_Init(void) {
    BT_TRACE_AND_ASSERT("bc6");
    int err = 0;

    k_work_init(&btDeferredWork, btDeferredWorkHandler);

    for (uint8_t peerId = PeerIdFirstHost; peerId <= PeerIdLastHost; peerId++) {
        Peers[peerId].id = peerId;
        Peers[peerId].conn = NULL;
        Peers[peerId].connectionId = ConnectionId_Invalid;
        strcpy(Peers[peerId].name, "host0");
        Peers[peerId].name[4] = '1' + peerId - PeerIdFirstHost;
    }

    err = bt_conn_auth_cb_register(&conn_auth_callbacks);
    if (err) {
        LOG_WRN("Failed to register authorization callbacks.");
    }

    err = bt_conn_auth_info_cb_register(&conn_auth_info_callbacks);
    if (err) {
        LOG_WRN("Failed to register authorization info callbacks.");
    }
}

void num_comp_reply(int passkey) {
    struct bt_conn *conn;


    if (!auth_conn) {
        return;
    }

    conn = auth_conn;

    if (passkey >= 0) {
        bt_conn_auth_passkey_entry(conn, passkey);
        LOG_INF("Sending passkey to conn %s", GetPeerStringByConn(conn));
#if DEVICE_HAS_OLED
        PairingScreen_Feedback("Pairing...");
#endif
    } else {
        conn = unsetAuthConn(true);
#if DEVICE_HAS_OLED
        PairingScreen_Feedback("Pairing failed!");
#endif
    }
}

uint8_t BtConn_UnusedPeripheralConnectionCount() {
    uint8_t count = ACTUAL_PERIPHERAL_CONNECTION_COUNT;

    for (uint8_t peerId = PeerIdFirstHost; peerId <= PeerIdLastHost; peerId++) {
        if (Peers[peerId].conn && count > 0) {
            count--;
        }
    }
    if (auth_conn && count > 0) {
        count--;
    }
    return count;
}

// Unused in left half
ATTR_UNUSED static void disconnectOldestHost() {
    uint32_t oldestSwitchover = UINT32_MAX;
    uint8_t oldestPeerId = PeerIdUnknown;
    for (uint8_t peerId = PeerIdFirstHost; peerId <= PeerIdLastHost; peerId++) {
        if (Peers[peerId].conn && Peers[peerId].lastSwitchover < oldestSwitchover) {
            oldestSwitchover = Peers[peerId].lastSwitchover;
            oldestPeerId = peerId;
        }
    }

    if (oldestPeerId != PeerIdUnknown) {
        LOG_INF("Disconnecting oldest host %d", oldestPeerId);
        safeDisconnect(Peers[oldestPeerId].conn, BT_REASON_NOT_SELECTED);
    }
}

ATTR_UNUSED static void disconnectAllHids() {
    for (uint8_t peerId = PeerIdFirstHost; peerId <= PeerIdLastHost; peerId++) {
        if (Peers[peerId].conn && Connections_Type(Peers[peerId].connectionId) == ConnectionType_BtHid) {
            safeDisconnect(Peers[peerId].conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        }
    }
}

void BtConn_ReserveConnections() {
#if DEVICE_IS_UHK80_RIGHT
    // We reserve a slot for the selected host while it is a BLE target we have
    // not reached yet.
    bool needToReach = Connections_IsSelectedConnecting();
    connection_state_t hostState = Connections_GetState(CurrentHostConnectionId);

    if (needToReach) {
        // clear filters and restart advertising
        BtAdvertise_Stop();

        BtConn_DisconnectAllUnidentified();

        uint8_t unusedConnectionCount = BtConn_UnusedPeripheralConnectionCount();

        if (unusedConnectionCount == 0) {
            disconnectOldestHost();
            // Advertising will get started when the host actually gets disconnected
        } else {
            BtManager_StartScanningAndAdvertisingAsync(false, "ReserveConnections");
        }
        WIDGET_REFRESH(&TargetWidget);
    } else {
        // TODO: what should we do if the selected connection is connected but not ready?
        // Is this even a legal code path?
        // Just log for now.
        if (hostState == ConnectionState_Connected) {
            LOG_WRN("Selected host is connected but not yet ready in ReserveConnections. Waiting...");
        }
    }
#endif
}

void Bt_SetEnabled(bool enabled) {
    Cfg.Bt_Enabled = enabled;

    if (enabled) {
        LOG_WRN("Starting bluetooth on request.");
        BtManager_StartBt();
    } else {
        LOG_WRN("Shutting down bluetooth on request!");
        BtManager_StopBt();
        BtConn_DisconnectAll();
    }
}

uint8_t BtConn_ConnectedHidCount(const bt_addr_le_t* excludeAddr) {
    uint8_t connectedHids = 0;
    for (uint8_t peerId = PeerIdFirstHost; peerId <= PeerIdLastHost; peerId++) {
        if (Peers[peerId].conn && Connections_Type(Peers[peerId].connectionId) == ConnectionType_BtHid) {
            if (excludeAddr == NULL || !BtAddrEq(excludeAddr, &Peers[peerId].addr)) {
                    connectedHids++;
            }
        }
    }
    return connectedHids;
}

