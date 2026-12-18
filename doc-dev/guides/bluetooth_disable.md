# Disabling Bluetooth persistently (UHK80)

Some users need Bluetooth disabled for good, e.g., due to workplace policy. Each UHK80 device (left half, right half, dongle) keeps its own persistent flag. If it is set, the device never advertises, scans or connects over Bluetooth.

- `set bluetooth.enabled 1` does not override it.
- Erasing Bluetooth settings (unpairing) keeps it.
- Pairing started from Agent fails immediately.
- With Bluetooth disabled on both halves, the halves communicate over the bridge cable only.

## Setting it

Open the zephyr shell of each device (see [logs](./logs.md)): Agent's Advanced Settings → logging, check the device, then type into its shell:

- `settings write string uhk/bt/disabled 1` - disable Bluetooth on this device.
- `settings delete uhk/bt/disabled` - enable Bluetooth on this device again.
- `settings read string uhk/bt/disabled` - check the state. `Setting not found` means Bluetooth is enabled.

Then reboot the device. The change takes effect only on the next boot.

Set it on **both halves**. If only the right half has it, the left half still advertises whenever the bridge cable is disconnected.

## Implementation

- Stored as zephyr setting `uhk/bt/disabled`. If the key is present, Bluetooth is disabled, whatever its value. (A zero-length value is not possible: zephyr settings treat it as a delete.)
- The Bluetooth stack itself is still initialized. `BtManager` treats the flag like `!Cfg.Bt_Enabled`: it never starts advertising or scanning. OOB pairing (`BtPair_Pair*`) ends with failure right away.
