# Disabling Bluetooth persistently (UHK80)

Some users need Bluetooth disabled for good, e.g., due to workplace policy. Each UHK80 device (left half, right half, dongle) keeps its own persistent flag. If it is set, the device never advertises, scans or connects over Bluetooth.

- `set bluetooth.enabled 1` does not override it.
- Erasing Bluetooth settings (unpairing) keeps it.
- Pairing started from Agent fails immediately.
- With Bluetooth disabled on both halves, the halves communicate over the bridge cable only.

All commands below are typed into the zephyr shell of the device: in Agent, open Advanced Settings → logging and check the device (see [logs](./logs.md)).

## Access Zephyr shell

First, you need to access zephyr shell:

1. Open Settings and check "Enable advanced settings".
2. Open Advanced Settings -> logging.

## Disabling Bluetooth

Do this on **both halves**. If only the right half has it, the left half still advertises whenever the bridge cable is disconnected.

1. `settings write string uhk/bt/disabled 1`
2. `kernel reboot cold` - the change takes effect only after a reboot.
3. Optionally, check with `settings read string uhk/bt/disabled`. It prints the stored value.

## Re-enabling Bluetooth

On each device that should use Bluetooth again:

1. `settings delete uhk/bt/disabled`
2. `kernel reboot cold`
3. Optionally, check with `settings read string uhk/bt/disabled`. It prints `Setting not found`.

## Implementation

- Stored as zephyr setting `uhk/bt/disabled`. If the key is present, Bluetooth is disabled, whatever its value. (A zero-length value is not possible: zephyr settings treat it as a delete.)
- The Bluetooth stack itself is still initialized. `BtManager` treats the flag like `!Cfg.Bt_Enabled`: it never starts advertising or scanning. OOB pairing (`BtPair_Pair*`) ends with failure right away.
