#include "chboot_config.h"
#include "port_ch585_ble.h"

#if CHBOOT_TRANS_BLE_ENABLE

#include <string.h>

#define SAFEOPERATE __asm__ volatile("fence.i" ::: "memory")
#ifdef __STRICT_ANSI__
#define asm __asm__
#endif
#include "CH58x_common.h"
#ifdef __STRICT_ANSI__
#undef asm
#endif
#include "CH58xBLE_LIB.h"
#include "chboot_port.h"

#define BLE_HEAP_SIZE (12U * 1024U)
#define BLE_RX_SIZE 4096U
#define BLE_HANDLE_NONE GAP_CONNHANDLE_INIT
#define BLE_ATT_OVERHEAD 3U
#define BLE_L2CAP_OVERHEAD 4U
#define BLE_PERIPHERAL_COUNT 1U
#define BLE_CONN_MIN 6U
#define BLE_CONN_MAX 12U
/* The supervision window covers software P-256 and CodeFlash operations. */
#define BLE_CONN_TIMEOUT 3000U
#define BLE_UPDATE_CONN_EVT 0x0001U
#define BLE_UPDATE_PHY_EVT 0x0002U
#define BLE_CALIBRATE_EVT 0x0004U
#define BLE_CALIBRATE_START_MS 500U
#define BLE_CALIBRATE_PERIOD_MS 120000U
#define BLE_CLOSE_TIMEOUT_MS 250U

#define UUID16(value) { (uint8_t)(value), (uint8_t)((value) >> 8) }

extern void LLE_IRQHandler(void);
uint32_t g_LLE_IRQLibHandlerLocation;

static uint32_t heap[BLE_HEAP_SIZE / sizeof(uint32_t)] __attribute__((aligned(4)));
static struct {
    bool initialized;
    bool active;
    bool linked;
    uint16_t connection;
    tmosTaskID task;
    uint16_t head;
    uint16_t used;
    uint8_t rx[BLE_RX_SIZE];
} ble;

static const uint8_t service_uuid[] = UUID16(CHBOOT_CH585_BLE_SERVICE_UUID);
static const uint8_t rx_uuid[] = UUID16(CHBOOT_CH585_BLE_RX_UUID);
static const uint8_t tx_uuid[] = UUID16(CHBOOT_CH585_BLE_TX_UUID);
static gattAttrType_t service_type = { ATT_BT_UUID_SIZE, service_uuid };
static uint8_t rx_props = GATT_PROP_WRITE_NO_RSP | GATT_PROP_WRITE;
static uint8_t tx_props = GATT_PROP_NOTIFY;
static uint8_t rx_value;
static uint8_t tx_value;
static gattCharCfg_t tx_cccd[BLE_PERIPHERAL_COUNT];

enum {
    ATTR_SERVICE,
    ATTR_RX_DESC,
    ATTR_RX_VALUE,
    ATTR_TX_DESC,
    ATTR_TX_VALUE,
    ATTR_TX_CCCD
};

static gattAttribute_t attributes[] = {
    [ATTR_SERVICE] = { { ATT_BT_UUID_SIZE, primaryServiceUUID }, GATT_PERMIT_READ, 0U,
                       (uint8_t *)&service_type },
    [ATTR_RX_DESC] = { { ATT_BT_UUID_SIZE, characterUUID }, GATT_PERMIT_READ, 0U, &rx_props },
    [ATTR_RX_VALUE] = { { ATT_BT_UUID_SIZE, rx_uuid }, GATT_PERMIT_WRITE, 0U, &rx_value },
    [ATTR_TX_DESC] = { { ATT_BT_UUID_SIZE, characterUUID }, GATT_PERMIT_READ, 0U, &tx_props },
    [ATTR_TX_VALUE] = { { ATT_BT_UUID_SIZE, tx_uuid }, 0U, 0U, &tx_value },
    [ATTR_TX_CCCD] = { { ATT_BT_UUID_SIZE, clientCharCfgUUID }, GATT_PERMIT_READ | GATT_PERMIT_WRITE,
                       0U, (uint8_t *)tx_cccd }
};

