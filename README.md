# presserator

An ESP32-S3 USB keyboard bridge. A Linux host utility sends typed ASCII text to
the ESP32 over Bluetooth LE, and the ESP32 presents it to the target computer
as a USB HID keyboard. The status LED blinks every half second when idle and
pulses when keystrokes reach the USB connection.

To clear saved Bluetooth bonds, hold **BOOT** on the running ESP32 for five
seconds. The status LED flashes three times. If your host still lists
Presserator as paired, forget it in the host's Bluetooth settings before
connecting again.

## Bluetooth pairing

The ESP32-S3 needs a six-digit pairing code before it advertises over Bluetooth.
Extract the release firmware bundle, put the board in bootloader mode, and run
the following command from the extracted directory with esptool 5 installed.

```sh
python flash.py --port /dev/ttyACM0
```

The script prompts for your code without echoing it. Enter the same code in the
Linux Bluetooth pairing prompt. If Linux already lists Presserator as paired,
forget it in Bluetooth settings before pairing again.

Running the script with a new code revokes saved bonds. Pass `--keep-code` to
upgrade while keeping an existing code and its bonds. The five-second **BOOT**
hold clears the bonds and keeps the code.

To forget the current Linux host on both sides, run `just run --unpair` while
Presserator is powered and still paired. If you have more than one paired
Presserator, pass its Bluetooth address after `--unpair`. If Linux has
already forgotten Presserator, use the five-second **BOOT** hold instead.

The Linux CLI also supports these Bluetooth commands:

- `just run --list` scans for about five seconds and lists Presserators known to BlueZ.
- `just run --status [BLE-device-address]` reports the current pairing, bond,
  connection, and keyboard service state from BlueZ.
- `just run --pair [BLE-device-address]` pairs and checks the keyboard service
  without starting a typing session. Enter the code in the BlueZ pairing prompt.

## Development

Install ESP-IDF at `/opt/esp-idf`
Install [direnv](https://direnv.net/)

```sh
direnv allow
just target
just provision
just monitor
```

Run `just target` once to pick up the provisioning partition and put the board
in bootloader mode before running `just provision`. The recipe builds the
firmware, prompts for a pairing code, and flashes both. Use
`just provision /dev/ttyUSB0` to select a different serial port. Later
`just flash` runs keep the provisioned code and saved bonds.

## Host text sender

Build the Linux host utility with:

```sh
just host
```

Run it interactively to send each typed key immediately:

```sh
just run
```

Press Ctrl-Shift-V to send the host clipboard through the terminal, or
Ctrl-Shift-C to quit. On WezTerm, Ctrl-Shift-C needs the Presserator-specific
key binding described below. To send the clipboard once and exit:

```sh
just run --clipboard
```

Interactive mode forwards Ctrl-letter combinations (including Ctrl-C and Ctrl-Z),
Alt combinations, arrows, Home/End, Insert/Delete, Page Up/Down, Tab/Shift-Tab,
Escape, and F1–F12. Modified navigation and function keys retain their modifiers.
Unknown terminal key sequences are ignored without ending the session.

To send text from a pipe or file instead:

```sh
printf 'Hello, world!\n' | just run
```

It reads ASCII text from the terminal or standard input, discovers and connects
to the Presserator over Bluetooth LE, then writes binary key-state protocol
packets to its GATT service. Each character becomes a HID key press followed by
a release. For example:

```sh
printf 'Hello, world!\n' | build/host/presserator-host
```
