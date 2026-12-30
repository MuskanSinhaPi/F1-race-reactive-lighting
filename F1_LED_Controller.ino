// ============================================================
//  F1 NodeMCU — standalone race controller
//
//  Data ownership:
//    SignalR: Race/Started and live TopThree leader
//    Jolpica: schedule, results, season standings
//    EEPROM: last winner, current mode, WDC team, lifecycle markers
//
//  Display modes:
//    LIVE    — last race P1 colour at rest; live leader during a race
//    DISPLAY — defending Constructors' Champion
//              label: "DEFENDING WCC" normally, "WCC CHAMPION" when confirmed
//    Team    — fixed team colour, no live updates
//
//  Final race flow:
//    1. Race finishes → checkered animation with RACE WINNER colour
//    2. Main screen shows WDC PENDING while Jolpica standings settle
//    3. Two matching Jolpica standings polls confirm the champion
//    4. Gold season-end screen uses the Constructors' Champion
//    5. EEPROM updated, display mode shows WDC team going forward
//    6. Season end screen persists 12h, button dismisses
//
//  Non-final race: checkered animation only, main screen persists
//
//  Boot paths:
//    Season end within 12h  → restore gold screen
//    Race finish within 12h → Jolpica re-confirms (handles DQ) → show finish
//    Normal boot            → Jolpica last race seeds colour + lastGPName
//                           → Jolpica next race seeds countdown + round info
//
//  Bug fixes applied (original):
//    1. lastRaceTeamID/currentTeamID seeded from EEPROM before Jolpica
//       so warm white never appears even on Jolpica failure
//    2. NTP sync waits up to 30s; updateClock() shows -- until synced
//    3. drawMainScreen() then applyMode() — correct colour on boot
//       without needing button press
//
//  Historical fixes retained in this revision:
//    4. Jolpica filter documents use ArduinoJson v7 dynamic JsonDocument
//       storage; the filters are deliberately limited to only the fields
//       consumed by each request to keep heap usage low.
//    5. Results and WDC confirmation are autonomous via Jolpica.
//    6. BOOT "NO RACE TODAY" BUG (this patch):
//       On a normal boot (PATH C) landing well outside the 12h
//       raceFinishedRecently() window but BEFORE the next race has
//       started, the firmware had no state at all for "last race is
//       over, next one hasn't started yet." fetchLastRaceFromJolpica()'s
//       power-loss recovery only fires when persistedRound < completedRound
//       (i.e. EEPROM is BEHIND Jolpica) — it does nothing when EEPROM
//       already agrees with Jolpica on the last completed round, which is
//       the ordinary case. Meanwhile PATH C's own missed-finish recovery
//       block only fires when fetchNextRaceFromJolpica() found the
//       *upcoming* race already in progress (raceEpoch <= now) — it does
//       nothing while the next race is still in the future. With both
//       guards failing, raceFinished stayed false, phase fell to 0 (next
//       race is far off), and the TFT rendered "NO RACE TODAY" for a race
//       that had, in fact, already finished (round 12 confirmed finished
//       by Jolpica, round 13 correctly identified as next).
//       Fixed by adding an explicit persistent "race complete, waiting for
//       next race" reconstruction to PATH C's post-boot state resolution:
//       if Jolpica gave us a valid last-completed round and no race is
//       currently live, raceFinished is set true (TFT: RACE COMPLETE)
//       regardless of how long ago the race actually finished — that is
//       a distinct concept from the 12h animation-replay eligibility
//       window, which is untouched. This state is naturally superseded
//       when Jolpica discovers that the immediate-next round has started.
// ============================================================

#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecure.h>
#include <WiFiClient.h>
#include <ArduinoWebsockets.h>
#include <ArduinoJson.h>
#include <SoftwareSerial.h>
#include <EEPROM.h>
#include <time.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <SPI.h>
using namespace websockets;

#define TFT_CS   D2
#define TFT_DC   D1
#define TFT_RST  -1
Adafruit_ST7735 tft = Adafruit_ST7735(TFT_CS, TFT_DC, TFT_RST);

#define BUTTON_PIN D3
#define NANO_RX    D6
#define NANO_TX    D8
SoftwareSerial nanoSerial(NANO_RX, NANO_TX);

const char* ssid     = "YOUR-WIFI-SSID";
const char* password = "YOUR-WIFI-PASSWORD";

unsigned long lastWifiCheck   = 0;
unsigned long lastClockUpdate = 0;
unsigned long lastNTPSync     = 0;
const unsigned long wifiRetry    =  30000;
const unsigned long clockRefresh =   1000;
const unsigned long ntpResync    = 1800000;

// PATCH: autonomous Jolpica fallback timing
unsigned long lastJolpicaPoll        = 0;
const unsigned long jolpicaPollInterval = 120000; // 2 min while a race is live
// Championship confirmation is a separate, tiny endpoint.  Once the final
// result exists, waiting two full race-result polling periods made the UI
// look stuck; use two independent confirmations fifteen seconds apart.
unsigned long lastWccConfirmationPoll = 0;
const unsigned long wccConfirmationPollInterval = 15000;
unsigned long lastOffSeasonDetailsFetch = 0;
const unsigned long offSeasonDetailsInterval = 21600000UL; // 6h
// Keep optional off-season HTTPS calls out of boot and championship-confirm
// paths.  A single request is run only after the UI is established.
bool offSeasonPodiumPending = false;
bool offSeasonSchedulePending = false;
bool bootWaitingForJolpica = false;
unsigned long offSeasonDetailsNotBefore = 0;
bool wdcDriverFetchPending = false;
unsigned long wdcDriverFetchNotBefore = 0;
const unsigned long JOLPICA_FINISH_WINDOW_SEC = 43200; // 12h after race start
int lastKnownFinishedRound = -1;

// Periodic schedule/season refresh so a continuously powered device never
// needs a reboot to learn about the next GP, a new race weekend, or a season
// rollover.
unsigned long lastJolpicaScheduleRefresh = 0;
const unsigned long jolpicaScheduleRefreshInterval = 300000; // 5 min
bool silentJolpicaRefresh = false;
// Only one blocking Jolpica job may run at a time.
volatile bool jolpicaBusy = false;

// PATCH: IST offset — DISPLAY ONLY now. The system clock (time(nullptr)) is
// kept in true UTC (see configTime(0,0,...) in setup()) so every countdown/
// phase comparison is timezone-agnostic — it works the same for a race in
// Austin, Suzuka, or Melbourne, since Jolpica always reports UTC. This
// constant is added only when rendering the on-screen wall clock / date,
// which should show local (IST) time for readability.
#define IST_OFFSET_SEC 19800  // UTC+5:30 — display purposes only

// PATCH: checkered-flag boot-replay eligibility (persisted in EEPROM so it
// survives multiple reboots within the window, not just RAM-lived per-boot).
const unsigned long ANIM_REPLAY_WINDOW_SEC = 43200; // 12 hours
bool bootFinishAnimEligible = false;
bool raceFinishAnimationActive = false;
uint8_t raceFinishAnimationStep = 0;
unsigned long raceFinishAnimationChangedAt = 0;
unsigned long raceFinishAnimationStartedAt = 0;
int raceFinishAnimationTeamID = 7;

int pendingJolpicaWDC = 0;
int pendingJolpicaWDCPolls = 0;
bool wdcValidationDoneThisBoot = false;

// PATCH: one-shot (with retry) refetch of the next race once the previous
// one is fully wrapped up (phase 4), so raceStartEpoch/raceName/currentRound
// don't stay pinned to a race that already happened.
bool nextRaceRefetched = false;
unsigned long lastNextRaceRefetchAttempt = 0;
const unsigned long nextRaceRefetchRetryInterval = 300000; // retry every 5 min until it succeeds
time_t raceFinishedAtEpoch = 0; // PATCH: independent of raceStartEpoch — see handleRaceFinished()

#define TEAM_FERRARI       1
#define TEAM_ALPINE        2
#define TEAM_ASTON         3
#define TEAM_HAAS          4
#define TEAM_AUDI          5
#define TEAM_CADILLAC      6
#define TEAM_MCLAREN       7
#define TEAM_MERCEDES      8
#define TEAM_RACINGBULLS   9
#define TEAM_REDBULL      10
#define TEAM_WILLIAMS     11

#define MODE_DISPLAY   0
#define MODE_LIVE      1
#define MODE_FERRARI   2
#define MODE_ALPINE    3
#define MODE_ASTON     4
#define MODE_HAAS      5
#define MODE_AUDI      6
#define MODE_CADILLAC  7
#define MODE_MCLAREN   8
#define MODE_MERCEDES  9
#define MODE_RBULLS   10
#define MODE_REDBULL  11
#define MODE_WILLIAMS 12
#define MODE_COUNT    13

#define CMD_DISPLAY      0
#define CMD_PULSE      255
#define CMD_CHECKERED   99
#define CMD_LIGHTS_OUT  77

#define EEPROM_LAST_RACE      0
#define EEPROM_SAVED_MODE     1
#define EEPROM_WDC_CHAMP      2
#define EEPROM_LAST_GP_NAME   3
#define EEPROM_LAST_RACE_TIME 24
#define EEPROM_SEASON_TIME    28
#define EEPROM_INIT_FLAG      32
#define EEPROM_FINISH_ANIM_ROUND 33  // legacy slot; no longer used to gate animation replay
#define EEPROM_CHAMPION_SCHEMA 33    // reuses legacy slot for one-time WCC migration
#define EEPROM_TOTAL_ROUNDS      34  // PATCH: persist season length across power cycles
#define EEPROM_MAGIC             0xA5
#define CHAMPION_SCHEMA_VERSION  0xC3
#define EEPROM_LAST_RACE_ROUND   35
#define EEPROM_RACE_STARTED_ROUND 39
#define EEPROM_RACE_ENDED_ROUND   40
#define EEPROM_RACE_ENDED_TIME    42
#define EEPROM_WCC_CONFIRMED_FLAG 46
#define EEPROM_WCC_CONFIRMED_MAGIC 0x5C
#define EEPROM_WDC_DRIVER_NAME    48
#define EEPROM_WDC_DRIVER_NAME_LEN 31
#define EEPROM_JOLPICA_SEASON      80
#define EEPROM_LAST_PODIUM_TLA     84


#define C_PANEL     0x0841
#define C_BORDER    0x2945
#define C_WHITE     0xFFFF
#define C_GREY      0x8C51
#define C_RED       0xF800
#define C_GREEN     0x07E0
#define C_YELLOW    0xFFE0
#define C_GOLD      0xC600
#define C_DIM       0x4A49
#define C_BLACK     0x0000
#define C_ORANGE    0xFB00

uint16_t teamTFTColor[] = {
  C_WHITE,
  0xD800, 0x1252, 0x0494, 0xD805, 0xB000,
  0xBDD7, 0xFB00, 0x0697, 0x2832, 0xF926, 0x1496,
};

const char* teamNames[] = {
  "", "FERRARI", "ALPINE", "ASTON MARTIN",
  "HAAS", "AUDI", "CADILLAC", "McLAREN",
  "MERCEDES", "RACING BULLS", "RED BULL", "WILLIAMS"
};

bool raceFinished       = false;
bool raceSunday         = false;
bool raceCancelled      = false;
bool lightsOutTriggered = false;
bool lightsOutAnimationActive = false;
uint8_t lightsOutAnimationStep = 0;
unsigned long lightsOutAnimationChangedAt = 0;
const char* lightsOutStatusText = "LIVE";
uint16_t lightsOutStatusColor = C_GREEN;
bool lastButtonState    = HIGH;
bool buttonLatched      = false;
unsigned long buttonReleasedAt = 0;
bool nanoReady          = false;
bool piAvailable        = false;
bool raceIsLive         = false;
bool gettingReadyDisplayed = false;
bool wdcConfirmed       = false;
int  wdcTeamID          = 0;
bool seasonScreenActive = false;
bool raceAnimationPlayedThisBoot   = false;
bool seasonAnimationPlayedThisBoot = false;
bool seasonCelebrationActive = false;
int seasonCelebrationTeamID = 0;
uint8_t seasonCelebrationStep = 0;
unsigned long seasonCelebrationChangedAt = 0;
bool isFinalRound = false;
bool pendingWDC   = false;
unsigned long lastDebounce = 0;
int    currentMode    = MODE_LIVE;
int    currentRound   = -1;
int    totalRounds    = 24;
int    lastSentTeam   = -1;
int    lastRaceTeamID = TEAM_MCLAREN;   // FIX 1: never 0
int    currentTeamID  = TEAM_MCLAREN;   // FIX 1: never 0
time_t raceStartEpoch = 0;
int scheduledRound = -1; // round currently scheduled to start next/current



// Current live race is deliberately kept separate from the next scheduled GP.
// Jolpica can advance its "next" race while the present race is still live.
char currentRaceName[64] = "";
time_t currentRaceStartEpoch = 0;
int currentRaceRound = -1;
// The start timestamp returned with Jolpica's last completed result.  It is
// used only to decide whether an OFFLINE recovery is still inside the 12-hour
// celebration window; never manufacture a fresh "finish now" timestamp for
// an old result.
time_t lastCompletedRaceStartEpoch = 0;

char raceName[64]  = "TBC";
char nextGPMarquee[128] = "NEXT GP: TBC";
int marqueeX = 160;
unsigned long lastMarqueeUpdate = 0;
const unsigned long marqueeInterval = 100;  // scroll speed
char lastGPName[64] = "";
char defendingWDCDriver[EEPROM_WDC_DRIVER_NAME_LEN + 1] = "";
char p1Status[16]  = "LOADING";
char liveP1Tla[4] = "---";
char liveP2Tla[4] = "---";
char liveP3Tla[4] = "---";
char liveP1Team[16] = "";
char driverTicker[64] = "";
int driverTickerX = 8;
unsigned long lastDriverTickerUpdate = 0;
double lastDiff    = 999999;

// ============================================================
//  INTEGRATED F1 LIVE TIMING — DIRECT TO THIS NODEMCU
// ============================================================
// This NodeMCU connects directly to F1 SignalR and applies the live P1
// constructor locally. Jolpica is the authoritative schedule, result, and
// championship source; no external controller is required.
// ============================================================

WebsocketsClient f1WebSocket;

const char* F1_HOST = "livetiming.formula1.com";
const char* F1_NEGOTIATE_URL =
  "https://livetiming.formula1.com/signalrcore/negotiate?negotiateVersion=1";

String f1ConnectionToken = "";
String f1AwsCookie = "";

bool f1Connected = false;
bool f1CallbacksRegistered = false;
bool f1RaceActive = false;
String f1CurrentLeader = "";
String f1SessionType = "";
bool f1SessionStartedPending = false;
bool f1StartRequested = false;
bool f1FinishReported = false;
bool f1FinishCheckRequested = false;
bool f1CheckeredRequested = false;
bool f1RaceEndPending = false;
// Set after the first authoritative Race/Started event so the current
// pre-race socket is replaced by a TopThree-only socket.
bool f1SwitchToTopThreeOnly = false;

unsigned long lastF1Attempt = 0;
// A failed TLS negotiation is synchronous on ESP8266. Retrying every ten
// seconds caused the observed 1–2 second periodic display/button stalls.
const unsigned long F1_RECONNECT_INTERVAL = 60000;

bool startIntegratedF1();
void stopIntegratedF1();
bool negotiateIntegratedF1();
bool connectIntegratedF1();
void f1OnMessage(WebsocketsMessage message);
void f1OnEvent(WebsocketsEvent event, String data);
void processF1SessionInfo(String data);
void processF1SessionStatus(String data);
void processF1TopThree(String data);
void updateLiveTopThreeTicker(const String &data, int linesPos, int p1Pos);
void serviceF1RaceTransitions();
void applyF1Leader(String team);
void prepareScheduledRaceForWSS();
static void promoteScheduledRaceIfStarted();

void fetchLastRaceFromJolpica(bool forRebootReplay);
void fetchNextRaceFromJolpica();
void fetchFinalPodiumFromJolpica();
void fetchNextSeasonFirstRace();
void serviceDeferredJolpicaDetails();
void presentLoadedMode();
void fetchSeasonTotal();
void checkRaceFinishViaJolpica();   // PATCH: new
void checkWDCViaJolpica();          // PATCH: new
void finalizeWDCConfirmation(int cid, const char* driverName = nullptr);
String fetchWDCDriverName();
bool raceFinishAnimEligible(int round); // PATCH: new
void checkSeasonRollover(int newCompletedRound); // PATCH: new
void updateCountdown();             // PATCH: new
int  getRacePhase();
void applyMode(int mode);
void updateTeamDisplay(int teamID, bool isLive);
void updateStatus(const char* status, uint16_t color);
void updateModeDisplay();
void updateInfoLine();
void sendToNano(int cmd);
bool raceFinishedRecently();
bool seasonFinishedRecently();
void triggerRaceFinishAnimation(int teamID);
void serviceRaceFinishAnimation();
void triggerSeasonEndCelebration(int champID);
void serviceSeasonEndCelebration();
void checkButton();
void connectWiFi();
void maintainWiFi();
void checkLightsOutCountdown();
void startLightsOutAnimation(const char* statusText, uint16_t statusColor);
void serviceLightsOutAnimation();
void drawBootScreen();
void drawStatusLine(const char* msg, uint16_t color);
void drawMainScreen();
void drawRaceFinishedScreen(int teamID);
void drawSeasonEndScreen(int champID);
void updateClock();
void handleRaceFinished(int teamID);
void handleIncoming();
void restorePersistentTestState();
void buildNextGPMarquee();
int displaySeasonYear();
void buildLiveTopThreeMarquee();
void buildDriverTicker();
void updateDriverTicker();
void updateNextGPMarquee() ;
const char* getModeName(int mode);
time_t parseUTCEpoch(const char* dateStr, const char* timeStr);
int getTeamID(String team);

int getRacePhase() {
  if (raceStartEpoch == 0) return 0;
  time_t now = time(nullptr);
  double diff = difftime(now, raceStartEpoch);
  if (diff < -21600) return 0;
  if (diff < 0)      return 1;
  if (diff < 7200)   return 2;
  if (diff < 43200)  return 3;
  return 4;
}

// At the published start time the timing feed can still be waiting for its
// authoritative Race/Started message.  This is neither LIVE nor FINISHED.
// Keeping it explicit prevents the next-GP countdown from being shown as a
// live race and makes reboot recovery deterministic.
bool raceIsGettingReady() {
  if (raceFinished || raceIsLive || f1RaceEndPending ||
      currentRaceRound <= lastKnownFinishedRound ||
      currentRaceStartEpoch <= 0) return false;
  return time(nullptr) >= currentRaceStartEpoch;
}

time_t parseUTCEpoch(const char* dateStr, const char* timeStr) {
  int ry, rm, rd, hh, mm, ss = 0;
  sscanf(dateStr, "%d-%d-%d", &ry, &rm, &rd);
  sscanf(timeStr, "%d:%d:%dZ", &hh, &mm, &ss);
  int y = ry, m = rm, d = rd;
  int days = (y - 1970) * 365;
  for (int i = 1970; i < y; i++)
    if ((i % 4 == 0 && i % 100 != 0) || i % 400 == 0) days++;
  int mdays[] = {31,28,31,30,31,30,31,31,30,31,30,31};
  if ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0) mdays[1] = 29;
  for (int i = 0; i < m - 1; i++) days += mdays[i];
  days += d - 1;
  return (time_t)days * 86400 + hh * 3600 + mm * 60 + ss;
}


// ============================================================
// JOLPICA HTTPS HARDENING
// The ESP8266 keeps a long-lived F1 WebSocket open. Repeated HTTPS/TLS
// handshakes can otherwise leave BearSSL/HTTPClient connection state around
// long enough to cause later GET() calls to return -1.
// Every Jolpica request therefore uses a fresh client, small TLS buffers,
// no HTTP keep-alive, and an explicit stop after HTTPClient::end().
// ============================================================
static void prepareJolpicaClient(WiFiClientSecure &client) {
  client.setInsecure();
  client.setTimeout(5000);
  // Keep TLS buffers modest for the ESP8266, but not so small that normal
  // Jolpica TLS records/HTTP headers cause the connection to be dropped.
  client.setBufferSizes(2048, 1024);
}

static void finishJolpicaRequest(HTTPClient &https,
                                 WiFiClientSecure &client) {
  https.end();
  client.stop();
  delay(40);
}

void fetchLastRaceFromJolpica(bool forRebootReplay) {
  drawStatusLine(
      forRebootReplay ? "Confirming result..." : "Fetching last GP...",
      C_YELLOW
  );

  WiFiClientSecure client;
  prepareJolpicaClient(client);

  HTTPClient https;

  if (!https.begin(
      client,
      "https://api.jolpi.ca/ergast/f1/current/last/results.json?limit=1"
  )) {
    Serial.println("Jolpica last: begin() FAILED");
    return;
  }

  https.setTimeout(5000);
  https.setUserAgent("F1LiveController/1.0");
  https.setReuse(false);
  https.addHeader("Accept-Encoding", "identity");

  int code = https.GET();

  Serial.printf("Jolpica last HTTP: %d\n", code);

  if (code <= 0) {
    Serial.printf(
      "Jolpica last error: %s\n",
      https.errorToString(code).c_str()
    );
    finishJolpicaRequest(https, client);
    return;
  }

  String payload = https.getString();

  Serial.printf(
    "Jolpica last payload length: %d\n",
    payload.length()
  );

  Serial.println("----- JOLPICA LAST RESPONSE -----");
  Serial.println(payload);
  Serial.println("----- END RESPONSE -----");

  finishJolpicaRequest(https, client);

  if (code != HTTP_CODE_OK) {
    Serial.printf("Jolpica last: HTTP %d\n", code);
    return;
  }

  JsonDocument doc;

  DeserializationError err = deserializeJson(doc, payload);

  if (err) {
    Serial.printf(
      "Jolpica last JSON ERROR: %s\n",
      err.c_str()
    );
    return;
  }

  Serial.println("Jolpica last JSON parsed OK");

  const char* con =
      doc["MRData"]["RaceTable"]["Races"][0]
         ["Results"][0]["Constructor"]["name"];

  const char* gpN =
      doc["MRData"]["RaceTable"]["Races"][0]["raceName"];

  const char* rndS =
      doc["MRData"]["RaceTable"]["Races"][0]["round"];
  const char* raceDate =
      doc["MRData"]["RaceTable"]["Races"][0]["date"];
  const char* raceTime =
      doc["MRData"]["RaceTable"]["Races"][0]["time"];

  Serial.printf("last P1    = %s\n", con  ? con  : "NULL");
  Serial.printf("last GP    = %s\n", gpN ? gpN : "NULL");
  Serial.printf("last round = %s\n", rndS ? rndS : "NULL");

  if (con) {
    int t = getTeamID(String(con));

    if (t >= 1 && t <= 11) {
      lastRaceTeamID = t;
      currentTeamID = t;

      EEPROM.write(EEPROM_LAST_RACE, t);

      Serial.printf(
        "Jolpica P1: %s\n",
        teamNames[t]
      );
    }
  }

  if (gpN) {
    strncpy(
      lastGPName,
      gpN,
      sizeof(lastGPName) - 1
    );

    lastGPName[sizeof(lastGPName) - 1] = '\0';

    char* g = strstr(lastGPName, " Grand Prix");
    if (g) *g = '\0';

    for (int i = 0; i < 20; i++) {
      EEPROM.write(
        EEPROM_LAST_GP_NAME + i,
        i < (int)strlen(lastGPName)
          ? lastGPName[i]
          : 0
      );
    }
  }

  if (rndS) {
    currentRound = atoi(rndS);
  }
  lastCompletedRaceStartEpoch =
      (raceDate && raceTime) ? parseUTCEpoch(raceDate, raceTime) : 0;

      // Do NOT advance EEPROM_LAST_RACE_ROUND here.  The recovery block below
  // must be able to compare the newly observed Jolpica result against the
  // previously persisted completed round.  handleRaceFinished() owns the
  // persistent completion update.
  EEPROM.commit();

  Serial.printf(
    "Jolpica: rnd %d P1=%s GP=%s\n",
    currentRound,
    teamNames[lastRaceTeamID],
    lastGPName
  );

  // POWER-LOSS RECOVERY:
  // If the NodeMCU was OFF when a race finished, EEPROM still contains the
  // previously completed round. A newer Jolpica /last/results round therefore
  // represents a finish that happened while the device was powered off.
  // Route it through the existing handleRaceFinished() path.
  int completedRound = currentRound;
  int completedTeamID = lastRaceTeamID;
  // IMPORTANT: read the persisted round BEFORE writing currentRound above.
  // The previous ordering made persistedRound == completedRound every time,
  // so the power-loss recovery condition could never fire.
  int persistedRound = EEPROM.read(EEPROM_LAST_RACE_ROUND);

  // A missed result must be recorded even if the board was off, but an old
  // result must NOT be converted into a new finish event.  The old code
  // called handleRaceFinished() for any newly discovered historical round;
  // that wrote EEPROM_LAST_RACE_TIME = now and replayed the chequered flag on
  // every later boot.  Jolpica supplies the race start time, so use a
  // conservative 16-hour window (up to four hours for the event plus the
  // twelve-hour celebration window) before allowing the finish sequence.
  bool resultStillRecent =
      lastCompletedRaceStartEpoch > 0 &&
      time(nullptr) >= lastCompletedRaceStartEpoch &&
      difftime(time(nullptr), lastCompletedRaceStartEpoch) < 57600;

  if (!raceFinishedRecently() && resultStillRecent &&
      completedRound >= 1 &&
      completedRound <= 40 &&
      persistedRound >= 1 &&
      persistedRound < completedRound &&
      completedTeamID >= 1 &&
      completedTeamID <= 11) {

    Serial.printf(
      "BOOT FINISH RECOVERY: round %d > persisted round %d; winner=%s\n",
      completedRound,
      persistedRound,
      teamNames[completedTeamID]
    );

    checkSeasonRollover(completedRound);
    lastKnownFinishedRound = completedRound;
    EEPROM.write(EEPROM_LAST_RACE_ROUND, (uint8_t)completedRound);
    EEPROM.commit();

    // Existing finish path: checkered sequence, EEPROM finish timestamp,
    // WDC handling and next-GP refresh remain centralized here.
    handleRaceFinished(completedTeamID);
  } else if (!raceFinishedRecently() &&
             completedRound >= 1 && completedRound <= 40 &&
             persistedRound >= 1 && persistedRound < completedRound) {
    // Historical recovery: retain the winner/round for normal LIVE history,
    // but deliberately leave the finish timestamp untouched and never show
    // RACE COMPLETE or the animation.
    Serial.printf("Historical result recovered: round %d (no replay)\n",
                  completedRound);
    checkSeasonRollover(completedRound);
    lastKnownFinishedRound = completedRound;
    EEPROM.write(EEPROM_LAST_RACE_ROUND, (uint8_t)completedRound);
    EEPROM.commit();
  } else if (!raceFinishedRecently() &&
             completedRound >= 1 && completedRound <= 40 &&
             persistedRound < 1) {
    // Older builds could retain winner/GP text but leave the completed-round
    // marker at zero. Without repairing it, the next-GP resolver starts at
    // round 1 and scans the entire finished season on every boot.
    Serial.printf("Historical result seeded: completed round %d (no replay)\n",
                  completedRound);
    lastKnownFinishedRound = completedRound;
    EEPROM.write(EEPROM_LAST_RACE_ROUND, (uint8_t)completedRound);
    EEPROM.commit();
  }

}

