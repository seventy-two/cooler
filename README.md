# cooler

A small Windows window for Corsair Commander Core coolers (the hub on
Elite Capellix / Elite LCD AIOs), so iCUE doesn't have to run. It sets
the pump and fan curves, with presets, and **saves them on the controller
itself**: it runs them on the liquid temperature with the app closed and
across restarts. Nothing needs to stay running, unless you turn the
lights on (below).

It talks to the controller with Windows' HID API, using the protocol
liquidctl and FanControl.CorsairLink document.

- Presets Silent, Quiet, Balanced, Performance, or drag the points (up to
  7; double-click adds, right-click removes).
- Every curve keeps to safety rules: full speed by 50°C liquid at the
  latest, the pump never under 50%, never slower as it warms.
- Only connected fan ports are changed.
- Reads happen on opening, F5, and after saving. Each read puts the
  controller in software mode briefly, so **its lights blink once**
  (a known Commander Core quirk).
- It refuses to save while iCUE is running.

## Lights

The Lights row sets every LED (pump head and fans) to one colour, with a
brightness. Nobody has worked out how to save lighting on the controller
itself, so it only shows while cooler is feeding it. And the controller
can't take colours from the PC and run its saved curves at the same time:
while the lights are on, cooler holds it in software mode and runs the
curves itself, once a second, from the liquid temperature (the same
curves, as saved on the controller; the pump never under 60% this way).

- With the lights on, closing the window leaves cooler in the tray, and it
  starts with Windows (`-tray`, in the Run key; removed when you turn the
  lights off). Quit from the tray menu to hand the controller back.
- It lets go when iCUE starts, on shutdown, and picks up again after sleep.
- If cooler dies without letting go, the controller goes back to its saved
  curves and lighting by itself within about half a minute (checked: fans
  held at 30% were back on their curve 45 s after a deliberate abandon).
- With the lights on, reads don't make them blink, and the readings are live.

Colours go to endpoint 0x22 (data type 0x12), R, G, B per LED, pump first,
233 LEDs' worth (a 29-LED pump and six 34-LED fans) so any layout is
covered. Speeds go to 0x18 (0x07): channel, 0, percent, 0 each. The LED
layout endpoint (0x1e) is never written. From OpenRGB, OpenLinkHub,
SignalRGB and FanControl.CorsairLink.

## Building

`build.bat` (Visual Studio 2022 C++ tools) builds `build\cooler.exe` and
runs the protocol tests. The tests also build anywhere:

    g++ -std=c++17 -Isrc tests/tests.cpp src/protocol.cpp -o tests && ./tests

`cooler.exe -dump <file>` reads everything once (raw endpoints included).
`cooler.exe -apply <preset> <file>` saves a preset with no window.
`cooler.exe -drive <seconds> <log> <rrggbb> [fan%|-1] [abandon|leds=N]` runs the
lights and curves headless for a while, logging every tick; `leds=37`
lights only the pump head (29) and the first fan (8).
`cooler.exe -test <seconds>` opens a window that never takes the
foreground, no tray, and closes itself (settings from `COOLER_DIR`).
