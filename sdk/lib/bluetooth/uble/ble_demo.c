/**
  ******************************************************************************
  * @file    sdk\lib\bluetooth\uble
  * @author  TAIXIN-SEMI Application Team
  * @version V2.0.0
  * @date    03-07-2025
  * @brief   This file contains three BLE configuration network features.
  ******************************************************************************
  * @attention
  *
  * COPYRIGHT 2023 TAIXIN-SEMI
  *
  ******************************************************************************
  */ 

/* Includes ------------------------------------------------------------------*/
#include "lib/bluetooth/uble/ble_demo.h"
#include "lib/umac/ieee80211.h"
#include "lib/lmac/hgic.h"
#include "syscfg.h"

/* -------------------------------------------------------------------------- */
/*                     ESP BluFi 协议定义 (0xFFFF / 0xFF01 / 0xFF02)          */
/* -------------------------------------------------------------------------- */
#define BLUFI_SERVICE_UUID          0xFFFF
#define BLUFI_CHAR_WRITE_UUID       0xFF01
#define BLUFI_CHAR_NOTIFY_UUID      0xFF02

#define BLUFI_TYPE_CTRL             0x00
#define BLUFI_TYPE_DATA             0x01

/* CTRL subtypes */
#define BLUFI_CTRL_ACK              0x00
#define BLUFI_CTRL_SET_SEC_MODE     0x01
#define BLUFI_CTRL_SET_WIFI_OPMODE  0x02
#define BLUFI_CTRL_CONN_TO_AP       0x03
#define BLUFI_CTRL_DISCONN_FROM_AP  0x04
#define BLUFI_CTRL_GET_WIFI_STATUS  0x05
#define BLUFI_CTRL_GET_VERSION      0x07
#define BLUFI_CTRL_DISCONNECT_BLE   0x08
#define BLUFI_CTRL_GET_WIFI_LIST    0x09

/* DATA subtypes */
#define BLUFI_DATA_STA_SSID         0x02
#define BLUFI_DATA_STA_PASSWD       0x03
#define BLUFI_DATA_WIFI_REP         0x0F
#define BLUFI_DATA_REPLY_VERSION    0x10
#define BLUFI_DATA_WIFI_LIST        0x11
#define BLUFI_DATA_ERROR_INFO       0x12

/* Frame control bits */
#define BLUFI_FC_ENC                0x01
#define BLUFI_FC_CHECK              0x02
#define BLUFI_FC_DIR_E2P            0x04
#define BLUFI_FC_REQ_ACK            0x08
#define BLUFI_FC_FRAG               0x10

/* 兼容默认 23B BLE MTU: 4B 帧头 + 2B 分包剩余总长 + 14B 负载 = 20B */
#define BLUFI_FRAG_MAX_PAYLOAD      14
#define BLUFI_RX_FRAG_BUF_SIZE      128
#define BLUFI_SCAN_MAX_AP           15

struct blufi_state {
    uint8  send_seq;
    uint8  opmode;          /* 1 = STA */
    uint8  scan_pending;
    uint8  connecting;
    uint16 frag_len;
    uint8  frag_buf[BLUFI_RX_FRAG_BUF_SIZE];
    char   ssid[SSID_MAX_LEN + 1];
    char   passwd[PASSWD_MAX_LEN + 1];
};

static struct blufi_state g_blufi = {
    .opmode = 1,
};

static char g_blufi_dev_name[16] = "BLUFI_TXW82X";

static uint16 blufi_crc16_be(const uint8 *data, uint32 len)
{
    uint16 crc = 0;
    for (uint32 i = 0; i < len; i++) {
        crc ^= ((uint16)data[i] << 8);
        for (uint8 b = 0; b < 8; b++) {
            if (crc & 0x8000) {
                crc = (uint16)((crc << 1) ^ 0x1021);
            } else {
                crc = (uint16)(crc << 1);
            }
        }
    }
    return crc;
}

static inline uint8 blufi_build_type(uint8 frame_type, uint8 subtype)
{
    return (uint8)(((subtype & 0x3F) << 2) | (frame_type & 0x03));
}

static int32 blufi_notify_raw(const uint8 *pkt, uint32 len)
{
    int32 hdl = uble_uuid_2hdl(BLUFI_CHAR_NOTIFY_UUID, 16);
    if (hdl <= 0) {
        hdl = 10;
    }
    return uble_gatt_notify((uint16)hdl, (uint8 *)pkt, (int32)len);
}

