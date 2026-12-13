# aacpd

**AirPods in-ear auto-pause and battery level for Linux.**

A small background daemon that brings two AirPods features to Linux desktops:

- **In-ear auto-pause.** Take an earbud out and your music pauses. Put it back
  and playback resumes.
- **Battery level in GNOME.** The AirPods' charge shows up in
  **Settings → Power** and in the Bluetooth quick settings menu, like any other
  Bluetooth device. GNOME also warns you when the battery is low.

It is written in C, has a single runtime dependency (`libsystemd`) and runs as
a systemd user service. It is light on resources: it sleeps until the AirPods
send something.

> aacpd is an independent project. It is not affiliated with, authorized or
> endorsed by Apple Inc. "AirPods" is a trademark of Apple Inc.

---

## Contents

- [How it works](#how-it-works)
- [Tested on](#tested-on)
- [Requirements](#requirements)
- [Build and install](#build-and-install)
- [Usage](#usage)
- [Configuration](#configuration)
- [Updating](#updating)
- [Uninstalling](#uninstalling)
- [Behaviour in detail](#behaviour-in-detail)
- [Known limitations](#known-limitations)
- [Troubleshooting](#troubleshooting)
- [Protocol notes](#protocol-notes)
- [Credits](#credits)
- [License](#license)

---

## How it works

AirPods expose more than the standard Bluetooth audio profiles. On top of A2DP
and HFP they speak a proprietary Apple protocol, usually called **AAP** or
**AACP**, on L2CAP channel (PSM) `0x1001`. Apple devices use it for battery
levels, ear detection, noise control, renaming and more. Linux does not speak
it, so by default you get audio and nothing else.

aacpd speaks just enough of that protocol to read two kinds of
notifications. It then forwards them to the parts of the desktop that already
know what to do with them:

```
AirPods ──AACP (L2CAP PSM 0x1001)──▶ aacpd
                                       │
            battery notifications ─────┼──▶ BlueZ (BatteryProvider1)
                                       │        └─▶ UPower ─▶ GNOME Settings,
                                       │                      quick settings,
                                       │                      low-battery alerts
                                       │
            ear-detection notifications┴──▶ MPRIS Pause / Play (session bus)
                                                └─▶ Firefox, Chrome, Spotify, VLC, …
```

- **Battery:** aacpd registers with BlueZ as a *battery provider* through
  `org.bluez.BatteryProviderManager1`. BlueZ then shows a standard
  `org.bluez.Battery1` interface on the AirPods device, as if the headset
  reported it natively. UPower and GNOME pick that up with no extra glue.
- **Auto-pause:** aacpd talks to media players over
  [MPRIS](https://specifications.freedesktop.org/mpris-spec/latest/), the
  standard D-Bus interface that Firefox, Chromium/Chrome, Spotify, VLC, mpv
  (with `mpv-mpris`), Rhythmbox and most other Linux players implement.

aacpd **only reads**. It never changes any setting stored on the AirPods.

## Tested on

| Component | Version |
|---|---|
| AirPods | AirPods (2nd generation), model A2031 |
| Distribution | Fedora 44 |
| Desktop | GNOME Shell 50 |
| BlueZ | 5.88 |
| systemd / libsystemd | 259 |

Other AirPods models use the same notification packets for battery and ear
detection, so they should work too. They are untested: reports are welcome.
The daemon is not GNOME-specific. Any desktop whose battery UI reads from UPower
(KDE Plasma, for example) should show the level, and any MPRIS player can be
auto-paused.

## Requirements

**To build:**

- a C compiler (GCC or Clang)
- [Meson](https://mesonbuild.com) ≥ 1.1 and Ninja
- pkg-config
- libsystemd development files, version ≥ 247

| Distribution | Install command |
|---|---|
| Fedora | `sudo dnf install gcc meson ninja-build pkgconf-pkg-config systemd-devel` |
| Debian / Ubuntu | `sudo apt install gcc meson ninja-build pkg-config libsystemd-dev` |
| Arch Linux | `sudo pacman -S gcc meson ninja pkgconf systemd-libs` |

The BlueZ development headers are **not** needed. The few L2CAP definitions
aacpd uses are declared in the source.

**To run:**

- BlueZ with `BatteryProviderManager1`. Check that it is available:

  ```sh
  busctl introspect org.bluez /org/bluez/hci0 | grep BatteryProviderManager1
  ```

  If that prints nothing, your BlueZ is either too old or ships the interface
  as experimental. Set `Experimental = true` in the `[General]` section of
  `/etc/bluetooth/main.conf` and restart Bluetooth with
  `sudo systemctl restart bluetooth`. Auto-pause works without it; only the
  battery level needs it.
- a systemd user session (the default on all major desktop distributions)
- AirPods already paired and connected through your normal Bluetooth settings

## Build and install

1. **Find the MAC address of your AirPods.** They must be paired. They are
   listed with the name you gave them:

   ```sh
   bluetoothctl devices
   # Device F0:D3:1F:XX:XX:XX AirPods
   ```

2. **Configure, build and install** into your home directory. No root is
   needed:

   ```sh
   git clone https://github.com/usb/aacpd.git
   cd aacpd
   meson setup build --prefix="$HOME/.local" -Dairpods_mac=F0:D3:1F:XX:XX:XX
   meson install -C build
   ```

   This installs two files:

   | File | Purpose |
   |---|---|
   | `~/.local/bin/aacpd` | the daemon |
   | `~/.local/share/systemd/user/aacpd.service` | the systemd user service, with your MAC address filled in |

3. **Enable and start the service:**

   ```sh
   systemctl --user daemon-reload
   systemctl --user enable --now aacpd.service
   ```

   From now on it starts automatically with your graphical session.

4. **Check that it works:**

   ```sh
   systemctl --user status aacpd
   upower -d | grep -A12 'dev_'      # your AirPods should appear with a percentage
   ```

   Then open **Settings → Power**. If Settings was already open, close and
   reopen it.

## Usage

There is nothing to do: once the service is running, it just works.

- Take either earbud out while something is playing: playback pauses.
- Put it back: playback resumes.
- Check the battery level in **Settings → Power**, in the Bluetooth section of
  the quick settings menu, or from a terminal:

  ```sh
  upower -d
  bluetoothctl info F0:D3:1F:XX:XX:XX | grep Battery
  ```

**Watching what it does.** aacpd logs every event to the journal:

```sh
journalctl --user -u aacpd -f
```

```
aacpd started for F0:D3:1F:XX:XX:XX (/org/bluez/hci0/dev_F0_D3_1F_XX_XX_XX)
bluez: F0:D3:1F:XX:XX:XX connected
bluez: battery provider registered
aacp: connected to F0:D3:1F:XX:XX:XX
battery: left 66%, right 66%, case n/a
battery: published 66%
in-ear: primary=in ear secondary=in ear
in-ear: primary=in ear secondary=out
mpris: Pause → org.mpris.MediaPlayer2.chromium.instance121171
in-ear: primary=in ear secondary=in ear
mpris: Play → org.mpris.MediaPlayer2.chromium.instance121171
```

**Running it by hand** without the service, for example while developing:

```sh
./build/aacpd F0:D3:1F:XX:XX:XX                    # default adapter /org/bluez/hci0
./build/aacpd F0:D3:1F:XX:XX:XX /org/bluez/hci1    # another adapter
```

Stop the service first (`systemctl --user stop aacpd`). Otherwise two
instances will fight over the same events.

## Configuration

Everything is set at configure time with Meson options:

| Option | Default | Description |
|---|---|---|
| `airpods_mac` | *(required)* | Bluetooth MAC address of the AirPods to manage |
| `systemd_user_unit_dir` | `<prefix>/<datadir>/systemd/user` | Where to install `aacpd.service` |

To change an option on an existing build directory:

```sh
meson configure build -Dairpods_mac=AA:BB:CC:DD:EE:FF
meson install -C build
systemctl --user daemon-reload
systemctl --user restart aacpd
```

To see all options and their current values, run `meson configure build`.

To use a Bluetooth adapter other than `hci0`, add its D-Bus path as a second
argument to `ExecStart=` in `data/aacpd.service.in`.

## Updating

```sh
git pull
meson install -C build                 # rebuilds if needed, then installs
systemctl --user daemon-reload         # only needed if the .service file changed
systemctl --user restart aacpd
```

## Uninstalling

```sh
systemctl --user disable --now aacpd.service
ninja -C build uninstall
systemctl --user daemon-reload
```

## Behaviour in detail

### Connection

- aacpd watches the AirPods' `Connected` property in BlueZ. It opens its own
  connection **only when BlueZ reports them as already connected**. It never
  starts a Bluetooth connection by itself, so it cannot pull the AirPods away
  from your phone or another computer.
- When the AirPods connect, it waits 2 seconds so that BlueZ and PipeWire can
  finish setting up the audio profiles. Then it opens the AACP channel, sends
  the handshake and subscribes to notifications.
- If the channel drops while the AirPods are still connected, it retries every
  10 seconds. When the AirPods disconnect, it closes the channel and removes
  the battery entry.
- If `bluetoothd` restarts, or the Bluetooth adapter goes away and comes back
  (after suspend, or when Bluetooth is switched off and on), aacpd
  registers again by itself.

### Auto-pause

AirPods report ear status as **primary / secondary** bud, not left / right.
Roles can swap: the bud that holds the link to the computer is the primary. For
that reason aacpd only looks at the overall state:

| Transition | Action |
|---|---|
| both in ear → **any** bud out (or in the case) | pause every MPRIS player that is *Playing*, and remember which ones |
| → both in ear again | resume **only** the players aacpd paused, and only if they are still *Paused* |
| both buds back in the case | forget the remembered players, so nothing resumes by surprise later |

So if you pause something yourself, aacpd never starts it again, and it never
resumes a player you started yourself in the meantime.

### Battery level

The system shows **one** percentage per device, while AirPods report three:
left, right and case. aacpd publishes:

1. the **lowest** of the buds that are in use (not charging);
2. if both buds are charging in the case, the lowest of the two;
3. nothing (the entry disappears) if neither bud reports a level.

The case level is not published. In testing it was only reported while at
least one bud was inside the case. When reported, it is visible in the journal.

The AirPods send a battery update about once a minute and whenever the state
changes.

## Known limitations

- **One pair of AirPods per instance.** The MAC address is fixed at build time.
- **Case battery is not shown in GNOME.** See [Battery level](#battery-level).
- **No left/right double-tap remapping.** On 2nd-generation AirPods a double tap
  sends the configured action as a standard AVRCP media key. If both buds are
  set to Play/Pause, the computer receives identical events and cannot tell
  which side was tapped. The AACP channel does not report taps either. Per-bud
  actions can only be changed in the AirPods' own settings, from an Apple
  device.
- **Single tap does nothing** on AirPods 1st and 2nd generation. This is a
  hardware limit, not something software can change.
- **Short audio gap when the primary bud is removed.** The AirPods hand over
  the link to the other bud. This happens inside the headset, with or without
  aacpd.
- **No settings changes.** aacpd does not rename, set noise control, change
  tap actions and so on. See [LibrePods](#credits) for a full-featured app.

## Troubleshooting

**`bluez: RegisterBatteryProvider failed: ...` in the log**
Your BlueZ does not expose `BatteryProviderManager1`, or exposes it only in
experimental mode. See [Requirements](#requirements). Auto-pause still works.

**The battery does not appear in Settings → Power**
- Check that the log says `battery: published NN%`.
- Check UPower directly: `upower -d`. If the AirPods are listed there, close and
  reopen GNOME Settings.
- The entry only exists while the AirPods are connected and at least one bud
  reports a level.

**`aacp: connection failed: ...` repeating in the log**
- Make sure the MAC address is right: `systemctl --user cat aacpd`.
- Another program may hold the AACP channel. LibrePods or a second aacpd
  instance are the usual suspects. Stop it and restart aacpd.
- Disconnect and reconnect the AirPods from the Bluetooth settings.

**The service does not start at login**
It is tied to `graphical-session.target`. Check with
`systemctl --user is-enabled aacpd` and
`systemctl --user status graphical-session.target`. On a non-systemd-managed
session you can start it by hand or change `WantedBy=` to `default.target`.

**Music pauses but does not resume**
aacpd only resumes players it paused itself, and only when **both** buds are
back in your ears. If you put the buds in the case in between, it forgets on
purpose.

**A player is not paused**
It probably does not implement MPRIS. Check with:

```sh
busctl --user list | grep org.mpris.MediaPlayer2
```

## Protocol notes

All AACP data packets start with the header `04 00 04 00`, followed by an
opcode and a payload. aacpd uses only the following:

| Direction | Packet | Meaning |
|---|---|---|
| → AirPods | `00 00 04 00 01 00 02 00 00 00 00 00 00 00 00 00` | handshake |
| → AirPods | `04 00 04 00 0F 00 FF FF FF FF` | subscribe to notifications |
| ← AirPods | `04 00 04 00 04 00 <n> { <comp> 01 <level> <status> 01 } × n` | battery |
| ← AirPods | `04 00 04 00 06 00 <primary> <secondary>` | ear detection |

Values:

- **Battery component:** `02` = right, `04` = left, `08` = case
- **Battery status:** `01` = charging, `02` = not charging, `04` = disconnected / not available, `05` = optimized charging
- **Battery level:** percentage, 0–100
- **Ear status:** `00` = in ear, `01` = out of ear, `02` = in case

Example: `04 00 04 00 04 00 03 04 01 4C 02 01 02 01 4C 02 01 08 01 00 04 01` means
left 76 % not charging, right 76 % not charging, case not available.

The other packets the AirPods send (device information, audio source, settings
and so on) are ignored. Full protocol documentation is maintained by the
projects listed below.

## Credits

The protocol knowledge used here comes from the people who reverse-engineered
it:

- [LibrePods](https://github.com/librepods-org/librepods): a full-featured
  open-source AirPods app for Android and Linux, with detailed
  [AAP definitions](https://github.com/librepods-org/librepods/blob/main/docs/AAP%20Definitions.md).
- [tyalie/AAP-Protocol-Defintion](https://github.com/tyalie/AAP-Protocol-Defintion):
  the first public documentation of the protocol.

aacpd contains no code from either project.

## License

Copyright © 2026 Boban Spiroski <boban.spiroski@nocte.org>

aacpd is free software, released under the
[GNU General Public License v3.0 or later](LICENSE).
