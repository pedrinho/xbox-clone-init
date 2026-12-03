# xbox-clone-init

Make the cheap **"For Xbox One Wired Controller"** clone (model **HS-X0304**, USB ID `045e:02ea`) work on
**macOS and Apple Arcade**.

The controller is detected, but it never sends a single button press. This small helper sends the two start-up
packets the clone is waiting for, **through Apple's own Xbox driver**. After that, macOS treats it like a real Xbox
controller: Apple Arcade, the Games app, System Settings → Game Controllers, and any game that uses Apple's
GameController framework.

- No root access, no kernel extension, no DriverKit entitlement, no SIP changes, no firmware flashing.
- About 100 lines of Swift, running as a per-user LaunchAgent.

---

## The problem

You plug in the controller (directly or through a USB-C adapter or hub) and:

- macOS **detects** it: System Information shows a *Microsoft "Controller"*, and System Settings → Game Controllers
  lists it.
- Apple Arcade games **don't react** to anything.
- Pressing buttons in System Settings → Game Controllers **highlights nothing**.
- The light on the controller **stays off**.

## Does this apply to me?

1. The label on the back says **"FOR XBOX ONE WIRED CONTROLLER"**, model **HS-X0304** (other clones may behave the
   same way).
2. macOS sees it as a Microsoft Xbox One S controller:
   ```sh
   system_profiler SPUSBHostDataType | grep -A6 "Controller:"
   #   Manufacturer: Microsoft
   #   USB Vendor ID: 0x045e
   #   USB Product ID: 0x02ea
   hidutil list | grep -i xbox
   #   0x45e 0x2ea ... AppleUserHIDDevice  Controller  XboxOneSGamepad
   ```