static void blufi_send_frame(uint8 frame_type, uint8 subtype, const uint8 *payload, uint32 len)
{
    uint8 type_byte = blufi_build_type(frame_type, subtype);
    uint8 pkt[4 + 2 + BLUFI_FRAG_MAX_PAYLOAD];

    if (!payload || len == 0) {
        pkt[0] = type_byte;
        pkt[1] = BLUFI_FC_DIR_E2P;
        pkt[2] = g_blufi.send_seq++;
        pkt[3] = 0;
        blufi_notify_raw(pkt, 4);
        return;
    }

    uint32 offset = 0;
    while (offset < len) {
        uint32 remain = len - offset;
        uint8  fc = BLUFI_FC_DIR_E2P;
        uint32 chunk_len;

        if (remain > BLUFI_FRAG_MAX_PAYLOAD) {
            fc |= BLUFI_FC_FRAG;
            pkt[0] = type_byte;
            pkt[1] = fc;
            pkt[2] = g_blufi.send_seq++;
            pkt[3] = (uint8)(2 + BLUFI_FRAG_MAX_PAYLOAD);
            pkt[4] = (uint8)(remain & 0xFF);
            pkt[5] = (uint8)((remain >> 8) & 0xFF);
            os_memcpy(pkt + 6, payload + offset, BLUFI_FRAG_MAX_PAYLOAD);
            chunk_len = 4 + 2 + BLUFI_FRAG_MAX_PAYLOAD;
            offset += BLUFI_FRAG_MAX_PAYLOAD;
        } else {
            pkt[0] = type_byte;
            pkt[1] = fc;
            pkt[2] = g_blufi.send_seq++;
            pkt[3] = (uint8)remain;
            os_memcpy(pkt + 4, payload + offset, remain);
            chunk_len = 4 + remain;
            offset = len;
        }

        if (blufi_notify_raw(pkt, chunk_len) < 0) {
            break;
        }
        if (offset < len) {
            os_sleep_ms(10);
        }
    }
}

static void blufi_send_ack(uint8 seq)
{
    blufi_send_frame(BLUFI_TYPE_CTRL, BLUFI_CTRL_ACK, &seq, 1);
}

void blufi_reset(void)
{
    g_blufi.send_seq = 0;
    g_blufi.opmode = 1;
    g_blufi.scan_pending = 0;
    g_blufi.connecting = 0;
    g_blufi.frag_len = 0;
    g_blufi.ssid[0] = '\0';
    g_blufi.passwd[0] = '\0';
}

uint8 blufi_is_scan_pending(void)
{
    return g_blufi.scan_pending;
}

uint8 blufi_is_connecting(void)
{
    return g_blufi.connecting;
}

void blufi_set_connecting(uint8 connecting)
{
    g_blufi.connecting = connecting ? 1 : 0;
}

void blufi_send_wifi_report(uint8 is_connected)
{
    uint8 buf[3 + 2 + SSID_MAX_LEN];
    uint32 pos = 0;
    const char *ssid = g_blufi.ssid[0] ? g_blufi.ssid : (const char *)sys_cfgs.ssid;

    buf[pos++] = g_blufi.opmode ? g_blufi.opmode : 1;
    buf[pos++] = is_connected ? 0 : 1;  /* 0=STA已连接, 1=未连接 */
    buf[pos++] = 0;                     /* softap_conn_num */

    if (is_connected && ssid[0] != '\0') {
        uint32 ssid_len = os_strlen(ssid);
        if (ssid_len > SSID_MAX_LEN) {
            ssid_len = SSID_MAX_LEN;
        }
        buf[pos++] = BLUFI_DATA_STA_SSID;
        buf[pos++] = (uint8)ssid_len;
        os_memcpy(buf + pos, ssid, ssid_len);
        pos += ssid_len;
    }

    blufi_send_frame(BLUFI_TYPE_DATA, BLUFI_DATA_WIFI_REP, buf, pos);
}