static bStatus_t write_attribute(uint16_t connection, gattAttribute_t *attr, uint8_t *value,
                                 uint16_t len, uint16_t offset, uint8_t method)
{
    uint16_t tail;
    uint16_t first;

    if (!ble.active || !ble.linked || connection != ble.connection) {
        return ATT_ERR_WRITE_NOT_PERMITTED;
    }
    if (attr->handle == attributes[ATTR_TX_CCCD].handle) {
        return GATTServApp_ProcessCCCWriteReq(connection, attr, value, len, offset, GATT_CLIENT_CFG_NOTIFY);
    }
    if (attr->handle != attributes[ATTR_RX_VALUE].handle) {
        return ATT_ERR_WRITE_NOT_PERMITTED;
    }
    if (method != ATT_WRITE_REQ && method != ATT_WRITE_CMD) {
        return ATT_ERR_ATTR_NOT_LONG;
    }
    if (offset != 0U) {
        return ATT_ERR_INVALID_OFFSET;
    }
    if (len > CHBOOT_CH585_BLE_MTU) {
        return ATT_ERR_INVALID_VALUE_SIZE;
    }
    if (len > BLE_RX_SIZE - ble.used) {
        return ATT_ERR_INSUFFICIENT_RESOURCES;
    }
    tail = (uint16_t)((ble.head + ble.used) % BLE_RX_SIZE);
    first = len < BLE_RX_SIZE - tail ? len : (uint16_t)(BLE_RX_SIZE - tail);
    memcpy(ble.rx + tail, value, first);
    memcpy(ble.rx, value + first, len - first);
    ble.used += len;
    return SUCCESS;
}

static gattServiceCBs_t service_callbacks = {
    .pfnWriteAttrCB = write_attribute
};

static bStatus_t advertise(uint8_t enable)
{
    return GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, sizeof(enable), &enable);
}

static void role_changed(gapRole_States_t state, gapRoleEvent_t *event)
{
    if (event == NULL) {
        return;
    }
    if (event->gap.opcode == GAP_LINK_ESTABLISHED_EVENT && event->gap.hdr.status == SUCCESS) {
        uint16_t handle = event->linkCmpl.connectionHandle;

        if (!ble.active || ble.linked) {
            (void)GAPRole_TerminateLink(handle);
            return;
        }
        ble.connection = handle;
        ble.linked = true;
        ble.head = 0U;
        ble.used = 0U;
        GATTServApp_InitCharCfg(handle, tx_cccd);
        (void)tmos_start_task(ble.task, BLE_UPDATE_CONN_EVT, MS1_TO_SYSTEM_TIME(100U));
        (void)tmos_start_task(ble.task, BLE_UPDATE_PHY_EVT, MS1_TO_SYSTEM_TIME(200U));
    } else if (event->gap.opcode == GAP_LINK_TERMINATED_EVENT && ble.linked &&
               event->linkTerminate.connectionHandle == ble.connection) {
        GATTServApp_InitCharCfg(ble.connection, tx_cccd);
        (void)tmos_stop_task(ble.task, BLE_UPDATE_CONN_EVT);
        (void)tmos_stop_task(ble.task, BLE_UPDATE_PHY_EVT);
        ble.connection = BLE_HANDLE_NONE;
        ble.linked = false;
        ble.head = 0U;
        ble.used = 0U;
        if (ble.active) {
            (void)advertise(TRUE);
        }
    } else if ((state & GAPROLE_STATE_ADV_MASK) == GAPROLE_STARTED && ble.active) {
        (void)advertise(TRUE);
    }
}

static gapRolesCBs_t role_callbacks = { .pfnStateChange = role_changed };
static gapBondCBs_t bond_callbacks;

static void calibrate_oscillator(void)
{
    Calibration_LSI(Level_64);
}

