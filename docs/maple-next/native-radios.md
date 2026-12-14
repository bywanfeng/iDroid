<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Experimental native Bluetooth transport

On an iOS profile, connect one idle USB Bluetooth HCI controller to a USB Host capable
Android device. Enable USB Bluetooth for iOS in display settings, grant access to that
device and restart the guest. Permission may need to be granted again after unplugging.
Disable the switch and restart to restore normal job pruning. No Root service is used.

The app looks for interface zero (E0/01/01) with interrupt IN and bulk IN/OUT.
It will not detach a driver, select between candidates, change the phone's Bluetooth
state or install firmware. A failed claim or Read BD_ADDR probe leaves HCI unavailable.
The adapter needs to be ready for standard commands. Use a dedicated adapter, since
the guest controls it and can affect its pairing state. Unplugging requires a restart.

The local socket checks both peers' UIDs. Only bluetoothd gets the H4 environment
default and the UART control handler. The device tree uses the controller's address.
The experimental channel supports one pair of fixed rings and H4 commands, events
and ACL. No SCO, ISO, vendor commands, packet pools or real UART power management.
The wake device is a placeholder. The adapter can reject commands expected by iOS.
The layout follows the public [XNU Skywalk headers](https://github.com/apple-oss-distributions/xnu/tree/f6217f89/bsd/skywalk).
Compatibility with the guest's specific channel schema must be checked on device.

## AirDrop boundary

The opt-in job refresh keeps bluetoothuserd, rapportd and wifip2pd available on
demand. It does not provide a wireless driver. See the OneiOS
[Bluetooth transport](https://github.com/akshaynexus/OneiOS/blob/c801314e0f97ca7f1fbd4cc4446667c5462ecf19/docs/hardware.md#L1525-L1556)
and [AWDL integration](https://github.com/akshaynexus/OneiOS/blob/c801314e0f97ca7f1fbd4cc4446667c5462ecf19/runtime/bridges/wifi/awdl.rs#L1-L18).
A real compatible Wi-Fi driver, AWDL scheduling, scoped IPv6 and discovery are still
required. Root alone cannot supply them. No substitute Android share target or
synthetic awdl0 is exposed.

## Acceptance still open

1. Verify normal boot with the option off, access declined, a busy adapter and no adapter.
2. Verify an actual channel open in the kernel log, HCI reset and command completion,
   discovery and pairing from guest Settings, daemon restart and unplug recovery.
3. After AWDL support lands, confirm discovery in both directions with an Apple peer,
   a declined request, an accepted transfer and matching file digests both ways.
   Record the device, controller, firmware, driver and build. UI visibility alone is insufficient.

The portable CI tests cover ring boundaries, H4 fragmentation and reversible job
selection. They cannot verify the guest ABI or hardware.