void fetchSeasonTotal() {
  WiFiClientSecure client;
  prepareJolpicaClient(client);
  HTTPClient https;
  https.begin(client, "https://api.jolpi.ca/ergast/f1/current.json?limit=1");
  https.setTimeout(5000);
  https.setUserAgent("F1LiveController/1.0");
  https.setReuse(false);
  https.addHeader("Accept-Encoding", "identity"); // PATCH: courteous identification per Jolpica community norms
  int code = https.GET();
  if (code != 200) {
    Serial.printf("Season total: HTTP %d\n", code);
    finishJolpicaRequest(https, client);
    return;
  }
  String payload = https.getString();
  JsonDocument filter;
  filter["MRData"]["total"] = true;
  filter["MRData"]["RaceTable"]["season"] = true;
  JsonDocument doc;
    DeserializationError err =
      deserializeJson(doc, payload, DeserializationOption::Filter(filter));
  
  finishJolpicaRequest(https, client);
  
  if (err) {
      Serial.printf("Season total JSON ERROR: %s\n",
                    err.c_str());
      return;
  }

  const char* totS = doc["MRData"]["total"];
  const char* seasonS = doc["MRData"]["RaceTable"]["season"];
  if (seasonS) {
    uint16_t jolpicaSeason = (uint16_t)atoi(seasonS);
    uint16_t storedSeason = 0;
    EEPROM.get(EEPROM_JOLPICA_SEASON, storedSeason);
    if (jolpicaSeason >= 2000 && jolpicaSeason <= 2100) {
      if (storedSeason != 0 && storedSeason != jolpicaSeason) {
        Serial.printf("Jolpica: season rollover %u -> %u\n", storedSeason, jolpicaSeason);
        checkSeasonRollover(0);
        lastKnownFinishedRound = 0;
        EEPROM.write(EEPROM_LAST_RACE_ROUND, 0);
        EEPROM.write(EEPROM_RACE_STARTED_ROUND, 0);
        EEPROM.write(EEPROM_RACE_ENDED_ROUND, 0);
      }
      EEPROM.put(EEPROM_JOLPICA_SEASON, jolpicaSeason);
      EEPROM.commit();
    }
  }
  if (totS) {
    totalRounds = atoi(totS);
    // PATCH: persist so a fetch failure right after a power cycle doesn't
    // silently fall back to the hardcoded default of 24.
    if (totalRounds >= 1 && totalRounds <= 250) {
      EEPROM.write(EEPROM_TOTAL_ROUNDS, (uint8_t)totalRounds);
      EEPROM.commit();
    }
    Serial.printf("Season total: %d rounds\n", totalRounds);
  }
}
void buildNextGPMarquee() {
  if (raceStartEpoch == 0) {
    if (strcmp(raceName, "NEXT SEASON") == 0)
      strcpy(nextGPMarquee, "NEXT SEASON: CALENDAR PENDING");
    else
      strcpy(nextGPMarquee, "NEXT GP: CALENDAR PENDING");
    return;
  }

  time_t istEpoch = raceStartEpoch + IST_OFFSET_SEC;
  struct tm* t = gmtime(&istEpoch);

  const char* dayNames[] = {
    "SUN", "MON", "TUE", "WED",
    "THU", "FRI", "SAT"
  };

  const char* monthNames[] = {
    "JAN", "FEB", "MAR", "APR",
    "MAY", "JUN", "JUL", "AUG",
    "SEP", "OCT", "NOV", "DEC"
  };

  snprintf(
    nextGPMarquee,
    sizeof(nextGPMarquee),
    "NEXT GP: %s | %s %02d %s | %02d:%02d IST",
    raceName[0] != '\0' ? raceName : "TBC",
    dayNames[t->tm_wday],
    t->tm_mday,
    monthNames[t->tm_mon],
    t->tm_hour,
    t->tm_min
  );
}

int displaySeasonYear() {
  time_t now = time(nullptr);
  if (now > 1700000000) {
    struct tm* tm_ = gmtime(&now);
    if (tm_) return 1900 + tm_->tm_year;
  }
  uint16_t season = 0;
  EEPROM.get(EEPROM_JOLPICA_SEASON, season);
  return (season >= 2000 && season <= 2100) ? season : 0;
}

void buildLiveTopThreeMarquee() {
  buildDriverTicker();
}

void buildDriverTicker() {
  // Driver callsigns are intentionally a post-race presentation only. During
  // the race the card shows the leading constructor; TopThree still drives
  // that constructor and the Nano pulse internally.
  if (raceIsLive && !raceFinished) {
    driverTicker[0] = '\0';
    return;
  }
  snprintf(driverTicker, sizeof(driverTicker), "P1 %s  |  P2 %s  |  P3 %s",
           liveP1Tla, liveP2Tla, liveP3Tla);
  driverTickerX = 8;
}

void updateDriverTicker() {
  if (bootWaitingForJolpica || seasonScreenActive || currentMode != MODE_LIVE) return;
  if (!driverTicker[0]) return;
  if (millis() - lastDriverTickerUpdate < marqueeInterval) return;
  lastDriverTickerUpdate = millis();

  // The lower line of the constructor card is reserved for the live/post-race
  // driver ticker. It never touches the next-GP marquee in the top bar.
  tft.fillRect(8, 62, 148, 9, C_PANEL);
  tft.setTextColor(C_WHITE); tft.setTextSize(1); tft.setTextWrap(false);
  tft.setCursor(driverTickerX, 63); tft.print(driverTicker);
  tft.setTextWrap(true);

  int width = strlen(driverTicker) * 6;
  if (width <= 148) return;
  --driverTickerX;
  if (driverTickerX < -width) driverTickerX = 148;
}

void updateNextGPMarquee() {
  if (bootWaitingForJolpica || seasonScreenActive) return;

  if (millis() - lastMarqueeUpdate < marqueeInterval)
    return;

  lastMarqueeUpdate = millis();

  // Clear marquee area
  tft.fillRect(0, 16, 160, 12, C_PANEL);

  tft.setTextColor(C_WHITE);
  tft.setTextSize(1);
  tft.setTextWrap(false);
  
  tft.setCursor(marqueeX, 20);
  tft.print(nextGPMarquee);
  
  tft.setTextWrap(true);

  marqueeX--;

  // 6 pixels per character at text size 1
  int textWidth = strlen(nextGPMarquee) * 6;

  // Once the entire message has disappeared,
  // restart from the right with a small gap.
  if (marqueeX < -textWidth) {
    marqueeX = 160;
  }
}
void fetchNextRaceFromJolpica() {
  if (!silentJolpicaRefresh) drawStatusLine("Fetching next GP...", C_YELLOW);

  // Start immediately after the most reliable completed-round marker.  The
  // EEPROM byte may be erased by a fresh flash, but Jolpica's /last result
  // has already populated currentRound/lastKnownFinishedRound in this boot.
  // Never fall back to round 1 and walk an entire completed season.
  int completedRound = EEPROM.read(EEPROM_LAST_RACE_ROUND);
  if (lastKnownFinishedRound > completedRound) completedRound = lastKnownFinishedRound;
  if (currentRound > completedRound) completedRound = currentRound;
  // A confirmed final championship is an authoritative season-complete
  // marker even if an upload/reset left the single EEPROM round byte empty.
  // It prevents a later refresh from ever restarting at round 1.
  if ((isFinalRound || wdcConfirmed) && totalRounds > completedRound)
    completedRound = totalRounds;
  int startRound = completedRound + 1;

  if (startRound < 1) startRound = 1;

  // The current season is complete. Do not wrap 24 -> 1 and scan old races:
  // that causes long blocking HTTPS loops, API rate limits, and a stale F1
  // socket after the finale. Jolpica's season metadata is the authority for
  // the round count; the first race of the next season will be discovered
  // only after Jolpica's `current` season actually rolls over.
  if (startRound > totalRounds) {
    scheduledRound = -1;
    currentRaceRound = -1;
    currentRaceStartEpoch = 0;
    raceStartEpoch = 0;
    // Do not pretend that round 1 of the old season is next.  Jolpica may
    // not have published the following calendar yet, so state that clearly.
    strncpy(raceName, "NEXT SEASON", sizeof(raceName) - 1);
    raceName[sizeof(raceName) - 1] = '\0';
    buildNextGPMarquee();
    if (lastOffSeasonDetailsFetch == 0 ||
        millis() - lastOffSeasonDetailsFetch >= offSeasonDetailsInterval) {
      lastOffSeasonDetailsFetch = millis();
      offSeasonPodiumPending = true;
      offSeasonSchedulePending = true;
      if (!silentJolpicaRefresh) bootWaitingForJolpica = true;
      offSeasonDetailsNotBefore = millis() + 10000;
    }
    Serial.printf("Jolpica: season complete at round %d/%d; awaiting next season schedule\n",
                  startRound - 1, totalRounds);
    return;
  }

  time_t now = time(nullptr);

  // One bounded attempt prevents a temporary API outage from blocking the
  // TFT, button, and timing socket for tens of seconds. The next scheduled
  // refresh retries safely.
  const int MAX_ATTEMPTS_PER_ROUND = 1;

  for (int round = startRound; round <= totalRounds; round++) {

    bool roundSucceeded = false;

    for (int attempt = 1;
         attempt <= MAX_ATTEMPTS_PER_ROUND;
         attempt++) {

      WiFiClientSecure client;
      prepareJolpicaClient(client);

      HTTPClient https;

      String url =
        "https://api.jolpi.ca/ergast/f1/current/" +
        String(round) + ".json";

      Serial.printf(
        "Jolpica next: trying round %d (attempt %d/%d)\n",
        round, attempt, MAX_ATTEMPTS_PER_ROUND
      );

      if (!https.begin(client, url)) {
        Serial.printf(
          "Jolpica round %d: begin() FAILED\n",
          round
        );
        delay(500);
        continue;
      }

      https.setTimeout(5000);
      https.setUserAgent("F1LiveController/1.0");
      https.setReuse(false);
      https.addHeader("Accept-Encoding", "identity");

      int code = https.GET();

      Serial.printf(
        "Jolpica round %d HTTP: %d\n",
        round, code
      );

      if (code != HTTP_CODE_OK) {
        Serial.printf(
          "Jolpica round %d failed — retrying same round\n",
          round
        );
        finishJolpicaRequest(https, client);
        delay(500);
        continue;
      }

      String payload = https.getString();
      finishJolpicaRequest(https, client);

      JsonDocument doc;

      DeserializationError err =
        deserializeJson(doc, payload);

      if (err) {
        Serial.printf(
          "Jolpica round %d JSON ERROR: %s\n",
          round, err.c_str()
        );
        delay(500);
        continue;
      }

      JsonVariant race =
        doc["MRData"]["RaceTable"]["Races"][0];

      const char* name  = race["raceName"];
      const char* date  = race["date"];
      const char* rtime = race["time"];
      const char* rndS  = race["round"];

      if (!name || !date || !rtime || !rndS) {
        Serial.printf(
          "Jolpica round %d: incomplete race data\n",
          round
        );
        delay(500);
        continue;
      }

      time_t raceEpoch =
        parseUTCEpoch(date, rtime);

      Serial.printf(
        "Round %s: %s %s %s\n",
        rndS, name, date, rtime
      );

      // Successfully retrieved and parsed this round.
      roundSucceeded = true;

      // The first uncompleted round may already have started while Jolpica
      // still reports it as "next". Keep it as CURRENT race state, but do
      // not return: continue searching so raceName/raceStartEpoch can hold
      // the NEXT GP that should be displayed.
      if (raceEpoch <= now) {
        if (round == startRound) {
          strncpy(currentRaceName, name, sizeof(currentRaceName) - 1);
          currentRaceName[sizeof(currentRaceName) - 1] = '\0';
          char* cg = strstr(currentRaceName, " Grand Prix");
          if (cg) *cg = '\0';

          currentRaceStartEpoch = raceEpoch;
          currentRaceRound = round;
          raceSunday = true;

          // The schedule tells us that this round is underway, but it does NOT
          // tell us that lights-out has occurred. SessionStatus=Started is the
          // authoritative trigger. If that Started event was already persisted
          // for this round, we can safely resume live TopThree/pulse after boot
          // without requesting SessionStatus again. Otherwise stay non-live until
          // the WSS delivers SessionStatus=Started.
          int startedRound = EEPROM.read(EEPROM_RACE_STARTED_ROUND);
          int endedRound = EEPROM.read(EEPROM_RACE_ENDED_ROUND);
          if (endedRound == round) {
            f1RaceEndPending = true;
            raceIsLive = false;
            f1RaceActive = false;
            lightsOutTriggered = true;
          } else if (startedRound == round) {
            raceIsLive = true;
            f1RaceActive = true;
            lightsOutTriggered = true;
          } else {
            raceIsLive = false;
            f1RaceActive = false;
            lightsOutTriggered = false;
          }

          // PATCH (fix 6): Jolpica confirming that the immediate-next round
          // has already started is definitive proof a NEW race is now live.
          // Nothing previously cleared raceFinished here, so a device that
          // had correctly been showing "RACE COMPLETE" for the prior race
          // (including via the new persistent PATH-C reconstruction below)
          // would keep showing it even after the following race went live.
          raceFinished = false;

          Serial.printf("CURRENT RACE FOUND: %s | round %d/%d (still live)\n",
                        currentRaceName, currentRaceRound, totalRounds);
          // This round is complete from the perspective of the retry loop:
          // do not repeat the same HTTPS/TLS request. Let the outer round loop
          // advance to the next scheduled GP.
          break;
        } else {
          Serial.printf("Round %d already passed — trying next round\n", round);
          break;
        }
      }

      // ============================================================
      // FUTURE RACE FOUND
      // ============================================================

      strncpy(
        raceName,
        name,
        sizeof(raceName) - 1
      );
      raceName[sizeof(raceName) - 1] = '\0';

      char* g = strstr(raceName, " Grand Prix");
      if (g) *g = '\0';

      raceStartEpoch = raceEpoch;
      scheduledRound = atoi(rndS);
      currentRound = scheduledRound;
      buildNextGPMarquee();
      lastDiff =
        difftime(raceStartEpoch, time(nullptr));

      lightsOutTriggered = false;
      Serial.printf(
        "NEXT GP FOUND: %s | round %d/%d\n",
        raceName,
        currentRound,
        totalRounds
      );

      return;
    }

    // ============================================================
    // IMPORTANT:
    // If this round could not be retrieved after all attempts,
    // DO NOT skip it and try the next round.
    // ============================================================

    if (!roundSucceeded) {
      Serial.printf(
        "Jolpica round %d: all %d attempts failed — "
        "ABORTING next-race search\n",
        round,
        MAX_ATTEMPTS_PER_ROUND
      );

      Serial.println(
        "Keeping previous race schedule."
      );

      return;
    }
  }

  Serial.println(
    "Jolpica next: no future race found"
  );
}

// Fetch only the final podium once the season is over. This is a compact
// Jolpica response and avoids retaining any large F1 live-timing payload.
void fetchFinalPodiumFromJolpica() {
  WiFiClientSecure client;
  prepareJolpicaClient(client);
  // The three-place result response is currently ~2.3 KB.  This one-shot,
  // off-season request has no live socket open, so a 4 KB RX buffer avoids
  // truncating the JSON while keeping the live timing buffer at 2 KB.
  client.setBufferSizes(4096, 1024);
  HTTPClient https;
  https.begin(client, "https://api.jolpi.ca/ergast/f1/current/last/results.json?limit=3");
  https.setTimeout(5000);
  https.setUserAgent("F1LiveController/1.0");
  https.setReuse(false);
  https.addHeader("Accept-Encoding", "identity");
  int code = https.GET();
  if (code != 200) {
    Serial.printf("Jolpica podium HTTP %d\n", code);
    finishJolpicaRequest(https, client);
    return;
  }
  String payload = https.getString();
  finishJolpicaRequest(https, client);
  JsonDocument filter;
  for (uint8_t i = 0; i < 3; ++i) {
    filter["MRData"]["RaceTable"]["Races"][0]["Results"][i]["Driver"]["code"] = true;
    filter["MRData"]["RaceTable"]["Races"][0]["Results"][i]["Constructor"]["name"] = true;
  }
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, payload, DeserializationOption::Filter(filter));
  if (err) {
    Serial.printf("Jolpica podium parse err: %s (body=%u bytes)\n",
                  err.c_str(), payload.length());
    return;
  }
  char* tlas[] = { liveP1Tla, liveP2Tla, liveP3Tla };
  for (uint8_t i = 0; i < 3; ++i) {
    const char* code = doc["MRData"]["RaceTable"]["Races"][0]["Results"][i]["Driver"]["code"];
    if (code) {
      strncpy(tlas[i], code, 3);
      tlas[i][3] = '\0';
    }
  }
  const char* team = doc["MRData"]["RaceTable"]["Races"][0]["Results"][0]["Constructor"]["name"];
  if (team) {
    strncpy(liveP1Team, team, sizeof(liveP1Team) - 1);
    liveP1Team[sizeof(liveP1Team) - 1] = '\0';
  }
  for (uint8_t i = 0; i < 3; ++i) {
    const char* tla = tlas[i];
    for (uint8_t j = 0; j < 3; ++j)
      EEPROM.write(EEPROM_LAST_PODIUM_TLA + (i * 4) + j, tla[j]);
    EEPROM.write(EEPROM_LAST_PODIUM_TLA + (i * 4) + 3, '\0');
  }
  EEPROM.commit();
  buildDriverTicker();
  if (currentMode == MODE_LIVE && raceFinished)
    updateTeamDisplay(lastRaceTeamID, false);
  Serial.printf("Jolpica podium: P1=%s P2=%s P3=%s\n", liveP1Tla, liveP2Tla, liveP3Tla);
}

// During the off-season, `current` may still be last season. Query next
// season round 1 directly, but leave TBC intact if Jolpica has not published
// it yet.
void fetchNextSeasonFirstRace() {
  uint16_t season = 0;
  EEPROM.get(EEPROM_JOLPICA_SEASON, season);
  if (season < 2000 || season > 2100) return;
  WiFiClientSecure client;
  prepareJolpicaClient(client);
  HTTPClient https;
  String url = "https://api.jolpi.ca/ergast/f1/" + String(season + 1) + "/1.json";
  https.begin(client, url);
  https.setTimeout(5000);
  https.setUserAgent("F1LiveController/1.0");
  https.setReuse(false);
  https.addHeader("Accept-Encoding", "identity");
  int code = https.GET();
  if (code != 200) {
    Serial.printf("Jolpica next-season HTTP %d\n", code);
    finishJolpicaRequest(https, client);
    return;
  }
  String payload = https.getString();
  finishJolpicaRequest(https, client);
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    Serial.printf("Jolpica next-season parse err: %s\n", err.c_str());
    return;
  }
  JsonVariant race = doc["MRData"]["RaceTable"]["Races"][0];
  const char* name = race["raceName"];
  const char* date = race["date"];
  const char* rtime = race["time"];
  if (!name || !date || !rtime) return;
  strncpy(raceName, name, sizeof(raceName) - 1);
  raceName[sizeof(raceName) - 1] = '\0';
  char* gp = strstr(raceName, " Grand Prix");
  if (gp) *gp = '\0';
  raceStartEpoch = parseUTCEpoch(date, rtime);
  scheduledRound = 1;
  buildNextGPMarquee();
  Serial.printf("Jolpica next season: %s round 1\n", raceName);
}