void blufi_send_wifi_list(void)
{
    struct hgic_bss_info *bsslist = NULL;
    uint8 *payload = NULL;
    const uint32 payload_cap = BLUFI_SCAN_MAX_AP * (2 + SSID_MAX_LEN);
    uint32 pos = 0;
    uint8  count = 0;
    int32  cnt;

    g_blufi.scan_pending = 0;
    bsslist = (struct hgic_bss_info *)os_zalloc(sizeof(struct hgic_bss_info) * 20);
    payload = (uint8 *)os_zalloc(payload_cap);
    if (!bsslist || !payload) {
        os_printf(KERN_ERR"blufi: alloc scan buf failed\r\n");
        if (bsslist) os_free(bsslist);
        if (payload) os_free(payload);
        blufi_send_frame(BLUFI_TYPE_DATA, BLUFI_DATA_WIFI_LIST, NULL, 0);
        return;
    }

    cnt = ieee80211_get_bsslist(bsslist, 20, 0);
    if (cnt <= 0) {
        os_free(bsslist);
        os_free(payload);
        blufi_send_frame(BLUFI_TYPE_DATA, BLUFI_DATA_WIFI_LIST, NULL, 0);
        return;
    }

    for (int32 i = 0; i < cnt && count < BLUFI_SCAN_MAX_AP; i++) {
        uint32 ssid_len = 0;
        while (ssid_len < sizeof(bsslist[i].ssid) && bsslist[i].ssid[ssid_len] != '\0') {
            ssid_len++;
        }
        if (ssid_len == 0) {
            continue;
        }

        /* 按 SSID 去重 */
        uint8 dup = 0;
        for (int32 j = 0; j < i; j++) {
            if (os_strncmp((const char *)bsslist[j].ssid, (const char *)bsslist[i].ssid, sizeof(bsslist[i].ssid)) == 0) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }

        if (pos + 2 + ssid_len > payload_cap) {
            break;
        }

        int8 rssi = bsslist[i].signal;
        if (rssi > 0) {
            rssi = -rssi;
        }
        payload[pos++] = (uint8)(ssid_len + 1);
        payload[pos++] = (uint8)rssi;
        os_memcpy(payload + pos, bsslist[i].ssid, ssid_len);
        pos += ssid_len;
        count++;
    }

    os_printf(KERN_NOTICE"blufi: send wifi list (%d APs, %u bytes)\r\n", count, pos);
    blufi_send_frame(BLUFI_TYPE_DATA, BLUFI_DATA_WIFI_LIST, payload, pos);
    os_free(bsslist);
    os_free(payload);
}