static tmosEvents process_events(tmosTaskID task, tmosEvents events)
{
    uint8_t *msg;

    if ((events & SYS_EVENT_MSG) != 0U) {
        while ((msg = tmos_msg_receive(task)) != NULL) {
            (void)tmos_msg_deallocate(msg);
        }
    }
    if (ble.active && (events & BLE_CALIBRATE_EVT) != 0U) {
        BLE_RegInit();
        calibrate_oscillator();
        (void)tmos_start_task(task, BLE_CALIBRATE_EVT, MS1_TO_SYSTEM_TIME(BLE_CALIBRATE_PERIOD_MS));
    }
    if (ble.active && ble.linked) {
        if ((events & BLE_UPDATE_CONN_EVT) != 0U) {
            (void)GAPRole_PeripheralConnParamUpdateReq(ble.connection, BLE_CONN_MIN, BLE_CONN_MAX,
                                                      0U, BLE_CONN_TIMEOUT, task);
        }
        if ((events & BLE_UPDATE_PHY_EVT) != 0U) {
            (void)GAPRole_UpdatePHY(ble.connection, 0U, GAP_PHY_BIT_LE_2M, GAP_PHY_BIT_LE_2M, 0U);
        }
    }
    return 0U;
}

static uint8_t tx_power(void)
{
    static const struct {
        int8_t dbm;
        uint8_t reg;
    } levels[] = {
        { -20, LL_TX_PWR_MINUS_20_DBM }, { -15, LL_TX_PWR_MINUS_15_DBM },
        { -10, LL_TX_PWR_MINUS_10_DBM }, { -8, LL_TX_PWR_MINUS_8_DBM },
        { -5, LL_TX_PWR_MINUS_5_DBM }, { -3, LL_TX_PWR_MINUS_3_DBM },
        { -1, LL_TX_PWR_MINUS_1_DBM }, { 0, LL_TX_PWR_0_DBM },
        { 1, LL_TX_PWR_1_DBM }, { 2, LL_TX_PWR_2_DBM },
        { 3, LL_TX_PWR_3_DBM }, { 4, LL_TX_PWR_4_DBM }
    };
    const int requested = CHBOOT_TRANS_BLE_TX_POWER_DBM;
    unsigned i = 0U;

    while (i + 1U < sizeof(levels) / sizeof(levels[0]) &&
           levels[i].dbm + levels[i + 1U].dbm <= 2 * requested) {
        ++i;
    }
    return levels[i].reg;
}

__HIGH_CODE __INTERRUPT void BB_IRQHandler(void)
{
    BB_IRQLibHandler();
}

static uint16_t sample_temperature(void)
{
    const uint8_t touch = R8_TKEY_CFG;
    const uint8_t sensor = R8_TEM_SENSOR;
    const uint8_t channel = R8_ADC_CHANNEL;
    const uint8_t config = R8_ADC_CFG;
    const uint8_t gain = R8_ADC_CONVERT & RB_ADC_PGA_GAIN2;
    uint16_t sample;

    ADC_InterTSSampInit();
    R8_ADC_CONVERT |= RB_ADC_START;
    while ((R8_ADC_CONVERT & RB_ADC_START) != 0U) {
    }
    sample = R16_ADC_DATA;
    R8_ADC_CFG = config;
    R8_ADC_CHANNEL = channel;
    R8_ADC_CONVERT |= gain;
    R8_TEM_SENSOR = sensor;
    R8_TKEY_CFG = touch;
    return sample;
}

static void radio_clock(bool enable)
{
    sys_safe_access_enable();
    if (enable) {
        R8_SLP_CLK_OFF1 &= (uint8_t)~RB_SLP_CLK_BLE;
    } else {
        R8_SLP_CLK_OFF1 |= RB_SLP_CLK_BLE;
    }
    sys_safe_access_disable();
}

static void radio_irqs(FunctionalState enable)
{
    /* The stack owns the BLEB fast vector. BLEL uses the startup vector table. */
    if (enable == ENABLE) {
        PFIC_EnableIRQ(BLEB_IRQn);
        PFIC_EnableIRQ(BLEL_IRQn);
    } else {
        PFIC_DisableIRQ(BLEB_IRQn);
        PFIC_DisableIRQ(BLEL_IRQn);
        PFIC_ClearPendingIRQ(BLEB_IRQn);
        PFIC_ClearPendingIRQ(BLEL_IRQn);
    }
}