void checkRaceFinishViaJolpica() {
  if (jolpicaBusy) return;

  // This resolver is also called immediately after SignalR reports that the
  // session ended. At that point raceIsLive/f1RaceActive have deliberately
  // already been cleared. They therefore MUST NOT gate this function.
  //
  // Require only a tracked race that can still be resolved.
  if (raceFinished || currentRaceRound <= 0 || currentRaceStartEpoch <= 0) {
    Serial.println("Jolpica finish check skipped — no tracked race to resolve.");
    return;
  }
  jolpicaBusy = true;

  WiFiClientSecure client;
  prepareJolpicaClient(client);
  HTTPClient https;

  https.begin(client, "https://api.jolpi.ca/ergast/f1/current/last/results.json?limit=1");
  https.setTimeout(5000);
  https.setUserAgent("F1LiveController/1.0");
  https.setReuse(false);
  https.addHeader("Accept-Encoding", "identity");

  int code = https.GET();
  if (code != 200) {
    Serial.printf("Auto-check: HTTP %d\n", code);
    finishJolpicaRequest(https, client);
    jolpicaBusy = false;
    return;
  }

  // /last/results is a small response (~1.2 KB).  ArduinoJson's nested-array
  // filter can silently omit Results[0] on this endpoint, which previously
  // made every automatic finish check report "fields missing". Parse the
  // complete, bounded response instead; this call runs only at finish / every
  // two minutes and has ample heap headroom.
  String payload = https.getString();
  finishJolpicaRequest(https, client);

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, payload);

  if (err) {
    Serial.printf("Auto-check: parse err: %s (body=%u bytes)\n",
                  err.c_str(), payload.length());
    jolpicaBusy = false;
    return;
  }

  const char* con =
    doc["MRData"]["RaceTable"]["Races"][0]["Results"][0]["Constructor"]["name"];
  const char* rndS =
    doc["MRData"]["RaceTable"]["Races"][0]["round"];

  if (!con || !rndS) {
    Serial.println("Auto-check: result fields missing");
    jolpicaBusy = false;
    return;
  }

  int finishedRound = atoi(rndS);
  int teamID = getTeamID(String(con));
  Serial.printf("Jolpica: latest official result is round %d, P1=%s\n",
                finishedRound, con);

  // This poll resolves only the race currently tracked by this device.  Do
  // not let an out-of-order schedule refresh or a later published result
  // finish the wrong GP.
  if (finishedRound != currentRaceRound) {
    Serial.printf("Jolpica result is round %d; tracking round %d — ignored\n",
                  finishedRound, currentRaceRound);
    jolpicaBusy = false;
    return;
  }

  // The official result endpoint is now authoritative for this race. Queue a
  // separate podium fetch regardless of whether the finish handler already
  // ran; this covers reboots/duplicate polls where the round marker matches.
  offSeasonPodiumPending = true;
  offSeasonDetailsNotBefore = millis() + 1000;

  // Only act once for a newly published result.
  if (finishedRound != lastKnownFinishedRound && teamID >= 1 && !raceFinished) {
    checkSeasonRollover(finishedRound);
    lastKnownFinishedRound = finishedRound;
    EEPROM.write(EEPROM_LAST_RACE_ROUND, (uint8_t)finishedRound);
    EEPROM.commit();

    if (!wdcConfirmed && finishedRound >= totalRounds) isFinalRound = true;

    Serial.printf(
      "Jolpica confirms round %d finished, P1=%s\n",
      finishedRound, teamNames[teamID]);

    if (currentMode == MODE_LIVE) updateTeamDisplay(teamID, true);

    // Jolpica has confirmed completion. Close the live polling gate before
    // entering the existing finish/checkered/TFT/EEPROM path.
    raceIsLive = false;
    f1RaceActive = false;

    handleRaceFinished(teamID);
    // Fetch the official three-place result separately, after the matching
    // result is known. It is deferred so it cannot block finish animation or
    // the race-end state transition.
    offSeasonPodiumPending = true;
    offSeasonDetailsNotBefore = millis() + 5000;
    if (currentMode == MODE_LIVE) updateInfoLine();
  } else if (finishedRound != lastKnownFinishedRound) {
    // Keep rollover tracking in sync even if the constructor could not be
    // mapped to one of our known teams.
    checkSeasonRollover(finishedRound);
    lastKnownFinishedRound = finishedRound;
  }

  jolpicaBusy = false;
}

// PATCH: new helper. A race-finish is eligible for the checkered-flag
// boot/toggle replay only within the configured 12h window after the actual
// finish AND only if we
// haven't already shown it for this specific round (persisted in EEPROM
// so repeated reboots within the window don't replay it over and over).
// PATCH: new function. Resets per-season WDC state when a season rollover
// is detected (the newly-learned "last completed round" is numerically
// LESS than the one we knew about — e.g. round 1 of a new season arriving
// after round 24 of the old one). Without this, once a season's WDC is
// confirmed, wdcConfirmed would stay true forever (nothing else resets it),
// silently blocking isFinalRound/pendingWDC/checkWDCViaJolpica() for every
// subsequent season — the same root bug as the boot-time one, just
// recurring annually instead of on every reboot.
void checkSeasonRollover(int newCompletedRound) {

  if (newCompletedRound < lastKnownFinishedRound) {

    // New season → clear current-season WDC state
    wdcConfirmed = false;
    isFinalRound = false;
    pendingWDC = false;

    // Clear pending Jolpica confirmation
    pendingJolpicaWDC = 0;
    pendingJolpicaWDCPolls = 0;

    // Clear old season-end screen state
    seasonScreenActive = false;
    seasonAnimationPlayedThisBoot = false;

    // DO NOT clear EEPROM_WDC_CHAMP.
    // It is still the defending champion.
    EEPROM.write(EEPROM_WCC_CONFIRMED_FLAG, 0);
    uint16_t noSeason = 0;
    EEPROM.put(EEPROM_JOLPICA_SEASON, noSeason);
    EEPROM.commit();

    Serial.println("Season rollover detected — WDC state reset for new season");
  }
}

bool raceFinishAnimEligible(int round) {
  (void)round;  // Kept for compatibility; eligibility is not round-gated.

  time_t stored;
  EEPROM.get(EEPROM_LAST_RACE_TIME, stored);

  time_t now = time(nullptr);

  if (stored < 1700000000 || stored > now)
    return false;

  if (difftime(now, stored) >= ANIM_REPLAY_WINDOW_SEC)
    return false;

  return !raceAnimationPlayedThisBoot;
}

// Confirm the Constructors' Champion only from two matching Jolpica
// constructor-standings polls after the final-round result is confirmed.
void finalizeWDCConfirmation(int cid, const char* driverName) {
  // Never open another HTTPS connection from a standings callback.  That
  // was the Soft-WDT reset in the supplied log: confirmation was followed by
  // a second TLS handshake before loop() could run again.
  wdcTeamID = cid; wdcConfirmed = true; pendingWDC = false;
  EEPROM.write(EEPROM_WDC_CHAMP, cid);
  EEPROM.write(EEPROM_WCC_CONFIRMED_FLAG, EEPROM_WCC_CONFIRMED_MAGIC);
  if (driverName && driverName[0]) {
    strncpy(defendingWDCDriver, driverName, EEPROM_WDC_DRIVER_NAME_LEN);
    defendingWDCDriver[EEPROM_WDC_DRIVER_NAME_LEN] = '\0';
    for (uint8_t i = 0; i < EEPROM_WDC_DRIVER_NAME_LEN; ++i)
      EEPROM.write(EEPROM_WDC_DRIVER_NAME + i, defendingWDCDriver[i]);
  }
  time_t nowT = time(nullptr);
  if (nowT > 1700000000) EEPROM.put(EEPROM_SEASON_TIME, nowT);
  EEPROM.commit();
  Serial.printf("WCC confirmed: %s\n", teamNames[cid]);
  wdcValidationDoneThisBoot = true;
  // The driver name must be refreshed with the same final-season authority;
  // an old non-empty EEPROM name is not proof that it belongs to this WCC.
  wdcDriverFetchPending = true;
  wdcDriverFetchNotBefore = millis() + 5000;
  if (!bootWaitingForJolpica && currentMode == MODE_DISPLAY &&
      !seasonAnimationPlayedThisBoot)
    triggerSeasonEndCelebration(cid);
  if (bootWaitingForJolpica && !wdcDriverFetchPending)
    presentLoadedMode();
}

// This endpoint is queried only once a Constructors' Champion is already
// confirmed. It is intentionally separate: constructorStandings responses do
// not contain DriverStandings.
String fetchWDCDriverName() {
  WiFiClientSecure client;
  prepareJolpicaClient(client);
  HTTPClient https;
  https.begin(client, "https://api.jolpi.ca/ergast/f1/current/driverStandings/1.json?limit=1");
  // This is optional display data.  A short deadline is preferable to a
  // stalled controller if the standings endpoint is slow.
  https.setTimeout(2500);
  https.setUserAgent("F1LiveController/1.0");
  https.setReuse(false);
  https.addHeader("Accept-Encoding", "identity");
  int code = https.GET();
  if (code != 200) {
    Serial.printf("WDC driver check HTTP %d\n", code);
    finishJolpicaRequest(https, client);
    return "";
  }
  String payload = https.getString();
  finishJolpicaRequest(https, client);
  JsonDocument filter;
  filter["MRData"]["StandingsTable"]["StandingsLists"][0]
        ["DriverStandings"][0]["Driver"]["givenName"] = true;
  filter["MRData"]["StandingsTable"]["StandingsLists"][0]
        ["DriverStandings"][0]["Driver"]["familyName"] = true;
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, payload, DeserializationOption::Filter(filter));
  if (err) {
    Serial.printf("WDC driver check parse err: %s\n", err.c_str());
    return "";
  }
  const char* given = doc["MRData"]["StandingsTable"]["StandingsLists"][0]
                         ["DriverStandings"][0]["Driver"]["givenName"];
  const char* family = doc["MRData"]["StandingsTable"]["StandingsLists"][0]
                          ["DriverStandings"][0]["Driver"]["familyName"];
  if (!given || !family) return "";
  return String(given) + " " + family;
}

// Run optional off-season lookups as independent, deferred jobs.  In
// particular, this must never be called from WCC confirmation itself: that
// path must finish, persist and return to loop() promptly.
void serviceDeferredJolpicaDetails() {
  if (jolpicaBusy || WiFi.status() != WL_CONNECTED) return;

  // The driver's name is part of the confirmed champion card, so it has
  // priority over optional podium/calendar work and is not held behind their
  // 30-second TLS spacing timer.
  if (wdcDriverFetchPending) {
    if ((long)(millis() - wdcDriverFetchNotBefore) < 0) return;
    wdcDriverFetchPending = false;
    jolpicaBusy = true;
    String name = fetchWDCDriverName();
    jolpicaBusy = false;
    if (!name.length()) {
      // A failed optional fetch never retries tightly or blocks normal use.
      wdcDriverFetchPending = true;
      wdcDriverFetchNotBefore = millis() + offSeasonDetailsInterval;
      return;
    }
    strncpy(defendingWDCDriver, name.c_str(), EEPROM_WDC_DRIVER_NAME_LEN);
    defendingWDCDriver[EEPROM_WDC_DRIVER_NAME_LEN] = '\0';
    for (uint8_t i = 0; i < EEPROM_WDC_DRIVER_NAME_LEN; ++i)
      EEPROM.write(EEPROM_WDC_DRIVER_NAME + i, defendingWDCDriver[i]);
    EEPROM.commit();
    Serial.printf("WDC driver confirmed: %s\n", defendingWDCDriver);
    if (seasonScreenActive) drawSeasonEndScreen(wdcTeamID);
    else if (currentMode == MODE_DISPLAY) updateTeamDisplay(wdcTeamID, false);
    if (bootWaitingForJolpica && wdcValidationDoneThisBoot)
      presentLoadedMode();
    return;
  }

  if ((long)(millis() - offSeasonDetailsNotBefore) < 0) return;

  if (offSeasonPodiumPending) {
    offSeasonPodiumPending = false;
    jolpicaBusy = true;
    fetchFinalPodiumFromJolpica();
    jolpicaBusy = false;
    // Keep separate TLS sessions well apart on the ESP8266.
    offSeasonDetailsNotBefore = millis() + 30000;
    return;
  }

  if (offSeasonSchedulePending) {
    offSeasonSchedulePending = false;
    jolpicaBusy = true;
    fetchNextSeasonFirstRace();
    jolpicaBusy = false;
  }

  if (bootWaitingForJolpica && !offSeasonPodiumPending &&
      !offSeasonSchedulePending &&
      (!isFinalRound || wdcValidationDoneThisBoot)) {
    Serial.println("Jolpica boot details complete; presenting selected mode.");
    presentLoadedMode();
  }
}

void checkWDCViaJolpica() {
  if (jolpicaBusy) return;
  // Final standings can appear long after the short race-finish display
  // window. The confirmed-season gate is intentionally persistent.
  if (!isFinalRound || (wdcConfirmed && wdcValidationDoneThisBoot)) return;

  jolpicaBusy = true;

  WiFiClientSecure client;
  prepareJolpicaClient(client);
  HTTPClient https;

  https.begin(
    client,
    "https://api.jolpi.ca/ergast/f1/current/constructorStandings/1.json?limit=1"
  );

  https.setTimeout(5000);
  https.setUserAgent("F1LiveController/1.0");
  https.setReuse(false);
  https.addHeader("Accept-Encoding", "identity");

  int code = https.GET();

  if (code != 200) {
    Serial.printf("WCC check: HTTP %d\n", code);
    finishJolpicaRequest(https, client);
    jolpicaBusy = false;
    return;
  }

  JsonDocument filter;
  filter["MRData"]["StandingsTable"]["StandingsLists"][0]
        ["ConstructorStandings"][0]["Constructor"]["name"] = true;
  filter["MRData"]["StandingsTable"]["StandingsLists"][0]
        ["DriverStandings"][0]["Driver"]["givenName"] = true;
  filter["MRData"]["StandingsTable"]["StandingsLists"][0]
        ["DriverStandings"][0]["Driver"]["familyName"] = true;

  // Use a completed body rather than parsing directly from the TLS stream.
  // The result resolver exposed an ESP8266 stream truncation/InvalidInput
  // failure; championship confirmation must not inherit that race-day risk.
  String payload = https.getString();
  JsonDocument doc;
  DeserializationError err = deserializeJson(
    doc,
    payload,
    DeserializationOption::Filter(filter)
  );

  finishJolpicaRequest(https, client);

  if (err) {
    Serial.printf("WCC check: parse err: %s (body=%u bytes)\n",
                  err.c_str(), payload.length());
    jolpicaBusy = false;
    return;
  }

  const char* con =
    doc["MRData"]["StandingsTable"]["StandingsLists"][0]
       ["ConstructorStandings"][0]["Constructor"]["name"];

  if (!con) {
    Serial.println("WCC check: constructor missing");
    jolpicaBusy = false;
    return;
  }

  int cid = getTeamID(String(con));

  if (cid < 1 || cid > 11) {
    Serial.println("WCC check: unknown constructor");
    jolpicaBusy = false;
    return;
  }

  Serial.printf(
    "WCC check: constructor standings candidate = %s\n",
    teamNames[cid]
  );

  if (pendingJolpicaWDC != cid) {
    pendingJolpicaWDC = cid;
    pendingJolpicaWDCPolls = 1;

    Serial.printf(
      "WCC check: candidate recorded (%s), waiting for confirmation poll\n",
      teamNames[cid]
    );

    jolpicaBusy = false;
    return;
  }

  pendingJolpicaWDCPolls++;

  Serial.printf(
    "WCC check: %s seen %d consecutive polls\n",
    teamNames[cid],
    pendingJolpicaWDCPolls
  );

  if (pendingJolpicaWDCPolls >= 2) {
    Serial.printf(
      "Jolpica confirms Constructors' Champion: %s\n",
      teamNames[cid]
    );

    finalizeWDCConfirmation(cid);

    pendingJolpicaWDC = 0;
    pendingJolpicaWDCPolls = 0;
  }

  jolpicaBusy = false;
}

// ============================================================

