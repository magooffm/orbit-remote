# Roadmap

Ideas for Orbit Remote (Home Ring until 1.7.3), roughly in the order they build on each other. Nothing here is promised.

## Done in 1.5.0

- Customise on screen (the gear): hide, rename, move a thing to another kind, leave a light out of room switching.
- One setup for every screen, per account, or per screen.
- Groups: rooms of your own, holding things from any real rooms.
- My view / Everything switch.

## Done in 1.6.0

- Places: give each kind (and each system in By system) a fixed spot on the ring, in every room.
- Colours for kinds, floors, rooms, groups and single things.
- Look: Dark, Light, or follow Home Assistant's theme, per screen or per person like the rest of the setup.
- After a Home Assistant restart, an open screen no longer treats an unread setup as an empty one, and never saves over it.
- The setup keeps fields it does not know, so an older card can no longer strip what a newer one saved.

## Done in 1.7.0

- A bar above the ring: pick the kinds to show (one kind drops the kind ring entirely), By room / By system, Lock layout.
- Two rings at a time by default, set per screen.
- Sensors and Other left out of All unless picked.

## Done in 1.7.1

- Ring only (the new default): no corners or panel, the ring has the whole card. Tap a light, switch, fan, speaker or blind to switch it; tap anything else or hold any thing for Home Assistant's own dialog. The panel shows only while customising. `layout: full` or Customise brings corners and panel back, per screen.

## Done in 1.7.2

- Choose what floor and room labels say: temperature, readings such as humidity or CO₂, and how many of each kind are on. One shared choice per level, and an own choice for any floor or room.

## Done in 2.0.0

- The card is now only the knob's editor, rebuilt around it; the old dashboard card stays in 1.7.3.
  - A working copy of the knob, drawn as the knob draws it, from live states; turning only previews.
  - Layout: rename (with a hint when the knob would cut a name), drag to reorder, rooms and floors of your own, things added from a list by their Home Assistant room, undo. Kept by the integration in Home Assistant's storage.
  - Settings: the outside temperature sensor, and the knob's own settings (step, send delay, dim and sleep times, vibrations with a try button, never sleep).
  - Scenes: the knob's saved scenes, with their colours and dates; clear a slot.
  - Live: a switch that makes the copy act for real, as the knob does (values once it rests, buttons, scene restore).
  - The knob's status (awake, battery) and Send now.
- The knob: dim and sleep times as settings, an Awake sensor, and actions for the card (try a vibration, clear a scene).
- Renamed to **Orbit Remote**, and packed as a Home Assistant integration (HACS type Integration) instead of a script and template sensors:
  - It keeps the layout and the scenes' copy in Home Assistant's storage, sends the rooms and scenes when the knob wakes or the layout changes, clears scenes on a sleeping knob when it wakes, and keeps Never sleep for it. The editor is a panel in the sidebar (admins only); the integration has no entities of its own.
  - Set up from Settings → Devices & services; it takes over Home Ring's layout and scenes.
  - The knob's firmware can be used as an ESPHome package straight from the repository.
  - Tests against Home Assistant's own test framework, run in the GitHub workflow with hassfest and the HACS check.

## Done in 2.1.0

- The knob's device file holds everything that is yours (Wi-Fi, fixed address, API key) in plain ESPHome sections; the firmware from GitHub holds none of it.
- The firmware reports its version; Home Assistant shows a repair notice, and the editor a hint, while the knob runs older firmware than the integration came with.
- The firmware needs ESPHome 2026.12 or newer and says so; it is built with the newest ESPHome and its beta on every change and every week.

## Done in 2.1.1

- The knob's battery percentage is steady: it measures every second and ignores the short dips, which made a full battery show anything from 60 to 100 %.
- The editor's Never sleep switch is visible again.
- On phones, the ring scrolls away with the page instead of staying over the lists, and the settings use the full width.
- The device file encrypts updates over Wi-Fi with the API key, without a second key, and refuses unencrypted ones.

## Next release

- Child lock: a three-digit code on the knob for heating, music, blinds or lights, set in the editor, all day or at certain times; an action to switch it from automations. The ring in the editor can use it too, with a checkbox.
- Cooldown: a pause for lights and blinds after many quick switches.

## Ideas

### Editor

- **Looks:** a light look for the page around the knob; themes for the knob itself, chosen in the editor.
- **Phone:** a layout for narrow screens, with touch turning.

### New or changed things in Home Assistant

Once you have your own layout, a new lamp doesn't reach the knob until you add it in the editor, a renamed entity id drops off the knob without a word, and so does a thing you remove.

- **A notice in Home Assistant** (a repair notice, like the one for old firmware; no entities needed) when a light, blind, speaker or thermostat on the knob is renamed or removed, or a new one appears. One notice for everything, sent once things have settled: a new device often gets its room and name a little later, and a device that is only offline is not a removed one.
- **One place to deal with it:** the notice leads to the editor, which opens with a "What's new" list.
  - New: **Add** (already sorted into the matching room, with a short name) or **Not on the knob**, which is remembered, so it never asks again. **Add all** for several at once.
  - Changed: a new entity id is followed by itself, keeping its place and its name on the knob. A changed name or room is offered, old → new, and never overwrites a name you gave it.
  - Removed: **Remove**, or **Replace with…** for a swapped device, which takes over its place and name.
- **The knob gets it** straight away when awake, otherwise when it next wakes.
- To decide: which changes deserve a notice and which only show in the editor; whether saved scenes follow a renamed or replaced light.

### Knob: a smoother ring

Built and measured on a real knob: about 32 frames a second while the ring turns, and up to 58 when only part of the screen changes. It was about 10: LVGL spent about 2 ms on each of the ring's 20–30 arcs, and a click was only felt once the frame was done.

- **The ring is drawn by our own code** (`ring_painter.cpp`): each pixel's angle and distance from the centre are worked out once at start-up, and each frame is coloured from a small table. Its names and icons are drawn once and reused. LVGL only does the centre, the values and the buttons.
- **Only what changed is redrawn:** 5–15 % of the screen when changing a value.
- **Vibration runs on its own**, so a click is felt at once even while a frame is being drawn.
- **The program runs from PSRAM** instead of flash, with a 32 KB instruction cache: 28 ms a frame instead of 54. It takes about 17 KB more internal RAM; waking is still fine in use.
- **If more is ever needed:** draw on the second CPU core.

### Knob: panels of settings

For things run by helpers rather than devices, such as a party mode with its own switch, choices and numbers per room.

- **A panel:** a switch plus a list of settings (`input_select` choices, `input_number` values), each setting optionally shown only when another one has a certain value (for example colour pages only when the palette is "custom").
- **On the knob:** the panel's switch is the button at the bottom; each setting is a page to swipe to. A choice splits the arc into one segment per option, with the option's name in the centre; a number is an arc like brightness. Colour names tint the arc.
- **Several panels of one kind** (one per room) open as a ring from one slice, with a dot for each one that is on.
- **Set up in your copy of the script**, like the outside temperature, so no entity names live in the repo; a loop covers helpers that follow a naming pattern.
- Keep the panels' data out of internal RAM: a panel can mean a dozen subscriptions.