static chboot_err_t stack_init(void)
{
    uint8_t mac[B_ADDR_LEN] __attribute__((aligned(4)));
    bleConfig_t cfg = {
        .MEMAddr = (uintptr_t)heap,
        .MEMLen = sizeof(heap),
        .BufNumber = 12U,
        .BufMaxLen = CHBOOT_CH585_BLE_MTU + BLE_ATT_OVERHEAD + BLE_L2CAP_OVERHEAD,
        .TxNumEvent = 8U,
        .RxNumEvent = 8U,
        .ConnectNumber = BLE_PERIPHERAL_COUNT,
        .srandCB = SYS_GetSysTickCnt,
        .tsCB = sample_temperature,
        .rcCB = calibrate_oscillator
    };

    if (memcmp(VER_LIB, VER_FILE, sizeof(VER_FILE) - 1U) != 0) {
        return CHBOOT_ERR_UNSUPPORTED;
    }
    if (GetMACAddress(mac) != 0U) {
        return CHBOOT_ERR_IO;
    }
    memcpy(cfg.MacAddr, mac, sizeof(mac));
    cfg.TxPower = tx_power();
    g_LLE_IRQLibHandlerLocation = (uintptr_t)LLE_IRQLibHandler;
    PFIC_SetPriority(BLEL_IRQn, 0xF0U);
    radio_clock(true);
    sys_safe_access_enable();
    R8_CK32K_CONFIG = (R8_CK32K_CONFIG & (uint8_t)~(RB_CLK_OSC32K_XT | RB_CLK_XT32K_PON)) |
        RB_CLK_INT32K_PON;
    sys_safe_access_disable();
    LSECFG_Current(LSE_RCur_100);
    calibrate_oscillator();
    /* The DFU radio stays awake, so TMOS can use the HSE timebase. */
    if (BLE_LibInit(&cfg) != SUCCESS || TMOS_TimerInit(NULL) != SUCCESS ||
        GAPRole_PeripheralInit() != SUCCESS) {
        return CHBOOT_ERR_IO;
    }
    radio_irqs(ENABLE);
    return CHBOOT_OK;
}