void setup() {
  Serial.begin(115200);
  delay(200);
  nanoSerial.begin(9600);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  EEPROM.begin(96);

  tft.initR(INITR_BLACKTAB);
  tft.setRotation(1);
  drawBootScreen();

  connectWiFi();

  // Register the direct F1 SignalR client once. It reconnects from loop()
  // if F1 or Wi-Fi is temporarily unavailable.
  f1WebSocket.onMessage(f1OnMessage);
  f1WebSocket.onEvent(f1OnEvent);
  f1CallbacksRegistered = true;
  drawStatusLine("WiFi OK", C_GREEN);

  // PATCH: kept in true UTC now — no gmtOffset. The ESP8266 core's time()
  // would otherwise return "local" time once configTime() is given a
  // non-zero offset, which silently broke every countdown/phase comparison
  // against raceStartEpoch (also true UTC). IST_OFFSET_SEC is now applied
  // only at display time (updateClock(), drawSeasonEndScreen()).
  configTime(0, 0, "time.cloudflare.com", "time.google.com", "pool.ntp.org");
  drawStatusLine("Syncing time...", C_YELLOW);
  time_t now = time(nullptr);
  unsigned long tStart = millis();
  while (now < 100000 && millis() - tStart < 20000) { delay(500); now = time(nullptr); }
  if (now > 100000) {
    drawStatusLine("Time synced", C_GREEN);
    Serial.printf("NTP OK: %ld\n", (long)now);
  } else {
    drawStatusLine("Time sync failed", C_RED);
    Serial.println("NTP blocked — clock unavailable, continuing boot");
  }
  delay(200);

  if (EEPROM.read(EEPROM_INIT_FLAG) != EEPROM_MAGIC) {
    Serial.println("First boot — EEPROM init");
    EEPROM.write(EEPROM_LAST_RACE,  TEAM_MERCEDES);
    EEPROM.write(EEPROM_WDC_CHAMP,  TEAM_MCLAREN);
    EEPROM.write(EEPROM_SAVED_MODE, MODE_LIVE);
    time_t zero = 0;
    EEPROM.put(EEPROM_LAST_RACE_TIME, zero);
    EEPROM.put(EEPROM_SEASON_TIME,    zero);
    EEPROM.write(EEPROM_INIT_FLAG,    EEPROM_MAGIC);
    EEPROM.write(EEPROM_FINISH_ANIM_ROUND, 255); // legacy slot retained; no longer used for animation gating
    EEPROM.write(EEPROM_TOTAL_ROUNDS, 24);        // PATCH: sane default season length
    EEPROM.write(EEPROM_LAST_RACE_ROUND, 0);   // no completed race known yet
    EEPROM.write(EEPROM_RACE_STARTED_ROUND, 0); // no race-start event known yet
    EEPROM.write(EEPROM_RACE_ENDED_ROUND, 0);   // no live F1 end hint known yet
    EEPROM.put(EEPROM_RACE_ENDED_TIME, zero);
    EEPROM.write(EEPROM_WCC_CONFIRMED_FLAG, 0);
    for (uint8_t i = 0; i < EEPROM_WDC_DRIVER_NAME_LEN; ++i)
      EEPROM.write(EEPROM_WDC_DRIVER_NAME + i, 0);
    bool initSaved = EEPROM.commit();
    Serial.printf("EEPROM init commit: %s (magic now 0x%02X)\n",
                  initSaved ? "OK" : "FAILED", EEPROM.read(EEPROM_INIT_FLAG));
  }

  // One-time migration from the old, unsafe championship value. Earlier
  // builds could store a race winner or the leading driver's constructor in
  // this slot. McLaren is the known defending Constructors' Champion for the
  // installed season; after this migration the slot changes only after the
  // final-round result and confirmed Jolpica constructor standings.
  if (EEPROM.read(EEPROM_CHAMPION_SCHEMA) != CHAMPION_SCHEMA_VERSION) {
    EEPROM.write(EEPROM_WDC_CHAMP, TEAM_MCLAREN);
    EEPROM.write(EEPROM_CHAMPION_SCHEMA, CHAMPION_SCHEMA_VERSION);
    EEPROM.commit();
    Serial.println("WCC migration: defending Constructors' Champion = McLAREN");
  }

  int savedMode = EEPROM.read(EEPROM_SAVED_MODE);
  if (savedMode < 0 || savedMode >= MODE_COUNT) savedMode = MODE_LIVE;
  currentMode = savedMode;
  int savedWDC = EEPROM.read(EEPROM_WDC_CHAMP);
  for (uint8_t i = 0; i < EEPROM_WDC_DRIVER_NAME_LEN; ++i)
    defendingWDCDriver[i] = EEPROM.read(EEPROM_WDC_DRIVER_NAME + i);
  defendingWDCDriver[EEPROM_WDC_DRIVER_NAME_LEN] = '\0';
  bool savedWCCConfirmed =
    EEPROM.read(EEPROM_WCC_CONFIRMED_FLAG) == EEPROM_WCC_CONFIRMED_MAGIC;
  if (savedWCCConfirmed && savedWDC >= 1 && savedWDC <= 11) {
    wdcConfirmed = true;
    wdcTeamID = savedWDC;
  }

  // FIX 1: seed colour from EEPROM before ANY Jolpica call
  {
    int savedTeam = EEPROM.read(EEPROM_LAST_RACE);
    if (savedTeam >= 1 && savedTeam <= 11) {
      lastRaceTeamID = savedTeam;
      currentTeamID  = savedTeam;
    }
    for (int i = 0; i < 20; i++) lastGPName[i] = EEPROM.read(EEPROM_LAST_GP_NAME + i);
    lastGPName[20] = '\0';
    char* storedTlas[] = { liveP1Tla, liveP2Tla, liveP3Tla };
    for (uint8_t i = 0; i < 3; ++i) {
      bool valid = true;
      for (uint8_t j = 0; j < 3; ++j) {
        uint8_t b = EEPROM.read(EEPROM_LAST_PODIUM_TLA + (i * 4) + j);
        if (b < 'A' || b > 'Z') valid = false;
        storedTlas[i][j] = (char)b;
      }
      storedTlas[i][3] = '\0';
      if (!valid) strcpy(storedTlas[i], "---");
    }
    // PATCH: seed totalRounds too, so a fetch failure right after a power
    // cycle doesn't fall back to the hardcoded default of 24.
    int savedTotalRounds = EEPROM.read(EEPROM_TOTAL_ROUNDS);
    if (savedTotalRounds >= 10 && savedTotalRounds <= 40) totalRounds = savedTotalRounds;
    Serial.printf("EEPROM seed: %s | %s\n", teamNames[lastRaceTeamID], lastGPName);
    int savedCompletedRound = EEPROM.read(EEPROM_LAST_RACE_ROUND);
    if (savedCompletedRound >= 1 && savedCompletedRound <= 40) {
      lastKnownFinishedRound = savedCompletedRound;
      Serial.printf("EEPROM seed: last completed round = %d\n",
                    lastKnownFinishedRound);
    } else {
      lastKnownFinishedRound = -1;
    }
  }

  // PATH A: season end within 12h
  if (savedWDC >= 1 && savedWDC <= 11 && seasonFinishedRecently()) {
    wdcTeamID = savedWDC; wdcConfirmed = true;
    lastRaceTeamID = savedWDC; currentTeamID = savedWDC;
    nanoReady = true;
    fetchSeasonTotal();
    // PATCH: this had the same currentRound-clobbering bug as PATH B/C —
    // except worse here, since currentRound is never seeded before this
    // point in PATH A at all (still at its -1 default), so
    // lastKnownFinishedRound would get set to garbage, silently breaking
    // checkSeasonRollover()'s comparison for the *next* season. PATH A
    // only ever runs when the season has just ended, so the completed
    // round is definitionally the final one — no need to derive it from
    // whatever fetchNextRaceFromJolpica() happens to leave in currentRound.
    lastKnownFinishedRound = totalRounds;
    isFinalRound = true;
    fetchNextRaceFromJolpica();
    // The season celebration belongs exclusively to Display Mode. A reboot
    // in LIVE or a team mode must not hijack that mode.
    if (currentMode == MODE_DISPLAY) {
      drawSeasonEndScreen(savedWDC);
      seasonScreenActive = true;
      sendToNano(savedWDC); sendToNano(CMD_CHECKERED);
      triggerSeasonEndCelebration(savedWDC);
    } else {
      drawMainScreen();
      applyMode(currentMode);
    }
    // Season-end state never opens the live-race WSS.
    return;
  }

  // PATH B: race finish within 12h
  if (raceFinishedRecently()) {
    delay(1500);
    fetchLastRaceFromJolpica(true);
    // PATCH: capture the completed round BEFORE fetchNextRaceFromJolpica()
    // runs — that call overwrites currentRound with (next race's round - 1),
    // which is wrong once the season rolls over (next race becomes next
    // season's round 1, silently zeroing out our "is this the final round"
    // check below). This was a latent bug independent of everything else.
    fetchSeasonTotal();
    int lastCompletedRound = currentRound;
    // A failed Jolpica request leaves currentRound at its sentinel value (-1).
    // Never interpret that as a round decrease or season rollover.
    if (lastCompletedRound >= 1) {
      // Reset per-season WDC state only when a real completed-round value
      // was successfully obtained.
      checkSeasonRollover(lastCompletedRound);
      lastKnownFinishedRound = lastCompletedRound;
    } else {
      Serial.println("Boot: Jolpica result unavailable — preserving stored season state.");
    }
    fetchNextRaceFromJolpica();
    currentTeamID = lastRaceTeamID;
    raceFinished  = true;
    nanoReady     = true;
    // PATCH: this boot path sets raceFinished directly (not via
    // handleRaceFinished()), so the loop()-level cleanup/retry logic — which
    // now keys off raceFinishedAtEpoch instead of getRacePhase() — needs it
    // seeded here too. Use the actual stored finish time (not "now"), since
    // we may be booting hours after the race actually ended.
    EEPROM.get(EEPROM_LAST_RACE_TIME, raceFinishedAtEpoch);
    // raceStartEpoch starts at 0 every boot, so ">0" here reliably means
    // the fetch just above actually succeeded.
    nextRaceRefetched = (raceStartEpoch > 0);
    // PATCH: previously this set wdcConfirmed=true here just because a past
    // champion was known in EEPROM — but PATH B fires for ANY recent race
    // finish, not just the finale. That made wdcConfirmed true on ~every
    // boot for the rest of the device's life (nothing ever set it back to
    // false), which permanently blocked isFinalRound/pendingWDC from being
    // set, blocked the Pi's own "confirmed" push, and made
    // checkWDCViaJolpica() dead code. wdcTeamID still gets seeded for
    // display purposes; applyMode() already has its own EEPROM fallback for
    // the defending-champion color regardless of wdcConfirmed's value.
    if (savedWDC >= 1 && savedWDC <= 11) wdcTeamID = savedWDC;
    if (lastCompletedRound >= totalRounds) {
      isFinalRound = true;
      // Do not present a possibly stale persisted champion before this boot
      // validates the final constructor standings.
      wdcConfirmed = false;
      pendingWDC = true;
      bootWaitingForJolpica = true;
      // Revalidate persisted championship state once per boot. Older builds
      // could mark the seeded defending team as already confirmed.
      wdcValidationDoneThisBoot = false;
      lastJolpicaPoll = millis() - jolpicaPollInterval;
      lastWccConfirmationPoll = millis() - wccConfirmationPollInterval;
    }

    // Replay only as part of this boot, only within twelve hours, and only
    // when the saved mode was LIVE. A later manual mode toggle never replays
    // an old race finish.
    bootFinishAnimEligible = raceFinishAnimEligible(lastCompletedRound);
    if (bootFinishAnimEligible && currentMode == MODE_LIVE) {
      triggerRaceFinishAnimation(lastRaceTeamID);
      raceAnimationPlayedThisBoot = true;
    } else {
      drawMainScreen();
      updateTeamDisplay(lastRaceTeamID, true);
      updateStatus(pendingWDC ? "WCC PENDING" : "FINISHED",
                   pendingWDC ? C_YELLOW      : C_GREEN);
      updateInfoLine();
    }
    bootFinishAnimEligible = false;
    // applyMode() is the single authoritative LED/TFT state application.
    // Do not pre-send lastRaceTeamID here, or DISPLAY/team modes can inherit
    // a stale LIVE colour for a moment.
    applyMode(currentMode);
    // Recent-finish state never opens the live-race WSS.
    return;
  }

  // PATH C: normal boot
  // 1.5s delay — first HTTPS call after boot needs extra heap settling time
  delay(1500);
  fetchLastRaceFromJolpica(false);
  currentTeamID = lastRaceTeamID;
  fetchSeasonTotal();
  // PATCH: capture before fetchNextRaceFromJolpica() can clobber it (same
  // bug as PATH B — see comment there).
  int lastCompletedRound = currentRound;
  if (lastCompletedRound >= 1) {
    checkSeasonRollover(lastCompletedRound);
    lastKnownFinishedRound = lastCompletedRound;
  } else {
    Serial.println("Boot: Jolpica result unavailable — preserving stored season state.");
  }
  fetchNextRaceFromJolpica();

  // PATCH (fix 6 — the actual root cause of the "NO RACE TODAY" bug):
  // PERSISTENT "RACE COMPLETE, WAITING FOR NEXT RACE" RECONSTRUCTION.
  //
  // Neither of the two recovery blocks above fires in the ordinary case
  // where: (a) EEPROM already agrees with Jolpica on the last completed
  // round (so fetchLastRaceFromJolpica()'s persistedRound < completedRound
  // guard is false), and (b) the next race hasn't started yet (so
  // currentRaceRound/currentRaceStartEpoch are still at their -1/0
  // defaults, and the block just above never runs). That is exactly the
  // normal state of the world for most of the time between two race
  // weekends — and previously the firmware had literally no state for it,
  // so getRacePhase() fell through to 0 and the TFT printed "NO RACE
  // TODAY" for a race that Jolpica had already confirmed finished.
  //
  // The TFT's transient RACE COMPLETE presentation is deliberately limited
  // to the same 12-hour post-race window as the persisted finish timestamp.
  // After 12h, the completed-race state remains in EEPROM for winner/history
  // bookkeeping, but PATH C must not resurrect the TFT's RACE COMPLETE screen.
  //
  // Guarded to only apply when we're not already inside a live/next-race
  // window, and only when Jolpica gave us an
  // actual completed-round number this boot (>= 1); a genuine Jolpica
  // outage on a fresh boot still falls through to the old "NO RACE TODAY"
  // default further below rather than guessing.
  if (!raceFinished &&
      raceFinishedRecently() &&
      !(currentRaceRound > lastKnownFinishedRound && currentRaceStartEpoch > 0) &&
      lastKnownFinishedRound >= 1 &&
      lastRaceTeamID >= 1 && lastRaceTeamID <= 11) {

    Serial.printf(
      "BOOT: round %d already finished, next race not yet live — "
      "restoring RACE COMPLETE state (winner=%s)\n",
      lastKnownFinishedRound, teamNames[lastRaceTeamID]);

    raceFinished = true;
    raceIsLive = false;
    raceSunday = false;
    f1RaceActive = false;
    currentTeamID = lastRaceTeamID;
    // Deliberately NOT setting raceFinishedAtEpoch here: that timestamp
    // drives the 12h loop()-level auto-clear and the checkered-flag replay
    // eligibility window, neither of which should fire for a race that
    // finished long enough ago to have fallen out of PATH B. Leaving it at
    // its default (0) keeps this state stable until a genuinely new race
    // is confirmed as the next current round by Jolpica.
  }

  // Establish race state from the schedule immediately on boot.
  // fetchNextRaceFromJolpica()
  // preserves the immediate next round even when its start time has passed,
  // which means that round is the current live race until Jolpica publishes
  // its result.
  int phase = getRacePhase();

  if (raceFinished) {
    raceIsLive = false;
    raceSunday = true;
    Serial.printf("BOOT: race completed = %s; next GP = %s\n",
                  lastGPName, raceName);
  } else if (currentRaceStartEpoch > 0 &&
      currentRaceRound > lastKnownFinishedRound &&
      time(nullptr) >= currentRaceStartEpoch) {
    // The schedule says this round has started, but lights-out is authoritative
    // from SessionStatus=Started. A persisted Started round allows a reboot
    // during the race to resume live TopThree/pulse without SessionStatus.
    raceSunday = true;
    int startedRound = EEPROM.read(EEPROM_RACE_STARTED_ROUND);
    int endedRound = EEPROM.read(EEPROM_RACE_ENDED_ROUND);
    if (endedRound == currentRaceRound) {
      f1RaceEndPending = true;
      f1FinishCheckRequested = true;
      raceIsLive = false;
      f1RaceActive = false;
      lightsOutTriggered = true;
      Serial.printf("BOOT: F1 reported %s ended; awaiting Jolpica result\n", currentRaceName);
    } else if (startedRound == currentRaceRound) {
      raceIsLive = true;
      f1RaceActive = true;
      lightsOutTriggered = true;
      Serial.printf("BOOT: current race resumed LIVE = %s; next GP = %s\n",
                    currentRaceName, raceName);
    } else {
      raceIsLive = false;
      f1RaceActive = false;
      lightsOutTriggered = false;
      Serial.printf("BOOT: current race is scheduled/live by time = %s; waiting for SessionStatus=Started\n",
                    currentRaceName);
    }
  } else if (phase == 1) {
    raceSunday = true;
    raceIsLive = false;
  } else {
    raceSunday = false;
    raceIsLive = false;
  }
  // PATCH: no longer sets wdcConfirmed=true here — see the matching comment
  // in PATH B for why that was wrong (this fires on every normal boot, not
  // just at the actual finale, and nothing ever reset it back to false).
  if (savedWDC >= 1 && savedWDC <= 11) wdcTeamID = savedWDC;
  // PATCH: previously missing entirely from this path — a full power-off
  // through an entire race weekend (not just a Pi outage) lands here, not
  // PATH B, so isFinalRound/pendingWDC were silently never evaluated and
  // the WDC-pending flow could be skipped even though the season had
  // actually just ended.
  if (lastCompletedRound >= totalRounds) {
    isFinalRound = true;
    wdcConfirmed = false;
    pendingWDC = true;
    bootWaitingForJolpica = true;
    wdcValidationDoneThisBoot = false;
    lastJolpicaPoll = millis() - jolpicaPollInterval;
    lastWccConfirmationPoll = millis() - wccConfirmationPollInterval;
  }
  // PATCH (fix 6): mirrors PATH B's bookkeeping so loop()'s "next race
  // already fetched" retry logic doesn't spend the rest of the device's
  // uptime re-fetching a next race we already have (raceStartEpoch was
  // already populated by fetchNextRaceFromJolpica() above).
  if (raceFinished) nextRaceRefetched = (raceStartEpoch > 0);
  nanoReady = true;
  if (bootWaitingForJolpica) {
    drawStatusLine("Loading race details...", C_YELLOW);
  } else {
    presentLoadedMode();
  }

  // Prepare the next race's current-race identity before the initial WSS gate.
  // This is required when booting inside the T-6h window: the first WSS
  // connection must know which race it is preparing for so it can subscribe
  // to SessionStatus before the scheduled start.
  prepareScheduledRaceForWSS();

  // Start direct F1 SignalR only inside the T-6h / current-race lifecycle gate.
  if (shouldConnectIntegratedF1()) {
    lastF1Attempt = millis();
    startIntegratedF1();
  } else {
    Serial.printf("F1: WSS deferred; no live race. heap=%u\n", ESP.getFreeHeap());
  }
}

void updateInfoLine() {
  tft.fillRect(0, 100, 160, 12, C_PANEL);
  tft.setTextColor(C_GREY); tft.setTextSize(1);
  tft.setCursor(4, 103);
  if (seasonScreenActive) tft.print("SEASON COMPLETE!");
  else if (raceFinished)  tft.print("RACE COMPLETE");
  else if (raceCancelled) tft.print("RACE CANCELLED");
  else if (f1RaceEndPending) {
    char endedLabel[48];
    snprintf(endedLabel, sizeof(endedLabel), "%s GP ENDED",
             currentRaceName[0] ? currentRaceName : "RACE");
    tft.print(endedLabel);
  }
  else if (raceIsLive && !raceFinished) {
    const char* gp = currentRaceName[0] ? currentRaceName : raceName;
    char label[48];
    snprintf(label, sizeof(label), "%s GP IN PROGRESS", gp[0] ? gp : "CURRENT");
    tft.print(label);
  }
  else if (raceIsGettingReady()) tft.print("GETTING READY...");
  else if (raceSunday)
    tft.print("RACE TODAY");
  else                    tft.print("NO RACE TODAY");
}

#if 0  // Retired HTTP server: no Pi endpoint or browser log mirror.
void sendHttpResponse(WiFiClient &client, int code, const String &body, const char* contentType) {
  client.printf("HTTP/1.1 %d %s\r\n", code, code == 200 ? "OK" : "Bad Request");
  client.print("Content-Type: "); client.print(contentType); client.print("\r\n");
  client.println("Connection: close");
  client.println();
  client.print(body);
  client.flush();
}

#if 0  // Retired synthetic hardware-test harness; excluded from production.
void testSaveState() {
  if (testSnapshotValid) return;

  // Capture production EEPROM exactly once before any test can alter it.
  // This makes /test/reset genuinely reversible even if an older test path
  // accidentally reached handleRaceFinished().
  if (!testEEPROMSnapshotValid) {
    testSavedLastRaceEEPROM = EEPROM.read(EEPROM_LAST_RACE);
    testSavedLastRaceRoundEEPROM = EEPROM.read(EEPROM_LAST_RACE_ROUND);
    EEPROM.get(EEPROM_LAST_RACE_TIME, testSavedLastRaceTimeEEPROM);
    testEEPROMSnapshotValid = true;
  }

  testSnapshotValid = true;
  testModeActive = true;
  testRaceIsLive = raceIsLive;
  testRaceFinished = raceFinished;
  testRaceSunday = raceSunday;
  testRaceCancelled = raceCancelled;
  testLightsOutTriggered = lightsOutTriggered;
  testCurrentTeamID = currentTeamID;
  testLastRaceTeamID = lastRaceTeamID;
  strncpy(testCurrentRaceName, currentRaceName, sizeof(testCurrentRaceName)-1);
  testCurrentRaceName[sizeof(testCurrentRaceName)-1] = '\0';
  testCurrentRaceStartEpoch = currentRaceStartEpoch;
  testRaceStartEpoch = raceStartEpoch;
  strncpy(testRaceName, raceName, sizeof(testRaceName)-1);
  testRaceName[sizeof(testRaceName)-1] = '\0';
  testCurrentRound = currentRound;
  testScheduledRound = scheduledRound;
  testSeasonScreenActive = seasonScreenActive;
}

void testRestoreState() {
  if (!testSnapshotValid) return;
  raceIsLive = testRaceIsLive;
  raceFinished = testRaceFinished;
  raceSunday = testRaceSunday;
  raceCancelled = testRaceCancelled;
  lightsOutTriggered = testLightsOutTriggered;
  currentTeamID = testCurrentTeamID;
  lastRaceTeamID = testLastRaceTeamID;
  strncpy(currentRaceName, testCurrentRaceName, sizeof(currentRaceName)-1);
  currentRaceName[sizeof(currentRaceName)-1] = '\0';
  currentRaceStartEpoch = testCurrentRaceStartEpoch;
  raceStartEpoch = testRaceStartEpoch;
  strncpy(raceName, testRaceName, sizeof(raceName)-1);
  raceName[sizeof(raceName)-1] = '\0';
  currentRound = testCurrentRound;
  scheduledRound = testScheduledRound;
  seasonScreenActive = testSeasonScreenActive;
  testSnapshotValid = false;
  testModeActive = false;
  testRaceIsLive = false;
  testRaceFinished = false;
  testRaceSunday = false;
  testRaceCancelled = false;
  drawMainScreen();
  applyMode(currentMode);
}

void testEnterLive(int teamID) {
  if (teamID < 1 || teamID > 11) teamID = TEAM_MCLAREN;
  testSaveState();
  raceFinished = false;
  raceCancelled = false;
  f1FinishReported = false;
  f1FinishCheckRequested = false;
  raceSunday = true;
  raceIsLive = true;
  f1RaceActive = true;
  lightsOutTriggered = true; // simulated live/reboot state: no lights-out replay
  currentTeamID = teamID;
  lastRaceTeamID = teamID;
  strncpy(currentRaceName, "TEST", sizeof(currentRaceName)-1);
  currentRaceName[sizeof(currentRaceName)-1] = '\0';
  currentRaceStartEpoch = time(nullptr);
  raceStartEpoch = time(nullptr) + 86400;
  currentRound = 99;
  scheduledRound = 100;
  testRaceIsLive = true;
  testRaceFinished = false;
  testRaceSunday = true;
  testLightsOutTriggered = true;
  if (currentMode == MODE_LIVE) {
    updateTeamDisplay(teamID, true);
    updateInfoLine();
    updateStatus("TEST LIVE", C_GREEN);
    sendToNano(teamID);
    lastSentTeam = teamID;
    sendToNano(CMD_PULSE);
  }
  Serial.printf("TEST: LIVE mode active, team=%s\n", teamNames[teamID]);
}

void testLightsOut() {
  testSaveState();
  testModeActive = true;
  if (currentMode == MODE_LIVE) {
    sendToNano(CMD_LIGHTS_OUT);
    lightsOutTriggered = true;
    for (int i = 0; i < 5; i++) {
      tft.fillScreen(C_RED); delay(150);
      tft.fillScreen(C_BLACK); delay(150);
    }
    drawMainScreen();
    updateStatus("TEST LIVE", C_GREEN);
  }
  Serial.println("TEST: LIGHTS OUT sequence played");
}

void testFinishTransient(int teamID) {
  if (teamID < 1 || teamID > 11) teamID = currentTeamID;
  if (teamID < 1 || teamID > 11) teamID = TEAM_MCLAREN;
  testSaveState();
  raceIsLive = false;
  raceFinished = true;
  raceSunday = true;
  raceCancelled = false;
  currentTeamID = teamID;
  lastRaceTeamID = teamID;
  testRaceFinished = true;
  if (currentMode == MODE_LIVE) {
    // Explicitly leave pulse mode before the checkered animation.
    sendToNano(CMD_DISPLAY);
    lastSentTeam = -1;
    drawRaceFinishedScreen(teamID);
    sendToNano(CMD_CHECKERED);
    delay(9000);
    sendToNano(teamID);
    drawMainScreen();
    updateTeamDisplay(teamID, true);
    updateStatus("TEST COMPLETE", C_GREEN);
    updateInfoLine();
  }
  Serial.printf("TEST: transient RACE FINISHED, winner=%s (EEPROM untouched)\n", teamNames[teamID]);
}

void testWDCProjected(int teamID) {
  if (teamID < 1 || teamID > 11) teamID = TEAM_MCLAREN;
  testSaveState();
  pendingWDC = true;
  currentTeamID = teamID;
  if (currentMode == MODE_LIVE) {
    updateTeamDisplay(teamID, true);
    updateStatus("WDC PROJECTED", C_YELLOW);
    updateInfoLine();
  }
  Serial.printf("TEST: WDC PROJECTED -> %s (EEPROM untouched)\n", teamNames[teamID]);
}

void testWDCConfirmed(int teamID) {
  if (teamID < 1 || teamID > 11) teamID = TEAM_MCLAREN;
  testSaveState();
  wdcTeamID = teamID;
  wdcConfirmed = true;
  pendingWDC = false;
  triggerSeasonEndCelebration(teamID);
  Serial.printf("TEST: WDC CONFIRMED -> %s (EEPROM untouched)\n", teamNames[teamID]);
}

void restorePersistentTestState() {
  if (!persistentTestModeActive) return;

  // Persistent test state is deliberately isolated from production F1.
  // NEVER allow a test reboot to open the real SignalR connection.
  f1Connected = false;
  f1RaceActive = false;
  f1ConnectionToken = "";
  f1AwsCookie = "";

  if (persistentTestModeLive) {
    testModeActive = true;
    raceIsLive = true;
    f1RaceActive = true;
    raceFinished = false;
    raceSunday = true;
    raceCancelled = false;
    lightsOutTriggered = true;
    currentMode = MODE_LIVE;
    currentTeamID = persistentTestLeaderTeam;
    lastRaceTeamID = persistentTestLeaderTeam;

    Serial.printf("TEST RECOVERY: LIVE reconstructed, team=%s. Real WSS disabled.\n",
                  teamNames[persistentTestLeaderTeam]);
  } else if (persistentTestModeComplete) {
    testModeActive = true;
    raceIsLive = false;
    f1RaceActive = false;
    raceFinished = true;
    raceSunday = true;
    raceCancelled = false;
    lightsOutTriggered = true;
    currentMode = MODE_LIVE;
    currentTeamID = persistentTestLeaderTeam;
    lastRaceTeamID = persistentTestLeaderTeam;

    Serial.println("TEST RECOVERY: RACE COMPLETE reconstructed after reboot.");
    Serial.println("TEST RECOVERY: no pulse; no lights-out replay; real WSS disabled.");
  }
}

void testResetToProductionState() {
  // Stop any real WSS first. Test mode must never leave a live TLS socket behind.
  stopIntegratedF1();
  clearPersistentTestState();
  testSignalRSimulation = false;

  // Restore production EEPROM that existed before the test harness was used.
  // This is what prevents a synthetic finish from becoming a real boot-time
  // RACE COMPLETE after reboot.
  if (testEEPROMSnapshotValid) {
    EEPROM.write(EEPROM_LAST_RACE, testSavedLastRaceEEPROM);
    EEPROM.write(EEPROM_LAST_RACE_ROUND, testSavedLastRaceRoundEEPROM);
    EEPROM.put(EEPROM_LAST_RACE_TIME, testSavedLastRaceTimeEEPROM);
    EEPROM.commit();
    testEEPROMSnapshotValid = false;
    Serial.println("TEST: production finish EEPROM restored from pre-test snapshot.");
  }
  testSnapshotValid = false;
  testModeActive = false;
  testRaceIsLive = false;
  testRaceFinished = false;
  testRaceSunday = false;
  testRaceCancelled = false;
  testLightsOutTriggered = false;

  // Reconstruct the real production schedule. This makes /test/reset safe
  // even after a reboot, when the RAM snapshot no longer exists.
  raceFinished = false;
  raceIsLive = false;
  raceSunday = false;
  raceCancelled = false;
  lightsOutTriggered = false;
  f1RaceActive = false;
  seasonScreenActive = false;
  raceFinishedAtEpoch = 0;
  nextRaceRefetched = false;
  currentRaceStartEpoch = 0;
  currentRaceRound = -1;
  scheduledRound = -1;
  currentRaceName[0] = '\0';
  f1SessionType = "";
  f1CurrentLeader = "";
  sendToNano(CMD_DISPLAY);
  lastSentTeam = -1;
  scheduledRound = -1;

  if (WiFi.status() == WL_CONNECTED) {
    delay(200);
    fetchLastRaceFromJolpica(false);
    fetchSeasonTotal();
    fetchNextRaceFromJolpica();
  }

  currentTeamID = lastRaceTeamID;
  raceFinishedAtEpoch = 0;
  raceFinished = false;
  raceIsLive = false;
  f1RaceActive = false;
  nanoReady = true;
  sendToNano(CMD_DISPLAY);
  lastSentTeam = -1;
  drawMainScreen();
  applyMode(currentMode);
  updateCountdown();

  // Only the real production schedule may start F1 WSS.
  if (shouldConnectIntegratedF1()) {
    lastF1Attempt = millis();
    startIntegratedF1();
  } else {
    Serial.printf("TEST: reset -> safe production state; WSS OFF; next GP=%s; heap=%u\n",
                  raceName, ESP.getFreeHeap());
  }
}

#endif