static void blufi_handle_rx(const uint8 *raw, int32 len)
{
    if (!raw || len < 4) {
        return;
    }

    uint8 type_byte = raw[0];
    uint8 fc        = raw[1];
    uint8 seq       = raw[2];
    uint8 data_len  = raw[3];
    uint8 has_check = (fc & BLUFI_FC_CHECK) ? 1 : 0;
    int32 expect    = 4 + data_len + (has_check ? 2 : 0);

    if (len < expect) {
        os_printf(KERN_WARNING"blufi: short packet len=%d expect=%d\r\n", len, expect);
        return;
    }

    if (has_check) {
        uint16 calc = blufi_crc16_be(raw + 2, 2 + data_len);
        uint16 pkt_crc = (uint16)raw[4 + data_len] | ((uint16)raw[5 + data_len] << 8);
        if (calc != pkt_crc) {
            uint8 err = 0x01;
            os_printf(KERN_WARNING"blufi: crc mismatch calc=%04x pkt=%04x\r\n", calc, pkt_crc);
            g_blufi.frag_len = 0;
            blufi_send_frame(BLUFI_TYPE_DATA, BLUFI_DATA_ERROR_INFO, &err, 1);
            return;
        }
    }

    if (fc & BLUFI_FC_REQ_ACK) {
        blufi_send_ack(seq);
    }

    if (fc & BLUFI_FC_ENC) {
        uint8 err = 0x02;
        os_printf(KERN_WARNING"blufi: encrypted frame unsupported, disable security in EspBlufi\r\n");
        g_blufi.frag_len = 0;
        blufi_send_frame(BLUFI_TYPE_DATA, BLUFI_DATA_ERROR_INFO, &err, 1);
        return;
    }

    const uint8 *data = raw + 4;
    uint32 payload_len = data_len;

    /* 分包重组 */
    if (fc & BLUFI_FC_FRAG) {
        if (data_len >= 2) {
            uint32 chunk = data_len - 2;
            if (g_blufi.frag_len + chunk <= BLUFI_RX_FRAG_BUF_SIZE) {
                os_memcpy(g_blufi.frag_buf + g_blufi.frag_len, data + 2, chunk);
                g_blufi.frag_len += (uint16)chunk;
            } else {
                os_printf(KERN_ERR"blufi: frag overflow\r\n");
                g_blufi.frag_len = 0;
            }
        }
        return;
    } else if (g_blufi.frag_len > 0) {
        if (g_blufi.frag_len + data_len <= BLUFI_RX_FRAG_BUF_SIZE) {
            os_memcpy(g_blufi.frag_buf + g_blufi.frag_len, data, data_len);
            g_blufi.frag_len += data_len;
            data = g_blufi.frag_buf;
            payload_len = g_blufi.frag_len;
        } else {
            os_printf(KERN_ERR"blufi: frag assemble overflow\r\n");
            g_blufi.frag_len = 0;
            return;
        }
    }

    uint8 frame_type = type_byte & 0x03;
    uint8 subtype    = (type_byte >> 2) & 0x3F;

    if (frame_type == BLUFI_TYPE_CTRL) {
        switch (subtype) {
            case BLUFI_CTRL_GET_VERSION: {
                uint8 ver[2] = { 0x01, 0x04 };
                blufi_send_frame(BLUFI_TYPE_DATA, BLUFI_DATA_REPLY_VERSION, ver, sizeof(ver));
                break;
            }
            case BLUFI_CTRL_SET_SEC_MODE:
                break;
            case BLUFI_CTRL_SET_WIFI_OPMODE:
                if (payload_len >= 1) {
                    g_blufi.opmode = data[0];
                }
                break;
            case BLUFI_CTRL_GET_WIFI_STATUS:
                blufi_send_wifi_report(sys_status.wifi_connected ? 1 : 0);
                break;
            case BLUFI_CTRL_GET_WIFI_LIST:
                os_printf(KERN_NOTICE"blufi: start wifi scan\r\n");
                g_blufi.scan_pending = 1;
                if (ieee80211_scan(sys_cfgs.wifi_mode ? sys_cfgs.wifi_mode : WIFI_MODE_STA, 1, NULL) != 0) {
                    blufi_send_wifi_list();
                }
                break;
            case BLUFI_CTRL_CONN_TO_AP:
                os_memset(sys_cfgs.ssid, 0, sizeof(sys_cfgs.ssid));
                os_memset(sys_cfgs.passwd, 0, sizeof(sys_cfgs.passwd));
                os_strncpy((char *)sys_cfgs.ssid, g_blufi.ssid, SSID_MAX_LEN);
                os_strncpy(sys_cfgs.passwd, g_blufi.passwd, PASSWD_MAX_LEN);
                sys_cfgs.key_mgmt = (g_blufi.passwd[0] != '\0') ? WPA_KEY_MGMT_PSK : WPA_KEY_MGMT_NONE;
                os_printf(KERN_NOTICE"blufi: connect to AP ssid=%s (key_mgmt=%u)\r\n",
                          sys_cfgs.ssid, sys_cfgs.key_mgmt);
                SYSEVT_NEW_BLE_EVT(SYSEVT_BLE_NETWORK_CONFIGURED, 0);
                break;
            case BLUFI_CTRL_DISCONN_FROM_AP:
                g_blufi.connecting = 0;
                ieee80211_iface_stop(WIFI_MODE_STA);
                blufi_send_wifi_report(0);
                break;
            case BLUFI_CTRL_DISCONNECT_BLE:
                os_printf(KERN_NOTICE"blufi: peer requested BLE disconnect\r\n");
                break;
            default:
                break;
        }
    } else if (frame_type == BLUFI_TYPE_DATA) {
        if (subtype == BLUFI_DATA_STA_SSID) {
            uint32 copy_len = payload_len > SSID_MAX_LEN ? SSID_MAX_LEN : payload_len;
            os_memcpy(g_blufi.ssid, data, copy_len);
            g_blufi.ssid[copy_len] = '\0';
            os_printf(KERN_NOTICE"blufi: recv STA_SSID = %s\r\n", g_blufi.ssid);
        } else if (subtype == BLUFI_DATA_STA_PASSWD) {
            uint32 copy_len = payload_len > PASSWD_MAX_LEN ? PASSWD_MAX_LEN : payload_len;
            os_memcpy(g_blufi.passwd, data, copy_len);
            g_blufi.passwd[copy_len] = '\0';
            os_printf(KERN_NOTICE"blufi: recv STA_PASSWD len = %u\r\n", copy_len);
        }
    }

    g_blufi.frag_len = 0;
}