3. It produces no input. Build and run `tools/hidwatch.swift` (see [Diagnostic tools](#diagnostic-tools)), then press
   buttons. If you get `input reports (id 32): 0`, this project is for you.

## Install

Requirements: macOS with the Xcode Command Line Tools (`xcode-select --install`). It was developed on macOS 26.6
(Tahoe) on Apple silicon.

```sh
git clone https://github.com/pedrinho/xbox-clone-init.git
cd xbox-clone-init
./install.sh
```

Then **unplug the controller and plug it back in**. Within about 2 seconds the light turns on, and the controller
works everywhere. The Xbox button even opens the Games app.

`install.sh` does three things:
1. Compiles `src/main.swift` into `~/Library/Application Support/xbox-clone-init/xbox-clone-init`.
2. Writes `~/Library/LaunchAgents/local.xbox-clone-init.plist`, which starts the helper at login and keeps it
   running.
3. Starts it with `launchctl bootstrap`.

The log is `~/Library/Logs/xbox-clone-init.log`:
```
xbox-clone-init running; waiting for 045e:02ea
controller 0x1000b28ba connected
controller 0x1000b28ba: init sent (ok)
controller 0x1000b28ba: input is flowing
```

## Uninstall

```sh
./uninstall.sh
```

---

## How it works (short version)

Xbox One controllers speak **GIP** (Gaming Input Protocol) over two USB interrupt endpoints. A genuine controller
starts sending input once the host turns it on. This clone needs two extra packets first, which Windows sends but
macOS doesn't:

1. **Identify** `04 20 01 00`: the host asks the controller to describe itself.
2. A specific **ACK** `01 20 01 09 00 1e 20 10 00 00 00 00 00`.

These are the packets from the Linux xpad "zeroplus" fix
([paroj/xpad#161](https://github.com/paroj/xpad/issues/161)).

Apple's built-in driver (`com.apple.gamecontroller.driver.XboxGamepad`, class `XboxOneSGamepad`) never sends them,
and it only exposes two **HID output reports**:

| Report ID | Size (incl. ID) | Meant for |
|---|---|---|
| 1 | 13 bytes | GIP `0x01` (ACK) |
| 5 | 5 bytes  | GIP `0x05` (power) |

There's no report 4, and macOS rejects any attempt to send report ID 4. But the driver writes the output report
buffer to the controller **as-is**: the report ID doubles as the GIP command byte. So a buffer that *starts with
`0x04`*, sent as report 5, arrives at the controller as a GIP identify packet. The extra trailing `0x00` is
ignored. The ACK fits report 1 exactly.

On every connect, after a 1.5 s pause that lets Apple's driver finish its own setup, the helper sends:

| # | via report | bytes | meaning |
|---|---|---|---|
| 1 | 5 | `05 20 01 01 00` | power on |
| 2 | 5 | `05 20 02 0f 06` | Xbox One S init (as xpad sends it) |
| 3 | 5 | `04 20 01 00 00` | **identify**, "smuggled" through report 5 |
| 4 | 1 | `01 20 01 09 00 1e 20 10 00 00 00 00 00` | **zeroplus ACK**, sent 200 ms later |

Apple's driver stays in charge of the device the whole time, so everything above it (GameController.framework,
Apple Arcade) just sees a working Xbox controller.

---

## The full story

This is how the fix was found, step by step, in case it helps someone with a similar device.

1. **Detected, but silent.** Apple's `XboxOneSGamepad` driver loaded, and GameController.framework reported an
   "Xbox One" controller with an extended gamepad profile. But 0 HID input reports arrived across several 30-second
   tests, with two different USB-C adapters.
2. **Standard init through Apple's driver.** Power-on `05 20 00 01 00` and the Xbox One S init `05 20 .. 0f 06`,
   sent as report 5, were accepted but changed nothing.
3. **Found the matching Linux bug.** [paroj/xpad#161](https://github.com/paroj/xpad/issues/161) describes a
   `045e:02ea` clone with the same symptom. The fix there is the identify + ACK pair above, taken from a Windows USB
   capture.
4. **Half the fix through Apple's driver.** Report ID 4 (identify) is rejected. Sending only the ACK (report 1)
   made the controller **disconnect and re-enumerate about 8 s later**. So the packets *do* reach the controller,
   but on its own the ACK just upsets it.
5. **Going below the driver.** `tools/gipprobe.c` uses libusb under `sudo` to detach Apple's driver and talk to the
   endpoints directly (OUT `0x02`, IN `0x82`, 64-byte interrupt). Two lessons from this step:
   - Polling with short timeouts was a mistake. On macOS, every cancelled libusb transfer sends
     `CLEAR_FEATURE(ENDPOINT_HALT)` to the device, and the first raw probe saw nothing at all. Long-lived async
     transfers fixed that.
   - With proper reads, a freshly plugged controller **announces itself every 0.5 s**:
     `02 20 01 1c 7e ed 81 9a c0 5e 00 00 5e 04 ea 02 ...` (note `5e 04 ea 02` = `045e:02ea`).
6. **The Linux fix works on raw USB.** After identify, the controller replied with its GIP descriptor (including the
   string `Windows.Xbox.Input.Gamepad`). After the ACK, it sent a status packet (`03 20 ...`) and then thousands of
   input packets (`20 00 ...`): buttons, D-pad, triggers 0–1023, Xbox button (`07 20 ...`). The light turned on.
7. **Hand-off to Apple's driver failed.** Initialising on raw USB and then giving the device back to Apple's driver
   didn't work. Releasing a libusb capture re-enumerates the device with a **USB port reset**, and after that the
   clone stays completely silent (no announce, no input) **until it's physically unplugged**.
8. **Smuggling identify through report 5.** Sending `04 20 01 00 00` as report 5 worked on the first try. The light
   turned on, Apple's driver delivered input report 32 for every button, and the Xbox button opened the Games app.
   `src/main.swift` packages exactly this.

### Why not write a "real" driver?

| Approach | Why it was rejected |
|---|---|
| Custom DriverKit driver | Needs Apple-granted USB entitlements for Microsoft's vendor ID `045e` (or SIP disabled), and it would have to outrank Apple's own Xbox driver. |
| User-space driver plus a virtual gamepad | Virtual HID devices need the Apple-restricted `com.apple.developer.hid.virtual.device` entitlement, and GameController.framework (what Apple Arcade uses) doesn't detect virtual gamepads ([Sunshine PR #5171](https://github.com/LizardByte/Sunshine/pull/5171)). |
| Keep Apple's driver, just send the missing packets | ✅ No special permissions, and Arcade sees a first-class Xbox controller. |

---

## Technical reference

**Device (HS-X0304)**
- Reports itself as Manufacturer `Microsoft`, Product `Controller`, VID `0x045e`, PID `0x02ea`, bcdDevice
  `0x0408`.
- USB 2.0 full speed (12 Mb/s).
- Interface 0: class `0xFF`, subclass `0x47`, protocol `0xD0`, interrupt OUT `0x02` / IN `0x82`, 64 bytes,
  bInterval 4. Interfaces 1 and 2 have no endpoints at alt setting 0.
- It answers Microsoft OS 1.0 descriptor requests: string `0xEE` = `MSFT100` with vendor code `0x90`, and its
  compatible ID is `XGIP10`.

**GIP header:** `[command] [flags] [sequence] [length (varint)]`
- Flags: `0x10` = ACK requested, `0x20` = system message, `0x40` = first chunk, `0x80` = chunked.
- ACK payload: `00 <cmd> 20 <received LE16> 00 00 <remaining LE16>`.

**Input packet** `20 00 <seq> 0e` followed by:

| Bytes | Content |
|---|---|
| 0 | buttons: bit 2 Menu, 3 View, 4 A, 5 B, 6 X, 7 Y |
| 1 | bit 0–3 D-pad up/down/left/right, 4 LB, 5 RB, 6 LS, 7 RS |
| 2–3 | LT (0–1023) |
| 4–5 | RT (0–1023) |
| 6–13 | LX, LY, RX, RY (signed 16-bit) |

**Apple driver HID reports** (through `IOHIDDeviceSetReport` / the input report callback)
- Output: report 1 (13 bytes) and report 5 (5 bytes).
- Input: reports 1, 5, 7 and 32. Report 32 is the raw GIP input packet.

## Diagnostic tools

`tools/` holds the two tools used during the investigation.

**`tools/hidwatch.swift`** (no root needed) shows what Apple's driver receives, decoded into buttons, triggers and
sticks:
```sh
swiftc -O tools/hidwatch.swift -o tools/hidwatch && tools/hidwatch 30
```

**`tools/gipprobe.c`** (needs root and libusb) works on raw USB, below Apple's driver. Its modes are `listen`,
`linux`, `windows` and `handoff`; the header comment explains each one.
```sh
brew install libusb
clang -O2 -o tools/gipprobe tools/gipprobe.c $(pkg-config --cflags --libs libusb-1.0)
sudo tools/gipprobe listen
```
⚠️ After a `gipprobe` run, unplug and replug the controller before using it normally. See step 7 above.

## Troubleshooting and known limitations

- **The controller stopped responding:** unplug it and plug it back in. Only a power cycle gets the clone out of
  its silent state.
- **Nothing happens on plug-in:** check the log and that the agent is running:
  `launchctl print gui/$(id -u)/local.xbox-clone-init | grep state`.
- **Verified:** A, B, X, Y, LB, RB, LT and RT (analog), D-pad, Menu, View, Xbox button, in Apple Arcade and System
  Settings.
- **Not verified yet:**
  - The analog sticks. They stayed at their rest values in every test, so it's unclear whether that's because they
    weren't moved. Reports welcome.
  - Behaviour after Mac sleep/wake.
- **A genuine Xbox One S controller connected by USB** has the same USB ID, so it receives these packets too. That's
  untested. If it misbehaves, run `./uninstall.sh`.
- **A different clone with another VID/PID:** change `kIOHIDVendorIDKey` / `kIOHIDProductIDKey` in `src/main.swift`.
  Use `tools/gipprobe.c` first to check that it announces itself and responds to the same packets.

## Credits

- The init packets come from [paroj/xpad#161](https://github.com/paroj/xpad/issues/161) (found from a Windows USB
  capture by the issue reporter, patched in the xpad `zeroplus` branch).
- [SDL](https://github.com/libsdl-org/SDL)'s 2026 work on third-party Xbox controllers over libusb on macOS
  confirmed that raw USB access was viable.

## License

MIT. See [LICENSE](LICENSE).

Not affiliated with Microsoft or Apple. "Xbox" is a trademark of Microsoft; "Apple Arcade" is a trademark of Apple.
