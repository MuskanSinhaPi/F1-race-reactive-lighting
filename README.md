# F1 Live Leader Display

An ambient IoT display that follows Formula 1 race leadership in real time. An ESP8266 NodeMCU connects **directly to the F1 live-timing feed**, shows the current race leader on a 1.8" TFT, and tells an Arduino Nano to light a WS2812B LED strip in the leading constructor's colour.

During a race the strip glows in the P1 constructor's colour and pulses. Leadership changes fade smoothly from one team colour to the next. At lights-out you get a red flash sequence, at the flag a checkered-wipe animation, and after the final round of the season a gold celebration for the Drivers' Champion's constructor.

---

## Live simulator

[![F1 lighting simulator preview](docs/preview.gif)](https://muskansinhapi.github.io/F1-race-reactive-lighting/)

**[▶ Open the interactive simulator](https://muskansinhapi.github.io/F1-race-reactive-lighting/)**
<br>Run a race weekend or the season finale and watch the LED strip and TFT respond.

---

## Contents

1. [Features](#features)
2. [System architecture](#system-architecture)
3. [How it works](#how-it-works)
4. [Hardware and wiring](#hardware-and-wiring)
5. [Serial protocol and team IDs](#serial-protocol-nodemcu--nano)
6. [Display modes and button](#display-modes-and-button)
7. [TFT layout and status texts](#tft-layout)
8. [Boot behaviour](#boot-behaviour)
9. [Race lifecycle](#race-lifecycle)
10. [Season finale and WDC confirmation](#season-finale-and-wdc-confirmation)
11. [Optional Raspberry Pi push interface](#optional-raspberry-pi-push-interface-update)
12. [Test endpoints](#local-hardware-test-endpoints)
13. [EEPROM layout](#eeprom-layout)
14. [Data sources](#data-sources)
15. [Setup and configuration](#setup-and-configuration)
16. [Troubleshooting](#troubleshooting)
17. [Known limitations](#known-limitations)
18. [Production checklist](#production-checklist)

---

## Features

**Live race**
- Direct connection from the NodeMCU to the F1 live-timing SignalR feed. No Raspberry Pi or second microcontroller is required for live leadership.
- Live P1 constructor shown on the TFT and mirrored on the LED strip, with smooth fade transitions between teams.
- Lights-out animation triggered by the real `SessionStatus = Started` event for the Race session, not by a clock estimate.
- Continuous LED pulse (re-sent every 2.5 s) for as long as the race is live.
- Race-finish detection via Jolpica polling (every 2 minutes while live), with an optional push from the Pi as a faster path.
- Checkered-flag wipe animation with the winning constructor's colour when the race finishes.

**Between races and across seasons**
- Scrolling "NEXT GP" marquee with name, date and time in IST, plus a live `d HH:MM:SS` countdown to the next race.
- Schedule, round number and season length refreshed from Jolpica every 5 minutes, so a continuously powered device never needs a reboot to learn about the next GP.
- Automatic season rollover detection (round 1 of the new season appearing after the old finale).
- "RACE COMPLETE" state with the last winner's colour kept for 12 hours after the flag.

**Season finale**
- Final-round detection (`completed round >= season length`).
- "WDC PENDING" status after the final race, then an autonomous standings poll that confirms the Drivers' Champion's constructor (two consecutive identical polls required).
- Gold season-end celebration and a dedicated season-end screen that survives reboots for 12 hours and is dismissed with the button.
- The champion's constructor is stored and becomes the "DEFENDING WDC" colour for DISPLAY mode.

**Robustness**
- EEPROM persistence of last winner, last GP, completed round, race-started round, last mode, season length, champion and finish/season timestamps.
- Power-loss recovery: if a race finished while the device was off, the next boot detects the newer completed round and plays the finish.
- Boot replay of the checkered / champion animation if rebooted within 12 hours of the event.
- Wi-Fi watchdog (checks every 30 s, reconnects automatically) and NTP resync every 30 minutes.
- Heap-aware WebSocket gating: the F1 socket is only opened inside the race window and only if enough free heap is available.
- Hardened Jolpica HTTPS: a fresh TLS client per request, small buffers, no keep-alive, request lock, and ArduinoJson filtering to keep RAM use low.
- Built-in HTTP test panel to exercise the LEDs, TFT and full race lifecycle without waiting for a real race.

**Manual control**
- 13-mode button cycle: DISPLAY (defending champion), LIVE, or lock to any of the 11 constructors.

---
## Demo

<table>
  <tr>
    <td align="center" width="33%">
      <img src="assets/electronics.png" alt="Electronics build" width="100%"><br>
      <sub><b>Electronics</b></sub>
    </td>
    <td align="center" width="33%">
      <a href="https://youtube.com/shorts/0bZ0NmNNc0Q"><img src="https://img.youtube.com/vi/0bZ0NmNNc0Q/hqdefault.jpg" alt="Mode Toggle" width="100%"></a><br>
      <sub><b>▶ Mode Toggle </b></sub>
    </td>
    <td align="center" width="33%">
      <a href="https://youtube.com/shorts/2ph6uqRt__w"><img src="https://img.youtube.com/vi/2ph6uqRt__w/hqdefault.jpg" alt="Live race" width="100%"></a><br>
      <sub><b>▶ Live race</b></sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="33%">
      <a href="https://youtube.com/shorts/jd6rYznQuts"><img src="https://img.youtube.com/vi/jd6rYznQuts/hqdefault.jpg" alt="Race Finish" width="100%"></a><br>
      <sub><b>▶ Race Finish</b></sub>
    </td>
    <td align="center" width="33%">
      <a href="https://youtube.com/shorts/bmpEt9L8Thk"><img src="https://img.youtube.com/vi/bmpEt9L8Thk/hqdefault.jpg" alt="Lights Out" width="100%"></a><br>
      <sub><b>▶ Lights Out</b></sub>
    </td>
    <td align="center" width="33%">
      <a href="https://youtube.com/shorts/UO1iK05NXCc?si=AHJvVZv1D6bTppsH"><img src="https://youtube.com/shorts/UO1iK05NXCc?si=AHJvVZv1D6bTppsH" alt="WDC celebration" width="100%"></a><br>
      <sub><b>▶ WDC celebration</b></sub>
    </td>
  </tr>
</table>
---

## System architecture

```
Internet
   │
   ├── F1 live timing (SignalR/WebSocket) ──┐  live P1, session start
   └── Jolpica API (HTTPS, Ergast-style) ───┤  schedule, results, standings
                                            ▼
                                   NodeMCU ESP8266
                                   • Wi-Fi, NTP (true UTC)
                                   • F1 SignalR client
                                   • Jolpica client + race/season state machine
                                   • EEPROM persistence
                                   • ST7735 TFT driver
                                   • HTTP server :8080 (optional Pi push + test panel)
                                            │  UART, 9600 baud, 1 byte commands
                                            ▼
                                   Arduino Nano
                                   • WS2812B timing at 5 V logic
                                   • Fade engine, pulse, lights-out, checkered
                                            │
                                            ▼
                                   WS2812B strip (60–300 LEDs)

   (optional)  Raspberry Pi ──HTTP GET /update──► NodeMCU :8080
```

The NodeMCU owns all logic, including live leadership. The Nano exists because WS2812B strips need a 5 V data signal, which the ESP8266's 3.3 V GPIO cannot reliably supply.

The Raspberry Pi from earlier revisions is now **optional**. The NodeMCU no longer polls it. If a Pi is present it *pushes* status to the NodeMCU (see [Optional Raspberry Pi push interface](#optional-raspberry-pi-push-interface-update)); everything works without it.

---

## How it works

| Concern | Source | Used for |
|---------|--------|----------|
| Race start (lights-out) | F1 SignalR `SessionStatus` + `SessionInfo` | The *only* trigger for lights-out and the live state |
| Live leader | F1 SignalR `TopThree` | P1 constructor on TFT and LEDs |
| Schedule, round numbers, season length | Jolpica | Countdown, marquee, "next GP", season rollover |
| Race result / finish | Jolpica `last/results` (polled), or Pi push | Finish animation, winner, completed round |
| Champion | Jolpica `driverStandings` (polled), or Pi push | Season-end celebration |
| Wall clock | NTP | Everything time-based (kept in true UTC internally; IST only for display) |

Time is held in **true UTC** internally, so every countdown and phase comparison is timezone-independent. `IST_OFFSET_SEC` (+5:30) is added only when drawing the clock, the marquee and the season-end year.

---

## Hardware and wiring

| Component | Notes |
|-----------|-------|
| NodeMCU (ESP8266) | Wi-Fi, F1 feed, Jolpica, race logic, TFT |
| Arduino Nano | LED timing and animations |
| WS2812B LED strip | 60–300 LEDs, 5 V |
| 1.8" SPI TFT (ST7735) | 128×160, used in landscape (160×128) |
| 5 V PSU ≥ 4 A | For the LED strip |
| 330 Ω resistor | Nano → strip data line |
| 1000 µF capacitor | Across strip 5 V / GND |
| 1 kΩ resistor | NodeMCU TX → Nano RX protection |
| Push button | Mode cycle / dismiss season screen |
| Raspberry Pi (optional) | Only if you want push-based status; not needed for live leadership |

### Circuit schematic

![Wiring schematic](assets/wiring-schematic.svg)

The diagram above is a Fritzing-style schematic of the full build. The tables below list the same connections pin by pin.

### NodeMCU → TFT (ST7735)

| TFT pin | NodeMCU pin |
|---------|-------------|
| VCC | 3V3 |
| GND | GND |
| LED | 3V3 |
| SCK | D5 (GPIO14) |
| SDA (MOSI) | D7 (GPIO13) |
| CS | D2 (GPIO4) |
| A0 / DC | D1 (GPIO5) |
| RESET | not connected in firmware (`TFT_RST = -1`). Tie to 3V3 so the panel resets on power-up |

### NodeMCU → Nano (serial)

```
NodeMCU D8 (TX, GPIO15) → 1 kΩ → Nano serial RX pin
NodeMCU GND             → Nano GND
```

The link is one-way (NodeMCU → Nano). `D6` is declared as the NodeMCU's software-serial RX but the Nano never sends data back. Use whichever Nano RX pin your Nano sketch's software serial is configured for.

### Nano → LED strip

```
Nano D6  → 330 Ω → Strip DIN
Strip 5V ← PSU +5 V
Strip GND → PSU GND → Nano GND
```

All grounds must be common. Power the Nano separately via USB, not from the LED PSU through VIN.

### NodeMCU pin reference

| Pin | Use | Boot note |
|-----|-----|-----------|
| D1 (GPIO5) | TFT DC | Safe |
| D2 (GPIO4) | TFT CS | Safe |
| D3 (GPIO0) | Push button (to GND, internal pull-up) | Must be HIGH at boot, so don't hold the button while powering on |
| D5 (GPIO14) | TFT SCK | Safe |
| D6 (GPIO12) | Software-serial RX (unused by Nano link) | Safe |
| D7 (GPIO13) | TFT MOSI | Safe |
| D8 (GPIO15) | Software-serial TX to Nano | Must be LOW at boot, so the Nano must not drive it HIGH during startup |

---

## Serial protocol (NodeMCU → Nano)

Single-byte commands at 9600 baud.

| Value | Meaning |
|-------|---------|
| 0 | Display mode (warm white) |
| 1–11 | Set colour to team ID |
| 77 | Lights-out animation |
| 99 | Checkered wipe |
| 255 | Pulse effect |

### Team IDs and LED colours

| ID | Team | LED RGB (Nano) |
|----|------|----------------|
| 1 | Ferrari | (220, 0, 0) |
| 2 | Alpine | (0, 90, 255) |
| 3 | Aston Martin | (0, 100, 60) |
| 4 | Haas | (180, 180, 180) + red accents |
| 5 | Audi | (160, 0, 0) |
| 6 | Cadillac | (200, 200, 210) + blue accents |
| 7 | McLaren | (255, 95, 0) |
| 8 | Mercedes | (0, 210, 170) |
| 9 | Racing Bulls | (0, 70, 200) |
| 10 | Red Bull | (0, 20, 120) + red accents |
| 11 | Williams | (0, 140, 255) |

White-based teams (Haas, Cadillac) use reduced intensity to limit current draw. LED colours live in the Nano sketch; the TFT has its own RGB565 palette in the NodeMCU sketch.

### Team-name matching

Constructor names from F1 and Jolpica are matched by case-insensitive substring: `ferrari`, `alpine`, `aston`, `haas`, `audi`, `cadillac`, `mclaren`, `mercedes`, `racing bulls` / `rb f1 team` / `visa cash app racing bulls` / `vcarb`, `red bull` / `redbull`, `williams`. Racing Bulls is checked before Red Bull. If a team is renamed or a new team joins, update `getTeamID()`, the ID/name tables and the colour tables on both boards.

---

## Display modes and button

One button on D3 (300 ms debounce) cycles modes. The selected mode is saved to EEPROM and restored on boot.

| Mode | Name on TFT | Behaviour |
|------|-------------|-----------|
| 0 | DISPLAY | Shows the **constructor of the Drivers' Champion**: labelled "DEFENDING WDC" normally, "WDC CHAMPION" once this season's title is confirmed. Status shows `DEFENDING` / `CHAMPIONS!`. No live updates |
| 1 | LIVE | Shows the live P1 constructor during a race; otherwise the last race winner's colour (label "Last GP: … \| P1:") |
| 2 | FERRARI | Locks to that constructor, no live updates |
| 3 | ALPINE | " |
| 4 | ASTON MR | " |
| 5 | HAAS | " |
| 6 | AUDI | " |
| 7 | CADILLAC | " |
| 8 | McLAREN | " |
| 9 | MERCEDES | " |
| 10 | RB | Racing Bulls |
| 11 | RED BULL | " |
| 12 | WILLIAMS | " |

Button behaviour details:
- While the **season-end screen** is showing, a press dismisses it and returns to the main screen (it does not advance the mode).
- A real lights-out (`SessionStatus = Started`) **forces LIVE mode** and saves it, so a reboot mid-race resumes live pulsing instead of a manual mode.
- Animations (finish, lights-out, celebration) only play when the device is in LIVE mode. If a finish happened while you were in another mode and it is still inside the 12-hour replay window, the checkered animation plays the first time you switch into LIVE mode after boot.

---

## TFT layout

```
┌────────────────────────────────────────┐
│ F1 LIVE                       HH:MM:SS │  red header, IST clock
├────────────────────────────────────────┤
│ NEXT GP: Japan | SUN 05 APR | 10:30 IST│  scrolling marquee
├─┬──────────────────────────────────────┤
│█│ Last GP: Abu Dhabi | P1:             │  label depends on mode/state
│█│ McLAREN                              │  team name in team colour
├─┴──────────────────────────────────────┤
│ STATUS: LIVE                           │
├────────────────────────────────────────┤
│ MODE: LIVE                             │
├────────────────────────────────────────┤
│ Japan GP IN PROGRESS                   │  info line
├────────────────────────────────────────┤
│ Rnd 4/24             3d 02:15:09       │  round + countdown
└────────────────────────────────────────┘
```

**Card label**
- DISPLAY mode: `DEFENDING WDC` / `WDC CHAMPION`
- LIVE mode, race running: `Leading <GP> GP Now:`
- LIVE mode otherwise: `Last GP: <name> | P1:`
- Team modes: `CONSTRUCTOR`

**Status line values:** `LIVE`, `WDC LIVE!`, `RACE TODAY`, `FINISHED`, `WDC PENDING`, `WDC:<TEAM>?` (Pi projection), `NO RACE`, `RAIN DELAY`, `POSTPONED`, `CANCELLED`, `DEFENDING`, `CHAMPIONS!`, `WiFi Lost`, and `TEST …` variants.

**Info line values:** `<GP> GP IN PROGRESS`, `RACE COMPLETE`, `RACE CANCELLED`, `RACE TODAY`, `NO RACE TODAY`, `SEASON COMPLETE!`.

**Footer:** `Rnd N/Total` (or `Rnd --/Total` if unknown) on the left. On the right the countdown to the **next** GP as `Nd HH:MM:SS`, `LIVE NOW` while a race is running, or `TBC` if no schedule is known. The countdown stays on the next GP after a finish.

**Season-end screen:** gold "DRIVERS CHAMPION!" header, "WDC <year> CHAMP'S TEAM", the champion constructor in its colour, "Final GP: …", "Press button to dismiss", "SEASON COMPLETE!", and `Rnd N/N FINAL`.

---

## Boot behaviour

1. TFT boot screen, Wi-Fi connect (static IP, 30 s timeout), HTTP server on port 8080.
2. NTP sync (up to 20 s). If it fails the clock shows `--:--:--` and boot continues.
3. First-ever boot initialises EEPROM (last winner Mercedes, defending champion McLaren, mode LIVE, 24 rounds).
4. EEPROM seeds the colour, last GP name, season length and last completed round **before any network call**, so the display never starts on a placeholder colour even if Jolpica is down.
5. If a **persistent test state** exists, production bootstrap and the real F1 socket are skipped entirely (see [test endpoints](#local-hardware-test-endpoints)).
6. Otherwise one of three paths runs:

| Path | Condition | What happens |
|------|-----------|--------------|
| **A** Season end | Champion stored and season-end timestamp < 12 h old | Restores the gold season-end screen and plays checkered on the strip. No live socket |
| **B** Recent finish | Race-finish timestamp < 12 h old | Re-confirms the result with Jolpica (handles post-race disqualifications), fetches the next GP, replays the checkered animation once if in LIVE mode and eligible, shows `FINISHED` or `WDC PENDING`. No live socket |
| **C** Normal | Everything else | Fetches last result and season length, finds the next GP, resolves current-race state from the schedule (see below), then opens the F1 socket only if inside the race window |

Path C extras:
- **Missed-finish recovery:** if EEPROM is behind Jolpica's last completed round (the race finished while powered off), the finish is replayed through the normal finish handler.
- **Race already underway:** if the next round's start time has passed, it is tracked as the *current* race. It resumes as live (pulse + TopThree) only if a `Started` event for that round was previously persisted; otherwise the device waits for `SessionStatus = Started`.
- **Pre-race socket:** `prepareScheduledRaceForWSS()` promotes the next GP to "current" at T-6h so the first socket connection knows which race it is preparing for.

---

## Race lifecycle

### Race phase (time-based helper)

`getRacePhase()` compares NTP time with the next race start. It is used for `RACE TODAY` and for deciding when `scheduled` pushes count. It does **not** start the live state.

| Phase | Condition | Meaning |
|-------|-----------|---------|
| 0 | more than 6 h before start | Normal week |
| 1 | 0–6 h before start | Race day: `RACE TODAY` |
| 2 | 0–2 h after start | Race window |
| 3 | 2–12 h after start | Post-race window |
| 4 | more than 12 h after start | Idle |

### Live socket (F1 SignalR)

The WebSocket is opened only when `shouldConnectIntegratedF1()` allows it, and closed again as soon as it's not needed:

- Never while in test mode, and never after the current race is finished.
- **From T-6h** before a race's scheduled start, until `Started` has been recorded.
- **After the scheduled start**, while the race is current.
- Reconnect attempts every 10 s; skipped if free heap < 18 kB or largest free block < 10 kB.

Subscription strategy (kept minimal for ESP8266 RAM):
1. **Before lights-out:** subscribe to `SessionStatus` + `SessionInfo` only.
2. On the first `Started` for a `Race` session: the round number is written to EEPROM *before* the animation (so a reboot can't replay it), mode is forced to LIVE, the lights-out sequence plays (command 77 plus five red/black TFT flashes), and the socket is closed and reopened subscribed to `TopThree` only.
3. **After a reboot mid-race** (with `Started` already persisted): subscribe to `TopThree` only, no lights-out, and the pulse resumes.

`TopThree` frames are scanned as text for the first `Lines[].Team` value (no JSON parsing of large frames), mapped to a team ID, and applied to the TFT and Nano. A leader is ignored unless the race is genuinely live.

### Finish detection

1. **Jolpica polling:** every 2 minutes while the race is live, the device checks `last/results`. When a new completed round with a recognised winner appears, the finish path runs.
2. **Pi push (optional):** `status=finished` goes straight to the same finish path.

> Jolpica typically publishes official results some time after the flag (often tens of minutes), so the checkered animation can lag the real finish unless a Pi push arrives. The F1 `SessionStatus` Finished/Finalised events are **not** currently used to trigger the finish.

### On finish

- Live socket closed to free heap; live pulse stops.
- Winner colour, completed round, GP name and a **finish timestamp** are written to EEPROM (once per race).
- Checkered sequence (LIVE mode only): header flashes, "RACE FINISHED!" screen with winner and GP, Nano command 99, then the winner's colour. Takes about 9.5 s and blocks the loop while it plays.
- Status becomes `FINISHED` (or `WDC PENDING` on the final round).
- The next GP is refetched immediately so the countdown resets; if that fetch fails it is retried every 5 minutes.
- `RACE COMPLETE` is held for 12 hours (and indefinitely while a championship is still unconfirmed), then flags reset to idle (`NO RACE TODAY`, last winner's colour).
- A new live race clears the finished state.

### Cancelled, delayed, postponed

These come from the optional Pi push only: `RAIN DELAY` (keeps last colour, pulses if live), `POSTPONED`, `CANCELLED` (shows "Cancelled: <GP>", Nano back to display mode).

---

## Season finale and WDC confirmation

The display shows the **constructor of the Drivers' Champion**.

1. After the final round finishes (`completed round >= season length`), the device enters the finale state: status `WDC PENDING`.
2. Every 2 minutes it polls Jolpica's driver standings and reads P1's constructor. The same constructor must be seen on **two consecutive polls** before it is accepted.
3. On confirmation: the champion is saved to EEPROM, the season-end timestamp is stored, six gold flashes play, the season-end screen is drawn and the strip shows the champion's colour with the checkered wipe.
4. The season-end screen stays until the button is pressed, and is restored on reboot for 12 hours.
5. DISPLAY mode then shows the new champion as "WDC CHAMPION", and the stored champion becomes next season's "DEFENDING WDC".

**Ordering guarantee:** if a confirmation arrives before (or in the same Pi push as) the finish, it is held and only celebrated *after* the checkered-flag animation.

**Season rollover:** when round numbers restart (a completed round lower than the last known, or round 1 scheduled while the last completed round was the old finale), WDC/pending flags, the season-end state and the stored completed round are reset. The stored champion is deliberately **kept**; they are the defending champion.

---

## Optional Raspberry Pi push interface (`/update`)

The NodeMCU listens on **port 8080** (static IP `192.168.1.55` by default). A Pi, script or any HTTP client can push:

```
GET /update?team=<name>&status=<status>[&gp=<name>][&wdc_team=<name>&wdc_status=projected|confirmed]
```

| `status` | Effect |
|----------|--------|
| `live` | Supplemental only. Ignored until `SessionStatus = Started` has established the race (never triggers lights-out). Afterwards it can update the displayed leader; with a `projected` WDC team in the final round it shows that team and `WDC LIVE!` |
| `finished` | Runs the finish path with `team` as the winner. In the final round shows `WDC:<TEAM>?` if a projection is supplied, else `WDC PENDING` |
| `delayed` | `RAIN DELAY`, last winner colour; pulses if the race is live |
| `cancelled` | `CANCELLED`, resets animation/finale flags, Nano to display mode |
| `postponed` | `POSTPONED` |
| `scheduled` | Marks `RACE TODAY` only in phases 1–2; seeds the colour. Does **not** clear `RACE COMPLETE` |
| `idle` | `NO RACE`; keeps `RACE COMPLETE` between weekends |

`wdc_team` + `wdc_status=projected` marks the finale and shows the projection. `wdc_status=confirmed` triggers the celebration (deferred until the checkered animation has run if the race isn't marked finished yet). The device replies `OK`.

Since the NodeMCU now gets live leadership itself and confirms the champion independently, the Pi is a convenience (faster finish and WDC signals, delay/cancel notices), not a dependency. Refer to your Pi project's own documentation for its server code.

---

## Local hardware test endpoints

Browse to `http://<nodemcu-ip>:8080/test` for a clickable panel. Test mode is isolated from production: it never opens the real F1 socket and (by default) never writes production EEPROM.

| Endpoint | Purpose |
|----------|---------|
| `/test/live?team=McLaren` | Simulated live race with that leader, plus pulse |
| `/test/leader?team=Ferrari` | Live leader change via the local path |
| `/test/leader_signalr?team=Racing%20Bulls` | Leader change through the exact `TopThree` code path |
| `/test/pulse` | Send the pulse command |
| `/test/lightsout` | Lights-out sequence (Nano + TFT) |
| `/test/session?status=Started&type=Race` | Feed synthetic SignalR session frames; records a persistent *test* state |
| `/test/session?status=Finished` | Records a *test-complete* state (applied after reboot) |
| `/test/finish?team=McLaren` | Transient finish animation, EEPROM untouched |
| `/test/finish?team=McLaren&persist=1` | Runs the **real** finish path and **does write EEPROM** |
| `/test/wdc/projected?team=McLaren` | Show the WDC-pending projection |
| `/test/wdc/confirmed?team=McLaren` | Play the champion celebration (EEPROM untouched) |
| `/test/reset` | Restore pre-test EEPROM, clear test state, rebuild production state from Jolpica |
| `/test/test_status` | Dump persistent test state flags |
| `/test/test_reset` | Clear persistent test state (same restore, plus mode reset to LIVE) |
| `/test/clear_finish_history` | One-time cleanup: zero the stored finish timestamp |

If the board reboots while a persistent test state is stored, it comes back in that test state with production bootstrap and the real F1 socket disabled until `/test/reset`. The endpoints are unauthenticated, so keep the device on a trusted LAN and don't port-forward 8080.

---

## EEPROM layout

`EEPROM.begin(64)`. Initialised once, guarded by a magic byte.

| Address | Name | Contents |
|---------|------|----------|
| 0 | LAST_RACE | Last race winner team ID (1–11) |
| 1 | SAVED_MODE | Last button mode (0–12) |
| 2 | WDC_CHAMP | Champion constructor team ID (the "defending" colour) |
| 3–22 | LAST_GP_NAME | Short GP name (20 chars, " Grand Prix" stripped) |
| 24–27 | LAST_RACE_TIME | Epoch of last race finish detection |
| 28–31 | SEASON_TIME | Epoch of champion confirmation |
| 32 | INIT_FLAG | `0xA5` once initialised |
| 33 | (legacy) | Unused slot kept for compatibility |
| 34 | TOTAL_ROUNDS | Season length (restored if the fetch fails) |
| 35 | LAST_RACE_ROUND | Last completed round |
| 36–38 | TEST_STATE / TEST_LEADER / magic | Persistent test-mode record (`0x5A` magic at 38) |
| 39 | RACE_STARTED_ROUND | Round whose `Started` event has been seen (prevents lights-out replay and ends the need for `SessionStatus`) |

Stored timestamps are validated on read: anything below 1,700,000,000 (unsynced clock) or in the future is ignored.

---

## Data sources

| Source | Endpoint | Used for |
|--------|----------|----------|
| F1 live timing | `https://livetiming.formula1.com/signalrcore/negotiate` then `wss://…/signalrcore` | `SessionStatus`, `SessionInfo`, `TopThree` |
| Jolpica | `/ergast/f1/current.json?limit=1` | Season length |
| Jolpica | `/ergast/f1/current/<round>.json` | Race name, round, UTC start time (scans forward from last completed round) |
| Jolpica | `/ergast/f1/current/last/results.json?limit=1` | Last race winner, GP, round |
| Jolpica | `/ergast/f1/current/driverStandings.json` | Champion confirmation |

No API keys are required. Jolpica requests carry a `User-Agent` of `F1LiveController/1.0`, use no keep-alive and are serialised with a busy lock.

---

## Setup and configuration

### Libraries (Arduino IDE / ESP8266 core)

| Library | Notes |
|---------|-------|
| ESP8266 board package | `ESP8266WiFi`, `ESP8266HTTPClient`, `WiFiClientSecure`, `EEPROM`, `SoftwareSerial` |
| **ArduinoJson v7** | Required: the code uses `JsonDocument` (v6 will not compile) |
| ArduinoWebsockets | F1 SignalR client |
| Adafruit GFX + Adafruit ST7735/ST7789 | TFT |
| FastLED or Adafruit NeoPixel | Nano sketch only |

### Required library patch: reduce the TLS buffers (ESP8266 memory)

Out of the box, ArduinoWebsockets 0.5.4 never sets the TLS buffer sizes on the ESP8266, so BearSSL falls back to its large default receive buffer (about 16 kB). Together with the F1 feed's large JSON frames and the rest of the firmware, that exhausts the ESP8266's heap and the board crashes or resets when the socket connects or a big frame arrives. The fix is a one-line edit that shrinks the buffers. It lives inside the installed library, not the sketch, so **re-apply it after every library update or reinstall**.

File: `Documents/Arduino/libraries/ArduinoWebsockets/src/tiny_websockets/network/esp8266/esp8266_tcp.hpp`

In `SecuredEsp8266TcpClient`, add the marked line inside `setInsecure()`:

```cpp
void setInsecure() {
  this->client.setInsecure();
  this->client.setBufferSizes(2048, 1024);   // <-- added: RX 2048 B, TX 1024 B
}
```

| Item | Value |
|------|-------|
| Library version patched | ArduinoWebsockets 0.5.4 |
| Stock behaviour | No `setBufferSizes()` call, BearSSL default buffers (large RX) |
| Patched value | RX 2048 bytes, TX 1024 bytes |
| Other files | None. `websockets_client.cpp` differs from stock only by trailing whitespace |

You can verify your install against a clean copy at any time:

```bash
git clone https://github.com/gilmaimon/ArduinoWebsockets /tmp/aws
diff -ru -x .DS_Store /tmp/aws/src ~/Documents/Arduino/libraries/ArduinoWebsockets/src
```

The only meaningful difference should be the one added line above.

Notes:
- This sets TLS buffer sizes, not a hard WebSocket message limit. Large JSON messages arrive across several TLS records and are reassembled by the library, so a small buffer limits memory use, not message length.
- The patch only takes effect because the sketch connects without a fingerprint or certificates, which makes the library call `setInsecure()`. If you later add certificate pinning, set the buffer sizes in that code path too.
- The sketch's own HTTPS clients use matching sizes (`setBufferSizes(2048, 1024)` for Jolpica, `(1024, 512)` for the F1 negotiate call).
- Small receive buffers rely on the server's TLS records fitting in them. This works with F1's servers today, but if the socket suddenly fails to connect after a server-side change, try raising the RX value (for example 4096) and re-check free heap in the Serial log.
- The firmware also keeps frames small: it subscribes to `SessionStatus` + `SessionInfo` before lights-out and to `TopThree` only afterwards, and `processF1TopThree()` scans the text instead of parsing it as JSON.
- `connectIntegratedF1()` refuses to open the socket if free heap is under 18 kB or the largest free block is under 10 kB.
- `f1OnMessage()` copies each frame into a `String`, which briefly doubles its RAM use. If crashes return, that copy is the next place to optimise.

### NodeMCU sketch settings

```cpp
const char* ssid     = "YOUR_WIFI_SSID";       // 2.4 GHz only
const char* password = "YOUR_WIFI_PASSWORD";

// connectWiFi(): static IP
IPAddress(192,168,1,55)    // device IP
IPAddress(192,168,1,1)     // gateway / DNS
IPAddress(255,255,255,0)   // subnet
IPAddress(8,8,8,8)         // DNS fallback

#define IST_OFFSET_SEC 19800   // display-only timezone offset (UTC+5:30)
```

Change the static IP block to match your network, and change `IST_OFFSET_SEC` if you want the clock and marquee in another timezone. Don't commit real Wi-Fi credentials to a public repository. Keep them in an untracked header or edit them locally before flashing.

### Nano sketch

```cpp
#define NUM_LEDS  60   // your strip length
```

### Flash order

1. Flash the Nano sketch (USB), then power it over USB.
2. Flash the NodeMCU sketch with the button **not** pressed.
3. Power the LED strip from the 5 V PSU with grounds common.
4. Watch the Serial Monitor at 115200 baud for boot, NTP, Jolpica and F1 socket logs.
5. Open `http://192.168.1.55:8080/test` and run `/test/live`, `/test/lightsout` and `/test/finish` to verify the whole chain.

---

## Troubleshooting

**Only the first LED lights up**
The ESP8266's 3.3 V output is too low for WS2812B data at 5 V. Drive the strip from the Nano, as in this design.

**`failed to connect to esp8266: timed out waiting for packet header`**
Something is interfering with boot-strap pins. Make sure the button (D3) isn't held and the Nano isn't driving D8 HIGH at power-up.

**Boot loop**
GPIO0 (D3) must be HIGH and GPIO15 (D8) must be LOW at power-on.

**Clock shows `--:--:--`**
NTP hasn't synced (UDP 123 blocked or no internet). Time-dependent logic (countdown, 12 h windows, WSS gating) stays inactive until it syncs; the periodic resync will recover it.

**Countdown/marquee say `TBC`**
The schedule hasn't loaded. Check the Serial log for Jolpica HTTP codes. Schedule refresh retries every 5 minutes.

**Jolpica returns `-1` or TLS errors**
Heap/TLS pressure. The firmware already uses a fresh client per request and small buffers. Make sure the F1 socket is closed outside race windows, and check `ESP.getFreeHeap()` in the log.

**Crash/reset right after the F1 socket connects or when a large frame arrives**
The WebSocket library's TLS buffer edit is probably missing (for example after updating or reinstalling the library, which restores the large default buffers). Re-apply the edit described in [Required library patch](#required-library-patch-reduce-the-tls-buffers-esp8266-memory), and check the heap and frame sizes in the Serial log.

**F1 socket won't connect**
It only opens inside the race window (T-6h onward) and only with enough free heap. Look for `WSS connect deferred`, `AWSALBCORS cookie missing` or negotiate HTTP errors in the log. The F1 endpoint is unofficial and can change.

**No lights-out animation**
It requires `SessionStatus = Started` for a `Race` session while the device is in LIVE mode, and it plays only once per round (the round is stored in EEPROM). Use `/test/lightsout` to verify the hardware.

**Finish animation is late or missing**
The finish is detected from Jolpica results (or a Pi push), which can lag the flag. The animation only plays in LIVE mode; otherwise it replays on the first switch into LIVE within 12 hours.

**`WDC PENDING` doesn't clear**
Waiting for two identical standings polls. If Jolpica hasn't updated yet it will keep retrying every 2 minutes. `RACE COMPLETE` is deliberately not auto-cleared while a title is unconfirmed.

**Strange state after testing**
Open `/test/reset`. For devices tested with older firmware that wrote a synthetic finish time, use `/test/clear_finish_history` once.

---

## Known limitations

- **TLS certificates are not verified** (`setInsecure()`) for both Jolpica and F1 connections. Acceptable for a read-only display, but be aware of it.
- The F1 live-timing endpoint is undocumented and may change without notice.
- Finish and champion detection depend on Jolpica's publishing delay unless a Pi pushes them sooner.
- Finish/celebration animations use blocking delays (about 9.5 s) and briefly pause other work.
- Only the Race session is handled for lights-out and live leadership.
- Team renames or new entrants require code changes on both boards (see [Team-name matching](#team-name-matching)).
- The 12-hour windows (post-race "RACE COMPLETE", boot replay, season screen restore) are fixed constants.

---

## Production checklist

- [ ] Wi-Fi credentials and static-IP block set for your network (2.4 GHz)
- [ ] ArduinoJson **v7** installed; sketch compiles for NodeMCU
- [ ] ArduinoWebsockets TLS buffer patch applied (see Setup) and re-checked after any library update
- [ ] Nano sketch flashed with the correct `NUM_LEDS`
- [ ] Wiring checked, with all grounds common and the Nano powered over USB
- [ ] 5 V PSU ≥ 4 A, 330 Ω data resistor and 1000 µF capacitor fitted
- [ ] Boot reaches the main screen with a valid clock and next-GP marquee
- [ ] Button cycles modes 0–12 and the mode survives a power cycle
- [ ] `/test/live`, `/test/lightsout`, `/test/finish` and `/test/wdc/confirmed` behave correctly, then `/test/reset`
- [ ] Reboot within 12 h of a (test or real) finish replays the checkered animation once
- [ ] Reboot during a race resumes the pulse without replaying lights-out
- [ ] F1 socket opens only in the race window and closes after the finish
- [ ] 30-minute soak test: no resets, heap stable
- [ ] Router DHCP reservation for the NodeMCU's address; port 8080 not exposed to the internet

---

## Long-term notes

- Monitor Jolpica for schema or endpoint changes around season boundaries.
- Back up working firmware after any stable configuration.
- Keep a record of your Wi-Fi and static-IP settings outside the repository.
