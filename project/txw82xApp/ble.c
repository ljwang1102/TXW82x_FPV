#include "sys_config.h"
#include "basic_include.h"
#include "lib/net/skmonitor/skmonitor.h"
#include "lib/net/dhcpd/dhcpd.h"
#include "lib/net/uhttpd/uhttpd.h"
#include "lib/umac/ieee80211.h"
#include "lib/net/utils.h"
#include "lwip/err.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "lwip/sys.h"
#include "lwip/ip_addr.h"
#include "lwip/tcpip.h"
#include "lwip/dns.h"
#include "netif/ethernetif.h"
#include "lwip/apps/netbiosns.h"
#include "lwip/dns.h"
#include "syscfg.h"
#include "lib/bluetooth/uble/ble_demo.h"

/* ESP BluFi 配网事件处理 */
void sys_event_ble_netconfig(uint32 event_id, uint32 data, uint32 priv)
{
    switch (event_id) {
        case SYS_EVENT(SYS_EVENT_BLE, SYSEVT_BLE_CONNECTED):
        case SYS_EVENT(SYS_EVENT_BLE, SYSEVT_BLE_DISCONNECT):
            blufi_reset();
            break;

        case SYS_EVENT(SYS_EVENT_WIFI, SYSEVT_WIFI_SCAN_DONE):
#if SYS_APP_BLENC == 2
            if (blufi_is_scan_pending()) {
                blufi_send_wifi_list();
            }
#endif
            break;

        case SYS_EVENT(SYS_EVENT_WIFI, SYSEVT_WIFI_CONNECTTED):
#if SYS_APP_BLENC == 2
            os_printf(KERN_NOTICE"WiFi Connected, BluFi report status\r\n");
            blufi_set_connecting(0);
            blufi_send_wifi_report(1);
            os_sleep(1);
            os_printf(KERN_NOTICE"BLE Close!\r\n");
            ble_set_mode(0, 38);     //close BLE
            ble_set_coexist_en(0, 0);
#endif
            break;

        case SYS_EVENT(SYS_EVENT_WIFI, SYSEVT_WIFI_CONNECT_FAIL):
        case SYS_EVENT(SYS_EVENT_WIFI, SYSEVT_WIFI_WRONG_KEY):
#if SYS_APP_BLENC == 2
            if (blufi_is_connecting()) {
                blufi_set_connecting(0);
                blufi_send_wifi_report(0);
            }
#endif
            break;

        case SYS_EVENT(SYS_EVENT_BLE, SYSEVT_BLE_NETWORK_CONFIGURED):
            if (sys_cfgs.key_mgmt != WPA_KEY_MGMT_NONE && sys_cfgs.passwd[0] != '\0') {
                wpa_passphrase(sys_cfgs.ssid, (char *)sys_cfgs.passwd, sys_cfgs.psk);
            } else {
                os_memset(sys_cfgs.psk, 0, sizeof(sys_cfgs.psk));
            }
            sys_cfgs.wifi_mode = WIFI_MODE_STA;
            syscfg_save();

            ieee80211_iface_stop(WIFI_MODE_AP);
            ieee80211_iface_stop(WIFI_MODE_STA);
            wificfg_flush(WIFI_MODE_STA);
            netdev_set_wifi_mode((struct netdev *)dev_get(HG_WIFI0_DEVID), WIFI_MODE_STA);
#if SYS_APP_BLENC == 2
            blufi_set_connecting(1);
#endif
            ieee80211_iface_start(WIFI_MODE_STA);
#if SYS_APP_BLENC == 1
            ble_set_mode(0, 38);
#endif
            break;
    }
}

__init void sys_ble_netconfig_init()
{
#if SYS_APP_BLENC == 1
    ble_set_mode(1, 38);
#elif SYS_APP_BLENC == 2
    ble_set_coexist_en(1, 0);
    ble_set_mode(3, 38);
#endif
}

__init void sys_ble_init()
{
#if BLE_SUPPORT
    ble_demo_init();
#endif
}

