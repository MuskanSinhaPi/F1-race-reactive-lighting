# F1 Live Leader Display

An ambient IoT display that follows Formula 1 race leadership in real time. An ESP8266 NodeMCU connects **directly to the F1 live-timing feed**, shows the current race leader on a 1.8" TFT, and tells an Arduino Nano to light a WS2812B LED strip in the leading constructor's colour.

During a race the strip glows in the P1 constructor's colour and pulses. Leadership changes fade smoothly from one team colour to the next. At lights-out you get a red flash sequence, at the flag a checkered-wipe animation, and after the final round of the season a gold celebration for the **Constructors' Champion** (the display also names the Drivers' Champion).

---

## Live simulator

[![F1 lighting simulator: season finale](docs/preview.gif)](https://muskansinhapi.github.io/F1-race-reactive-lighting/)

**[▶ Open the interactive simulator](https://muskansinhapi.github.io/F1-race-reactive-lighting/)**
<br>Run a race weekend or the season finale and watch the LED strip and TFT respond. A [race-weekend clip](assets/preview-raceNew.gif) is also available. The simulator follows the firmware's logic, but the driver codes and names it shows are demo data.

---

## Contents

1. [Features](#features)
2. [Demo](#demo)
3. [System architecture](#system-architecture)
4. [How it works](#how-it-works)
5. [Hardware and wiring](#hardware-and-wiring)
6. [Serial protocol and team IDs](#serial-protocol-nodemcu--nano)
7. [Display modes and button](#display-modes-and-button)
8. [TFT layout and status texts](#tft-layout)
9. [Boot behaviour](#boot-behaviour)
10. [Race lifecycle](#race-lifecycle)
11. [Season finale and WCC confirmation](#season-finale-and-wcc-confirmation)
12. [EEPROM layout](#eeprom-layout)
13. [Data sources](#data-sources)
14. [Setup and configuration](#setup-and-configuration)
15. [Troubleshooting](#troubleshooting)
16. [Known limitations](#known-limitations)
17. [Production checklist](#production-checklist)

---

## Features

**Live race**
- Direct connection from the NodeMCU to the F1 live-timing SignalR feed. No Raspberry Pi or second microcontroller is needed.
- Live P1 constructor on the TFT and mirrored on the LED strip, with smooth fades between teams.
- **GETTING READY** state at the scheduled start, until the feed confirms lights-out.
- Lights-out animation triggered by the real `SessionStatus = Started` event for the Race session, not by a clock estimate.
- Continuous LED pulse (re-sent every 2.5 s) while the race is live.
- When the feed reports the end of the session, the checkered animation plays immediately. The card shows **PENDING** until Jolpica publishes the official result.
- After the result is confirmed, the winner's colour is kept and a scrolling **P1 / P2 / P3 driver-code ticker** appears on the team card.

**Between races and across seasons**
- Scrolling "NEXT GP" marquee (name, date and time in IST) and a live `d HH:MM:SS` countdown.
- Schedule, round and season length refreshed from Jolpica every 5 minutes, so a continuously powered device never needs a reboot.
- Off-season handling: "NEXT SEASON: CALENDAR PENDING" until the new calendar is published, then the first race of the new season is picked up automatically.
- "RACE COMPLETE" with the last winner's colour kept for 12 hours after the flag.

**Season finale**
- Final-round detection (`completed round >= season length`).
- `WCC PENDING` after the final race, then a standings poll every 15 s that confirms the Constructors' Champion once **two consecutive polls agree**.
- The Drivers' Champion's name is fetched afterwards and shown as `WDC: <name>`.
- Gold season-end celebration and a season-end screen (played in DISPLAY mode). The screen survives reboots for 12 hours and is dismissed with the button.

**Robustness**
- Non-blocking animations: lights-out, checkered and the celebration run as small state machines, so Wi-Fi, polling and the button stay responsive.
- SignalR callbacks only queue work. EEPROM writes, TFT drawing and Nano commands happen in `loop()`.
- EEPROM persistence of the last winner, GP, completed round, race-started and race-ended rounds, mode, season length, champion, driver name and last podium.
- Power-loss recovery: if a race finished while the device was off and the result is recent, the finish is replayed. Older results are recorded silently.
- Wi-Fi watchdog (30 s check, non-blocking reconnect) and NTP resync every 30 minutes.
- Heap-aware WebSocket gating, a 60 s reconnect interval, and a hardened Jolpica client (fresh TLS client per request, small buffers, 5 s timeouts, request lock, ArduinoJson filtering).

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
      <a href="https://youtube.com/shorts/UO1iK05NXCc"><img src="https://img.youtube.com/vi/UO1iK05NXCc/hqdefault.jpg" alt="Championship celebration" width="100%"></a><br>
      <sub><b>▶ Championship celebration</b></sub>
    </td>
  </tr>
</table>

---

## System architecture

```
Internet
   │
   ├── F1 live timing (SignalR/WebSocket) ──┐  live P1, session start / end
   └── Jolpica API (HTTPS, Ergast-style) ───┤  schedule, results, podium, standings
                                            ▼
                                   NodeMCU ESP8266
                                   • Wi-Fi (static IP), NTP (true UTC)
                                   • F1 SignalR client
                                   • Jolpica client + race/season state machine
                                   • EEPROM persistence
                                   • ST7735 TFT driver
                                            │  UART, 9600 baud, 1-byte commands
                                            ▼
                                   Arduino Nano
                                   • WS2812B timing at 5 V logic
                                   • Fade engine, pulse, lights-out, checkered
                                            │
                                            ▼
                                   WS2812B strip (60–300 LEDs)
```

The NodeMCU owns all logic. The Nano exists because WS2812B strips need a 5 V data signal, which the ESP8266's 3.3 V GPIO cannot reliably supply. The firmware runs **standalone**: there is no Raspberry Pi, no HTTP server and no test endpoint in the current revision.

---

## How it works

| Concern | Source | Used for |
|---------|--------|----------|
| Race start (lights-out) | F1 SignalR `SessionStatus` + `SessionInfo` | The *only* trigger for lights-out and the live state |
| Live leader | F1 SignalR `TopThree` | P1 constructor on TFT and LEDs |
| Session end | F1 SignalR `SessionStatus` (`Ends` / `Finished` / `Finalised`) | Immediate checkered animation and `PENDING`. A hint only, never an official result |
| Schedule, rounds, season length | Jolpica | Countdown, marquee, next GP, season rollover |
| Official result | Jolpica `last/results` | Winner, completed round, podium driver codes |
| Constructors' champion | Jolpica `constructorStandings/1` | Season-end celebration |
| Drivers' champion name | Jolpica `driverStandings/1` | `WDC: <name>` |
| Wall clock | NTP | Everything time-based (true UTC internally, IST only for display) |

Time is held in **true UTC** internally, so countdowns and windows are timezone-independent. `IST_OFFSET_SEC` (+5:30) is added only when drawing the clock, the marquee and the season year.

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
| Push button | Mode cycle / dismiss the season screen |

### Circuit schematic

![Wiring schematic](assets/wiring-schematic.svg)

The diagram is a Fritzing-style schematic of the full build. The tables below list the same connections pin by pin.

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

The link is one-way (NodeMCU → Nano). `D6` is declared as the NodeMCU's software-serial RX but the Nano never sends data back.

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

The pulse keep-alive (255) is not logged to the Serial Monitor, to keep the log readable.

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

Constructor names from F1 and Jolpica are matched by case-insensitive substring: `ferrari`, `alpine`, `aston`, `haas`, `audi`, `cadillac`, `mclaren`, `mercedes`, `racing bulls` / `rb f1 team` / `visa cash app racing bulls` / `vcarb`, `red bull` / `redbull`, `williams`. Racing Bulls is checked before Red Bull. If a team is renamed or a new one joins, update `getTeamID()`, the ID/name tables and the colour tables on both boards.

---

## Display modes and button

One button on D3 (300 ms debounce, with a release latch) cycles modes. The selected mode is saved to EEPROM and restored on boot.

| Mode | Name on TFT | Behaviour |
|------|-------------|-----------|
| 0 | DISPLAY | The **defending Constructors' Champion**: label `DEFENDING WCC`, status `DEFENDING`. Once this season's title is confirmed: `<year> WCC CHAMPIONS!` and `<year> CHAMPIONS!`. The card also shows `WDC: <driver name>` when known. This is the **only mode that plays the gold celebration** |
| 1 | LIVE | Live P1 constructor during a race; otherwise the last winner's colour (label `Last GP: … \| P1:`) with the podium ticker |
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

Button behaviour:
- While the **season-end screen** is showing, a press dismisses it and returns to the main screen (it does not advance the mode).
- A real lights-out (`SessionStatus = Started`) **forces LIVE mode** and saves it, so a reboot mid-race resumes live pulsing.
- The lights-out and finish animations play only in LIVE mode.
- The gold celebration plays when you are in DISPLAY mode with a confirmed title. This happens at confirmation, on boot, or when you press the button into DISPLAY.
- Finish replays are a **boot-only** event. Cycling back into LIVE later never replays an old finish.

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
│█│ P1 NOR  |  P2 PIA  |  P3 LEC         │  podium ticker (or WDC: <name>)
├─┴──────────────────────────────────────┤
│ STATUS: FINISHED                       │
├────────────────────────────────────────┤
│ MODE: LIVE                             │
├────────────────────────────────────────┤
│ RACE COMPLETE                          │  info line
├────────────────────────────────────────┤
│ Rnd 4/24             3d 02:15:09       │  round + countdown
└────────────────────────────────────────┘
```

**Card label**
- DISPLAY: `DEFENDING WCC` / `<year> WCC CHAMPIONS!`
- LIVE, race running: `Leading <GP> GP Now:`
- LIVE otherwise (including while a result is pending): `Last GP: <name> | P1:`
- Team modes: `CONSTRUCTOR`

**Card body**
- The team name in its colour, or a yellow `PENDING` between the flag and the official result.
- Bottom line: in LIVE mode when no race is running, the `P1 XXX | P2 XXX | P3 XXX` ticker (it scrolls when too wide). In DISPLAY mode, `WDC: <name>`. The ticker is empty during a race.

**Status values:** `LIVE`, `RACE TODAY`, `GETTING READY`, `CHECKERED - WAIT`, `FINISHED`, `WCC PENDING`, `NO RACE`, `DEFENDING`, `<year> CHAMPIONS!`, `WiFi Lost`, or the team name in a locked team mode.

**Info line:** `<GP> GP IN PROGRESS`, `<GP> GP ENDED` (result pending), `RACE COMPLETE`, `GETTING READY...`, `RACE TODAY`, `NO RACE TODAY`, `SEASON COMPLETE!`.

**Footer:** `Rnd N/Total` on the left. On the right, the countdown to the **next** GP as `Nd HH:MM:SS`, `LIVE NOW` while a race runs, `GETTING READY` at the scheduled start, or `TBC` if no schedule is known (for example in the off-season, when the marquee reads `NEXT SEASON: CALENDAR PENDING`).

**Season-end screen:** gold `CONSTRUCTORS CHAMP!` header, `WCC <year> CHAMPION TEAM`, the champion in its colour, `WDC: <driver>` (or `Final GP: …` until the name is known), `STATUS: CHAMPIONS!`, "Press button to dismiss", `SEASON COMPLETE!` and `Rnd N/N FINAL`.

---

## Boot behaviour

1. TFT boot screen, then Wi-Fi (static IP, connection starts in the background), then NTP sync (up to 20 s). If NTP fails, the clock shows `--:--:--` and boot continues.
2. First-ever boot initialises EEPROM. A one-time schema migration also sets the defending champion to **McLaren** (see [Setup](#nodemcu-sketch-settings) to change this).
3. EEPROM seeds the colour, last GP name, podium codes, season length and last completed round **before any network call**, so the display never starts on a placeholder even if Jolpica is down.
4. One of three paths runs:

| Path | Condition | What happens |
|------|-----------|--------------|
| **A** Season end | Champion stored and season-end timestamp < 12 h old | Finale state restored. In DISPLAY mode the gold screen and celebration are restored; in any other mode the main screen is shown. No live socket |
| **B** Recent finish | Race-finish timestamp < 12 h old | Re-confirms the result with Jolpica (handles post-race disqualifications), fetches the next GP, replays the checkered animation once if the saved mode is LIVE. After a finale, the champion is also re-validated. No live socket |
| **C** Normal | Everything else | Fetches the last result and season length, finds the next GP, resolves current-race state from the schedule, then opens the F1 socket only if inside the race window |

Path C details:
- **Missed-finish recovery:** if EEPROM is behind Jolpica's last completed round, a *recent* result (started within the last 16 h) is replayed through the normal finish handler. An older one is recorded silently, with no animation and no `RACE COMPLETE`.
- **Race already underway:** the next round is tracked as the *current* race. It resumes as live only if a `Started` event for that round was persisted. If the F1 feed had already reported the end, the device shows `PENDING` and replays the checkered sequence once (status `CHECKERED - WAIT`) while it waits for Jolpica.
- **Pre-race socket:** the next GP becomes "current" at T-6h so the first connection knows which race it is preparing for.

---

## Race lifecycle

### Race-day helper

`getRacePhase()` compares NTP time with the next race start and sets `RACE TODAY`. It does **not** start the live state.

| Phase | Condition | Meaning |
|-------|-----------|---------|
| 0 | more than 6 h before start | Normal week |
| 1 | 0–6 h before start | `RACE TODAY` |
| 2 | 0–2 h after start | Race window |
| 3 | 2–12 h after start | Post-race window |
| 4 | more than 12 h after start | Idle |

### Getting ready

At the published start time the device shows `GETTING READY` (status, info line and footer). The feed can lag the schedule, so the screen is neither live nor finished until SignalR confirms `Started`.

### Live socket (F1 SignalR)

The WebSocket is opened only when `shouldConnectIntegratedF1()` allows it and closed again when it's not needed:

- Never after the current race has finished or while a result is pending.
- **From T-6h** before the scheduled start until `Started` has been recorded, and from the scheduled start while the race is current.
- Reconnect attempts every 60 s, and only with at least 18 kB free heap and a 10 kB free block.

Subscription strategy (kept small for ESP8266 RAM):
1. **Before lights-out:** `SessionStatus` + `SessionInfo`.
2. On the first `Started` for a `Race` session the request is queued, and `loop()` then:
   - writes the round to EEPROM **before** the animation, so a reboot can't replay it;
   - forces LIVE mode and saves it;
   - plays lights-out (command 77 plus five red/black TFT flashes, 150 ms each);
   - adds a `TopThree` subscription on the **same socket**.
3. **After a reboot mid-race** (with `Started` already persisted): subscribes to `TopThree` + `SessionStatus`, no lights-out, and the pulse resumes.

`TopThree` frames are scanned as text. A frame is used only if it contains P1 (sparse P2/P3 deltas leave the leader unchanged). The P1 constructor drives the strip, and the driver codes and P1 team are read from the same frame. On a confirmed P1 *change*, the colour and the pulse are re-sent to the Nano and the screen is redrawn once.

### Finish

1. **Session end (immediate hint):** `Ends`, `Finished` or `Finalised` from the feed queues the checkered sequence. The end round and time are saved, the pulse stops, and the card shows `PENDING` with `<GP> GP ENDED`.
2. **Official result (Jolpica):** one immediate check, then every 2 minutes from the scheduled start. A result is accepted only if its round matches the tracked race. This also recovers a missed `Started` frame.
3. On the confirmed result:
   - the live socket is closed and the winner, round, GP and finish time are written to EEPROM (once per race);
   - status becomes `FINISHED` (or `WCC PENDING` in the final round) and the info line `RACE COMPLETE`;
   - the next GP is refetched so the countdown resets, retrying every 5 minutes if needed;
   - about 5 s later the podium (P1–P3 driver codes) is fetched and the ticker appears.
4. `RACE COMPLETE` is held for 12 hours (and indefinitely while a title is unconfirmed), then the display returns to idle (`NO RACE TODAY`, last winner's colour).

The checkered sequence runs without blocking: six header flashes, then the `RACE FINISHED!` card (`LEADER AT FLAG | <GP>`) with Nano command 99, then the leader's colour after about 9 s. It plays at most once per boot.

---

## Season finale and WCC confirmation

The display's champion is the **Constructors' Champion**.

1. After the final round (`completed round >= season length`), status is `WCC PENDING`.
2. Every 15 s the device polls Jolpica's constructor standings (P1). The same constructor must be seen on **two consecutive polls** before it is accepted.
3. On confirmation the champion and a confirmed flag are saved, and the season-end time is stored. If the device is in DISPLAY mode, the six gold flashes, the season-end screen and the champion-coloured checkered wipe play. In other modes it plays the next time you enter DISPLAY.
4. About 5 s later the Drivers' Champion's name is fetched and saved, and shown as `WDC: <name>`.
5. The screen stays until the button is pressed, and is restored on reboot for 12 hours (DISPLAY mode).
6. The stored champion then becomes next season's "DEFENDING WCC".

**Off-season:** once the final round is complete, the schedule scan stops. The marquee reads `NEXT SEASON: CALENDAR PENDING` and the footer shows `TBC`. Every 6 hours the device refetches the podium and looks for round 1 of the next season.

**Season rollover:** a change of Jolpica's `current` season (tracked in EEPROM), or the first real `Started` event of round 1, resets the WCC and finale flags and the stored completed round. The stored champion is deliberately **kept**, because they are now the defender.

---

## EEPROM layout

`EEPROM.begin(96)`. Initialised once, guarded by a magic byte.

| Address | Name | Contents |
|---------|------|----------|
| 0 | LAST_RACE | Last race winner team ID (1–11) |
| 1 | SAVED_MODE | Last button mode (0–12) |
| 2 | WDC_CHAMP | Constructors' champion team ID (the "defending" colour) |
| 3–22 | LAST_GP_NAME | Short GP name (20 chars, " Grand Prix" stripped) |
| 24–27 | LAST_RACE_TIME | Epoch of last race finish |
| 28–31 | SEASON_TIME | Epoch of champion confirmation |
| 32 | INIT_FLAG | `0xA5` once initialised |
| 33 | CHAMPION_SCHEMA | `0xC3` once the one-time champion migration has run |
| 34 | TOTAL_ROUNDS | Season length (restored if the fetch fails) |
| 35 | LAST_RACE_ROUND | Last completed round |
| 39 | RACE_STARTED_ROUND | Round whose `Started` event was seen (prevents a lights-out replay) |
| 40 | RACE_ENDED_ROUND | Round whose end the feed reported (awaiting the official result) |
| 42–45 | RACE_ENDED_TIME | Epoch when the feed reported the end |
| 46 | WCC_CONFIRMED_FLAG | `0x5C` when this season's champion is confirmed |
| 47 | CELEBRATION_ARMED | `0x5D` while the champion presentation is active |
| 48–78 | WDC_DRIVER_NAME | Drivers' champion name (up to 31 chars) |
| 80–81 | JOLPICA_SEASON | Season year, used to detect a rollover |
| 82–83 | CHAMPION_YEAR | Season year of the confirmed champion |
| 84–95 | LAST_PODIUM_TLA | Three 4-byte driver codes (P1–P3) |

Addresses 36–38 belonged to the retired test mode and are unused. Stored timestamps are validated on read: anything below 1,700,000,000 (unsynced clock) or in the future is ignored.

The three timestamps are stored as 4-byte `uint32_t` values through `getEpoch()` and `putEpoch()`. Don't use `EEPROM.put()` with a `time_t` here: it is 8 bytes on ESP8266 core 3.x and would overwrite neighbouring fields.

---

## Data sources

| Source | Endpoint | Used for |
|--------|----------|----------|
| F1 live timing | `https://livetiming.formula1.com/signalrcore/negotiate`, then `wss://…/signalrcore` | `SessionStatus`, `SessionInfo`, `TopThree` |
| Jolpica | `/ergast/f1/current.json?limit=1` | Season length and season year |
| Jolpica | `/ergast/f1/current/<round>.json` | Race name, round, UTC start (scans from the last completed round) |
| Jolpica | `/ergast/f1/current/last/results.json?limit=1` | Winner, GP, round |
| Jolpica | `/ergast/f1/current/last/results.json?limit=3` | Podium driver codes |
| Jolpica | `/ergast/f1/<season>/constructorStandings/1.json?limit=1` | Constructors' champion confirmation |
| Jolpica | `/ergast/f1/<season>/driverStandings/1.json?limit=1` | Drivers' champion name |
| Jolpica | `/ergast/f1/<next season>/1.json` | First race of the next season (off-season) |

No API keys are required. Jolpica requests carry a `User-Agent` of `F1LiveController/1.0`, use no keep-alive, take one attempt per round with a 5 s timeout (2.5 s for the driver standings), and are serialised with a busy lock.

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
- The sketch's own HTTPS clients use matching sizes (`setBufferSizes(2048, 1024)` for Jolpica and for the F1 negotiate call). The one-off podium request temporarily uses a 4 KB receive buffer, which is safe because no socket is open then.
- Small receive buffers rely on the server's TLS records fitting in them. This works with F1's servers today, but if the socket suddenly fails to connect after a server-side change, try raising the RX value (for example 4096) and re-check free heap in the Serial log.
- The firmware keeps frames small: it subscribes to `SessionStatus` + `SessionInfo` before lights-out and adds `TopThree` afterwards, and `processF1TopThree()` scans the text instead of parsing it as JSON.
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

Change the static IP block to match your network, and `IST_OFFSET_SEC` for another timezone.

**Defending champion:** the one-time migration in `setup()` sets the stored champion to `TEAM_MCLAREN`. If you flash in a season where someone else is the defending Constructors' Champion, change that line. It only changes the starting value, and later seasons are filled in automatically after each confirmation.

**Credentials:** don't commit real Wi-Fi credentials to a public repository. Keep them in an untracked header (for example `secrets.h`, listed in `.gitignore`) and commit a `secrets.example.h` with placeholders. If a password was ever pushed, change it.

### Nano sketch

```cpp
#define NUM_LEDS  60   // your strip length
```

### Flash order

1. Flash the Nano sketch (USB), then power it over USB.
2. Flash the NodeMCU sketch with the button **not** pressed.
3. Power the LED strip from the 5 V PSU with grounds common.
4. Watch the Serial Monitor at 115200 baud for boot, NTP, Jolpica and F1 socket logs.

---

## Troubleshooting

**Only the first LED lights up**
The ESP8266's 3.3 V output is too low for WS2812B data at 5 V. Drive the strip from the Nano, as in this design.

**`failed to connect to esp8266: timed out waiting for packet header`**
Something is interfering with boot-strap pins. Make sure the button (D3) isn't held and the Nano isn't driving D8 HIGH at power-up.

**Boot loop**
GPIO0 (D3) must be HIGH and GPIO15 (D8) must be LOW at power-on.

**Clock shows `--:--:--`**
NTP hasn't synced (UDP 123 blocked or no internet). Time-dependent logic (countdown, 12 h windows, socket gating) stays inactive until it syncs; the periodic resync will recover it.

**Countdown/marquee say `TBC` or `CALENDAR PENDING`**
Either the schedule hasn't loaded (check the Serial log for Jolpica HTTP codes; it retries every 5 minutes) or it's the off-season and the next calendar isn't published yet (it's rechecked every 6 hours).

**Jolpica returns `-1` or TLS errors**
Heap/TLS pressure. The firmware already uses a fresh client per request and small buffers. Make sure the F1 socket is closed outside race windows, and check `ESP.getFreeHeap()` in the log.

**Crash/reset right after the F1 socket connects or when a large frame arrives**
The WebSocket library's TLS buffer edit is probably missing (for example after updating or reinstalling the library). Re-apply it as described in [Required library patch](#required-library-patch-reduce-the-tls-buffers-esp8266-memory), and check the heap and frame sizes in the Serial log.

**F1 socket won't connect**
It opens only inside the race window (T-6h onward), only with enough free heap, and retries every 60 s. Look for `WSS connect deferred`, `AWSALBCORS cookie missing` or negotiate HTTP errors in the log. The F1 endpoint is unofficial and can change.

**No lights-out animation**
It requires `SessionStatus = Started` for a `Race` session while the device is in LIVE mode, and it plays only once per round (the round is stored in EEPROM).

**Stuck on `PENDING` / `GP ENDED`**
The feed reported the end, but Jolpica hasn't published the official result yet (often tens of minutes). It checks again every 2 minutes. The winner's colour, `FINISHED` and the podium ticker appear once it does.

**`WCC PENDING` doesn't clear**
It needs two identical constructor-standings polls, 15 s apart. If Jolpica hasn't updated yet it keeps retrying. `RACE COMPLETE` is deliberately not auto-cleared while a title is unconfirmed.

**No gold celebration after the finale**
It plays only in **DISPLAY** mode. Press the button until the mode reads `DISPLAY`.

**`Final GP:` shown instead of `WDC: <name>`**
The driver name hasn't been fetched yet. It is requested a few seconds after the champion is confirmed, with up to three attempts one minute apart.

**Podium ticker empty (`---`)**
The three-place result hasn't been fetched yet. It is requested a few seconds after the official result. A later boot fetches it again only once the season is complete; otherwise the saved codes are used.

---

## Known limitations

- The code isn't tested for robustness for a board that is powered on continuously during the season and between races. It has been programmed with the assumption that it is switched on for few hours on race weekends.
- **TLS certificates are not verified** (`setInsecure()`) for both Jolpica and F1 connections. Acceptable for a read-only display, but be aware of it.
- The F1 live-timing endpoint is undocumented and may change without notice.
- The official winner, podium and champion depend on Jolpica's publishing delay. The checkered animation does not (it follows the live feed's end-of-session signal), but the winner's colour and driver codes do.
- Only the Race session is handled for lights-out and live leadership.
- Delay, cancellation and postponement notices are not shown. They previously came from the retired Pi push.
- Team renames or new entrants require code changes on both boards (see [Team-name matching](#team-name-matching)).
- The 12-hour windows (post-race `RACE COMPLETE`, boot replay, season-screen restore) are fixed constants.
- Code isn't robust for handling the previous edition's champions after missing the entire season and being powered on next year directly. That will need to be handled manually for now. Hence, switch the board on at max in December before the new year to save champions data, that persist until the first gp of next year's edition is raced.

---

## Production checklist

- [ ] Wi-Fi credentials (kept out of git) and the static-IP block set for your network (2.4 GHz)
- [ ] ArduinoJson **v7** installed; sketch compiles for NodeMCU
- [ ] ArduinoWebsockets TLS buffer patch applied and re-checked after any library update
- [ ] Defending champion line in the one-time migration matches the current season
- [ ] Nano sketch flashed with the correct `NUM_LEDS`
- [ ] Wiring checked, with all grounds common and the Nano powered over USB
- [ ] 5 V PSU ≥ 4 A, 330 Ω data resistor and 1000 µF capacitor fitted
- [ ] Boot reaches the main screen with a valid clock and next-GP marquee
- [ ] Button cycles modes 0–12 and the mode survives a power cycle
- [ ] Reboot within 12 h of a finish replays the checkered animation once (LIVE mode)
- [ ] Reboot during a race resumes the pulse without replaying lights-out
- [ ] F1 socket opens only in the race window and closes after the finish
- [ ] After a finale, entering DISPLAY mode shows the gold screen with the champion and `WDC: <name>`
- [ ] 30-minute soak test: no resets, heap stable

---

## Long-term notes

- Monitor Jolpica for schema or endpoint changes around season boundaries.
- Re-apply the ArduinoWebsockets patch after any library update.
- Back up working firmware after any stable configuration.
- Keep a record of your Wi-Fi and static-IP settings outside the repository.