void handleIncoming() {
  WiFiClient client = server.available();
  if (!client) client = browserServer.available();
  if (!client) return;
  unsigned long timeout = millis();
  while (client.available() == 0) {
    if (millis() - timeout > 200) { client.stop(); return; }
  }
  String req = "";
  while (client.available()) {
    String line = client.readStringUntil('\n');
    if (req == "") req = line;
    if (line == "\r" || line == "") break;
  }
  Serial.println("Push: " + req);

  // Browser-accessible copy of the normal Serial output.  It refreshes in
  // place and keeps the latest 4 KiB, so it is safe on the ESP8266 heap and
  // does not require an open WebSocket or a serial monitor.
  if (req.indexOf("GET /logs") == 0) {
    String raw = Serial.snapshot();
    String escaped;
    escaped.reserve(raw.length() + 128);
    for (size_t i = 0; i < raw.length(); ++i) {
      char c = raw[i];
      if      (c == '&') escaped += "&amp;";
      else if (c == '<') escaped += "&lt;";
      else if (c == '>') escaped += "&gt;";
      else               escaped += c;
    }
    String page =
      "<!doctype html><meta charset='utf-8'><meta http-equiv='refresh' content='2'>"
      "<title>F1 NodeMCU logs</title><style>body{background:#101010;color:#ddd;"
      "font:13px monospace;margin:16px}pre{white-space:pre-wrap}</style>"
      "<h3>F1 NodeMCU — live logs</h3><p>Refreshes every 2 seconds; latest 4 KiB.</p><pre>";
    page += escaped;
    page += "</pre>";
    sendHttpResponse(client, 200, page, "text/html; charset=utf-8");
    client.stop();
    return;
  }

  #if 0  // Retired local test HTTP endpoints.
  // ============================================================
  // LOCAL HARDWARE TEST ENDPOINTS
  // ============================================================
  // Examples:
  //   /test                  -> endpoint list
  //   /test/live?team=McLaren
  //   /test/pulse
  //   /test/lightsout
  //   /test/leader?team=Ferrari
  //   /test/finish?team=McLaren
  //   /test/finish?team=McLaren&persist=1  (real finish path)
  //   /test/wdc/projected?team=McLaren
  //   /test/wdc/confirmed?team=McLaren
  //   /test/reset
  if (req.indexOf("GET /test") == 0) {
    auto extractTest = [&](String key) -> String {
      int idx = req.indexOf("?" + key + "=");
      if (idx < 0) idx = req.indexOf("&" + key + "=");
      if (idx < 0) return "";
      int start = idx + key.length() + 2;
      int end = req.indexOf('&', start);
      if (end < 0) end = req.indexOf(' ', start);
      if (end < 0) end = req.length();
      String val = req.substring(start, end);
      val.replace("+", " "); val.trim();
      return val;
    };

    if (req.indexOf("/test/reset") >= 0) {
      testResetToProductionState();
      sendTestResponse(client, 200, "TEST RESET -> PRODUCTION SAFE STATE\n");
      client.stop(); return;
    }

    // One-time recovery for devices that were previously tested with an older
    // firmware which incorrectly wrote the synthetic finish timestamp into
    // production EEPROM. This is deliberately explicit; normal /test/reset
    // never erases real production history.
    if (req.indexOf("/test/clear_finish_history") >= 0) {
      stopIntegratedF1();
      EEPROM.put(EEPROM_LAST_RACE_TIME, (time_t)0);
      EEPROM.commit();
      raceFinished = false;
      raceIsLive = false;
      f1RaceActive = false;
      raceSunday = false;
      raceFinishedAtEpoch = 0;
      sendToNano(CMD_DISPLAY);
      lastSentTeam = -1;
      drawMainScreen();
      applyMode(currentMode);
      updateCountdown();
      Serial.println("TEST: production finish timestamp cleared (one-time legacy test cleanup).");
      sendTestResponse(client, 200, "LEGACY TEST FINISH TIMESTAMP CLEARED\n");
      client.stop(); return;
    }

    String teamS = extractTest("team");
    int teamID = teamS.length() ? getTeamID(teamS) : currentTeamID;
    if (teamID < 1 || teamID > 11) teamID = TEAM_MCLAREN;

    if (req.indexOf("/test/live") >= 0) {
      testEnterLive(teamID);
      sendTestResponse(client, 200, String("TEST LIVE: ") + teamNames[teamID] + "\n");
      client.stop(); return;
    }
    if (req.indexOf("/test/pulse") >= 0) {
      testSaveState();
      sendToNano(CMD_PULSE);
      sendTestResponse(client, 200, "TEST PULSE: 255 sent\n");
      client.stop(); return;
    }
    if (req.indexOf("/test/lightsout") >= 0) {
      testLightsOut();
      sendTestResponse(client, 200, "TEST LIGHTS OUT: 77 sent + TFT sequence\n");
      client.stop(); return;
    }
    // ------------------------------------------------------------
    // SIGNALR LIFECYCLE TESTS
    // These call the SAME production SessionInfo/SessionStatus handlers
    // used by the real WebSocket path; no real race is required.
    //
    // /test/session?status=Started&type=Race
    // /test/session?status=Finished
    // /test/session?status=Finalised
    // /test/session?status=Inactive
    // /test/session?status=Started&type=Qualifying
    // ------------------------------------------------------------
        if (req.indexOf("/test/test_reset") >= 0) {
      testResetToProductionState();

      raceIsLive = false;
      f1RaceActive = false;
      raceFinished = false;
      raceSunday = false;
      raceCancelled = false;
      lightsOutTriggered = false;
      currentMode = MODE_LIVE;

      sendTestResponse(client, 200, "TEST persistent state RESET\n");
      client.stop(); return;
    }

    if (req.indexOf("/test/test_status") >= 0) {
      uint8_t state = EEPROM.read(EEPROM_TEST_STATE);
      uint8_t leader = EEPROM.read(EEPROM_TEST_LEADER);

      String body = "state=" + String(state) +
                    " live=" + String(persistentTestModeLive ? 1 : 0) +
                    " complete=" + String(persistentTestModeComplete ? 1 : 0) +
                    " leader=" + String(leader) +
                    " raceIsLive=" + String(raceIsLive ? 1 : 0) +
                    " f1RaceActive=" + String(f1RaceActive ? 1 : 0) +
                    " raceFinished=" + String(raceFinished ? 1 : 0) + "\n";
      sendTestResponse(client, 200, body);
      client.stop(); return;
    }

if (req.indexOf("/test/session") >= 0) {
      String status = extractTest("status");
      String type   = extractTest("type");

      if (status == "") {
        sendTestResponse(client, 400,
          "Use /test/session?status=Started&type=Race or "
          "/test/session?status=Finished\n");
        client.stop(); return;
      }

      // Feed the SAME production SignalR parsers, but mark the call as a
      // synthetic test so a SessionStatus=Finished cannot invoke the real
      // Jolpica finish resolver or contaminate production EEPROM.
      testSignalRSimulation = true;

      if (type != "") {
        String info = "{\"SessionInfo\":{\"Type\":\"" + type + "\"}}";
        processF1SessionInfo(info);
      }

      String statusPayload =
        "{\"SessionStatus\":{\"Status\":\"" + status + "\"}}";
      processF1SessionStatus(statusPayload);

      testSignalRSimulation = false;

      // Persist ONLY the dedicated test-state record. Production finish EEPROM
      // is never touched by this endpoint.
      if (status == "Started" && type == "Race") {
        savePersistentTestState(TEST_STATE_LIVE, persistentTestLeaderTeam);
      } else if (status == "Finished" ||
                 status == "Finalised" ||
                 status == "Inactive") {
        int winner = persistentTestLeaderTeam;
        if (winner < 1 || winner > 11) winner = TEAM_MCLAREN;
        savePersistentTestState(TEST_STATE_COMPLETE, winner);
      }

      sendTestResponse(client, 200,
        String("TEST SESSION: status=") + status +
        " type=" + type + "\n");
      client.stop(); return;
    }

    // Test the exact production leader path used by TopThree.
    if (req.indexOf("/test/leader_signalr") >= 0) {
      String team = extractTest("team");
      int teamID = getTeamID(team);

      if (teamID < 1 || teamID > 11) {
        sendTestResponse(client, 400, "Unknown team\n");
        client.stop(); return;
      }

      // Put the device into the isolated test-live state before invoking the
      // same leader application function used by processF1TopThree().
      testEnterLive(teamID);
      applyF1Leader(team);

      if (persistentTestModeLive) {
        persistentTestLeaderTeam = teamID;
        savePersistentTestState(TEST_STATE_LIVE, persistentTestLeaderTeam);
      }

      sendTestResponse(client, 200,
        String("TEST SIGNALR LEADER: ") + team +
        " / ID " + String(teamID) + "\n");
      client.stop(); return;
    }


    if (req.indexOf("/test/leader") >= 0) {
      testEnterLive(teamID);
      applyF1Leader(teamNames[teamID]);
      sendTestResponse(client, 200, String("TEST LEADER: ") + teamNames[teamID] + "\n");
      client.stop(); return;
    }
    if (req.indexOf("/test/finish") >= 0) {
      String persist = extractTest("persist");
      if (persist == "1") {
        handleRaceFinished(teamID);
        sendTestResponse(client, 200, String("TEST REAL FINISH PATH: ") + teamNames[teamID] + "\n");
      } else {
        testFinishTransient(teamID);
        sendTestResponse(client, 200, String("TEST TRANSIENT FINISH: ") + teamNames[teamID] + "\nEEPROM untouched\n");
      }
      client.stop(); return;
    }
    if (req.indexOf("/test/wdc/projected") >= 0) {
      testWDCProjected(teamID);
      sendTestResponse(client, 200, String("TEST WDC PROJECTED: ") + teamNames[teamID] + "\n");
      client.stop(); return;
    }
    if (req.indexOf("/test/wdc/confirmed") >= 0) {
      testWDCConfirmed(teamID);
      sendTestResponse(client, 200, String("TEST WDC CONFIRMED: ") + teamNames[teamID] + "\n");
      client.stop(); return;
    }

    String html =
      "<html><body><h2>F1 NodeMCU Test Panel</h2>"
      "<p><a href='/test/live?team=McLaren'>LIVE / PULSE</a></p>"
      "<p><a href='/test/leader?team=Ferrari'>LEADER: Ferrari</a></p>"
      "<p><a href='/test/leader?team=McLaren'>LEADER: McLaren</a></p>"
      "<p><a href='/test/leader?team=Mercedes'>LEADER: Mercedes</a></p>"
      "<p><a href='/test/lightsout'>LIGHTS OUT</a></p>"
      "<p><a href='/test/session?status=Started&type=Race'>SIGNALR: RACE START</a></p>"
      "<p><a href='/test/session?status=Finished'>SIGNALR: RACE FINISH</a></p>"
      "<p><a href='/test/leader_signalr?team=Ferrari'>SIGNALR LEADER: Ferrari</a></p>"
      "<p><a href='/test/leader_signalr?team=Racing%20Bulls'>SIGNALR LEADER: Racing Bulls</a></p>"
      "<p><a href='/test/finish?team=McLaren'>RACE FINISH (transient)</a></p>"
      "<p><a href='/test/finish?team=McLaren&persist=1'>RACE FINISH (REAL EEPROM)</a></p>"
      "<p><a href='/test/wdc/projected?team=McLaren'>WDC PROJECTED</a></p>"
      "<p><a href='/test/wdc/confirmed?team=McLaren'>WDC CONFIRMED</a></p>"
      "<p><a href='/test/reset'>RESET TEST STATE</a></p>"
      "</body></html>";
    sendTestResponse(client, 200, html, "text/html");
    client.stop(); return;
  }

  #endif

  #if 0  // Retired Pi push endpoint; this controller is NodeMCU-only.
  if (req.indexOf("/update") >= 0) {
    auto extract = [&](String key) -> String {
      int idx = req.indexOf("?" + key + "=");
      if (idx < 0) idx = req.indexOf("&" + key + "=");
      if (idx < 0) return "";
      int start = idx + key.length() + 2;
      int end   = req.indexOf('&', start);
      if (end < 0) end = req.indexOf(' ', start);
      if (end < 0) end = req.length();
      String val = req.substring(start, end);
      val.replace("+", " "); val.trim();
      return val;
    };
    String team     = extract("team");
    String status   = extract("status");
    String gp       = extract("gp");
    String wdcTeamS = extract("wdc_team");
    String wdcStatS = extract("wdc_status");
    Serial.printf("  team:%s status:%s gp:%s wdc:%s(%s)\n",
                  team.c_str(), status.c_str(), gp.c_str(),
                  wdcTeamS.c_str(), wdcStatS.c_str());
    if (gp.length() > 0) {
      strncpy(lastGPName, gp.c_str(), sizeof(lastGPName) - 1);
      lastGPName[sizeof(lastGPName) - 1] = '\0';
      char* g = strstr(lastGPName, " Grand Prix"); if (g) *g = '\0';
    }
    // PATCH: this ran BEFORE the status=="finished" branch further down —
    // so a single combined push (status=finished&wdc_status=confirmed,
    // which is exactly how the Pi would send the actual title-deciding
    // push) fired the gold season-end celebration BEFORE the checkered
    // flag animation even started, reversing the intended sequence. Now
    // deferred to handleRaceFinished() (which runs after this) whenever
    // raceFinished isn't already true — that covers both the same-push
    // case and a confirmation that genuinely arrives before the
    // finished push on the network.
    if (wdcTeamS.length() > 0 && wdcStatS == "confirmed" && !wdcConfirmed) {
      int cid = getTeamID(wdcTeamS);
      if (cid >= 1 && cid <= 11) {
        // A standings payload must not turn DISPLAY mode into the winner of
        // an ordinary GP.  Only a confirmed, completed season finale may
        // replace EEPROM_WDC_CHAMP.
        if (raceFinished && isFinalRound) {
          finalizeWDCConfirmation(cid);
        } else if (currentRaceRound == totalRounds || currentRound == totalRounds) {
          wdcConfirmationPending = true;
          pendingConfirmedTeamID = cid;
          Serial.println("WDC confirmed push received before race-finished — deferring celebration");
        } else {
          Serial.println("Ignoring WDC confirmation outside the season finale.");
        }
      }
    }
    if (wdcTeamS.length() > 0 && wdcStatS == "projected" && !wdcConfirmed)
      pendingWDC = true;

    int teamID     = getTeamID(team);
    int wdcTeamIDp = getTeamID(wdcTeamS);
    bool liveMode  = (currentMode == MODE_LIVE);

    if (status == "live") {
      // Pi live is useful as supplemental leader/state information, but it
      // is NOT the lights-out trigger. SessionStatus=Started is authoritative.
      // In particular, do not start the pulse or Jolpica result polling here.
      raceCancelled = false;
      raceSunday = true;
      // A Pi "live" notification is not evidence that this board has seen
      // Race/Started.  In particular, a delayed/stale notification from the
      // prior GP must never erase a persisted completion state.  Only the
      // SignalR Race/Started path clears raceFinished.
      int col = (isFinalRound && wdcTeamIDp >= 1 && wdcStatS == "projected") ? wdcTeamIDp
              : (teamID >= 1) ? teamID : lastRaceTeamID;
      currentTeamID = col;
      if (teamID >= 1 && teamID <= 11) {
        f1CurrentLeader = team;
      }

      if (f1RaceActive && lightsOutTriggered) {
        // SessionStatus has already established the live race, so a later Pi
        // live update may update the current leader/display, but still never
        // replays lights-out.
        if (liveMode) {
          updateTeamDisplay(col, true);
          updateInfoLine();
          if (col != lastSentTeam) { sendToNano(col); lastSentTeam = col; }
          updateStatus(wdcTeamIDp >= 1 && wdcStatS == "projected" ? "WDC LIVE!" : "LIVE", C_GREEN);
        } else {
          lastSentTeam = col;
        }
      } else {
        Serial.println("Pi LIVE received before SessionStatus=Started; waiting for authoritative race start.");
      }

    } else if (status == "finished") {
      // Reject a late finish push unless it belongs to the currently tracked
      // uncompleted race.  Previously any retained Pi request could stamp a
      // new finish time, replay the old flag, and overwrite the next GP.
      if (currentRaceRound <= lastKnownFinishedRound ||
          currentRaceStartEpoch <= 0) {
        Serial.println("Ignoring stale Pi finished push: no tracked current race.");
        client.println("HTTP/1.1 202 Accepted");
        client.println("Connection: close");
        client.println();
        client.print("IGNORED STALE FINISH");
        client.stop();
        return;
      }
      raceCancelled = false; raceSunday = true; raceIsLive = false;
      if (currentRaceRound >= totalRounds) isFinalRound = true;
      if (teamID >= 1) { currentTeamID = teamID; lastRaceTeamID = teamID; }
      if (liveMode && teamID >= 1) updateTeamDisplay(teamID, true);
      handleRaceFinished(teamID);
      if (liveMode) {
        updateInfoLine();
        if (!wdcConfirmed && isFinalRound) {
          if (wdcTeamIDp >= 1 && wdcStatS == "projected") {
            char msg[16]; snprintf(msg, sizeof(msg), "WDC:%s?", teamNames[wdcTeamIDp]);
            updateStatus(msg, C_YELLOW);
          } else { updateStatus("WDC PENDING", C_YELLOW); }
        }
      }

    } else if (status == "delayed") {
        raceCancelled = false;
        currentTeamID = lastRaceTeamID;
    
        if (liveMode) {
            updateTeamDisplay(lastRaceTeamID, true);
            updateStatus("RAIN DELAY", C_YELLOW);
            updateInfoLine();
    
            if ((raceIsLive && !raceFinished) && !raceFinished)
                sendToNano(CMD_PULSE);
        }
    } else if (status == "cancelled") {
      raceCancelled = true; raceSunday = false; raceIsLive = false;
      // A cancellation update may refer to the upcoming GP after a previous
      // race has already finished. Preserve RACE COMPLETE in that case; a
      // new live race is the event that clears raceFinished.
      lightsOutTriggered = false; raceAnimationPlayedThisBoot = false;
      seasonAnimationPlayedThisBoot = false; isFinalRound = false; pendingWDC = false;
      currentTeamID = lastRaceTeamID;
      if (liveMode) {
        updateStatus("CANCELLED", C_RED); updateInfoLine(); drawMainScreen();
        if (lastGPName[0] != '\0') {
          tft.fillRect(8, 29, 148, 14, C_PANEL);
          tft.setTextColor(C_GREY); tft.setTextSize(1); tft.setCursor(8, 33);
          char label[27], gpShort[14]; strncpy(gpShort, lastGPName, 13); gpShort[13] = '\0';
          snprintf(label, sizeof(label), "Cancelled: %s", gpShort); tft.print(label);
        }
        sendToNano(CMD_DISPLAY);
      }

    } else if (status == "postponed") {
      raceCancelled = false; currentTeamID = lastRaceTeamID; raceIsLive = false;
      if (liveMode) {
        updateTeamDisplay(lastRaceTeamID, true);
        updateStatus("POSTPONED", C_RED); updateInfoLine();
        if (lastGPName[0] != '\0') {
          tft.fillRect(8, 29, 148, 14, C_PANEL);
          tft.setTextColor(C_GREY); tft.setTextSize(1); tft.setCursor(8, 33);
          char label[27], gpShort[14]; strncpy(gpShort, lastGPName, 13); gpShort[13] = '\0';
          snprintf(label, sizeof(label), "Postponed: %s", gpShort); tft.print(label);
        }
      }

    } else if (status == "scheduled") {
      // PATCH: "scheduled" just means ESPN has a scoreboard entry for the
      // upcoming race — it fires as soon as that entry appears (a day or
      // more out), not when the race is actually imminent. Only flip
      // raceSunday true once we're actually within the pre-race/live window
      // (same phase gate used everywhere else in the sketch). Don't force
      // it false either — if we're already past that gate for some reason,
      // a stale "scheduled" push shouldn't retract it.
      int phase = getRacePhase();
      if (phase == 1 || phase == 2) {
        raceSunday = true;
      }
      raceCancelled = false;
      // Do NOT clear raceFinished here. A scheduled push can describe the
      // upcoming GP for days after the previous race has finished. The
      // persistent RACE COMPLETE state is cleared only when the next race is
      // actually confirmed live (Pi live push / Jolpica current-race state).
      raceIsLive    = false;

      // Seed current team from Pi if provided (handles Mercedes→McLaren case)
      if (teamID >= 1) {
        currentTeamID = teamID;
      } else {
        currentTeamID = lastRaceTeamID;
      }

    } else if (status == "idle") {
      raceSunday = false; raceCancelled = false; raceIsLive = false;
      // Preserve RACE COMPLETE between race weekends. Only a genuinely live
      // next-race signal clears raceFinished.
      currentTeamID = lastRaceTeamID;           // keep last known colour
      if (liveMode) {
        updateTeamDisplay(lastRaceTeamID, true);
        updateStatus("NO RACE", C_GREY);
        updateInfoLine();
      }
    }

    client.println("HTTP/1.1 200 OK");
    client.println("Content-Type: text/plain");
    client.println("Connection: close");
    client.println();
    client.print("OK");
    client.flush();
    delay(1);
  }
  client.stop();
  #endif
}

#endif

void presentLoadedMode() {
  bootWaitingForJolpica = false;
  if (wdcConfirmed && (!isFinalRound || wdcValidationDoneThisBoot) &&
      currentMode == MODE_DISPLAY &&
      !raceIsLive && !f1RaceEndPending) {
    seasonScreenActive = true;
    drawSeasonEndScreen(wdcTeamID);
    sendToNano(wdcTeamID);
    triggerSeasonEndCelebration(wdcTeamID);
    return;
  }
  drawMainScreen();
  applyMode(currentMode);
  if (raceFinished) {
    updateStatus("FINISHED", C_GREEN);
    updateInfoLine();
  } else if (f1RaceEndPending) {
    time_t endedAt = 0;
    EEPROM.get(EEPROM_RACE_ENDED_TIME, endedAt);
    time_t nowT = time(nullptr);
    bool endedRecently = endedAt < 1700000000 ||
      (nowT >= endedAt && difftime(nowT, endedAt) < JOLPICA_FINISH_WINDOW_SEC);
    if (currentMode == MODE_LIVE && currentRaceRound > 0 && endedRecently) {
      sendToNano(CMD_CHECKERED);
      if (endedAt < 1700000000 && nowT > 1700000000)
        EEPROM.put(EEPROM_RACE_ENDED_TIME, nowT);
      EEPROM.commit();
      raceAnimationPlayedThisBoot = true;
      Serial.printf("BOOT: checkered replay for ended round %d\n", currentRaceRound);
    }
    updateStatus("CHECKERED - WAIT", C_YELLOW);
    updateInfoLine();
  }
}

