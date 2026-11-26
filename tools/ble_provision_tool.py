#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
TXW82x BLE 配网上位机 (PyQt6 + bleak)

协议依据:
  - docs/TXW8xx SDK BLE配网开发指南_V1.0.pdf
  - sdk/lib/bluetooth/uble/ble_demo.c
  - project/txw82xApp/ble.c

GATT 特征 (默认 16-bit Tuya Service 0x1910，同时兼容 128-bit 360 Service):
  - Write (配网写入): 0x2b11 (Write Without Response)
      数据格式: ":<SSID>,<PASSWD>,<KEY_MGMT>"
      KEY_MGMT: 0=NONE, 1=WPA/WPA2-PSK, 2=WPA3-SAE, 3=WPA3-OWE
  - Notify (联网结果): 0x2b10 (成功回传 "network_connect_succ")
  - Read SSID:       0x2b12
  - Read Password:   0x2b13
"""

import asyncio
import sys
import threading
import time
from typing import Dict, Optional, Tuple

from PyQt6.QtCore import QObject, Qt, pyqtSignal
from PyQt6.QtWidgets import (
    QApplication,
    QCheckBox,
    QComboBox,
    QFormLayout,
    QGroupBox,
    QHBoxLayout,
    QLabel,
    QLineEdit,
    QListWidget,
    QListWidgetItem,
    QMainWindow,
    QMessageBox,
    QPushButton,
    QPlainTextEdit,
    QVBoxLayout,
    QWidget,
)

from bleak import BleakClient, BleakScanner

# 16-bit 默认 GATT UUID (BLE_UUID_128 == 0)
UUID_WRITE_16 = "00002b11-0000-1000-8000-00805f9b34fb"
UUID_NOTIFY_16 = "00002b10-0000-1000-8000-00805f9b34fb"
UUID_SSID_READ = "00002b12-0000-1000-8000-00805f9b34fb"
UUID_PASSWD_READ = "00002b13-0000-1000-8000-00805f9b34fb"

# 128-bit 可选 GATT UUID (BLE_UUID_128 == 1)
UUID_WRITE_128 = "36000002-0001-0002-0003-010203040506"
UUID_NOTIFY_128 = "36000003-0001-0002-0003-010203040506"

# 广播识别关键字
ADV_SERVICE_A201 = "0000a201-0000-1000-8000-00805f9b34fb"
BLE_NETCONFIG_OK = "network_connect_succ"

KEY_MGMT_ITEMS = [
    ("1 - WPA/WPA2-PSK (推荐)", "1"),
    ("0 - NONE (开放无密码)", "0"),
    ("2 - WPA3-SAE", "2"),
    ("3 - WPA3-OWE", "3"),
]


class BleWorker(QObject):
    """在独立后台 asyncio 线程中执行所有 bleak BLE 异步操作。"""

    log_sig = pyqtSignal(str)
    scan_done_sig = pyqtSignal(list)  # list[(name, address, rssi, is_txw)]
    connected_sig = pyqtSignal(bool, str)
    read_info_sig = pyqtSignal(str, str)  # ssid, passwd
    provision_ok_sig = pyqtSignal(str)

    def __init__(self) -> None:
        super().__init__()
        self._loop = asyncio.new_event_loop()
        self._thread = threading.Thread(target=self._run_loop, daemon=True)
        self._thread.start()
        self._client: Optional[BleakClient] = None
        self._write_uuid: Optional[str] = None
        self._notify_uuid: Optional[str] = None
        self._write_with_resp: bool = False

    def _run_loop(self) -> None:
        asyncio.set_event_loop(self._loop)
        self._loop.run_forever()

    def _submit(self, coro) -> None:
        asyncio.run_coroutine_threadsafe(coro, self._loop)

    def _log(self, msg: str) -> None:
        ts = time.strftime("%H:%M:%S")
        self.log_sig.emit(f"[{ts}] {msg}")

    # -------- 对外接口 (供主线程调用) --------

    def scan(self, timeout: float = 5.0) -> None:
        self._submit(self._scan_async(timeout))

    def connect(self, address: str, name: str) -> None:
        self._submit(self._connect_async(address, name))

    def disconnect(self) -> None:
        self._submit(self._disconnect_async())

    def read_device_wifi(self) -> None:
        self._submit(self._read_wifi_async())

    def send_provision(self, ssid: str, passwd: str, key_mgmt: str) -> None:
        self._submit(self._send_provision_async(ssid, passwd, key_mgmt))

    def shutdown(self) -> None:
        async def _close():
            await self._disconnect_async()
            self._loop.stop()

        if self._loop.is_running():
            asyncio.run_coroutine_threadsafe(_close(), self._loop)

    # -------- 异步实现 --------

    async def _scan_async(self, timeout: float) -> None:
        self._log(f"开始扫描 BLE 设备 ({timeout:.0f}s)...")
        try:
            discovered = await BleakScanner.discover(timeout=timeout, return_adv=True)
            results = []
            for addr, (dev, adv) in discovered.items():
                name = dev.name or adv.local_name or "(未知设备)"
                rssi = adv.rssi if adv.rssi is not None else -999
                uuids = [u.lower() for u in (adv.service_uuids or [])]
                svc_data_keys = [k.lower() for k in (adv.service_data or {}).keys()]
                is_txw = (
                    name == "SSS"
                    or ADV_SERVICE_A201 in uuids
                    or ADV_SERVICE_A201 in svc_data_keys
                )
                results.append((name, dev.address, rssi, is_txw))
            # 泰芯设备优先，其次按信号强度排序
            results.sort(key=lambda x: (not x[3], -x[2]))
            self._log(f"扫描完成，共发现 {len(results)} 个设备。")
            self.scan_done_sig.emit(results)
        except Exception as exc:
            self._log(f"扫描失败: {exc}")
            self.scan_done_sig.emit([])

    async def _connect_async(self, address: str, name: str) -> None:
        await self._disconnect_async()
        self._log(f"正在连接 {name} [{address}]...")
        try:
            client = BleakClient(
                address,
                timeout=12.0,
                disconnected_callback=self._on_disconnected,
            )
            await client.connect()
            self._client = client

            # 匹配 Write / Notify 特征 (优先 16-bit 0x2b11/0x2b10，兼容 128-bit)
            self._write_uuid = None
            self._notify_uuid = None
            self._write_with_resp = False

            all_chars: Dict[str, list] = {}
            for svc in client.services:
                for ch in svc.characteristics:
                    all_chars[ch.uuid.lower()] = list(ch.properties)

            if UUID_WRITE_16 in all_chars:
                self._write_uuid = UUID_WRITE_16
                self._notify_uuid = UUID_NOTIFY_16 if UUID_NOTIFY_16 in all_chars else None
            elif UUID_WRITE_128 in all_chars:
                self._write_uuid = UUID_WRITE_128
                self._notify_uuid = UUID_NOTIFY_128 if UUID_NOTIFY_128 in all_chars else None

            if not self._write_uuid:
                self._log("未找到配网 Write 特征 (0x2b11 / 36000002)，请检查设备固件。")
                await self._disconnect_async()
                self.connected_sig.emit(False, "未找到配网服务")
                return

            props = all_chars[self._write_uuid]
            # 0x2b11 仅支持 write-without-response，优先按实际属性决定
            self._write_with_resp = (
                "write-without-response" not in props and "write" in props
            )
            self._log(
                f"连接成功！Write={self._write_uuid[-12:]} ({','.join(props)})"
            )

            # 订阅 Notify 以接收联网成功通知 ("network_connect_succ")
            if self._notify_uuid:
                try:
                    await client.start_notify(self._notify_uuid, self._on_notify)
                    self._log(f"已订阅 Notify ({self._notify_uuid[-12:]})，等待设备反馈。")
                except Exception as exc:
                    self._log(f"订阅 Notify 失败 (不影响写入配网): {exc}")

            self.connected_sig.emit(True, f"{name} [{address}]")
            # 连接后顺便读一次当前保存的 Wi-Fi 参数
            await self._read_wifi_async()
        except Exception as exc:
            self._log(f"连接失败: {exc}")
            self._client = None
            self.connected_sig.emit(False, f"连接失败: {exc}")

    def _on_disconnected(self, _client: BleakClient) -> None:
        self._log("BLE 连接已断开（若刚收到配网成功通知，属于设备正常关闭 BLE）。")
        self._client = None
        self.connected_sig.emit(False, "未连接")

    def _on_notify(self, _sender, data: bytearray) -> None:
        raw = bytes(data)
        text = raw.rstrip(b"\x00").decode("utf-8", errors="replace")
        self._log(f"收到 Notify: {text!r} (hex: {raw.hex(' ')})")
        if BLE_NETCONFIG_OK in text:
            self.provision_ok_sig.emit(text)

    async def _disconnect_async(self) -> None:
        if self._client is not None:
            client = self._client
            self._client = None
            try:
                if client.is_connected:
                    await client.disconnect()
            except Exception as exc:
                self._log(f"断开异常: {exc}")

    async def _read_wifi_async(self) -> None:
        if not self._client or not self._client.is_connected:
            self._log("请先连接设备。")
            return
        ssid, passwd = "", ""
        try:
            raw_ssid = await self._client.read_gatt_char(UUID_SSID_READ)
            ssid = bytes(raw_ssid).split(b"\x00", 1)[0].decode("utf-8", errors="replace")
        except Exception as exc:
            self._log(f"读取 SSID (0x2b12) 失败: {exc}")
        try:
            raw_pwd = await self._client.read_gatt_char(UUID_PASSWD_READ)
            passwd = bytes(raw_pwd).split(b"\x00", 1)[0].decode("utf-8", errors="replace")
        except Exception as exc:
            self._log(f"读取密码 (0x2b13) 失败: {exc}")
        self._log(f"读取设备当前配置 -> SSID: {ssid!r}, Password: {passwd!r}")
        self.read_info_sig.emit(ssid, passwd)

    async def _send_provision_async(self, ssid: str, passwd: str, key_mgmt: str) -> None:
        if not self._client or not self._client.is_connected or not self._write_uuid:
            self._log("设备未连接，无法发送配网信息。")
            return
        payload_str = f":{ssid},{passwd},{key_mgmt}"
        payload = payload_str.encode("utf-8")
        self._log(
            f"发送配网数据 ({len(payload)} bytes): {payload_str!r} -> {self._write_uuid[-12:]}"
        )
        try:
            await self._client.write_gatt_char(
                self._write_uuid, payload, response=self._write_with_resp
            )
            self._log("写入完成！设备正在连接路由器，等待 Notify 通知...")
        except Exception as exc:
            self._log(f"写入失败: {exc}")


class BleProvisionWindow(QMainWindow):
    def __init__(self) -> None:
        super().__init__()
        self.setWindowTitle("TXW82x BLE 配网上位机")
        self.resize(760, 620)
        self.worker = BleWorker()
        self._devices: list[Tuple[str, str, int, bool]] = []
        self._is_connected = False
        self._init_ui()
        self._bind_signals()

    def _init_ui(self) -> None:
        central = QWidget()
        self.setCentralWidget(central)
        root = QVBoxLayout(central)

        # 1. 设备扫描与连接区
        scan_group = QGroupBox("1. 扫描与连接 BLE 设备")
        scan_layout = QVBoxLayout(scan_group)

        bar = QHBoxLayout()
        self.btn_scan = QPushButton("扫描设备")
        self.chk_only_txw = QCheckBox("仅显示泰芯配网设备 (SSS / 0xA201)")
        self.chk_only_txw.setChecked(True)
        self.btn_connect = QPushButton("连接选中设备")
        self.btn_disconnect = QPushButton("断开")
        self.btn_disconnect.setEnabled(False)
        bar.addWidget(self.btn_scan)
        bar.addWidget(self.chk_only_txw)
        bar.addStretch()
        bar.addWidget(self.btn_connect)
        bar.addWidget(self.btn_disconnect)
        scan_layout.addLayout(bar)

        self.list_devices = QListWidget()
        self.list_devices.setMinimumHeight(130)
        scan_layout.addWidget(self.list_devices)

        self.lbl_status = QLabel("状态：未连接")
        scan_layout.addWidget(self.lbl_status)
        root.addWidget(scan_group)

        # 2. Wi-Fi 配网参数区
        wifi_group = QGroupBox("2. Wi-Fi 配网参数（协议格式: :SSID,PASSWD,KEY_MGMT）")
        wifi_layout = QVBoxLayout(wifi_group)
        form = QFormLayout()

        self.edit_ssid = QLineEdit()
        self.edit_ssid.setPlaceholderText("输入 2.4GHz 路由器 SSID（不支持英文逗号）")
        self.edit_passwd = QLineEdit()
        self.edit_passwd.setPlaceholderText("输入 Wi-Fi 密码（无加密可留空）")

        self.cmb_keymgmt = QComboBox()
        for label, val in KEY_MGMT_ITEMS:
            self.cmb_keymgmt.addItem(label, val)

        form.addRow("Wi-Fi 名称 (SSID):", self.edit_ssid)
        form.addRow("Wi-Fi 密码 (PASSWD):", self.edit_passwd)
        form.addRow("加密方式 (KEY_MGMT):", self.cmb_keymgmt)
        wifi_layout.addLayout(form)

        action_bar = QHBoxLayout()
        self.btn_read = QPushButton("读取设备当前 Wi-Fi (0x2b12/0x2b13)")
        self.btn_send = QPushButton("发送配网信息")
        self.btn_read.setEnabled(False)
        self.btn_send.setEnabled(False)
        action_bar.addWidget(self.btn_read)
        action_bar.addStretch()
        action_bar.addWidget(self.btn_send)
        wifi_layout.addLayout(action_bar)
        root.addWidget(wifi_group)

        # 3. 日志区
        log_group = QGroupBox("3. 通信日志")
        log_layout = QVBoxLayout(log_group)
        self.txt_log = QPlainTextEdit()
        self.txt_log.setReadOnly(True)
        btn_clear = QPushButton("清空日志")
        btn_clear.clicked.connect(self.txt_log.clear)
        log_layout.addWidget(self.txt_log)
        log_layout.addWidget(btn_clear, alignment=Qt.AlignmentFlag.AlignRight)
        root.addWidget(log_group, stretch=1)

    def _bind_signals(self) -> None:
        self.btn_scan.clicked.connect(self._on_scan)
        self.chk_only_txw.stateChanged.connect(self._refresh_device_list)
        self.btn_connect.clicked.connect(self._on_connect)
        self.list_devices.itemDoubleClicked.connect(lambda _: self._on_connect())
        self.btn_disconnect.clicked.connect(self.worker.disconnect)
        self.btn_read.clicked.connect(self.worker.read_device_wifi)
        self.btn_send.clicked.connect(self._on_send)

        self.worker.log_sig.connect(self.txt_log.appendPlainText)
        self.worker.scan_done_sig.connect(self._on_scan_done)
        self.worker.connected_sig.connect(self._on_connected)
        self.worker.read_info_sig.connect(self._on_read_info)
        self.worker.provision_ok_sig.connect(self._on_provision_ok)

    def _on_scan(self) -> None:
        self.btn_scan.setEnabled(False)
        self.btn_scan.setText("扫描中...")
        self.worker.scan(timeout=5.0)

    def _on_scan_done(self, devices: list) -> None:
        self._devices = devices
        self.btn_scan.setEnabled(True)
        self.btn_scan.setText("扫描设备")
        self._refresh_device_list()

    def _refresh_device_list(self) -> None:
        self.list_devices.clear()
        only_txw = self.chk_only_txw.isChecked()
        for name, addr, rssi, is_txw in self._devices:
            if only_txw and not is_txw:
                continue
            tag = "[TXW] " if is_txw else ""
            item = QListWidgetItem(f"{tag}{name}  |  {addr}  |  RSSI: {rssi} dBm")
            item.setData(Qt.ItemDataRole.UserRole, (name, addr))
            self.list_devices.addItem(item)
        if self.list_devices.count() > 0:
            self.list_devices.setCurrentRow(0)

    def _on_connect(self) -> None:
        item = self.list_devices.currentItem()
        if not item:
            QMessageBox.warning(self, "提示", "请先扫描并选中一个 BLE 设备。")
            return
        name, addr = item.data(Qt.ItemDataRole.UserRole)
        self.btn_connect.setEnabled(False)
        self.lbl_status.setText(f"状态：正在连接 {name} [{addr}]...")
        self.worker.connect(addr, name)

    def _on_connected(self, ok: bool, info: str) -> None:
        self._is_connected = ok
        self.btn_connect.setEnabled(not ok)
        self.btn_disconnect.setEnabled(ok)
        self.btn_read.setEnabled(ok)
        self.btn_send.setEnabled(ok)
        self.lbl_status.setText(f"状态：{'已连接 ' + info if ok else info}")

    def _on_read_info(self, ssid: str, passwd: str) -> None:
        if ssid and not self.edit_ssid.text():
            self.edit_ssid.setText(ssid)
        if passwd and not self.edit_passwd.text():
            self.edit_passwd.setText(passwd)

    def _on_send(self) -> None:
        ssid = self.edit_ssid.text().strip()
        passwd = self.edit_passwd.text()
        key_mgmt = self.cmb_keymgmt.currentData()

        if not ssid:
            QMessageBox.warning(self, "提示", "Wi-Fi 名称 (SSID) 不能为空。")
            return
        if "," in ssid or "," in passwd:
            QMessageBox.warning(
                self,
                "格式限制",
                "SDK 协议以英文逗号分隔字段 (:SSID,PASSWD,KEY_MGMT)，SSID 和密码不能包含英文逗号。",
            )
            return
        if key_mgmt != "0" and not passwd:
            QMessageBox.warning(self, "提示", "加密网络需要输入密码；若无密码请选择 0 - NONE。")
            return

        self.worker.send_provision(ssid, passwd, key_mgmt)

    def _on_provision_ok(self, msg: str) -> None:
        QMessageBox.information(
            self,
            "配网成功",
            f"设备已成功连接路由器！\n设备通知: {msg}\n（设备随后会自动关闭 BLE）",
        )

    def closeEvent(self, event) -> None:
        self.worker.shutdown()
        super().closeEvent(event)


def main() -> int:
    app = QApplication(sys.argv)
    win = BleProvisionWindow()
    win.show()
    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