static int32 blufi_gatt_valhdl(const struct uble_value_entry *entry, uint8 read, uint8 *buff, int32 size, uint32 offset)
{
    if (read) {
        return 0;
    }
    blufi_handle_rx(buff, size);
    return 0;
}

static const struct uble_value_entry uble_demo_values[] = {
    { .type = UBLE_VALUE_TYPE_HDL,    .value = blufi_gatt_valhdl, .size = 0,                        .bitoff = 0, .maskbit = 0 },
    { .type = UBLE_VALUE_TYPE_STRING, .value = g_blufi_dev_name,  .size = sizeof(g_blufi_dev_name), .bitoff = 0, .maskbit = 0 },
};

static const struct uble_gatt_data uble_demo_att_table[] = {
    /* Generic Access service (0x1800) */
    { .att_type = 0x2800, .properties = 0,                     .att_value = 0x1800 },
    /* Characteristic: Device Name (0x2A00) */
    { .att_type = 0x2803, .properties = UBLE_GATT_CHARAC_READ, .att_value = 0x2A00 },
    { .att_type = 0x2A00, .properties = 0,                     .att_value = (uint32)&uble_demo_values[1] },
    /* Characteristic: Appearance (0x2A01) */
    { .att_type = 0x2803, .properties = UBLE_GATT_CHARAC_READ, .att_value = 0x2A01 },
    { .att_type = 0x2A01, .properties = 0,                     .att_value = 0 },

    /* ESP BluFi service (0xFFFF) */
    { .att_type = 0x2800, .properties = 0, .att_value = BLUFI_SERVICE_UUID },
    /* Characteristic: Write (0xFF01) */
    { .att_type = 0x2803, .properties = UBLE_GATT_CHARAC_WRITE | UBLE_GATT_CHARAC_WRITE_WITHOUT_RESPONSE, .att_value = BLUFI_CHAR_WRITE_UUID },
    { .att_type = BLUFI_CHAR_WRITE_UUID, .properties = 0, .att_value = (uint32)&uble_demo_values[0] },
    /* Characteristic: Notify (0xFF02) */
    { .att_type = 0x2803, .properties = UBLE_GATT_CHARAC_READ | UBLE_GATT_CHARAC_NOTIFY, .att_value = BLUFI_CHAR_NOTIFY_UUID },
    { .att_type = BLUFI_CHAR_NOTIFY_UUID, .properties = 0, .att_value = 0 },
    { .att_type = 0x2902, .properties = 0, .att_value = 0 }, /* Characteristic CCCD */
};

/**
 * @brief   This function is used to process data obtained from mode 1(Broadcast Configuration Network).
 *
 * @param   data    buffer
 * @param   len     buffer size
 */