void loop() {
  checkButton();
  maintainWiFi();
  serviceSeasonEndCelebration();
  serviceLightsOutAnimation();
  serviceRaceFinishAnimation();
  serviceF1RaceTransitions();
  serviceDeferredJolpicaDetails();

  // ── Direct F1 SignalR client ─────────────────────────────────────────────
  // No LAN hop to another NodeMCU: F1 data is consumed directly here.
  if (WiFi.status() == WL_CONNECTED) {
    // A future NEXT GP never opens WSS. At its actual start time, promote it
    // to CURRENT first, then the strict WSS gate may allow the connection.
    prepareScheduledRaceForWSS();
    promoteScheduledRaceIfStarted();
    bool wssAllowed = shouldConnectIntegratedF1();

    if (!wssAllowed) {
      // Hard lifecycle boundary: no live race/test => no SignalR socket.
      if (f1Connected) {
        Serial.println("F1: race no longer live — closing WSS.");
        stopIntegratedF1();
      }
      f1SwitchToTopThreeOnly = false;
    } else if (f1Connected) {
      f1WebSocket.poll();

      // Do not rebuild TLS immediately after lights-out: that was a likely
      // race-start reset point on the ESP8266. Add TopThree to the existing
      // socket instead. SessionStatus stays subscribed for the real-time
      // finish hint; SessionInfo traffic is harmless and ignored after start.
      if (f1SwitchToTopThreeOnly) {
        f1SwitchToTopThreeOnly = false;
        String subscribe =
          "{\"type\":1,"
          "\"target\":\"Subscribe\","
          "\"arguments\":[[\"TopThree\"]],"
          "\"invocationId\":\"2\"}";
        subscribe += char(0x1E);
        f1WebSocket.send(subscribe);
        Serial.println("F1: Started received — TopThree added on existing WSS.");
      }
    } else if (millis() - lastF1Attempt >= F1_RECONNECT_INTERVAL) {
      lastF1Attempt = millis();
      Serial.println();
      Serial.println("Attempting direct F1 reconnect...");
      startIntegratedF1();
    }
  }

  // ── Autonomous race-day detection ─────────────────────────────────────────
  // Phase 1 = pre-race window (≤6h before), Phase 2 = race window (≤2h after).
  // Phase 3 = post-race cooldown for the CURRENT/ongoing race. Correct as
  // long as raceFinished is still false — see the PATCH note below for why
  // phase can no longer be used once a race has actually finished.
  int phase = getRacePhase();

  if (phase == 1 || phase == 2) {
    if (!raceSunday && !raceFinished) {
      raceSunday = true;
      Serial.println("Auto raceSunday = true (phase " + String(phase) + ")");
    }
  }

  // The nominal start is only a hand-off point to the live timing feed. Do
  // not show the next GP or "LIVE" until SignalR confirms Race/Started.
  if (raceIsGettingReady()) {
    if (!gettingReadyDisplayed) {
      gettingReadyDisplayed = true;
      updateStatus("GETTING READY", C_YELLOW);
      updateInfoLine();
      Serial.println("Race start reached; waiting for SignalR Race/Started.");
    }
  } else {
    gettingReadyDisplayed = false;
  }

  // Lights-out is triggered only by F1 SignalR SessionStatus=Started.
  // A scheduled time is not evidence that lights-out occurred: races can be
  // delayed, red-flagged before start, or start late. Never manufacture LIVE
  // mode/pulsing from elapsed time.

  // PATCH: post-finish cleanup, the next-race refetch retry, and WDC polling
  // used to all be driven by getRacePhase()==4. That broke the moment we
  // added the "immediate refetch on finish" fix (handleRaceFinished() now
  // moves raceStartEpoch to the NEXT race right away, so the countdown
  // resets instantly) — getRacePhase() reads phase 0 almost immediately
  // after a finish, and phase 4 (checking the OLD race) is never reached
  // again. All three are now driven by raceFinishedAtEpoch instead, which
  // is set once, independently, at the actual moment of finish.
  // PATCH: guarded so the finale doesn't get auto-cleared while WDC
  // confirmation is still pending — without this, checkWDCViaJolpica()'s
  // polling window (which requires raceFinished) would silently die after
  // 12h even if the championship genuinely hasn't been confirmed yet
  // (e.g. a delayed stewards' decision).
  if (raceFinished && raceFinishedAtEpoch > 0 &&
      difftime(time(nullptr), raceFinishedAtEpoch) > JOLPICA_FINISH_WINDOW_SEC &&
      !(isFinalRound && !wdcConfirmed)) {
    raceFinished = raceSunday = raceCancelled = lightsOutTriggered = raceIsLive = false;
    stopIntegratedF1();
    currentTeamID = lastRaceTeamID;
  }

  if (!jolpicaBusy &&
      raceFinished && !nextRaceRefetched &&
      millis() - lastNextRaceRefetchAttempt > nextRaceRefetchRetryInterval) {
    lastNextRaceRefetchAttempt = millis();
    time_t epochBefore = raceStartEpoch;
    fetchNextRaceFromJolpica();
    fetchSeasonTotal();
    if (raceStartEpoch > 0 && raceStartEpoch != epochBefore) {
      nextRaceRefetched = true;
      drawMainScreen();
      if (currentMode == MODE_LIVE) applyMode(currentMode);
      Serial.println("Next race refetched (retry path)");
    }
    // else: fetch failed or returned the same epoch, will retry in 5 min
  }

  // ── Autonomous Jolpica finish/WDC polling ───────────────────────────────
  // raceStartEpoch intentionally points to the NEXT scheduled GP while a
  // race is live. Therefore finish detection must use currentRaceStartEpoch,
  // which is the separately tracked race that is actually in progress.
  // F1 has reported the chequered session: make one immediate official-result
  // check, outside the WebSocket callback. If Jolpica has not published yet,
  // the normal two-minute polling below continues.
  if (f1FinishCheckRequested && !jolpicaBusy && WiFi.status() == WL_CONNECTED) {
    f1FinishCheckRequested = false;
    lastJolpicaPoll = millis();
    Serial.println("Jolpica: immediate check after F1 finish status...");
    checkRaceFinishViaJolpica();
  }

  // ── Background Jolpica race-result polling ─────────────────────────────
  // Poll every two minutes once a tracked race reaches its scheduled start,
  // whether or not SignalR delivered Race/Started. This is the NodeMCU-only
  // recovery path for a missed start frame; it never triggers lights-out or
  // invents a live leader. Once a result is confirmed, polling stops.
  bool resultPollingAllowed =
      !raceFinished &&
      currentRaceRound > 0 &&
      currentRaceStartEpoch > 0 &&
      time(nullptr) >= currentRaceStartEpoch;

  // ── Background Jolpica result poll: every 2 minutes while LIVE ──────────
  // The returned completed round is compared against the persisted/known
  // completed round. A new result routes through the normal finish handler,
  // which immediately clears raceIsLive and therefore stops this polling
  // cycle.
  if (!jolpicaBusy &&
      resultPollingAllowed &&
      WiFi.status() == WL_CONNECTED &&
      millis() - lastJolpicaPoll > jolpicaPollInterval) {
    lastJolpicaPoll = millis();
    Serial.println("Jolpica: tracked-race result check...");
    checkRaceFinishViaJolpica();
  }

  // ── Autonomous WDC confirmation after a finale ─────────────────────────
  // The race-result poll ends once the race is finished.  A separate,
  // lightweight standings poll confirms the constructor champion when the
  // final-round race has finished but no external WDC confirmation arrives.
  // Two consecutive identical standings results are required by
  // checkWDCViaJolpica() before the season-end celebration is triggered.
  if (!jolpicaBusy &&
      isFinalRound &&
      (!wdcConfirmed || !wdcValidationDoneThisBoot) &&
      WiFi.status() == WL_CONNECTED &&
      millis() - lastWccConfirmationPoll > wccConfirmationPollInterval) {
    lastWccConfirmationPoll = millis();
    Serial.println("Jolpica: background final-round WDC confirmation check...");
    checkWDCViaJolpica();
  }

  // ── Continuous schedule/season refresh ──────────────────────────────────
  // This is independent of race-finish polling. It keeps the NEXT GP,
  // season length and current-race detection fresh while the device remains
  // powered continuously. It deliberately does not overwrite the separate
  // currentRace* state with the next GP.
  // The current and next race are already resolved at race start, and finish
  // handling fetches the next GP again. Avoid an unnecessary multi-request
  // schedule refresh during live running, which could otherwise pause the
  // TFT/button loop for several seconds every five minutes.
  bool trackedRaceRunning =
      !raceFinished && currentRaceRound > 0 && currentRaceStartEpoch > 0 &&
      time(nullptr) >= currentRaceStartEpoch;
  bool offSeasonChampion = wdcConfirmed && isFinalRound;
  unsigned long scheduleRefreshInterval = offSeasonChampion
      ? offSeasonDetailsInterval
      : jolpicaScheduleRefreshInterval;
  if (!jolpicaBusy &&
      !trackedRaceRunning &&
      WiFi.status() == WL_CONNECTED &&
      millis() - lastJolpicaScheduleRefresh >= scheduleRefreshInterval) {

    lastJolpicaScheduleRefresh = millis();

    time_t oldNextEpoch = raceStartEpoch;
    int oldNextRound = scheduledRound;
    bool oldRaceLive = raceIsLive;
    bool oldFinished = raceFinished;
    char oldNextName[64];
    char oldCurrentName[64];

    strncpy(oldNextName, raceName, sizeof(oldNextName) - 1);
    oldNextName[sizeof(oldNextName) - 1] = '\0';

    strncpy(oldCurrentName, currentRaceName, sizeof(oldCurrentName) - 1);
    oldCurrentName[sizeof(oldCurrentName) - 1] = '\0';

    silentJolpicaRefresh = true;
    fetchSeasonTotal();
    fetchNextRaceFromJolpica();
    silentJolpicaRefresh = false;

    // Never let a next-GP refresh turn an actually-running race into
    // NO RACE TODAY merely because Jolpica has advanced its future schedule.
    if (!oldFinished && oldRaceLive && currentRaceRound > 0 && currentRaceStartEpoch > 0 &&
        time(nullptr) >= currentRaceStartEpoch) {
      raceIsLive = true;
      raceFinished = false;
      raceSunday = true;
      f1RaceActive = true;
      lightsOutTriggered = true; // already underway; never replay lights-out
      strncpy(currentRaceName, oldCurrentName, sizeof(currentRaceName)-1);
      currentRaceName[sizeof(currentRaceName)-1] = '\0';
    }

    if (lastKnownFinishedRound < 0 && currentRaceRound > 0) {
      lastKnownFinishedRound = currentRaceRound - 1;
    }

    // If a new season's first race becomes visible after the old season's
    // finale, the round number resets to 1 while the previous completed round
    // is still the old season's final round. Reset the old season's WDC/season
    // screen state without requiring a reboot.
    // Keep the confirmed champion presentation through the off-season and
    // the next season's pre-race window. Clear it only once round 1 has
    // genuinely started, not merely because its schedule was published.
    bool seasonRolloverDetected =
      currentRaceRound == 1 &&
      currentRaceStartEpoch > 0 &&
      time(nullptr) >= currentRaceStartEpoch &&
      EEPROM.read(EEPROM_RACE_STARTED_ROUND) == 1 &&
      lastKnownFinishedRound >= totalRounds &&
      lastKnownFinishedRound > 1;

    if (seasonRolloverDetected) {
      checkSeasonRollover(0);
      lastKnownFinishedRound = 0;
      EEPROM.write(EEPROM_LAST_RACE_ROUND, 0);   // <-- add this
      EEPROM.commit();  
      raceFinished = false;
      raceSunday = false;
      raceCancelled = false;
      raceIsLive = false;
      Serial.println("Jolpica: NEW SEASON DETECTED — continuous rollover applied.");
    }

    bool stateChanged =
      oldNextEpoch != raceStartEpoch ||
      oldNextRound != scheduledRound ||
      oldRaceLive != raceIsLive ||
      oldFinished != raceFinished ||
      strcmp(oldNextName, raceName) != 0 ||
      strcmp(oldCurrentName, currentRaceName) != 0 ||
      seasonRolloverDetected;

    if (stateChanged) {
      if (currentMode == MODE_LIVE || seasonRolloverDetected) {
        seasonScreenActive = false;
        drawMainScreen();
        applyMode(currentMode);
      }
      Serial.println("Jolpica: live schedule/state refreshed.");
    } else {
      Serial.println("Jolpica: schedule refresh OK.");
    }
  }

  // ── Continuous pulse during the CURRENT live race ─────────────────────────
  // Do not use getRacePhase() here: raceStartEpoch/raceName refer to the NEXT
  // scheduled GP and may already have advanced while the current race is live.
  // raceIsLive is the authoritative current-race state.
  if (raceIsLive && !raceFinished && currentMode == MODE_LIVE) {
    static unsigned long lastPulse = 0;
    if (millis() - lastPulse > 2500) {
      sendToNano(CMD_PULSE);
      lastPulse = millis();
    }
  }

  if (millis() - lastNTPSync > ntpResync) {
    lastNTPSync = millis();
    configTime(0, 0, "pool.ntp.org"); // PATCH: true UTC, matches the initial sync
  }
  if (millis() - lastClockUpdate > clockRefresh) {
    lastClockUpdate = millis();
    updateClock();
    updateCountdown(); // PATCH: live d/h/m/s countdown to next race
  }
  
  updateNextGPMarquee();
  updateDriverTicker();
  delay(5);
}

void triggerRaceFinishAnimation(int teamID) {
  if (raceFinishAnimationActive || raceAnimationPlayedThisBoot) return;
  if (teamID < 1 || teamID > 11) teamID = lastRaceTeamID;
  raceFinishAnimationActive = true;
  raceFinishAnimationStep = 0;
  raceFinishAnimationChangedAt = 0;
  raceFinishAnimationStartedAt = millis();
  raceFinishAnimationTeamID = teamID;
  raceAnimationPlayedThisBoot = true;
  tft.fillScreen(C_BLACK); // always remove boot/status text before animation
  sendToNano(CMD_CHECKERED);
}

// Checkered presentation without delay(): Wi-Fi, Jolpica polling, buttons
// and the watchdog continue to run throughout the visual sequence.
void serviceRaceFinishAnimation() {
  if (!raceFinishAnimationActive) return;
  unsigned long now = millis();

  if (raceFinishAnimationStep < 6) {
    if (raceFinishAnimationChangedAt != 0 &&
        now - raceFinishAnimationChangedAt < 200) return;
    bool white = (raceFinishAnimationStep % 2 == 0);
    tft.fillRect(0, 0, 160, 16, white ? C_WHITE : C_BLACK);
    raceFinishAnimationChangedAt = now;
    ++raceFinishAnimationStep;
    return;
  }

  if (raceFinishAnimationStep == 6) {
    drawRaceFinishedScreen(raceFinishAnimationTeamID);
    raceFinishAnimationStep = 7;
    return;
  }

  // Keep the final card visible for the old nine-second presentation time,
  // but never stop processing the controller while it is on screen.
  if (now - raceFinishAnimationStartedAt < 9000) return;
  sendToNano(raceFinishAnimationTeamID);
  drawMainScreen();
  updateTeamDisplay(raceFinishAnimationTeamID, true);
  updateStatus(pendingWDC ? "WCC PENDING" : "FINISHED",
               pendingWDC ? C_YELLOW : C_GREEN);
  raceFinishAnimationActive = false;
}

void triggerSeasonEndCelebration(int champID) {
  if (seasonAnimationPlayedThisBoot || seasonCelebrationActive) return;
  seasonAnimationPlayedThisBoot = true;
  seasonCelebrationActive = true;
  seasonCelebrationTeamID = champID;
  seasonCelebrationStep = 0;
  seasonCelebrationChangedAt = 0;
}

// One animation phase per loop pass keeps Wi-Fi, the TFT clock, and the mode
// button responsive while the WCC celebration is running.
void serviceSeasonEndCelebration() {
  if (!seasonCelebrationActive) return;
  unsigned long now = millis();
  bool goldPhase = (seasonCelebrationStep % 2 == 0);
  unsigned long phaseDuration = goldPhase ? 180 : 130;
  if (seasonCelebrationChangedAt != 0 &&
      now - seasonCelebrationChangedAt < phaseDuration) return;

  if (seasonCelebrationStep < 12) {
    tft.fillScreen(goldPhase ? C_GOLD : C_BLACK);
    seasonCelebrationChangedAt = now;
    seasonCelebrationStep++;
    return;
  }

  drawSeasonEndScreen(seasonCelebrationTeamID);
  seasonScreenActive = true;
  sendToNano(seasonCelebrationTeamID);
  sendToNano(CMD_CHECKERED);
  seasonCelebrationActive = false;
}

void drawSeasonEndScreen(int champID) {
  tft.fillScreen(C_BLACK);
  tft.fillRect(0, 0, 160, 16, C_GOLD);
  tft.setTextColor(C_BLACK); tft.setTextSize(1);
  tft.setCursor(4, 4); tft.print("CONSTRUCTORS CHAMP!");
  tft.fillRect(0, 18, 160, 55, teamTFTColor[champID]);
  tft.setTextColor(C_BLACK); tft.setTextSize(1); tft.setCursor(8, 23);
  char yearBuf[8];
  time_t n = time(nullptr) + IST_OFFSET_SEC; // PATCH: display-only offset
  struct tm* tm_ = gmtime(&n);
  snprintf(yearBuf, sizeof(yearBuf), "%d", 1900 + tm_->tm_year);
  tft.print("WCC "); tft.print(yearBuf); tft.print(" CHAMPION TEAM");
  tft.setTextSize(2);
  int nl = strlen(teamNames[champID]);
  int cx = (160 - nl * 12) / 2; if (cx < 4) cx = 4;
  tft.setCursor(cx, 34); tft.print(teamNames[champID]);
  tft.setTextSize(1);
  if (defendingWDCDriver[0]) {
    tft.setCursor(8, 62); tft.print("WDC: "); tft.print(defendingWDCDriver);
  } else {
    char gpShort[14]; strncpy(gpShort, lastGPName, 13); gpShort[13] = '\0';
    char gpBuf[24]; snprintf(gpBuf, sizeof(gpBuf), "Final GP: %s", gpShort);
    tft.setCursor(8, 62); tft.print(gpBuf);
  }
  tft.fillRect(0, 74, 160, 13, C_PANEL); tft.drawFastHLine(0, 74, 160, C_BORDER);
  tft.setTextColor(C_GOLD); tft.setTextSize(1); tft.setCursor(4, 78); tft.print("STATUS: CHAMPIONS!");
  tft.fillRect(0, 87, 160, 13, C_PANEL); tft.drawFastHLine(0, 87, 160, C_BORDER);
  tft.setTextColor(C_GREY); tft.setCursor(4, 91); tft.print("Press button to dismiss");
  tft.fillRect(0, 100, 160, 13, C_PANEL); tft.drawFastHLine(0, 100, 160, C_BORDER);
  tft.setTextColor(C_YELLOW); tft.setCursor(4, 104); tft.print("SEASON COMPLETE!");
  tft.drawFastHLine(0, 113, 160, C_BORDER); tft.fillRect(0, 114, 160, 14, C_PANEL);
  tft.setTextColor(C_DIM); char rndBuf[20];
  snprintf(rndBuf, sizeof(rndBuf), "Rnd %d/%d FINAL", totalRounds, totalRounds);
  tft.setCursor(4, 118); tft.print(rndBuf);
}

void drawRaceFinishedScreen(int teamID) {
  // A finish replay can be entered straight from the boot/status screen.
  // Clear it first so old "Fetching…"/boot text cannot remain underneath
  // the checkered/result presentation.
  tft.fillScreen(C_BLACK);
  tft.fillRect(0, 0, 160, 16, C_RED);
  tft.setTextColor(C_WHITE); tft.setTextSize(1);
  tft.setCursor(4, 4); tft.print("RACE FINISHED!"); updateClock();
  tft.fillRect(0, 29, 160, 44, teamTFTColor[teamID]);
  tft.setTextColor(C_BLACK); tft.setTextSize(1); tft.setCursor(8, 33);
  char gpShort[14]; strncpy(gpShort, lastGPName, 13); gpShort[13] = '\0';
  char label[27]; snprintf(label, sizeof(label), "LEADER AT FLAG | %s", gpShort); tft.print(label);
  tft.setTextSize(2); tft.setCursor(8, 45); tft.print(teamNames[teamID]);
  tft.fillRect(0, 99, 160, 13, C_PANEL);
  tft.setTextColor(C_GREEN); tft.setTextSize(1); tft.setCursor(4, 103); tft.print("RACE COMPLETE");
}

void drawBootScreen() {
  tft.fillScreen(C_BLACK);
  tft.fillRect(0, 0, 160, 22, C_RED);
  tft.setTextColor(C_WHITE); tft.setTextSize(2); tft.setCursor(18, 5); tft.print("F1  LIVE");
  tft.fillRect(0, 106, 160, 22, C_PANEL);
  tft.setTextColor(C_GREY); tft.setTextSize(1); tft.setCursor(32, 112); tft.print("LED CONTROLLER");
  tft.fillRect(60, 30, 40, 40, C_ORANGE); tft.fillRect(65, 35, 30, 30, C_BLACK);
  tft.setTextColor(C_ORANGE); tft.setTextSize(2); tft.setCursor(68, 40); tft.print("F1");
  tft.setTextColor(C_GREY); tft.setTextSize(1); tft.setCursor(38, 82); tft.print("Booting...");
}

void drawStatusLine(const char* msg, uint16_t color) {
  tft.fillRect(0, 82, 160, 12, C_BLACK);
  tft.setTextColor(color); tft.setTextSize(1);
  int x = (160 - strlen(msg) * 6) / 2;
  tft.setCursor(x, 84); tft.print(msg);
}

void drawMainScreen() {
  tft.fillScreen(C_BLACK);
  seasonScreenActive = false;
  tft.fillRect(0, 0, 160, 16, C_RED);
  tft.setTextColor(C_WHITE); tft.setTextSize(1);
  tft.setCursor(4, 4); tft.print("F1 LIVE");
  tft.setCursor(100, 4); tft.print("--:--:--");
  tft.fillRect(0, 16, 160, 12, C_PANEL);
  tft.setTextColor(C_WHITE);
  tft.setTextSize(1);
  tft.setTextWrap(false);
  tft.setCursor(160, 20);
  tft.print(nextGPMarquee);
  tft.setTextWrap(true);
  tft.drawFastHLine(0, 28, 160, C_BORDER);
  tft.fillRect(0, 29, 4, 44, teamTFTColor[currentTeamID]);
  tft.fillRect(4, 29, 156, 44, C_PANEL);
  tft.drawRect(4, 29, 156, 44, C_BORDER);
  tft.setTextColor(C_GREY); tft.setTextSize(1); tft.setCursor(8, 33);
  if (currentMode == MODE_DISPLAY) {
    if (wdcConfirmed) {
      char label[24];
      snprintf(label, sizeof(label), "%d WCC CHAMPIONS!", displaySeasonYear());
      tft.print(label);
    } else tft.print("DEFENDING WCC");
  } else if (currentMode == MODE_LIVE) {
    if (f1RaceEndPending) {
      char pendingLabel[28];
      snprintf(pendingLabel, sizeof(pendingLabel), "Last GP: %s | P1:", currentRaceName);
      tft.print(pendingLabel);
    } else if (raceIsLive && !raceFinished) {
        char liveLabel[28];
        snprintf(liveLabel, sizeof(liveLabel), "Leading %s GP Now:", currentRaceName);
        tft.print(liveLabel);
    } else {
        if (lastGPName[0] != '\0') {
            char label[27], gpShort[14];
            strncpy(gpShort, lastGPName, 13);
            gpShort[13] = '\0';
            snprintf(label, sizeof(label), "Last GP: %s | P1:", gpShort);
            tft.print(label);
        } else {
            tft.print("Last GP: --- | P1:");
        }
    }
  } else { 
    tft.print("CONSTRUCTOR"); 
  }
  tft.fillRect(8, 43, 148, 20, C_PANEL);
  tft.setTextColor(teamTFTColor[currentTeamID]); tft.setTextSize(2);
  tft.setCursor(8, 45); tft.print(teamNames[currentTeamID]);
  tft.fillRect(0, 73, 160, 13, C_PANEL); tft.drawFastHLine(0, 73, 160, C_BORDER);
  tft.setTextColor(C_GREY); tft.setTextSize(1); tft.setCursor(4, 77); tft.print("STATUS:");
  tft.setTextColor(C_GREEN); tft.setCursor(52, 77); tft.print(p1Status);
  tft.fillRect(0, 86, 160, 13, C_PANEL); tft.drawFastHLine(0, 86, 160, C_BORDER);
  tft.setTextColor(C_GREY); tft.setTextSize(1); tft.setCursor(4, 90); tft.print("MODE:");
  tft.setTextColor(C_WHITE); tft.setCursor(40, 90); tft.print(getModeName(currentMode));
  tft.fillRect(0, 99, 160, 13, C_PANEL); tft.drawFastHLine(0, 99, 160, C_BORDER);
  tft.setTextColor(C_GREY); tft.setTextSize(1); tft.setCursor(4, 103);
  if (seasonScreenActive) tft.print("SEASON COMPLETE!");
  else if (raceFinished)  tft.print("RACE COMPLETE");
  else if (raceCancelled) tft.print("RACE CANCELLED");
  else if (raceIsLive && !raceFinished) {
    const char* gp = currentRaceName[0] ? currentRaceName : raceName;
    char liveLabel[48];
    snprintf(liveLabel, sizeof(liveLabel), "%s GP IN PROGRESS", gp[0] ? gp : "CURRENT");
    tft.print(liveLabel);
  }
  else if (raceIsGettingReady()) tft.print("GETTING READY...");
  else if (raceSunday)
    tft.print("RACE TODAY");
  else                    tft.print("NO RACE TODAY");
  tft.drawFastHLine(0, 112, 160, C_BORDER);
  tft.fillRect(0, 113, 160, 15, C_PANEL);
  tft.setTextColor(C_DIM); tft.setCursor(4, 117);
  char rndBuf[16];
  // After a result, currentRound may already identify the next scheduled GP.
  // The footer must continue to identify the GP that just concluded.
  int displayedRound = raceFinished ? lastKnownFinishedRound
                     : f1RaceEndPending ? currentRaceRound
                     : currentRound;
  if (displayedRound >= 1) {
      snprintf(rndBuf, sizeof(rndBuf),
               "Rnd %d/%d",
               displayedRound,
               totalRounds);
  } else {
      snprintf(rndBuf, sizeof(rndBuf),
               "Rnd --/%d",
               totalRounds);
  }
  tft.print(rndBuf);
  updateCountdown(); // PATCH: live d/h/m/s countdown, replaces the old static source tag
}