static chboot_err_t service_init(void)
{
    static uint8_t advert[] = {
        2U, GAP_ADTYPE_FLAGS, GAP_ADTYPE_FLAGS_GENERAL | GAP_ADTYPE_FLAGS_BREDR_NOT_SUPPORTED,
        3U, GAP_ADTYPE_16BIT_COMPLETE, (uint8_t)CHBOOT_CH585_BLE_SERVICE_UUID,
        (uint8_t)(CHBOOT_CH585_BLE_SERVICE_UUID >> 8)
    };
    static const char name[] = CHBOOT_TRANS_BLE_DEVICE_NAME;
    uint8_t gatt_name[GAP_DEVICE_NAME_LEN] = { 0 };
    uint8_t scan_rsp[31];
    uint32_t adv_ms = CHBOOT_TRANS_BLE_ADV_INTERVAL_MS;
    uint16_t adv_units = adv_ms < 20U ? 32U : adv_ms > 10240U ? 16384U : (uint16_t)((adv_ms * 8U + 4U) / 5U);
    uint16_t name_len = sizeof(name) - 1U;
    uint16_t min_interval = BLE_CONN_MIN;
    uint16_t max_interval = BLE_CONN_MAX;
    uint8_t pairing = GAPBOND_PAIRING_MODE_NO_PAIRING;

    if (name_len > sizeof(gatt_name)) {
        name_len = sizeof(gatt_name);
    }
    memcpy(gatt_name, name, name_len);
    scan_rsp[0] = (uint8_t)(name_len + 1U);
    scan_rsp[1] = name_len == sizeof(name) - 1U ? GAP_ADTYPE_LOCAL_NAME_COMPLETE : GAP_ADTYPE_LOCAL_NAME_SHORT;
    memcpy(scan_rsp + 2U, name, name_len);
    ble.connection = BLE_HANDLE_NONE;
    ble.task = TMOS_ProcessEventRegister(process_events);
    GATTServApp_InitCharCfg(INVALID_CONNHANDLE, tx_cccd);
    if (ble.task == INVALID_TASK_ID ||
        GGS_AddService(GATT_ALL_SERVICES) != SUCCESS ||
        GATTServApp_AddService(GATT_ALL_SERVICES) != SUCCESS ||
        GATTServApp_RegisterService(attributes, GATT_NUM_ATTRS(attributes),
                                    GATT_MAX_ENCRYPT_KEY_SIZE, &service_callbacks) != SUCCESS ||
        GGS_SetParameter(GGS_DEVICE_NAME_ATT, sizeof(gatt_name), gatt_name) != SUCCESS ||
        GAP_SetParamValue(TGAP_DISC_ADV_INT_MIN, adv_units) != SUCCESS ||
        GAP_SetParamValue(TGAP_DISC_ADV_INT_MAX, adv_units) != SUCCESS ||
        GAPRole_SetParameter(GAPROLE_ADVERT_DATA, sizeof(advert), advert) != SUCCESS ||
        GAPRole_SetParameter(GAPROLE_SCAN_RSP_DATA, name_len + 2U, scan_rsp) != SUCCESS ||
        GAPRole_SetParameter(GAPROLE_MIN_CONN_INTERVAL, sizeof(min_interval), &min_interval) != SUCCESS ||
        GAPRole_SetParameter(GAPROLE_MAX_CONN_INTERVAL, sizeof(max_interval), &max_interval) != SUCCESS ||
        GAPBondMgr_SetParameter(GAPBOND_PERI_PAIRING_MODE, sizeof(pairing), &pairing) != SUCCESS) {
        return CHBOOT_ERR_IO;
    }
    ble.active = true;
    if (advertise(TRUE) != SUCCESS ||
        GAPRole_PeripheralStartDevice(ble.task, &bond_callbacks, &role_callbacks) != SUCCESS) {
        ble.active = false;
        return CHBOOT_ERR_IO;
    }
    return CHBOOT_OK;
}

static int ble_init(void *ctx)
{
    chboot_err_t err;

    (void)ctx;
    if (ble.active) {
        return CHBOOT_OK;
    }
    if (ble.initialized) {
        radio_clock(true);
        radio_irqs(ENABLE);
        ble.active = true;
        err = advertise(TRUE) == SUCCESS ? CHBOOT_OK : CHBOOT_ERR_IO;
    } else {
        err = stack_init();
        if (err == CHBOOT_OK) {
            err = service_init();
            ble.initialized = err == CHBOOT_OK;
        }
    }
    if (err == CHBOOT_OK) {
        (void)tmos_start_task(ble.task, BLE_CALIBRATE_EVT, MS1_TO_SYSTEM_TIME(BLE_CALIBRATE_START_MS));
        return CHBOOT_OK;
    }
    ble.active = false;
    radio_irqs(DISABLE);
    radio_clock(false);
    return err;
}

static void ble_deinit(void *ctx)
{
    uint32_t start;

    (void)ctx;
    if (!ble.active) {
        return;
    }
    ble.active = false;
    (void)tmos_stop_task(ble.task, BLE_CALIBRATE_EVT);
    (void)advertise(FALSE);
    TMOS_SystemProcess();
    start = chboot_port_get_tick_ms();
    while (ble.linked && LL_GetNumberOfUnAckPacket(ble.connection) != 0U &&
           chboot_port_get_tick_ms() - start < BLE_CLOSE_TIMEOUT_MS) {
        TMOS_SystemProcess();
        chboot_port_wdg_feed();
    }
    if (ble.linked) {
        (void)GAPRole_TerminateLink(ble.connection);
        start = chboot_port_get_tick_ms();
        while (ble.linked && chboot_port_get_tick_ms() - start < BLE_CLOSE_TIMEOUT_MS) {
            TMOS_SystemProcess();
            chboot_port_wdg_feed();
        }
    }
    ble.head = 0U;
    ble.used = 0U;
    radio_irqs(DISABLE);
    radio_clock(false);
}

