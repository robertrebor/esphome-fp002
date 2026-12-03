# ESPHome component for the GROW FP002 facial / palm-vein recognition module

An unofficial [ESPHome](https://esphome.io/) external component for the
**GROW FP002** "Facial and Palm Vein Recognition Module" (Hangzhou Grow
Technology Co., Ltd, sold on AliExpress/AliExpress-adjacent stores as a
"UART facial recognition module with palm vein function"). It talks to the
module over its native UART protocol (obtained directly from the
manufacturer's User Manual, V1.01), so no camera streaming, no cloud, no
extra microcontroller-side ML - the module does the recognition itself and
just reports the result over serial.

Built and documented with help from Claude (Anthropic), based on the
official GROW FP002 UART protocol manual.

## Why

There's no "face recognition sensor" story in ESPHome's built-in component
list, and this specific module (cheap, UART, does the recognition on-board)
isn't supported anywhere I could find. This component wires it up as a
normal ESPHome device: sensors/binary_sensors/automation triggers for
recognition events, plus the ability to enroll and delete users straight
from Home Assistant.

**Status: works against the documented protocol and passes ESPHome's config
validation / code generation, but I don't have exhaustive hands-on hours on
real hardware yet.** Framing, checksum and field offsets are transcribed
carefully from the manual - see "Known unknowns" below for the one spot
that's genuinely ambiguous in the manual itself. Feedback / test reports
very welcome, that's the point of this thread.

## What it does

- Parses the module's binary UART protocol (sync word `EF AA`, MsgID, size,
  data, XOR checksum).
- Continuously re-issues a "verify" command in the background
  (`auto_verify`, on by default) so recognition just runs, no polling logic
  needed on your end.
- On a match: a `binary_sensor` (face recognized, on for 2 s per recognition), a
  `text_sensor` with the recognized user's name, a `sensor` with their
  numeric id, plus `on_face_recognized` / `on_face_rejected` automation
  triggers - wire these to a relay/lock, a notification, whatever you need.
  `on_face_rejected` gets `reason` and `face_seen` (true when someone was
  actually in front of the module, false for an empty-scene timeout).
- **Enroll / delete users directly from Home Assistant**, no companion app,
  no vendor Windows tool required, no Developer Tools/Actions either: it's a
  handful of regular entities (a text box, some toggles, buttons) that show
  up on the device itself under **Settings -> Devices & Services -> ESPHome**,
  right alongside its other sensors. Optional native HA actions
  (`esphome.<device>_add_user`, `..._delete_user`, `..._delete_all_users`)
  are also there if you'd rather drive this from an automation/script.
- A `registered_user_ids` / `registered_user_count` sensor pair, auto
  refreshed after boot and after every enroll/delete, so you can actually
  see which id to delete.
- Status and event entities (module ready, enroll status/progress, last
  event), a **custom web dashboard** served by the device itself, and a ready
  made **Home Assistant dashboard card** - see below.

Enrollment defaults to the module's **interactive 5-direction enroll**
(`MID_ENROLL`: center, right, left, down, up) rather than a single photo, for
better recognition accuracy. Since there's no screen to show "turn left /
turn right" prompts, the module's own status LED is used as the feedback
channel instead: it is **steady red** while the module waits for the face,
blinks **green once per captured direction** (then back to red) and **goes
off** when the enroll ends - on success or failure; wire `on_enroll_success`
/ `on_enroll_failed` to whatever notification you want in Home Assistant, and
have the person slowly turn their head and pause after each blink. Pass
`quick: true` to the `add_user` service (or `quick=true` to `enroll_user()`)
for the old one-photo enroll instead - faster, but likely less robust.
Palm-vein users always use the one-photo command, since the module has no
interactive mode for palm vein.

## Hardware

- The module itself: search AliExpress for "FP002 facial recognition
  module" / "GROW FP002" (~€15-20 at the time of writing). Comes with a
  6-pin JST/MX1.25 connector.
- Any ESP32 board with a spare UART.

Pinout (module -> ESP32):

| Module pin | Function | Connect to |
|---|---|---|
| 1 VCC | Power, 4.5-12V | External supply (see note below) |
| 2 GND | Ground | Common ground with the ESP32 |
| 3 TXD | Module -> host, TTL | ESP32 RX pin |
| 4 RXD | Host -> module, TTL | ESP32 TX pin |
| 5 IR | IR presence output | Optional: any free GPIO (GPIO4 below), see [IR presence sensor](#ir-presence-sensor-optional) |
| 6 VCC | IR sensor power, 3-5V | Optional: ESP32 3V3, only if you wire pin 5 |

The module draws up to ~200mA at 4.5-12V, so it will very likely need its
own supply rather than the ESP32's onboard 3.3V regulator - check your
board's regulator headroom before relying on it.

## IR presence sensor (optional)

Besides the camera, the module has a separate low-power IR proximity
sensor: pin 6 powers it (3-5V), pin 5 goes high while someone is in front
of the module (manual: up to ~70 cm). By default (`auto_verify: true`) the
component keeps the module verifying all the time - the module then runs
at ~200mA, gets warm and flashes its IR LEDs at everyone walking by. With
the IR sensor wired up, recognition only runs while someone is actually
there and the module idles in standby (~38mA) the rest of the time.

Wiring: pin 6 (VCC IR) -> ESP32 **3V3** (so the output is 3.3V and safe
for the GPIO), pin 5 (IR) -> a free GPIO, e.g. GPIO4. On real hardware
the output gives ~1-1.5 s pulses on movement and stays high while a
person keeps standing in front of it, hence the `delayed_off` filter.

```yaml
fp002:
  # ...
  auto_verify: false      # recognition is started by the presence sensor below

binary_sensor:
  - platform: gpio
    id: presence
    name: "Presence"
    device_class: occupancy
    pin:
      number: GPIO4
      mode:
        input: true
        pulldown: true      # keeps the pin low if the output ever floats
    filters:
      - delayed_off: 5s     # bridge the gaps between the ~1-1.5 s pulses
    on_press:
      - lambda: id(fp002_module).start_verify();   # someone came -> recognize

interval:
  # While someone stays in front and wasn't recognized yet, try again.
  # start_verify() skips itself if the module is busy (verify/enroll/delete)
  # or an LED blink is still running.
  - interval: 8s
    then:
      - if:
          condition:
            binary_sensor.is_on: presence
          then:
            - lambda: id(fp002_module).start_verify();
```

`Presence` also shows up in Home Assistant as an occupancy sensor
("someone is standing at the door"). Enrolling, deleting and the web
dashboard work the same either way - only the background recognition is
triggered differently. Going back is just `auto_verify: true`.

## Buzzer feedback (optional)

The module's LED is hard to see while you turn your head during the
5-direction enroll, so a small buzzer on a free GPIO helps. Everything is
plain ESPHome automations on the component's triggers - no extra code in
the component. Example for an **active** buzzer on GPIO13 (one that beeps
by itself when powered; drive it through a transistor if it draws more than
~12 mA):

```yaml
output:
  - platform: gpio
    pin: GPIO13
    id: buzzer

fp002:
  # ...
  enroll_progress:
    name: "Enroll Progress"
    on_value:                      # +1 per captured direction = green LED blink
      - if:
          condition:
            lambda: 'return x > 0;'  # 0 = enroll just started, no beep
          then:
            - output.turn_on: buzzer
            - delay: 120ms
            - output.turn_off: buzzer
  on_face_recognized:              # 2 short beeps
    - output.turn_on: buzzer
    - delay: 100ms
    - output.turn_off: buzzer
    - delay: 100ms
    - output.turn_on: buzzer
    - delay: 100ms
    - output.turn_off: buzzer
  on_face_rejected:                # 1 long beep, only if someone was there
    - if:
        condition:
          lambda: 'return face_seen;'
        then:
          - output.turn_on: buzzer
          - delay: 800ms
          - output.turn_off: buzzer
```

`face_seen` follows exactly the rule of the red LED blink and the
"Rejected" event, so the long beep never sounds for an empty-scene timeout
(e.g. the IR presence sensor reacting to someone walking past). For a
**passive** buzzer use an `ledc` output and set a frequency
(`output.ledc.set_frequency` + `output.set_level: 50%`) instead of
`output.turn_on`. With the IR presence sensor and its 8 s retry interval, a
person who keeps standing in front of the module is recognized - and beeped
at - again every 8 s.

## 3D-printed enclosure (optional)

The [`enclosure/`](enclosure/) folder holds a wall-mounted box for an
ESP32-DevKitC V4 (wired with Dupont cables) with the FP002 module in the front
panel. Outer size approx. 50 × 94 × 30 mm.

| File | What it is |
|---|---|
| `krabicka_telo.stl` / `.step` | Body (shell) — front panel with the Ø32.4 mm opening for the FP002, USB-C opening in the bottom wall |
| `krabicka_veko.stl` / `.step` | Lid — mounts to the wall, carries the ESP32 holder rails |
| `krabicka_parametricky.py` | Parametric [CadQuery](https://cadquery.readthedocs.io/) source (all dimensions in mm at the top of the file) |

Notes:
- Lid to wall: 2 × screw Ø4.5 mm holes with countersink on the inside.
- Body to lid: 4 × M3 screws (horizontal, from the top and bottom), self-tapping into Ø2.6 mm holes in the lid tabs.
- The ESP32 sits on the lid upside down, pins with Dupont cables toward the lid; the USB-C end points down to the opening in the bottom wall.
- Printed in PLA/PETG; STL files are oriented as modelled, rotate as needed in your slicer.
- The STL files are a fixed export; to change dimensions, edit the parameters in the `.py` file and re-export with CadQuery.

## Installation

Add this repo as an external component in your ESPHome YAML:

```yaml
external_components:
  - source: github://robertrebor/esphome-fp002@v1.3.2
    components: [fp002]
```

(If you forked this under your own account, point the URL at your fork
instead.)

Then see [`example.yaml`](example.yaml) for a complete working configuration,
including the add/delete-user entities described below. The short version:

```yaml
uart:
  id: fp002_uart
  tx_pin: GPIO17
  rx_pin: GPIO16
  baud_rate: 115200

fp002:
  id: fp002_module
  uart_id: fp002_uart
  auto_verify: true
  face_recognized_binary_sensor:
    name: "Face Recognized"
  recognized_user_name:
    name: "Recognized User Name"
  recognized_user_id:
    name: "Recognized User Id"
  registered_user_ids:
    name: "Registered User Ids"
  registered_user_count:
    name: "Registered User Count"
  on_face_recognized:
    - logger.log:
        format: "Recognized user %u (%s)"
        args: ["user_id", "user_name.c_str()"]
```

## Status and event entities

Optional entities that show what the module is doing - the web dashboard and
the Home Assistant card below are built on them, but they're useful on their
own too:

```yaml
fp002:
  # ...
  registered_palm_user_ids:
    name: "Registered Palm User Ids"  # text, palm-vein user ids (501-800), e.g. "501,503"
  registered_palm_user_count:
    name: "Registered Palm User Count"
  recognized_user_admin:
    name: "Recognized User Is Admin"  # binary_sensor, admin flag of the last recognized user
  module_ready:
    name: "Module Ready"      # binary_sensor, on while the module answers over UART (off after 3 missed replies)
  enroll_status:
    name: "Enroll Status"     # text, e.g. "Step 3/5: face left", "Done: name (ID 5)", "Failed: timeout"
  enroll_progress:
    name: "Enroll Progress"   # number of captured directions during an interactive enroll, 0-5
  last_event:
    name: "Last Event"        # text, e.g. "Recognized: name (ID 4)", "Rejected: not recognized (timeout)"
```

The admin flag is just a label stored with each user at enroll time - the
module itself gives admins no extra rights. It's returned on every
recognition (also as the `admin` argument of `on_face_recognized`, e.g. to let
only admins open a particular door), and **Delete All Users -> General users
only** removes every user *without* it.

`last_event` is deliberately quiet: a recognition is reported once when the
person changes or comes back, not on every verify cycle while they keep
standing in front of the module, and a rejection only when the module
actually saw a face or palm - an empty scene timing out every few seconds is
not logged. Other events: enrolled, enroll failed, deleted, delete failed,
bulk delete, module ready / module restarted / module not responding.

`module_ready` goes off when the module stops answering (3 commands in a row
without a reply - e.g. a loose UART wire or a hung module) and back on as soon
as it answers again. When the module is idle (IR presence sensor mode) the
ESP32 checks on it with a status request after 60 s without any message from
it, so an unplugged module shows up within about a minute.

## Web dashboard

`example.yaml` enables a custom page on the device itself, at
`http://<device-ip>/`, replacing the default ESPHome entity list:

- module and connection status,
- last recognized user,
- enroll form with live 5-direction progress (center / right / left / down /
  up) and hints for the person being enrolled,
- registered user ids (click one to select it for deletion), delete by id and
  delete all with a confirmation prompt,
- event log since the page was opened,
- English / Slovak (toggle in the header, defaults to the browser language and
  remembers the choice; status and event texts from the firmware are
  translated in the page, the firmware itself stays English).

```yaml
web_server:
  version: 3
  js_url: "https://cdn.jsdelivr.net/gh/robertrebor/esphome-fp002@v1.3.2/web/fp002-ui.js"
```

The page is a single script, [`web/fp002-ui.js`](web/fp002-ui.js), that uses
only the standard ESPHome web server API (live updates over `/events`,
commands as `POST /<domain>/<entity name>/<action>`), so all logic stays on
the ESP32. With `js_url` the browser downloads the script from jsDelivr (the
default ESPHome page does the same from esphome.io). To keep the device fully
offline, copy `web/fp002-ui.js` next to your YAML and embed it in the
firmware instead:

```yaml
web_server:
  version: 3
  js_url: ""
  js_include: "fp002-ui.js"
```

The web server has no login by default - anyone on your network who opens the
page can enroll or delete users. To require a username and password, add:

```yaml
web_server:
  # ...
  auth:
    username: admin
    password: !secret web_password
```

It expects the entity names from `example.yaml`; if you rename entities,
adjust the `ENTITIES` table at the top of the script. Entities you didn't
configure are simply hidden.

## Home Assistant dashboard card

[`ha/dashboard-card.yaml`](ha/dashboard-card.yaml) is the same overview as a
Home Assistant card, built only from standard cards (no HACS needed): module
status, last recognition, enroll form with status, user management with
confirmation on delete, and an event log. In a dashboard: **Edit dashboard ->
Add card -> Manual**, paste the file. It assumes the device is named
`fp002-face-recognition`; otherwise search/replace `fp002_face_recognition`
with your device name.

## Managing users as device entities (recommended)

`example.yaml` adds these as plain entities on the `fp002` device - no
Developer Tools, no calling a service, just fill in/flip/press like any
other entity. They show up under **Settings -> Devices & Services ->
ESPHome -> your device** (and on its device page), right next to
`Registered User Ids`/`Registered User Count`:

- **New User Name** (text) - who you're enrolling.
- **New User Is Admin** / **New User Is Palm Vein** / **New User Quick
  Enroll (single photo)** (switches) - flip on whichever apply, leave the
  rest off. Quick enroll off = the interactive 5-direction enroll (the
  default and the recommended one - see the step-by-step below); palm vein
  always uses single-photo regardless of the quick switch, since the module
  has no interactive mode for it.
- **Enroll New User** (button) - starts it, using whatever's currently set
  in the fields/switches above.
- **Delete User Id** (number) + **Delete User Is Palm Vein** (switch) +
  **Delete User By Id** (button) - delete one user.
- **Delete All Users - Which** (dropdown: all/face only/palm only/general
  only) + **Delete ALL Users** (button) - bulk delete. **Destructive**, so
  it's confirmed on the ESP32 itself: the first press only arms it (shown in
  **Last Event**), a second press within 15 s deletes, otherwise it's
  cancelled automatically. (The `delete_all_users` API action stays a single
  call - an automation calling it means it.)
- **Enroll New User** is ignored while another enroll is still running, and
  fails right away with "module not ready" if the module isn't answering.

## Calling it from an automation or script (optional)

If you'd rather trigger add/delete from an automation or script instead of
clicking through entities, `example.yaml` also has an `api: actions:`
block exposing the same three actions under **Developer Tools -> Actions**:
`esphome.<device>_add_user` (fields `user_name`, `admin`, `palm_vein`,
`quick`), `esphome.<device>_delete_user` (`user_id`, `palm_vein`), and
`esphome.<device>_delete_all_users` (`type`: 0=all, 1=face, 2=palm,
3=general). It's independent of the entities above - keep it, or delete the
whole block from your YAML if you only want the entities.

## Enrolling a new user, step by step

How to actually move your head for each direction:

![How to position your face for each enroll direction: pitch up/down, yaw left/right, and don't roll/tilt your head sideways](docs/face-orientation.png)

Pitch (nod) up/down and yaw (turn) left/right are both fine and expected -
those are exactly the up/down/left/right directions the module asks for.
Rolling/tilting your head sideways (last picture, the one with the red X) is
what to avoid for *every* direction, including center - it throws off the
angle detection regardless of which direction is currently being captured.

1. Position the module at face height, roughly **45-65cm** away (the
   manual's optimal range for face registration - it'll work anywhere from
   20-90cm, but closer to the optimum registers more reliably).
2. In Home Assistant, find the FP002 device (Settings -> Devices &
   Services -> ESPHome, or its device page), type the person's name into
   **New User Name**, flip **New User Is Admin** on if needed, and leave
   **New User Quick Enroll** off for the more accurate interactive enroll.
   Then press **Enroll New User**.
3. Have the person look straight at the module (center/front). The LED is
   **steady red** while the module waits for the face and blinks **green
   once** as soon as that direction is captured, then turns red again for
   the next one.
4. One direction at a time - this component asks for them in the order
   **center -> right -> left -> down -> up** - have the person slowly turn
   or tilt their head into position (see the picture above) and **hold it
   steady** for a moment. The manual is explicit about this: turn slowly and
   hold the pose, don't snap back to center right away - the module needs a
   moment to read the angle. Wait for the next green blink before moving on
   to the next direction.
5. Only pitch (nod up/down) and yaw (turn left/right) - never roll/tilt the
   head sideways, for any of the 5 directions (the red-X picture above).
6. After the 5th direction (up) is captured, the LED blinks **green** once
   more and **goes off**, and the module assigns the new user their id - `on_enroll_success` fires
   (check the log, or whatever automation you wired it to), and
   `registered_user_ids` refreshes automatically so you can see the new id.
7. If the LED instead **goes off** without that last green blink and Enroll
   Status shows `Failed: ...`, something failed partway through
   (moved too fast, bad lighting, one direction timed out) - check
   `on_enroll_failed` / the log for the reason code. A failed attempt
   doesn't leave anything partially registered, so just call `add_user`
   again from the start.
8. In a hurry, or enrolling a palm instead of a face? Flip **New User Quick
   Enroll** and/or **New User Is Palm Vein** on before pressing **Enroll New
   User** for the old single-photo enroll instead - one frontal photo, no
   multi-step dance, just somewhat less robust for recognition afterwards.
   For a palm, see the next section.

## Enrolling a palm (palm vein), step by step

Palm vein recognition reads the vein pattern under the skin of your palm
with the module's near-infrared camera, so it works at a much shorter
distance than a face. The steps below follow the manufacturer's manual
(sections 1.2 and 5.4.2) - they haven't been verified on real hardware yet,
reports welcome.

1. Have the hand ready about **15-20cm** in front of the module (the
   manual's palm registration distance; recognition later works at
   10-20cm).
2. In Home Assistant, on the FP002 device page, type the person's name into
   **New User Name**, flip **New User Is Palm Vein** on (and **New User Is
   Admin** if needed), then press **Enroll New User**. The **New User Quick
   Enroll** switch doesn't matter here - palm vein is always a single-frame
   enroll, the module has no interactive mode for it.
3. Hold the palm facing the module, fingers naturally spread, directly in
   front of the camera. Move it **slowly back and forth** (towards the module
   and away from it) until the enroll completes. The module waits up to
   `enroll_timeout` seconds (15 by default) for a usable palm.
4. There are no per-direction blinks for a palm: the LED is **steady red**
   while the module waits for the palm, blinks **green** once on success and
   **goes off** when the enroll ends (on failure without the green blink);
   `on_enroll_success` / `on_enroll_failed` fire the same way as for a face.
5. Palm users get ids from **501 to 800** (300 users max), separate from face
   ids (1-500). The new id is in the log and in the `user_id` argument of
   `on_enroll_success`.
6. Turn **New User Is Palm Vein** back off before enrolling a face again.
7. To delete a palm user, set **Delete User Id** to its id (501+), flip
   **Delete User Is Palm Vein** on and press **Delete User By Id** (see
   "Design notes" below for why this is the one spot worth checking with
   `logger: level: VERBOSE`).

Recognition needs no extra setup: the same background verify that matches
faces also matches palms, and the result shows up in the same **Recognized
User Name** / **Recognized User Id** entities.

Palm users are listed separately, in the optional **Registered Palm User
Ids** / **Registered Palm User Count** entities (refreshed together with the
face list after boot, enroll and delete); **Registered User Ids** / **Count**
stay face-only.

## Security notes

- **Who can manage users.** Enroll and delete are available to anything that
  can talk to the ESP32: the Home Assistant API (set an `api: encryption: key`),
  the web page (add `web_server: auth:` or remove `web_server`), OTA (set an
  `ota:` password) and the WiFi fallback access point (give `ap:` a password,
  otherwise anyone in WiFi range can join it when your WiFi is down and open
  the web page at 192.168.4.1). Someone who can enroll can add their own face
  as an admin.
- **The module link is not authenticated.** The ESP32 trusts whatever arrives
  on its UART RX pin. Anyone who opens the box and replaces the module with
  their own device can send a "recognized, admin" reply. If the result opens a
  door, keep the relay/lock and the decision **inside** the protected area
  (e.g. a Home Assistant automation or a second ESP32 behind the door), not in
  the box mounted outside next to the module, and don't rely on the outdoor
  box alone being screwed shut.
- **`Face Recognized` is a pulse.** It turns on for 2 s on every recognition,
  so each recognition (also of the same person) is a new off -> on change. For
  a door, trigger on that change or use `on_face_recognized`, not on the
  `Recognized User Name` text (it doesn't change when the same person comes
  back).
- **Web page script.** With `js_url` the browser loads `fp002-ui.js` from
  jsDelivr (GitHub). `js_include` embeds it in the firmware instead, so the page
  works without internet and doesn't depend on anything outside your network.

## Design notes / known unknowns

**Interactive enrollment without a screen.** `MID_ENROLL` (5 directions:
center, right, left, down, up) needs a command *per direction*, each waited
on for its own REPLY - there's no single "just do it" command. Normally
you'd pair that with a live UI showing "turn left / turn right / done".
Since a Home Assistant service call has no such UI, this component instead
drives the module's own status LED (`MID_LED_CONTROL`) as the feedback
channel: steady red while waiting for the face, a green blink after each
captured direction (then red again), LED off when the enroll ends. The LED
writes are fire-and-forget and non-blocking (`loop()` advances a small blink
state machine and only sends the next direction's command once the blink for
the previous one finishes), so it never blocks the rest of the device. After
a verify the LED blinks **green 2x** when someone was recognized and **red
2x** when a face/palm was seen but rejected (`recognition_led: false` turns
this off); an empty-scene timeout gives no blink. No new verify is started
while a blink is running, so LED frames never hit a running verify, and a
command is never written right behind an LED frame: it waits until the module
acknowledged the LED write (or 300 ms passed) - on real hardware a command
sent directly after an LED frame was occasionally dropped by the module. `quick: true` skips all of this
and falls back to the original single-frame `MID_ENROLL_SINGLE` command.

**`MID_DELUSER` command byte vs `user_type` field.** The manual's table for
this command lists two different command bytes - `0x20` for a face user and
`0x80` for a palm-vein user - *and* a `user_type` data byte (0=face,
1=palm) inside the same command's payload, which is redundant on its face.
This component sends both (the matching command byte *and* the `user_type`
byte) to be safe either way the module's firmware actually interprets it.
If deleting a palm-vein user doesn't work for you, this is the first thing
to check with `logger: level: VERBOSE` - reports welcome.

## Protocol reference (for anyone extending this)

- UART: 115200 baud, 8N1, 3.3V logic.
- Frame: `EF AA` + MsgID(1) + Size(2, big-endian) + Data(N) + Checksum(1).
- Checksum = XOR of MsgID, both size bytes, and all data bytes (sync word
  excluded).
- Top-level MsgID is `0x00` for a REPLY (response to a command) or `0x01`
  for a NOTE (unsolicited message - boot-ready, live face state during a
  scan, etc).
- Inside a REPLY, the first data byte is the original command's `mid`, the
  second is the `result` code (`0x00` = success), the rest is
  command-specific.
- `MID_VERIFY` (`0x12`) success payload: user_id (2 bytes, MSB first),
  user_name (32 bytes), admin (1 byte), unlock_status (1 byte).
- `MID_ENROLL_SINGLE` (`0x1D`): admin(1) + user_name(32) + face_direction(1,
  `0x00`=face/`0xFD`=palm) + timeout(1). Reply: user_id(2) + status(1).
- `MID_ENROLL` (`0x13`, interactive): admin(1) + user_name(32) + direction(1,
  one of `0x01` center/`0x02` right/`0x04` left/`0x08` down/`0x10` up) +
  timeout(1) - sent once per direction. Reply: user_id(2, `0xFFFF` while more
  directions are still needed, the real id once all 5 are captured) +
  face_direction(1, cumulative bitmask of directions captured so far).
- `MID_LED_CONTROL` (`0x90`): color(1, `0x00`=green/`0x01`=red/`0x02`=white) +
  switch(1, **inverted**: `0x00`=on/`0x01`=off). No meaningful reply data.
- `MID_DELUSER`: `0x20` (face) or `0x80` (palm), payload user_id(2) +
  user_type(1). No reply data.
- `MID_DELALL` (`0x21`): type(1) + begin_id(2) + end_id(2, only meaningful
  when type=4). No reply data.
- `MID_GET_ALL_USERID` (`0x24`): fmt(1) - this component uses the
  "short"/bitmap format. Reply: count(2) + a bitmap where bit `n` of byte
  `k` (0-indexed) means user id `k*8 + n + 1` is registered.

The full command table (image capture, template upload/download, LED
control, encrypted comms, etc.) is documented in the manufacturer's manual -
worth requesting directly from the seller if you buy the module, they were
responsive when asked.

## License

MIT, see [LICENSE](LICENSE).