void updateClock() {
  if (bootWaitingForJolpica || seasonScreenActive) return;
  time_t now = time(nullptr); // true UTC — system clock (see setup())
    if (now < 100000) {
      tft.print("--:--:--");
      return;
  }
  tft.fillRect(96, 1, 63, 14, C_RED);
  tft.setTextColor(C_WHITE); tft.setTextSize(1); tft.setCursor(98, 4);
  if (now > 100000) {
    time_t displayTime = now + IST_OFFSET_SEC; // PATCH: display-only offset
    struct tm* t = gmtime(&displayTime);        // gmtime: no further zone shift
    char buf[9]; sprintf(buf, "%02d:%02d:%02d", t->tm_hour, t->tm_min, t->tm_sec);
    tft.print(buf);
  } else {
    tft.print("--:--:--");
  }
}

// PATCH: new function. Live countdown to raceStartEpoch in d/h/m/s, drawn
// in the footer's right-hand slot (previously the static "Pi+ESPN"/
// "Jolpica" source tag). Purely local arithmetic on raceStartEpoch — no
// network call — so it works every second without "checking online",
// and it's timezone-agnostic since both sides of the diff are true UTC.
void updateCountdown() {
  if (bootWaitingForJolpica || seasonScreenActive) return;
  tft.fillRect(64, 116, 96, 9, C_PANEL);
  tft.setTextColor(C_WHITE); tft.setTextSize(1);
  tft.setCursor(64, 117);

  // raceStartEpoch is the NEXT GP while a race is underway. Never display
  // that future countdown over a live/current race or a completed-race state.
  if (raceIsLive && !raceFinished) { tft.print("LIVE NOW"); return; }
  if (raceIsGettingReady()) { tft.print("GETTING READY"); return; }
  // RACE COMPLETE is a status/presentation state; the footer still shows the
  // countdown to the NEXT GP immediately after the finish.
  if (raceStartEpoch == 0) { tft.print("TBC"); return; }
  time_t now = time(nullptr);
  double diff = difftime(raceStartEpoch, now);
  if (diff <= 0) { tft.print("LIVE NOW"); return; }
  long totalSec = (long)diff;
  long d = totalSec / 86400;
  long h = (totalSec % 86400) / 3600;
  long m = (totalSec % 3600) / 60;
  long s = totalSec % 60;
  char buf[16];
  snprintf(buf, sizeof(buf), "%ldd %02ld:%02ld:%02ld", d, h, m, s);
  tft.print(buf);
}

void updateTeamDisplay(int teamID, bool isLive) {
  tft.fillRect(0, 29, 4, 44, teamTFTColor[teamID]);
  tft.fillRect(4, 29, 156, 44, C_PANEL);
  tft.drawRect(4, 29, 156, 44, C_BORDER);
  tft.fillRect(8, 29, 148, 14, C_PANEL);
  tft.setTextColor(C_GREY); tft.setTextSize(1); tft.setCursor(8, 33);
  if (currentMode == MODE_DISPLAY) {
    if (wdcConfirmed) {
      char label[24];
      snprintf(label, sizeof(label), "%d WCC CHAMPIONS!", displaySeasonYear());
      tft.print(label);
    } else tft.print("DEFENDING WCC");

  } else if (currentMode == MODE_LIVE) {

    if (raceIsLive && !raceFinished) {
      char liveLabel[28];
        snprintf(liveLabel, sizeof(liveLabel), "Leading %s GP Now:", currentRaceName);
        tft.print(liveLabel);
    } else {
      if (lastGPName[0] != '\0') {
        char label[27], gpShort[14];
        strncpy(gpShort, lastGPName, 13);
        gpShort[13] = '\0';

        snprintf(label, sizeof(label), "Last GP: %s | P1:", gpShort);
        tft.print(label);
      } else {
        tft.print("Last GP: --- | P1:");
      }
    }

  } else {
    tft.print("CONSTRUCTOR");
  }
  tft.fillRect(8, 43, 148, 20, C_PANEL);
  if (f1RaceEndPending && currentMode == MODE_LIVE) {
    tft.setTextColor(C_YELLOW); tft.setTextSize(1);
    tft.setCursor(8, 49); tft.print("PENDING");
  } else {
    tft.setTextColor(teamTFTColor[teamID]); tft.setTextSize(2);
    tft.setCursor(8, 45); tft.print(teamNames[teamID]);
  }
  if (currentMode == MODE_DISPLAY && defendingWDCDriver[0]) {
    tft.fillRect(8, 62, 148, 9, C_PANEL);
    tft.setTextColor(C_WHITE); tft.setTextSize(1); tft.setCursor(8, 63);
    tft.print("WDC: "); tft.print(defendingWDCDriver);
  } else if (currentMode == MODE_LIVE && !raceIsLive && liveP1Tla[0] != '-') {
    buildDriverTicker();
    tft.fillRect(8, 62, 148, 9, C_PANEL);
    tft.setTextColor(C_WHITE); tft.setTextSize(1); tft.setCursor(8, 63);
    tft.print(driverTicker);
  }
}

void updateStatus(const char* status, uint16_t color) {
  strncpy(p1Status, status, sizeof(p1Status) - 1);
  p1Status[sizeof(p1Status) - 1] = '\0';
  if (seasonScreenActive) return;
  tft.fillRect(52, 74, 106, 11, C_PANEL);
  tft.setTextColor(color); tft.setTextSize(1); tft.setCursor(52, 77); tft.print(status);
}

void updateModeDisplay() {
  if (seasonScreenActive) return;
  tft.fillRect(40, 87, 118, 11, C_PANEL);
  tft.setTextColor(C_WHITE); tft.setTextSize(1); tft.setCursor(40, 90); tft.print(getModeName(currentMode));
}

void handleRaceFinished(int teamID) {
  int completedRound = currentRaceRound;
  if (completedRound < 1 || completedRound > 40) {
    completedRound = currentRound;
  }
  // The finale is a property of the race that just completed, not of an
  // arbitrary WDC field carried by a Pi update.
  if (completedRound >= totalRounds) isFinalRound = true;
  bool firstTime = !raceFinished;
  raceFinished = true;
  raceIsLive = false;
  f1RaceActive = false;
  currentRaceStartEpoch = 0;
  currentRaceRound = -1;
  // The live timing connection has no purpose after the race ends and can
  // consume substantial ESP8266 heap. Close it before the finish animation.
  stopIntegratedF1();
  lastSentTeam = teamID;
  if (firstTime) {
    bootFinishAnimEligible = false; // a new finish supersedes any pending boot-replay
    // PATCH: captured independently of raceStartEpoch, which is about to
    // get moved to the NEXT race a few lines down. Everything that needs
    // to know "how long since THIS race finished" (the 12h cleanup, the
    // refetch retry) now reads this instead of getRacePhase().
    raceFinishedAtEpoch = time(nullptr);
    nextRaceRefetched = false; // re-arm the retry mechanism for this new finish
  }
  if (teamID >= 1 && teamID <= 11) {
    currentTeamID = teamID; lastRaceTeamID = teamID;
    EEPROM.write(EEPROM_LAST_RACE, teamID);
  }

  if (completedRound >= 1 && completedRound <= 40) {
    EEPROM.write(EEPROM_LAST_RACE_ROUND, (uint8_t)completedRound);
    lastKnownFinishedRound = completedRound;
  }
  // The marker is valid only while that exact race is underway.  Retaining
  // it after finish made a later boot resume an old session as live (and is
  // especially unsafe when a new season reuses a round number).
  EEPROM.write(EEPROM_RACE_STARTED_ROUND, 0);
  EEPROM.write(EEPROM_RACE_ENDED_ROUND, 0);
  time_t noEndedTime = 0;
  EEPROM.put(EEPROM_RACE_ENDED_TIME, noEndedTime);
  f1RaceEndPending = false;
  
  // PATCH: store the actual finish-detection time exactly once for this
  // race. Duplicate finish events do not refresh the timestamp because only
  // firstTime reaches this block. Reboots/refreshes/mode toggles never write it.
  if (firstTime) {
    raceFinishedAtEpoch = time(nullptr);
    EEPROM.put(EEPROM_LAST_RACE_TIME, raceFinishedAtEpoch);
  }
  char shortGP[21] = {}; strncpy(shortGP, lastGPName, 20);
  char* g = strstr(shortGP, " Grand Prix"); if (g) *g = '\0';
  for (int i = 0; i < 20; i++) EEPROM.write(EEPROM_LAST_GP_NAME + i, shortGP[i]);
  EEPROM.commit();
  // PATCH: compute pendingWDC BEFORE setting status or triggering the
  // animation. It was previously computed after both, meaning the direct
  // updateStatus("FINISHED",...) call right below, AND
  // triggerRaceFinishAnimation()'s own pendingWDC check, would both see
  // the stale (pre-update) value on a race's actual first finish — i.e.
  // exactly the case that matters most.
  if (isFinalRound && !wdcConfirmed) pendingWDC = true;

  if (currentMode == MODE_LIVE)
    updateStatus(pendingWDC ? "WDC PENDING" : "FINISHED",
                 pendingWDC ? C_YELLOW      : C_GREEN);
  if (firstTime && !raceAnimationPlayedThisBoot && currentMode == MODE_LIVE)
    triggerRaceFinishAnimation(teamID >= 1 ? teamID : lastRaceTeamID);
  else if (firstTime && currentMode == MODE_LIVE)
    updateTeamDisplay(teamID >= 1 ? teamID : lastRaceTeamID, true);

  // PATCH: refetch the next race immediately so the countdown "resets"
  // right when we learn the race is over, instead of waiting for a
  // phase-based transition (raceStartEpoch is about to change, so phase
  // checks against it are no longer meaningful for "time since finish").
  if (firstTime) {
    time_t epochBefore = raceStartEpoch;
    fetchNextRaceFromJolpica();
    fetchSeasonTotal();
    // PATCH: previously set unconditionally, so a failed fetch here (e.g.
    // transient network hiccup right at race end) would falsely mark the
    // refetch as done and the loop() retry mechanism would never fire.
    // Only count it as done if we actually got a new epoch.
    nextRaceRefetched = (raceStartEpoch > 0 && raceStartEpoch != epochBefore);
    // PATCH: this is the critical gap — handleRaceFinished() is called from
    // BOTH the Pi's live "finished" push AND checkRaceFinishViaJolpica()'s
    // fallback, making it the one place every finish-detection path
    // actually converges. It never called checkSeasonRollover() before.
    // checkRaceFinishViaJolpica() only runs when the Pi HASN'T already set
    // raceFinished — so with a reliably-fast Pi, that fallback (and its
    // rollover check) may simply never fire in practice. Without this, a
    // device running continuously across a season boundary with a
    // perfectly working Pi would never detect the rollover at all, and
    // wdcConfirmed would stay stuck true from the old season indefinitely.
    // fetchNextRaceFromJolpica() sets currentRound = (next round - 1),
    // which — once the refetch succeeds — correctly equals the round that
    // JUST finished.
    // PATCH: guarded to currentRound >= 1. An external review raised a
    // theoretical concern: if fetchNextRaceFromJolpica() ever resolves to
    // "round 1 of next season" immediately after this season's finale,
    // currentRound would become (1 - 1) = 0, and checkSeasonRollover(0)
    // would fire prematurely — resetting isFinalRound/pendingWDC/
    // wdcConfirmed before the WDC-confirmation flow has had a chance to
    // run. I couldn't fully verify from here whether Jolpica's "current"
    // pointer actually behaves this way (Ergast's own FAQ suggests
    // "current" doesn't flip to the new season until that season's FIRST
    // race already has results, meaning /current/next.json should return
    // empty through the whole off-season rather than jumping ahead — but
    // I can't confirm this holds for Jolpica specifically without hitting
    // the live API, which I can't do from here). Round 0 isn't a real
    // round either way, so this guard is safe regardless of which theory
    // is correct: it simply skips acting on a round number that can't be
    // genuine, and waits for the next successful refetch — the fallback
    // in checkRaceFinishViaJolpica() (keyed off ACTUAL completed-race
    // data, never 0) will catch the real rollover regardless.
    if (nextRaceRefetched && currentRound >= 1) {
      checkSeasonRollover(currentRound);
      lastKnownFinishedRound = currentRound;
    }
    if (currentMode == MODE_LIVE) { drawMainScreen(); applyMode(currentMode); }
  }
}

void connectWiFi() {
  Serial.print("Connecting WiFi");
  WiFi.persistent(false); WiFi.setAutoReconnect(false);
  WiFi.mode(WIFI_STA); WiFi.disconnect(); delay(100);
  WiFi.config(
    IPAddress(192,168,1,55),   // static IP
    IPAddress(192,168,1,1),    // gateway
    IPAddress(255,255,255,0),  // subnet
    IPAddress(192,168,1,1),    // DNS — router as DNS resolver
    IPAddress(8,8,8,8)         // DNS2 — Google fallback
  );
  WiFi.begin(ssid, password);
  // WiFi association continues in the background. Blocking here previously
  // made the TFT and mode button appear frozen for up to 30 seconds whenever
  // the router briefly disappeared.
  Serial.println(" connection started");
}

void maintainWiFi() {
  if (millis() - lastWifiCheck > wifiRetry) {
    lastWifiCheck = millis();
    if (WiFi.status() != WL_CONNECTED) {
      f1Connected = false;
      updateStatus("WiFi Lost", C_RED);
      connectWiFi();
    }
  }
}

void sendToNano(int cmd) {
  if (!nanoReady) return;
  if (cmd < 0 || cmd > 255) return;
  nanoSerial.write((uint8_t)cmd);
  // CMD_PULSE is a periodic keepalive, not a diagnostic event. Logging it
  // every 2.5 seconds buries the much more important Jolpica poll/result
  // messages in the serial monitor.
  if (cmd != CMD_PULSE) Serial.printf("-> Nano: %d\n", cmd);
}

void checkButton() {
  bool state = digitalRead(BUTTON_PIN);
  if (state == HIGH) {
    if (buttonReleasedAt == 0) buttonReleasedAt = millis();
    if (buttonLatched && millis() - buttonReleasedAt >= 100) buttonLatched = false;
  } else {
    buttonReleasedAt = 0;
  }

  if (!buttonLatched && lastButtonState == HIGH && state == LOW) {
    if (millis() - lastDebounce > 300) {
      lastDebounce = millis();
      buttonLatched = true;
      if (seasonScreenActive) {
        seasonScreenActive = false; drawMainScreen(); applyMode(currentMode);
      } else {
        currentMode = (currentMode + 1) % MODE_COUNT;
        EEPROM.write(EEPROM_SAVED_MODE, currentMode); EEPROM.commit();
        // Finish replay is a boot-only event. Never resurrect it because the
        // user later cycles back into LIVE mode.
        applyMode(currentMode);
      }
    }
  }
  lastButtonState = state;
}

void applyMode(int mode) {
  if (seasonScreenActive) return;

  if (mode == MODE_DISPLAY) {
    // Always explicitly establish DISPLAY state on the Nano.
    sendToNano(CMD_DISPLAY);

    int d = wdcConfirmed && wdcTeamID >= 1
              ? wdcTeamID
              : (int)EEPROM.read(EEPROM_WDC_CHAMP);
    if (d < 1 || d > 11) d = lastRaceTeamID;

    updateTeamDisplay(d, false);
    if (wdcConfirmed) {
      char status[16];
      snprintf(status, sizeof(status), "%d CHAMPIONS!", displaySeasonYear());
      updateStatus(status, C_YELLOW);
    } else {
      updateStatus("DEFENDING", C_YELLOW);
    }
    updateModeDisplay();
    // If this boot began in another mode, entering DISPLAY is the one
    // permitted opportunity to play the confirmed season celebration.
    if (wdcConfirmed && (!isFinalRound || wdcValidationDoneThisBoot) &&
        !seasonAnimationPlayedThisBoot)
      triggerSeasonEndCelebration(d);
    return;
  }

  if (mode == MODE_LIVE) {
    lastSentTeam = -1;

    if (currentTeamID < 1 || currentTeamID > 11)
      currentTeamID = lastRaceTeamID;

    // Always explicitly establish LIVE team state on the Nano.
    sendToNano(currentTeamID);
    lastSentTeam = currentTeamID;

    updateTeamDisplay(currentTeamID, true);
    updateModeDisplay();

    // Pulse only while the race is actually live; never after finish.
    if ((raceIsLive && !raceFinished) && !raceFinished)
      sendToNano(CMD_PULSE);

    int livePhase = getRacePhase();
    if      (raceFinished && pendingWDC)        updateStatus("WCC PENDING", C_YELLOW);
    else if (raceFinished)                      updateStatus("FINISHED",    C_GREEN);
    else if (raceIsLive && !raceFinished)        updateStatus("LIVE",        C_GREEN);
    else if (raceSunday)                        updateStatus("RACE TODAY",  C_YELLOW);
    else if (raceCancelled)                     updateStatus("CANCELLED",   C_RED);
    else                                        updateStatus("NO RACE",     C_GREY);

    updateInfoLine();
    return;
  }

  int teamID = mode - 1;

  // Team modes always establish their own LED colour explicitly.
  sendToNano(teamID);
  updateTeamDisplay(teamID, false);
  updateStatus(teamNames[teamID], teamTFTColor[teamID]);
  updateModeDisplay();
}

const char* getModeName(int mode) {
  switch (mode) {
    case MODE_DISPLAY:  return "DISPLAY";
    case MODE_LIVE:     return "LIVE";
    case MODE_FERRARI:  return "FERRARI";
    case MODE_ALPINE:   return "ALPINE";
    case MODE_ASTON:    return "ASTON MR";
    case MODE_HAAS:     return "HAAS";
    case MODE_AUDI:     return "AUDI";
    case MODE_CADILLAC: return "CADILLAC";
    case MODE_MCLAREN:  return "McLAREN";
    case MODE_MERCEDES: return "MERCEDES";
    case MODE_RBULLS:   return "RB";
    case MODE_REDBULL:  return "RED BULL";
    case MODE_WILLIAMS: return "WILLIAMS";
    default:            return "LIVE";
  }
}

void checkLightsOutCountdown() {
  // Lights-out is deliberately NOT driven by the Jolpica scheduled start
  // time. Broadcast timing can differ from the live race start, and the
  // direct F1 SignalR SessionStatus=Started event is the authoritative
  // trigger while the NodeMCU is powered on. If the board reboots after the
  // race has already started, fetchNextRaceFromJolpica() marks
  // lightsOutTriggered=true so the animation is not replayed; the normal
  // 255 pulse resumes instead.
}

// Keep display I/O out of the WebSocket callback.  Each loop pass draws one
// frame only, so Wi-Fi, the watchdog and the button remain serviced.
void startLightsOutAnimation(const char* statusText, uint16_t statusColor) {
  if (lightsOutAnimationActive) return;

  lightsOutStatusText = statusText;
  lightsOutStatusColor = statusColor;
  lightsOutAnimationActive = true;
  lightsOutAnimationStep = 1;  // first red frame is drawn now
  lightsOutAnimationChangedAt = millis();
  sendToNano(CMD_LIGHTS_OUT);
  tft.fillScreen(C_RED);
  Serial.println("F1: non-blocking lights-out animation started.");
}

void serviceLightsOutAnimation() {
  if (!lightsOutAnimationActive) return;
  if (millis() - lightsOutAnimationChangedAt < 150) return;

  if (lightsOutAnimationStep < 10) {
    // Steps 1,3,5... are black; 2,4,6... are red.
    tft.fillScreen((lightsOutAnimationStep & 1) ? C_BLACK : C_RED);
    ++lightsOutAnimationStep;
    lightsOutAnimationChangedAt = millis();
    return;
  }

  lightsOutAnimationActive = false;
  drawMainScreen();
  updateStatus(lightsOutStatusText, lightsOutStatusColor);
  f1SwitchToTopThreeOnly = true;
  Serial.println("F1: lights-out animation complete; switching to TopThree.");
}

// SignalR callbacks must stay allocation- and I/O-light on ESP8266.  Apply
// persistent state, TFT work and Nano commands here from the main loop.
void serviceF1RaceTransitions() {
  if (f1StartRequested) {
    f1StartRequested = false;
    if (currentRaceRound <= 0 || currentRaceStartEpoch <= 0 || raceFinished) return;

    // First actual green-flag event of round 1 ends the off-season champion
    // presentation.  Do not clear it merely because next year's calendar
    // became available.
    if (seasonScreenActive) {
      seasonScreenActive = false;
      if (currentRaceRound == 1 && lastKnownFinishedRound >= totalRounds) {
        checkSeasonRollover(0);
        lastKnownFinishedRound = 0;
        EEPROM.write(EEPROM_LAST_RACE_ROUND, 0);
      }
    }

    EEPROM.write(EEPROM_RACE_STARTED_ROUND, (uint8_t)currentRaceRound);
    EEPROM.write(EEPROM_RACE_ENDED_ROUND, 0);
    time_t noEndedTime = 0;
    EEPROM.put(EEPROM_RACE_ENDED_TIME, noEndedTime);
    EEPROM.write(EEPROM_SAVED_MODE, MODE_LIVE);
    EEPROM.commit();

    currentMode = MODE_LIVE;
    f1RaceActive = true;
    raceIsLive = true;
    gettingReadyDisplayed = false;
    raceSunday = true;
    raceCancelled = false;
    lightsOutTriggered = true;
    f1FinishReported = false;
    f1FinishCheckRequested = false;
    f1RaceEndPending = false;
    f1CurrentLeader = "";

    Serial.printf("F1: persisted RACE STARTED round=%d\n", currentRaceRound);
    startLightsOutAnimation("LIVE", C_GREEN);
  }

  if (f1CheckeredRequested) {
    f1CheckeredRequested = false;
    if (currentRaceRound <= 0 || raceFinished) return;

    EEPROM.write(EEPROM_RACE_ENDED_ROUND, (uint8_t)currentRaceRound);
    time_t endedNow = time(nullptr);
    if (endedNow > 1700000000) EEPROM.put(EEPROM_RACE_ENDED_TIME, endedNow);
    EEPROM.commit();

    raceIsLive = false;
    f1RaceActive = false;
    f1RaceEndPending = true;
    f1FinishCheckRequested = true;
    if (currentMode == MODE_LIVE) {
      // The official F1 terminal status is sufficient to show the checkered
      // sequence immediately. Jolpica remains responsible only for formal
      // P1–P3/result confirmation in the background.
      triggerRaceFinishAnimation(currentTeamID);
    }
    Serial.println("F1: race ended; checkered played, awaiting Jolpica result.");
  }
}

bool raceFinishedRecently() {
  time_t stored; EEPROM.get(EEPROM_LAST_RACE_TIME, stored);
  time_t now = time(nullptr);
  if (stored < 1700000000 || stored > now) return false;
  return difftime(now, stored) < 43200;
}

bool seasonFinishedRecently() {
  time_t stored; EEPROM.get(EEPROM_SEASON_TIME, stored);
  time_t now = time(nullptr);
  if (stored < 1700000000 || stored > now) return false;
  return difftime(now, stored) < 43200;
}