static int ble_send(void *ctx, const uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    const uint32_t start = chboot_port_get_tick_ms();
    gattMsg_t msg;
    attHandleValueNoti_t *notification = &msg.handleValueNoti;
    uint16_t mtu;
    bStatus_t result;

    (void)ctx;
    if (len == 0U) {
        return 0;
    }
    if (buf == NULL || !ble.active) {
        return CHBOOT_ERR_PARAM;
    }
    do {
        TMOS_SystemProcess();
        if (!ble.linked || (GATTServApp_ReadCharCfg(ble.connection, tx_cccd) & GATT_CLIENT_CFG_NOTIFY) == 0U) {
            return CHBOOT_ERR_TIMEOUT;
        }
        mtu = ATT_GetMTU(ble.connection);
        mtu = mtu > BLE_ATT_OVERHEAD ? mtu - BLE_ATT_OVERHEAD : ATT_MTU_SIZE - BLE_ATT_OVERHEAD;
        if (mtu > CHBOOT_CH585_BLE_MTU) {
            mtu = CHBOOT_CH585_BLE_MTU;
        }
        notification->handle = attributes[ATTR_TX_VALUE].handle;
        notification->len = len < mtu ? (uint16_t)len : mtu;
        notification->pValue = GATT_bm_alloc(ble.connection, ATT_HANDLE_VALUE_NOTI, notification->len, NULL, 0U);
        if (notification->pValue != NULL) {
            memcpy(notification->pValue, buf, notification->len);
            result = GATT_Notification(ble.connection, notification, FALSE);
            if (result == SUCCESS) {
                return notification->len;
            }
            GATT_bm_free(&msg, ATT_HANDLE_VALUE_NOTI);
            if (result == bleNotConnected) {
                return CHBOOT_ERR_TIMEOUT;
            }
        }
        chboot_port_wdg_feed();
    } while (chboot_port_get_tick_ms() - start < timeout_ms);
    return CHBOOT_ERR_TIMEOUT;
}

static int ble_recv(void *ctx, uint8_t *buf, size_t max_len, uint32_t timeout_ms)
{
    const uint32_t start = chboot_port_get_tick_ms();
    size_t len;
    size_t first;

    (void)ctx;
    if (max_len == 0U) {
        return 0;
    }
    if (buf == NULL || !ble.active) {
        return CHBOOT_ERR_PARAM;
    }
    do {
        TMOS_SystemProcess();
        /* Drain queued ATT responses before handing RX to the DFU protocol. */
        if (ble.used != 0U && LL_GetNumberOfUnAckPacket(ble.connection) == 0U) {
            len = max_len < ble.used ? max_len : ble.used;
            first = len < BLE_RX_SIZE - ble.head ? len : BLE_RX_SIZE - ble.head;
            memcpy(buf, ble.rx + ble.head, first);
            memcpy(buf + first, ble.rx, len - first);
            ble.head = (uint16_t)((ble.head + len) % BLE_RX_SIZE);
            ble.used -= (uint16_t)len;
            return (int)len;
        }
        chboot_port_wdg_feed();
    } while (chboot_port_get_tick_ms() - start < timeout_ms);
    return 0;
}

void ch585_ble_process(void)
{
    if (ble.active) {
        TMOS_SystemProcess();
    }
}

bool ch585_ble_is_active(void)
{
    return ble.active;
}

const chboot_link_ops_t g_chboot_link_ble_gatt = {
    .name = "ble_gatt",
    .max_mtu = CHBOOT_CH585_BLE_MTU,
    .channel = CHBOOT_CHANNEL_BLE,
    .init = ble_init,
    .deinit = ble_deinit,
    .send = ble_send,
    .recv = ble_recv
};

#endif