void ble_adv_parse_param(uint8 *data, uint32 len)
{
    uint8 *ptr = data;
    uint8 temp = 1;
    extern struct sys_config sys_cfgs;
#if 1 //sample code
    uint8 buff[33];
    while (ptr < data + len) {
        switch (ptr[0]) {
            case 1: //SSID
                os_memset(buff, 0, sizeof(buff));
                os_memcpy(buff, ptr + 2, ptr[1]);
                os_printf("SET ssid:%s\r\n", buff);
                os_memcpy(sys_cfgs.ssid, buff, sizeof(buff));
                break;
            case 2: //PassWord
                os_memset(buff, 0, sizeof(buff));
                os_memcpy(buff, ptr + 2, ptr[1]);
                os_printf("SET passwd:%s\r\n", buff);
                os_memcpy(sys_cfgs.passwd, buff, sizeof(buff));
                break;
            case 3: //Keymgmt
                os_memset(buff, 0, sizeof(buff));
                os_memcpy(buff, ptr + 2, ptr[1]);
                if (os_strncasecmp(buff, "NONE", 4) == 0) {
                    sys_cfgs.key_mgmt = WPA_KEY_MGMT_NONE;
                } else if (os_strncasecmp(buff, "WPA-PSK", 8) == 0) {
                    sys_cfgs.key_mgmt = WPA_KEY_MGMT_PSK;
                } else if (os_strncasecmp(buff, "SAE", 3) == 0) {
                    sys_cfgs.key_mgmt = WPA_KEY_MGMT_SAE;
                } else if (os_strncasecmp(buff, "OWE", 3) == 0) {
                    sys_cfgs.key_mgmt = WPA_KEY_MGMT_OWE;
                } else {
                    temp = 0;
                }
                if (temp) {
                    os_printf("SET keymgmt:%s\r\n", buff);
                } else {
                    os_printf("Unsupported keymgmt:%s\r\n", buff);
                }
                break;
            case 4: //auth
                os_printf("AUTH %d\r\n", ptr[2]);
                break;
            default:
                os_printf("Unsupport ID:%d\r\n", ptr[0]);
                break;
        }
        ptr += (ptr[1] + 2);
    }

    syscfg_dump();

    SYSEVT_NEW_BLE_EVT(SYSEVT_BLE_NETWORK_CONFIGURED, 0);
#endif
}

int32 ble_demo_init(void)
{
    uint8 adv_data[31];
    uint8 scan_resp[31];
    uint32 adv_len = 0;
    uint32 rsp_len = 0;
    uint32 name_len;

    blufi_reset();
    os_sprintf(g_blufi_dev_name, "BLUFI_%02X%02X", sys_cfgs.mac[4], sys_cfgs.mac[5]);
    name_len = os_strlen(g_blufi_dev_name);

    /* Flags: LE General Discoverable | BR/EDR Not Supported */
    adv_data[adv_len++] = 0x02;
    adv_data[adv_len++] = 0x01;
    adv_data[adv_len++] = 0x06;
    /* Complete List of 16-bit Service UUIDs: 0xFFFF (ESP BluFi) */
    adv_data[adv_len++] = 0x03;
    adv_data[adv_len++] = 0x03;
    adv_data[adv_len++] = 0xFF;
    adv_data[adv_len++] = 0xFF;
    /* Complete Local Name: BLUFI_XXXX */
    adv_data[adv_len++] = (uint8)(1 + name_len);
    adv_data[adv_len++] = 0x09;
    os_memcpy(adv_data + adv_len, g_blufi_dev_name, name_len);
    adv_len += name_len;

    /* Scan Response: Complete Local Name */
    scan_resp[rsp_len++] = (uint8)(1 + name_len);
    scan_resp[rsp_len++] = 0x09;
    os_memcpy(scan_resp + rsp_len, g_blufi_dev_name, name_len);
    rsp_len += name_len;

    uble_init(uble_demo_att_table, ARRAY_SIZE(uble_demo_att_table), 512, (void *)ble_adv_rx_data);
    bt_hci_set_advdata(adv_data, adv_len);
    bt_hci_set_scan_rsp(scan_resp, rsp_len);
    bt_hci_set_adv_interval(50000);
    bt_hci_set_adv_en(1);
    bt_hci_set_ll_length(251);
    os_printf(KERN_NOTICE"blufi: init done, adv name=%s\r\n", g_blufi_dev_name);
    return RET_OK;
}

/**
 *  @brief  Startup or shutdown mode.
 *  @param  mode
 *      0   close
 *      1   mode1(广播配网)
 *      2   mode2(可扫描配网)
 *      3   mode3(BLE协议配网)
 *  @param  chan    37/38/39
 */
int32 ble_set_mode(uint8 mode, uint8 chan)
{
    switch (mode) {
        case 0:
            ble_adv_ctrl_destory();
            break;
        case 1:
        case 2:
            ble_adv_ctrl_create();
            break;
        case 3:
            break;
        default:
            os_printf(KERN_ERR"Unsupported mode = %d\r\n", mode);
            return -ENOTSUPP;
    }
    return bt_hci_set_mode(mode, chan);
}

int32 ble_set_coexist_en(uint8 coexist, uint8 dec_duty)
{
    return bt_hci_set_coexist_en(coexist, dec_duty);
}

/*************************** (C) COPYRIGHT 2023 TAIXIN-SEMI ***** END OF FILE *****/