int getTeamID(String team) {
  team.toLowerCase();
  team.trim();

  if (team.indexOf("ferrari") >= 0)       return TEAM_FERRARI;
  if (team.indexOf("alpine") >= 0)        return TEAM_ALPINE;
  if (team.indexOf("aston") >= 0)         return TEAM_ASTON;
  if (team.indexOf("haas") >= 0)          return TEAM_HAAS;
  if (team.indexOf("audi") >= 0)          return TEAM_AUDI;
  if (team.indexOf("cadillac") >= 0)      return TEAM_CADILLAC;
  if (team.indexOf("mclaren") >= 0)       return TEAM_MCLAREN;
  if (team.indexOf("mercedes") >= 0)      return TEAM_MERCEDES;
  if (team.indexOf("racing bulls") >= 0)  return TEAM_RACINGBULLS;
  if (team.indexOf("rb f1 team") >= 0)    return TEAM_RACINGBULLS;
  if (team.indexOf("visa cash app racing bulls") >= 0) return TEAM_RACINGBULLS;
  if (team.indexOf("vcarb") >= 0)          return TEAM_RACINGBULLS;
  if (team.indexOf("rb f1 team") >= 0)     return TEAM_RACINGBULLS;
  if (team.indexOf("visa cash app racing bulls") >= 0) return TEAM_RACINGBULLS;
  if (team.indexOf("vcarb") >= 0)            return TEAM_RACINGBULLS;
  if (team.indexOf("red bull") >= 0)      return TEAM_REDBULL;
  if (team.indexOf("redbull") >= 0)       return TEAM_REDBULL;
  if (team.indexOf("williams") >= 0)      return TEAM_WILLIAMS;

  return 0;
}

// ============================================================
//  INTEGRATED F1 SIGNALR IMPLEMENTATION
// ============================================================

bool negotiateIntegratedF1() {
  Serial.println("F1: Negotiating...");

  WiFiClientSecure secureClient;
  secureClient.setInsecure();
  // Formula 1's negotiation response and TLS records can exceed the tiny
  // buffers previously used here, which surfaced on the ESP8266 as HTTP -5
  // (connection lost) while the same endpoint was otherwise reachable.
  secureClient.setBufferSizes(2048, 1024);
  secureClient.setTimeout(5000);

  HTTPClient https;

  const char* responseHeaders[] = { "Set-Cookie" };
  https.collectHeaders(responseHeaders, 1);

  if (!https.begin(secureClient, F1_NEGOTIATE_URL)) {
    Serial.println("F1: HTTPS begin failed.");
    return false;
  }

  https.setTimeout(5000);
  https.setReuse(false);
  https.addHeader("Content-Type", "application/json");
  https.addHeader("Origin", "https://www.formula1.com");
  https.addHeader("User-Agent", "Mozilla/5.0");
  https.addHeader("Accept-Encoding", "identity");

  int status = https.POST("{}");
  Serial.printf("F1 negotiate HTTP: %d\n", status);

  if (status != HTTP_CODE_OK) {
    https.end();
    return false;
  }

  String setCookie = https.header("Set-Cookie");
  int cookieStart = setCookie.indexOf("AWSALBCORS=");

  if (cookieStart < 0) {
    Serial.println("F1: AWSALBCORS cookie missing.");
    https.end();
    return false;
  }

  cookieStart += strlen("AWSALBCORS=");
  int cookieEnd = setCookie.indexOf(';', cookieStart);
  if (cookieEnd < 0) cookieEnd = setCookie.length();

  f1AwsCookie = setCookie.substring(cookieStart, cookieEnd);

  String response = https.getString();
  https.end();

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, response);

  if (err) {
    Serial.printf("F1 negotiation JSON error: %s\n", err.c_str());
    return false;
  }

  f1ConnectionToken = doc["connectionToken"].as<String>();

  if (f1ConnectionToken.length() == 0) {
    Serial.println("F1: no connection token.");
    return false;
  }

  Serial.println("F1: negotiation OK.");
  Serial.println("F1: AWSALBCORS received.");
  return true;
}

bool connectIntegratedF1() {
  if (!shouldConnectIntegratedF1()) return false;
  if (f1AwsCookie.length() == 0 ||
      f1ConnectionToken.length() == 0) {
    return false;
  }

  uint16_t maxBlock = ESP.getMaxFreeBlockSize();
  uint16_t freeHeap = ESP.getFreeHeap();
  Serial.printf("F1: heap before WSS connect = %u maxBlock=%u\n", freeHeap, maxBlock);
  if (maxBlock < 10000 || freeHeap < 18000) {
    Serial.println("F1: WSS connect deferred — insufficient heap.");
    return false;
  }

  // A failed/closed TLS socket can leave the ArduinoWebsockets client with
  // stale transport state. Explicitly stop it before every fresh handshake.
  f1WebSocket.close();
  delay(50);
  f1WebSocket.addHeader(
    "Cookie",
    "AWSALBCORS=" + f1AwsCookie
  );
  f1WebSocket.addHeader("Origin", "https://www.formula1.com");
  f1WebSocket.addHeader("User-Agent", "Mozilla/5.0");

  String path = "/signalrcore?id=" + f1ConnectionToken;

  Serial.print("F1: Opening SignalR WebSocket: ");
  Serial.println(path);

  bool result = f1WebSocket.connectSecure(
    F1_HOST,
    443,
    path
  );

  if (!result) {
    Serial.println("F1: WebSocket connection failed.");
    f1Connected = false;
    return false;
  }

  Serial.println("F1: WebSocket connected.");
  return true;
}

// Promote the already-fetched NEXT GP to CURRENT only when its scheduled
// start time has actually arrived. This is the only automatic transition
// from between-races -> live, and it never runs while test mode is active.
static void promoteScheduledRaceIfStarted() {
  if (raceFinished) return;
  if (currentRaceStartEpoch > 0 && currentRaceRound > 0) return;
  if (scheduledRound <= 0 || raceStartEpoch <= 0) return;
  if (scheduledRound != lastKnownFinishedRound + 1) return;

  time_t now = time(nullptr);
  if (now < raceStartEpoch) return;

  strncpy(currentRaceName, raceName, sizeof(currentRaceName) - 1);
  currentRaceName[sizeof(currentRaceName) - 1] = '\0';
  currentRaceStartEpoch = raceStartEpoch;
  currentRaceRound = scheduledRound;

  int startedRound = EEPROM.read(EEPROM_RACE_STARTED_ROUND);
  int endedRound = EEPROM.read(EEPROM_RACE_ENDED_ROUND);

  // Reaching the scheduled start does not itself trigger lights-out.
  // SessionStatus=Started remains authoritative.
  raceSunday = true;
  raceFinished = false;
  raceCancelled = false;

  if (endedRound == currentRaceRound) {
    f1RaceEndPending = true;
    f1FinishCheckRequested = true;
    raceIsLive = false;
    f1RaceActive = false;
    lightsOutTriggered = true;
    Serial.printf("F1: scheduled race is ended; awaiting Jolpica result for round %d\n", currentRaceRound);
  } else if (startedRound == currentRaceRound) {
    raceIsLive = true;
    f1RaceActive = true;
    lightsOutTriggered = true;
    Serial.printf("F1: scheduled race resumed live -> %s | round %d (Started already persisted)\n",
                  currentRaceName, currentRaceRound);
  } else {
    raceIsLive = false;
    f1RaceActive = false;
    lightsOutTriggered = false;
    Serial.printf("F1: scheduled race reached start -> %s | round %d; waiting for SessionStatus=Started\n",
                  currentRaceName, currentRaceRound);
  }
}

bool shouldConnectIntegratedF1() {
  if (WiFi.status() != WL_CONNECTED) return false;

  // Once the current race is finished, its WSS stays closed.
  if (raceFinished || f1RaceEndPending) return false;

  time_t now = time(nullptr);
  int startedRound = EEPROM.read(EEPROM_RACE_STARTED_ROUND);

  // ------------------------------------------------------------
  // CURRENT RACE
  // ------------------------------------------------------------
  if (currentRaceRound > 0 && currentRaceStartEpoch > 0) {
    // Race has started.
    // If Started was already persisted, we only need TopThree.
    // If not, we still connect so SessionStatus can trigger lights-out.
    if (now >= currentRaceStartEpoch) {
      return true;
    }

    // Race has not started yet: only connect during T-6h.
    if (startedRound != currentRaceRound &&
        now >= currentRaceStartEpoch - 21600) {
      return true;
    }
  }

  // ------------------------------------------------------------
  // NEXT SCHEDULED RACE
  // ------------------------------------------------------------
  // lastKnownFinishedRound is the single authoritative completed-round
  // counter. It is updated by every finish path, so continuous uptime can
  // advance from race N to N+1 without requiring a reboot.
  // Before prepareScheduledRaceForWSS() has copied it into currentRace*,
  // allow the socket during the six-hour pre-race window.
  if (scheduledRound > 0 && raceStartEpoch > 0 &&
      scheduledRound == lastKnownFinishedRound + 1 &&
      startedRound != scheduledRound) {
    if (now >= raceStartEpoch - 21600) {
      return true;
    }
  }

  return false;
}

void stopIntegratedF1() {
  if (f1Connected) {
    f1WebSocket.close();
  }
  f1Connected = false;
  f1RaceActive = false;
  f1SessionStartedPending = false;
  f1ConnectionToken = "";
  f1AwsCookie = "";
}

bool startIntegratedF1() {
  // This is a second hard gate in addition to every caller. No accidental
  // caller can negotiate TLS/WSS outside a real race.
  if (!shouldConnectIntegratedF1()) {
    Serial.printf("F1: WSS start refused — no live race/test. heap=%u\n",
                  ESP.getFreeHeap());
    return false;
  }

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("F1: WiFi not connected.");
    return false;
  }

  f1ConnectionToken = "";
  f1AwsCookie = "";
  f1Connected = false;

  if (!negotiateIntegratedF1()) {
    return false;
  }

  return connectIntegratedF1();
}


String liveLeaderLabel() {
  String gp = String(currentRaceName);
  gp.trim();

  if (gp.length() == 0) {
    gp = String(raceName);
    gp.trim();
  }

  if (gp.length() > 0) {
    return "Leading " + gp + " GP Now:";
  }

  return "Leading the Race Now:";
}

void prepareScheduledRaceForWSS() {
  if (scheduledRound <= 0 || raceStartEpoch <= 0) return;
  if (currentRaceRound > 0 && currentRaceStartEpoch > 0) return;

  time_t now = time(nullptr);

  if (now < raceStartEpoch - 21600) return;
  if (now >= raceStartEpoch) return;

  if (scheduledRound != lastKnownFinishedRound + 1) return;

  strncpy(currentRaceName, raceName, sizeof(currentRaceName) - 1);
  currentRaceName[sizeof(currentRaceName) - 1] = '\0';

  currentRaceStartEpoch = raceStartEpoch;
  currentRaceRound = scheduledRound;

  // IMPORTANT: this is only WSS preparation.
  // The race is NOT live yet.
  raceIsLive = false;
  // Preserve raceSunday if it was already established by the race phase;
  // this function only prepares the CURRENT race for the pre-start WSS.
  f1RaceActive = false;
  raceFinished = false;
  raceCancelled = false;

  Serial.printf(
    "F1: prepared current race for WSS — %s | round %d | T-6h window\n",
    currentRaceName,
    currentRaceRound
  );
}

void applyF1Leader(String team) {
  team.trim();

  if (team.length() == 0 || raceFinished) return;

  int teamID = getTeamID(team);

  if (teamID < 1 || teamID > 11) {
    Serial.print("F1: unknown constructor: ");
    Serial.println(team);
    return;
  }

  // TopThree is the authoritative live-leader feed for this device.
  // Do not require SessionInfo: we intentionally subscribe only to TopThree
  // to keep the ESP8266 heap stable. The locally known race window determines
  // whether this is the present race.
  // IMPORTANT: raceName/raceStartEpoch describe the NEXT scheduled GP.
  // During a live race, Jolpica may already have advanced those fields to
  // the following GP. Therefore getRacePhase() cannot be used here.
  // currentRaceStartEpoch/currentRaceRound describe the race actually in
  // progress.
  // TopThree never starts the race. SessionStatus=Started does that.
  // This also prevents a pre-race TopThree snapshot from causing the pulse.
  if (!f1RaceActive || !raceIsLive || currentRaceRound <= 0) {
    f1CurrentLeader = team;
    Serial.println("F1: no current live race — P1 remembered, not displayed.");
    return;
  }

  f1RaceActive = true;

  bool changed = (team != f1CurrentLeader);
  f1CurrentLeader = team;

  raceSunday = true;
  raceIsLive = true;
  raceCancelled = false;
  currentTeamID = teamID;

  if (changed) {
    Serial.println();
    Serial.println("***** DIRECT F1 P1 CHANGE *****");
    Serial.print("New: ");
    Serial.println(team);
    Serial.println("*******************************");

    // Redraw and send serial/Nano data only on an actual leader change.
    // TopThree snapshots arrive repeatedly; repainting the TFT for each one
    // was the race-day 5-second stutter.
    updateTeamDisplay(teamID, true);
    updateInfoLine();
    // The Nano's visible state can be stale after a reconnect or an
    // interrupted lights-out sequence even when lastSentTeam is current.
    // A confirmed P1 change must therefore always establish its colour and
    // pulse state explicitly.
    sendToNano(teamID);
    lastSentTeam = teamID;
    sendToNano(CMD_PULSE);
    updateStatus("LIVE", C_GREEN);
  }
}

void processF1SessionInfo(String data) {
  // SessionInfo and SessionStatus are separate F1 SignalR topics. SessionInfo
  // supplies the session identity/type; SessionStatus supplies Started,
  // Finished, Finalised, etc. Keep this parser lightweight.
  data.replace(String(char(0x1E)), "");

  int sessionInfoPos = data.indexOf("\"SessionInfo\"");
  if (sessionInfoPos < 0) return;

  int typePos = data.indexOf("\"Type\":\"", sessionInfoPos);
  if (typePos < 0) return;
  typePos += 8;

  int typeEnd = data.indexOf('"', typePos);
  if (typeEnd <= typePos) return;

  f1SessionType = data.substring(typePos, typeEnd);
  f1SessionType.trim();

  Serial.print("F1 Session Type: ");
  Serial.println(f1SessionType);

  // Do not let a Started snapshot from practice or qualifying leak into a
  // later Race SessionInfo update.
  if (f1SessionType != "Race") {
    f1SessionStartedPending = false;
  }

  // SessionStatus can arrive before SessionInfo in a snapshot. If a Race
  // Started signal was already seen, complete that transition now.
  if (f1SessionStartedPending && f1SessionType == "Race") {
    f1SessionStartedPending = false;
    processF1SessionStatus("{\"SessionStatus\":{\"Status\":\"Started\"}}");
  }
}

void processF1SessionStatus(String data) {
  data.replace(String(char(0x1E)), "");

  int sessionStatusPos = data.indexOf("\"SessionStatus\"");
  if (sessionStatusPos < 0) return;

  int statusPos = data.indexOf("\"Status\":\"", sessionStatusPos);
  if (statusPos < 0) {
    statusPos = data.indexOf("\"SessionStatus\":\"", sessionStatusPos);
    if (statusPos >= 0) statusPos += 17;
  } else {
    statusPos += 10;
  }
  if (statusPos < 0) return;

  int statusEnd = data.indexOf('\"', statusPos);
  if (statusEnd <= statusPos) return;

  String status = data.substring(statusPos, statusEnd);
  status.trim();

  Serial.print("F1 SessionStatus: ");
  Serial.println(status);

  // Once this race's Started event has been persisted, SessionStatus is no
  // longer needed. Ignore later Started snapshots/messages for this round.
  if (status == "Started" && currentRaceRound > 0 &&
      EEPROM.read(EEPROM_RACE_STARTED_ROUND) == currentRaceRound) {
    Serial.printf("F1: Started already persisted for round %d; ignoring SessionStatus.\n",
                  currentRaceRound);
    return;
  }

  // A live F1 finish is an immediate UI/refresh hint, never an official race
  // result. Defer the HTTPS call to loop() so the WebSocket callback remains
  // short and cannot starve Wi-Fi or the watchdog.
  // The live feed has used all three terminal labels in practice. "Ends" is
  // only a hint: Jolpica still has to confirm the matching round before any
  // winner, animation or socket shutdown occurs.
  if ((status == "Ends" || status == "Finished" || status == "Finalised") &&
      f1RaceActive && raceIsLive && !raceFinished) {
    if (!f1FinishReported) {
      f1FinishReported = true;
      f1RaceEndPending = true;
      f1CheckeredRequested = true;
      // Stop live processing immediately; persistence, Nano and TFT work are
      // deliberately deferred to serviceF1RaceTransitions() in loop().
      raceIsLive = false;
      f1RaceActive = false;
      Serial.println("F1: race ended; checkered queued.");
    }
    return;
  }

  // Only Race/Started can trigger lights-out. Other statuses have no effect
  // on the race lifecycle until Jolpica confirms an official result.
  if (status != "Started") return;

  if (f1SessionType.length() == 0) {
    f1SessionStartedPending = true;
    Serial.println("F1: Started received before SessionInfo; waiting for Race identity...");
    return;
  }

  if (f1SessionType != "Race") {
    f1SessionStartedPending = false;
    Serial.println("F1: non-race Started ignored.");
    return;
  }

  f1SessionStartedPending = false;

  if (currentRaceRound <= 0 || currentRaceStartEpoch <= 0) {
    Serial.println("F1: Started ignored — no current race is tracked.");
    return;
  }

  int storedStartedRound = EEPROM.read(EEPROM_RACE_STARTED_ROUND);

  // Already persisted: this is a duplicate or a reconnect snapshot. Never
  // replay lights-out. It is still enough to restore the live state.
  if (storedStartedRound == currentRaceRound) {
    Serial.printf(
      "F1: SessionStatus=Started already recorded for round %d; lights-out suppressed.\n",
      currentRaceRound
    );

    f1RaceActive = true;
    raceIsLive = true;
    raceSunday = true;
    raceFinished = false;
    raceCancelled = false;
    lightsOutTriggered = true;
    return;
  }

  // The callback intentionally only queues this state change. Flash writes,
  // TFT SPI and Nano serial traffic here were the likely source of the
  // post-lights-out ESP8266 reset observed during Brazil.
  if (!f1StartRequested) {
    f1StartRequested = true;
    Serial.println("F1: Race/Started received; lights-out queued.");
  }
}

void processF1TopThree(String data) {
  // Avoid ArduinoJson here. TopThree frames contain a large amount of driver
  // metadata and parsing the entire frame was contributing to ESP8266 heap
  // exhaustion. Crucially, SignalR may send a delta for P2 or P3 only, so
  // the first Team field is not necessarily the race leader.
  int linesPos = data.indexOf("\"Lines\"");
  if (linesPos < 0) return;

  // Accept a frame only when it contains the P1 line. If a partial P2/P3
  // frame arrives, preserve the last known leader instead of guessing. F1
  // also sends sparse updates keyed by zero-based line index, where "0" is
  // P1 and Position is omitted because it did not change.
  int p1Pos = data.indexOf("\"Position\":\"1\"", linesPos);
  if (p1Pos < 0) p1Pos = data.indexOf("\"Position\":1", linesPos);
  if (p1Pos < 0) p1Pos = data.indexOf("\"0\":{", linesPos);
  if (p1Pos < 0) {
    Serial.println("F1: TopThree delta has no P1; leader unchanged.");
    return;
  }

  // The normal snapshot is keyed 0/1/2. Extract only short call-signs and
  // P1's constructor from that already-received frame; never deserialize the
  // large live payload or subscribe to another topic.
  updateLiveTopThreeTicker(data, linesPos, p1Pos);

  int teamPos = data.indexOf("\"Team\":\"", p1Pos);
  if (teamPos < 0) return;
  teamPos += 8;

  int end = data.indexOf('\"', teamPos);
  if (end <= teamPos) return;

  applyF1Leader(data.substring(teamPos, end));
}

void updateLiveTopThreeTicker(const String &data, int linesPos, int p1Pos) {
  const char* keys[] = { "\"0\":{", "\"1\":{", "\"2\":{" };
  char* tlas[] = { liveP1Tla, liveP2Tla, liveP3Tla };

  for (uint8_t i = 0; i < 3; ++i) {
    int linePos = data.indexOf(keys[i], linesPos);
    if (linePos < 0) continue; // sparse delta: preserve the known entry
    int nextLine = (i < 2)
      ? data.indexOf(keys[i + 1], linePos + 4)
      : data.indexOf("\"3\":{", linePos + 4);
    int tlaPos = data.indexOf("\"Tla\":\"", linePos);
    if (tlaPos < 0 || (nextLine >= 0 && tlaPos > nextLine)) continue;
    tlaPos += 7;
    int tlaEnd = data.indexOf('"', tlaPos);
    if (tlaEnd <= tlaPos) continue;
    String tla = data.substring(tlaPos, tlaEnd);
    tla.toUpperCase();
    strncpy(tlas[i], tla.c_str(), 3);
    tlas[i][3] = '\0';

    if (i == 0) {
      int teamPos = data.indexOf("\"Team\":\"", linePos);
      if (teamPos >= 0 && (nextLine < 0 || teamPos < nextLine)) {
        teamPos += 8;
        int teamEnd = data.indexOf('"', teamPos);
        if (teamEnd > teamPos) {
          String team = data.substring(teamPos, teamEnd);
          strncpy(liveP1Team, team.c_str(), sizeof(liveP1Team) - 1);
          liveP1Team[sizeof(liveP1Team) - 1] = '\0';
        }
      }
    }
  }

  if (raceIsLive && !raceFinished) buildLiveTopThreeMarquee();
}

void f1OnMessage(WebsocketsMessage message) {
  String data = message.data();

  if (data.length() == 0) return;
  if (data == "{}") return;

  // A SignalR frame can contain more than one topic (notably the initial
  // subscription snapshot). Route every topic present; do not return after
  // the first match.
  if (data.indexOf("\"SessionInfo\"") >= 0) {
    processF1SessionInfo(data);
  }

  if (data.indexOf("\"SessionStatus\"") >= 0) {
    processF1SessionStatus(data);
  }

  if (data.indexOf("\"TopThree\"") >= 0) {
    processF1TopThree(data);
  }
}
void f1OnEvent(WebsocketsEvent event, String data) {
  if (event == WebsocketsEvent::ConnectionOpened) {
    Serial.println();
    Serial.println("=== DIRECT F1 WEBSOCKET CONNECTED ===");

    f1Connected = true;
    f1SessionType = "";
    f1SessionStartedPending = false;

    String handshake =
      "{\"protocol\":\"json\",\"version\":1}";
    handshake += char(0x1E);
    f1WebSocket.send(handshake);
    delay(100);

    int startedRound = EEPROM.read(EEPROM_RACE_STARTED_ROUND);
    bool needSessionStatus =
      (currentRaceRound > 0 && startedRound != currentRaceRound);

    // Before lights-out, subscribe only to SessionStatus + SessionInfo.
    // Afterwards TopThree drives the leader while SessionStatus supplies a
    // finish hint; Jolpica remains the sole official result source.
    String subscribe;
    if (needSessionStatus) {
      subscribe =
        "{\"type\":1,"
        "\"target\":\"Subscribe\","
        "\"arguments\":[[\"SessionStatus\",\"SessionInfo\"]],"
        "\"invocationId\":\"1\"}";
      Serial.println("F1: subscribing SessionStatus + SessionInfo (no TopThree yet)...");
    } else {
      subscribe =
        "{\"type\":1,"
        "\"target\":\"Subscribe\","
        "\"arguments\":[[\"TopThree\",\"SessionStatus\"]],"
        "\"invocationId\":\"1\"}";
      Serial.println("F1: subscribing TopThree + SessionStatus...");
    }

    subscribe += char(0x1E);
    f1WebSocket.send(subscribe);
  }

  else if (event == WebsocketsEvent::ConnectionClosed) {
    Serial.println("=== DIRECT F1 WEBSOCKET CLOSED ===");
    f1Connected = false;
    f1ConnectionToken = "";
    f1AwsCookie = "";
    // Force a completely fresh negotiate on the next reconnect.
    f1WebSocket.close();
  }

  else if (event == WebsocketsEvent::GotPing) {
    Serial.println("F1 PING");
  }

  else if (event == WebsocketsEvent::GotPong) {
    Serial.println("F1 PONG");
  }
}
