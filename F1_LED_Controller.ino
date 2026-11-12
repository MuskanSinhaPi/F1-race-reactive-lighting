// ============================================================
//  F1 NodeMCU — PRODUCTION (patched)
//
//  Push format from Pi:
//    GET /update?team=X&status=Y
//                [&gp=Z]
//                [&wdc_team=A&wdc_status=projected|confirmed]
//
//  Display modes:
//    LIVE    — last race P1 colour (Jolpica on boot, live push during race)
//              idle/delay/cancel/postponed/scheduled = lastRaceTeamID colour
//    DISPLAY — WDC driver's constructor (defending champion)
//              label: "DEFENDING WDC" normally, "WDC CHAMPION" when confirmed
//              status: "DEFENDING" normally, "CHAMPIONS!" when confirmed
//    Team    — fixed team colour, no live updates
//
//  Final race flow:
//    1. Race finishes → checkered animation with RACE WINNER colour
//    2. Main screen, status = "WDC:[team]?" (projection from Pi)
//    3. Pi polls Jolpica every 2 min → status cycles "WDC PENDING"
//    4. WDC confirmed push → gold season end screen (WDC driver's team)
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
//  PATCH (this revision):
//    4. Jolpica filter documents use ArduinoJson v7 dynamic JsonDocument
//       storage; the filters are deliberately limited to only the fields
//       consumed by each request to keep heap usage low.
//    5. Race-finish detection (animation, WDC pending flow) previously
//       depended 100% on a live push from the Pi. If the Pi never sent
//       "status=finished" (crash, WiFi drop, etc.), nothing downstream
//       ever fired — regardless of what Jolpica knew. Added
//       checkRaceFinishViaJolpica(), polled autonomously from loop()
//       during the post-race window, as a Pi-independent fallback that
//       triggers the same handleRaceFinished()/animation path.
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
//       the moment the next race is confirmed live (Pi "live"/"scheduled"
//       push, direct F1 WebSocket leader, or fetchNextRaceFromJolpica()
//       discovering the immediate-next round has already started — the
//       last of which now also explicitly clears raceFinished, since
//       previously nothing did).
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

const char* ssid     = "Muskan_2.4 G";
const char* password = "8527245177";

unsigned long lastWifiCheck   = 0;
unsigned long lastClockUpdate = 0;
unsigned long lastNTPSync     = 0;
const unsigned long wifiRetry    =  30000;
const unsigned long clockRefresh =   1000;
const unsigned long ntpResync    = 1800000;

// PATCH: autonomous Jolpica fallback timing
unsigned long lastJolpicaPoll        = 0;
const unsigned long jolpicaPollInterval = 120000; // 2 min while a race is live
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

// PATCH: handles a WDC-confirmed push arriving before raceFinished is true
// — either because it's bundled in the SAME push as status=finished (which
// was being processed in the wrong order: celebration before the checkered
// flag), or because it genuinely arrives out of order on the network. The
// confirmation is captured here and only acted on once handleRaceFinished()
// actually runs, guaranteeing checkered-flag-then-gold-screen ordering
// either way, instead of silently dropping an early confirmation.
bool wdcConfirmationPending = false;
int pendingConfirmedTeamID = 0;
int pendingJolpicaWDC = 0;
int pendingJolpicaWDCPolls = 0;

// PATCH: one-shot (with retry) refetch of the next race once the previous
// one is fully wrapped up (phase 4), so raceStartEpoch/raceName/currentRound
// don't stay pinned to a race that already happened.
bool nextRaceRefetched = false;
unsigned long lastNextRaceRefetchAttempt = 0;
const unsigned long nextRaceRefetchRetryInterval = 300000; // retry every 5 min until it succeeds
time_t raceFinishedAtEpoch = 0; // PATCH: independent of raceStartEpoch — see handleRaceFinished()

// ============================================================
//  LOCAL HARDWARE TEST MODE
// ============================================================
// These tests are transient by default: they exercise the real Nano/TFT/LED
// paths without changing EEPROM or the real race schedule.  /test/finish?persist=1
// is the explicit opt-in for exercising the real persistent finish path.
bool testModeActive = false;
bool testSnapshotValid = false;
// True only while /test/session is feeding synthetic SignalR frames.
bool testSignalRSimulation = false;
// EEPROM values captured before the first transient test operation.
uint8_t testSavedLastRaceEEPROM = 0;
uint8_t testSavedLastRaceRoundEEPROM = 0;
time_t testSavedLastRaceTimeEEPROM = 0;
bool testEEPROMSnapshotValid = false;
bool testRaceIsLive = false;
bool testRaceFinished = false;
bool testRaceSunday = false;
bool testRaceCancelled = false;
bool testLightsOutTriggered = false;
int testCurrentTeamID = 7;
int testLastRaceTeamID = 7;
char testCurrentRaceName[64] = "";
time_t testCurrentRaceStartEpoch = 0;
time_t testRaceStartEpoch = 0;
char testRaceName[64] = "";
int testCurrentRound = -1;
int testScheduledRound = -1;
bool testSeasonScreenActive = false;

void testSaveState();
void testRestoreState();
void testResetToProductionState();
void testEnterLive(int teamID);
void testFinishTransient(int teamID);
void testLightsOut();
void testWDCProjected(int teamID);
void testWDCConfirmed(int teamID);
void sendTestResponse(WiFiClient &client, int code, const String &body, const char* contentType = "text/plain");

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
#define EEPROM_TOTAL_ROUNDS      34  // PATCH: persist season length across power cycles
#define EEPROM_MAGIC             0xA5
#define EEPROM_LAST_RACE_ROUND   35
#define EEPROM_RACE_STARTED_ROUND 39

#define EEPROM_TEST_STATE       36
#define EEPROM_TEST_LEADER      37
#define EEPROM_TEST_MAGIC       0x5A

#define TEST_STATE_NONE         0
#define TEST_STATE_LIVE         1
#define TEST_STATE_COMPLETE     2

bool persistentTestModeActive = false;
bool persistentTestModeLive = false;
bool persistentTestModeComplete = false;
int  persistentTestLeaderTeam = TEAM_MCLAREN;

void savePersistentTestState(uint8_t state, int leaderTeam) {
  EEPROM.write(EEPROM_TEST_STATE, state);
  EEPROM.write(EEPROM_TEST_LEADER,
               (leaderTeam >= 1 && leaderTeam <= 11) ? leaderTeam : TEAM_MCLAREN);
  EEPROM.write(EEPROM_TEST_STATE + 2, EEPROM_TEST_MAGIC);
  EEPROM.commit();

  persistentTestModeActive = (state != TEST_STATE_NONE);
  persistentTestModeLive = (state == TEST_STATE_LIVE);
  persistentTestModeComplete = (state == TEST_STATE_COMPLETE);
  if (leaderTeam >= 1 && leaderTeam <= 11) persistentTestLeaderTeam = leaderTeam;

  Serial.print("TEST EEPROM: state=");
  Serial.print(state);
  Serial.print(" leader=");
  Serial.println(persistentTestLeaderTeam);
}

void clearPersistentTestState() {
  EEPROM.write(EEPROM_TEST_STATE, TEST_STATE_NONE);
  EEPROM.write(EEPROM_TEST_LEADER, 0);
  EEPROM.write(EEPROM_TEST_STATE + 2, 0);
  EEPROM.commit();

  persistentTestModeActive = false;
  persistentTestModeLive = false;
  persistentTestModeComplete = false;
  persistentTestLeaderTeam = TEAM_MCLAREN;

  Serial.println("TEST EEPROM: persistent test state cleared.");
}

void loadPersistentTestState() {
  uint8_t magic = EEPROM.read(EEPROM_TEST_STATE + 2);
  uint8_t state = EEPROM.read(EEPROM_TEST_STATE);
  uint8_t leader = EEPROM.read(EEPROM_TEST_LEADER);

  if (magic != EEPROM_TEST_MAGIC ||
      state < TEST_STATE_LIVE || state > TEST_STATE_COMPLETE) {
    persistentTestModeActive = false;
    persistentTestModeLive = false;
    persistentTestModeComplete = false;
    return;
  }

  persistentTestModeActive = true;
  persistentTestModeLive = (state == TEST_STATE_LIVE);
  persistentTestModeComplete = (state == TEST_STATE_COMPLETE);
  persistentTestLeaderTeam =
      (leader >= 1 && leader <= 11) ? leader : TEAM_MCLAREN;

  Serial.print("TEST EEPROM: recovered state=");
  Serial.print(state);
  Serial.print(" leader=");
  Serial.println(persistentTestLeaderTeam);
}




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

WiFiServer server(8080);

bool raceFinished       = false;
bool raceSunday         = false;
bool raceCancelled      = false;
bool lightsOutTriggered = false;
bool lastButtonState    = HIGH;
bool nanoReady          = false;
bool piAvailable        = false;
bool raceIsLive         = false;
bool wdcConfirmed       = false;
int  wdcTeamID          = 0;
bool seasonScreenActive = false;
bool raceAnimationPlayedThisBoot   = false;
bool seasonAnimationPlayedThisBoot = false;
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

char raceName[64]  = "TBC";
char nextGPMarquee[128] = "NEXT GP: TBC";
int marqueeX = 160;
unsigned long lastMarqueeUpdate = 0;
const unsigned long marqueeInterval = 100;  // scroll speed
char lastGPName[64] = "";
char p1Status[16]  = "LOADING";
double lastDiff    = 999999;

// ============================================================
//  INTEGRATED F1 LIVE TIMING — DIRECT TO THIS NODEMCU
// ============================================================
// The old spare-NodeMCU bridge is no longer required.
// This NodeMCU connects directly to F1 SignalR and applies the
// live P1 constructor locally, eliminating the .51 -> .55 LAN hop.
//
// Pi /update remains supported as a fallback/control path.
// Jolpica remains the authoritative race-finish/WDC fallback.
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
// Set after the first authoritative Race/Started event so the current
// pre-race socket is replaced by a TopThree-only socket.
bool f1SwitchToTopThreeOnly = false;

unsigned long lastF1Attempt = 0;
const unsigned long F1_RECONNECT_INTERVAL = 10000;

bool startIntegratedF1();
void stopIntegratedF1();
bool negotiateIntegratedF1();
bool connectIntegratedF1();
void f1OnMessage(WebsocketsMessage message);
void f1OnEvent(WebsocketsEvent event, String data);
void processF1SessionInfo(String data);
void processF1SessionStatus(String data);
void processF1TopThree(String data);
void applyF1Leader(String team);
void prepareScheduledRaceForWSS();
static void promoteScheduledRaceIfStarted();

void fetchLastRaceFromJolpica(bool forRebootReplay);
void fetchNextRaceFromJolpica();
void fetchSeasonTotal();
void checkRaceFinishViaJolpica();   // PATCH: new
void checkWDCViaJolpica();          // PATCH: new
void finalizeWDCConfirmation(int cid); // PATCH: new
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
void triggerSeasonEndCelebration(int champID);
void checkButton();
void connectWiFi();
void maintainWiFi();
void checkLightsOutCountdown();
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
  client.setTimeout(20000);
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

  https.setTimeout(20000);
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

  if (!raceFinishedRecently() &&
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
  }

}

void fetchSeasonTotal() {
  WiFiClientSecure client;
  prepareJolpicaClient(client);
  HTTPClient https;
  https.begin(client, "https://api.jolpi.ca/ergast/f1/current.json?limit=1");
  https.setTimeout(20000);
  https.setUserAgent("F1LiveController/1.0");
  https.setReuse(false);
  https.addHeader("Accept-Encoding", "identity"); // PATCH: courteous identification per Jolpica community norms
  int code = https.GET();
  if (code != 200) {
    Serial.printf("Season total: HTTP %d\n", code);
    finishJolpicaRequest(https, client);
    return;
  }
  JsonDocument filter;
  filter["MRData"]["total"] = true;
  JsonDocument doc;
    DeserializationError err =
      deserializeJson(
          doc,
          https.getStream(),
          DeserializationOption::Filter(filter)
      );
  
  finishJolpicaRequest(https, client);
  
  if (err) {
      Serial.printf("Season total JSON ERROR: %s\n",
                    err.c_str());
      return;
  }

  const char* totS = doc["MRData"]["total"];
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
    strcpy(nextGPMarquee, "NEXT GP: TBC");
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
void updateNextGPMarquee() {
  if (seasonScreenActive) return;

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

  // Start immediately after the last completed race.
  int startRound = EEPROM.read(EEPROM_LAST_RACE_ROUND) + 1;

  if (startRound < 1 || startRound > totalRounds)
    startRound = 1;

  time_t now = time(nullptr);

  const int MAX_ATTEMPTS_PER_ROUND = 3;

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

      https.setTimeout(10000);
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
          if (startedRound == round) {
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
  https.setTimeout(20000);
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

  JsonDocument filter;
  filter["MRData"]["RaceTable"]["Races"][0]["Results"][0]["Constructor"]["name"] = true;
  filter["MRData"]["RaceTable"]["Races"][0]["round"] = true;

  JsonDocument doc;
  DeserializationError err = deserializeJson(
    doc, https.getStream(), DeserializationOption::Filter(filter));
  finishJolpicaRequest(https, client);

  if (err) {
    Serial.printf("Auto-check: parse err: %s\n", err.c_str());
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

  // Only act if this is a result we have not already processed and the Pi
  // has not already told us the race finished.
  if (finishedRound != lastKnownFinishedRound && teamID >= 1 && !raceFinished) {
    checkSeasonRollover(finishedRound);
    lastKnownFinishedRound = finishedRound;
    EEPROM.write(EEPROM_LAST_RACE_ROUND, (uint8_t)finishedRound);
    EEPROM.commit();

    if (!wdcConfirmed && finishedRound >= totalRounds) isFinalRound = true;

    Serial.printf(
      "Auto-check: Jolpica confirms round %d finished, P1=%s (no Pi push seen)\n",
      finishedRound, teamNames[teamID]);

    if (currentMode == MODE_LIVE) updateTeamDisplay(teamID, true);

    // Jolpica has confirmed completion. Close the live polling gate before
    // entering the existing finish/checkered/TFT/EEPROM path.
    raceIsLive = false;
    f1RaceActive = false;

    handleRaceFinished(teamID);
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

    // Clear pending Pi confirmation
    wdcConfirmationPending = false;
    pendingConfirmedTeamID = 0;

    // Clear old season-end screen state
    seasonScreenActive = false;
    seasonAnimationPlayedThisBoot = false;

    // DO NOT clear EEPROM_WDC_CHAMP.
    // It is still the defending champion.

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

// PATCH: new function. Closes the last Pi-dependency gap: WDC *confirmation*
// (as opposed to just detecting that the final race finished) previously
// only ever happened via a Pi push's wdc_team/wdc_status=confirmed params.
// If the Pi was down through the whole finale, isFinalRound/pendingWDC would
// correctly show "WDC PENDING" (via checkRaceFinishViaJolpica) but the gold
// champion screen would never fire. Once the season is actually over, the
// P1 entry in Jolpica's current driver standings IS the champion (barring a
// rare post-hoc penalty/appeal), so we can confirm it the same way.
// NOTE: not verified against a live response — confirm the field path
// (StandingsLists[0].DriverStandings[0].Constructors[0].name) once you can
// test against api.jolpi.ca, since I can't reach that domain from here.
// PATCH: new function. Extracted so the exact same confirm-and-celebrate
// logic can be reached from three places: checkWDCViaJolpica() (below),
// the Pi's live confirmed push, and a deferred confirmation that arrived
// before the race-finished push was processed (see wdcConfirmationPending).
void finalizeWDCConfirmation(int cid) {
  wdcTeamID = cid; wdcConfirmed = true; pendingWDC = false;
  EEPROM.write(EEPROM_WDC_CHAMP, cid);
  time_t nowT = time(nullptr);
  if (nowT > 1700000000) EEPROM.put(EEPROM_SEASON_TIME, nowT);
  EEPROM.commit();
  Serial.printf("WDC confirmed: %s\n", teamNames[cid]);
  if (!seasonAnimationPlayedThisBoot) { delay(1500); triggerSeasonEndCelebration(cid); }
}

void checkWDCViaJolpica() {
  if (jolpicaBusy) return;
  if (wdcConfirmed || !isFinalRound || !raceFinished) return;

  jolpicaBusy = true;

  WiFiClientSecure client;
  prepareJolpicaClient(client);
  HTTPClient https;

  https.begin(
    client,
    "https://api.jolpi.ca/ergast/f1/current/driverStandings.json"
  );

  https.setTimeout(20000);
  https.setUserAgent("F1LiveController/1.0");
  https.setReuse(false);
  https.addHeader("Accept-Encoding", "identity");

  int code = https.GET();

  if (code != 200) {
    Serial.printf("WDC check: HTTP %d\n", code);
    finishJolpicaRequest(https, client);
    jolpicaBusy = false;
    return;
  }

  JsonDocument filter;
  filter["MRData"]["StandingsTable"]["StandingsLists"][0]
        ["DriverStandings"][0]["Constructors"][0]["name"] = true;

  JsonDocument doc;
  DeserializationError err = deserializeJson(
    doc,
    https.getStream(),
    DeserializationOption::Filter(filter)
  );

  finishJolpicaRequest(https, client);

  if (err) {
    Serial.printf("WDC check: parse err: %s\n", err.c_str());
    jolpicaBusy = false;
    return;
  }

  const char* con =
    doc["MRData"]["StandingsTable"]["StandingsLists"][0]
       ["DriverStandings"][0]["Constructors"][0]["name"];

  if (!con) {
    Serial.println("WDC check: constructor missing");
    jolpicaBusy = false;
    return;
  }

  int cid = getTeamID(String(con));

  if (cid < 1 || cid > 11) {
    Serial.println("WDC check: unknown constructor");
    jolpicaBusy = false;
    return;
  }

  Serial.printf(
    "WDC check: standings candidate = %s\n",
    teamNames[cid]
  );

  if (pendingJolpicaWDC != cid) {
    pendingJolpicaWDC = cid;
    pendingJolpicaWDCPolls = 1;

    Serial.printf(
      "WDC check: candidate recorded (%s), waiting for confirmation poll\n",
      teamNames[cid]
    );

    jolpicaBusy = false;
    return;
  }

  pendingJolpicaWDCPolls++;

  Serial.printf(
    "WDC check: %s seen %d consecutive polls\n",
    teamNames[cid],
    pendingJolpicaWDCPolls
  );

  if (pendingJolpicaWDCPolls >= 2) {
    Serial.printf(
      "Auto-check: WDC confirmed via Jolpica standings: %s\n",
      teamNames[cid]
    );

    // finalizeWDCConfirmation() may perform the season-end animation and
    // block for several seconds, but it does not perform another Jolpica
    // request. Release the lock immediately afterwards.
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
  EEPROM.begin(64);
  loadPersistentTestState();

  tft.initR(INITR_BLACKTAB);
  tft.setRotation(1);
  drawBootScreen();

  connectWiFi();
  server.begin();
  Serial.printf("HTTP server on %s:8080\n", WiFi.localIP().toString().c_str());
  restorePersistentTestState();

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
    EEPROM.commit();
  }

  int savedMode = EEPROM.read(EEPROM_SAVED_MODE);
  if (savedMode < 0 || savedMode >= MODE_COUNT) savedMode = MODE_LIVE;
  currentMode = savedMode;
  int savedWDC = EEPROM.read(EEPROM_WDC_CHAMP);

  // FIX 1: seed colour from EEPROM before ANY Jolpica call
  {
    int savedTeam = EEPROM.read(EEPROM_LAST_RACE);
    if (savedTeam >= 1 && savedTeam <= 11) {
      lastRaceTeamID = savedTeam;
      currentTeamID  = savedTeam;
    }
    for (int i = 0; i < 20; i++) lastGPName[i] = EEPROM.read(EEPROM_LAST_GP_NAME + i);
    lastGPName[20] = '\0';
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

  // PERSISTENT TEST BOOT ISOLATION. If a test state exists, do not run any
  // production finish reconstruction or open the real F1 WSS. The test state
  // is intentionally self-contained until /test/reset is called.
  if (persistentTestModeActive) {
    nanoReady = true;
    drawMainScreen();
    if (persistentTestModeLive) {
      // Explicitly send exactly one simulated live pulse. Do not call
      // applyMode() first, because MODE_LIVE would pulse a second time.
      sendToNano(persistentTestLeaderTeam);
      lastSentTeam = persistentTestLeaderTeam;
      sendToNano(CMD_PULSE);
      updateTeamDisplay(persistentTestLeaderTeam, true);
      updateStatus("TEST LIVE", C_GREEN);
      updateInfoLine();
    } else if (persistentTestModeComplete) {
      updateTeamDisplay(persistentTestLeaderTeam, true);
      updateStatus("TEST COMPLETE", C_GREEN);
      updateInfoLine();
    }
    Serial.println("TEST BOOT: production Jolpica/WSS bootstrap skipped.");
    return;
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
    drawSeasonEndScreen(savedWDC);
    seasonScreenActive = true;
    sendToNano(savedWDC); sendToNano(CMD_CHECKERED);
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
    if (!wdcConfirmed && lastCompletedRound >= totalRounds) { pendingWDC = true; isFinalRound = true; }

    // PATCH: replay the checkered-flag animation on every reboot landing
    // within 12h of the actual finish, but at most once per boot. If we boot
    // into a different mode, defer to checkButton()'s first manual toggle
    // into LIVE. Consumption is RAM-only; do not persist it in EEPROM.
    bootFinishAnimEligible = raceFinishAnimEligible(lastCompletedRound);
    if (bootFinishAnimEligible && currentMode == MODE_LIVE) {
      triggerRaceFinishAnimation(lastRaceTeamID);
      raceAnimationPlayedThisBoot = true;
      bootFinishAnimEligible = false;
    } else {
      drawMainScreen();
      updateTeamDisplay(lastRaceTeamID, true);
      updateStatus(pendingWDC ? "WDC PENDING" : "FINISHED",
                   pendingWDC ? C_YELLOW      : C_GREEN);
      updateInfoLine();
    }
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

  // POWER-LOSS / MISSED-FINISH RECOVERY:
  // If Jolpica says round N is finished and the schedule has already moved
  // to round N+1, this device is looking at a race that has just completed.
  // This also repairs the older firmware state where EEPROM_LAST_RACE_ROUND
  // was advanced by fetchLastRaceFromJolpica() before handleRaceFinished()
  // could persist the finish timestamp.
  //
  // We only use this fallback when there is NO valid recent finish timestamp;
  // an already-valid timestamp is handled by PATH B above.  This prevents a
  // normal boot during a live race from being mistaken for a finished race.
  {
    time_t storedFinish = 0;
    EEPROM.get(EEPROM_LAST_RACE_TIME, storedFinish);
    time_t nowBoot = time(nullptr);
    bool currentRaceIsNext =
      (currentRaceRound > lastKnownFinishedRound && currentRaceStartEpoch > 0);
    bool storedFinishInvalid =
      (storedFinish < 1700000000 || storedFinish > nowBoot);

    if (!raceFinished && currentRaceIsNext && storedFinishInvalid &&
        lastKnownFinishedRound >= 1 &&
        lastKnownFinishedRound < currentRaceRound &&
        lastRaceTeamID >= 1 && lastRaceTeamID <= 11) {

      Serial.printf("BOOT FINISH RECOVERY: round %d is complete; next/current round=%d; winner=%s\n",
                    lastKnownFinishedRound, currentRaceRound,
                    teamNames[lastRaceTeamID]);

      raceFinished = true;
      raceIsLive = false;
      raceSunday = true;
      f1RaceActive = false;
      raceFinishedAtEpoch = nowBoot;
      EEPROM.put(EEPROM_LAST_RACE_TIME, raceFinishedAtEpoch);
      EEPROM.write(EEPROM_LAST_RACE, lastRaceTeamID);
      EEPROM.write(EEPROM_LAST_RACE_ROUND, (uint8_t)lastKnownFinishedRound);
      EEPROM.commit();
      nextRaceRefetched = true;

      if (currentMode == MODE_LIVE) {
        updateStatus("FINISHED", C_GREEN);
        triggerRaceFinishAnimation(lastRaceTeamID);
      }
    }
  }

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
  // window (checked by the two blocks above, which run first and both
  // return before this if either fired) and only when Jolpica gave us an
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
    // is confirmed live (Pi push, WebSocket leader, or
    // fetchNextRaceFromJolpica() finding the next round already started —
    // see the raceFinished = false added there).
  }

  // Establish race state from the schedule immediately on boot.
  // Do not wait for Pi /update or F1 SignalR. fetchNextRaceFromJolpica()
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
    if (startedRound == currentRaceRound) {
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
  if (!wdcConfirmed && lastCompletedRound >= totalRounds) { pendingWDC = true; isFinalRound = true; }
  // PATCH (fix 6): mirrors PATH B's bookkeeping so loop()'s "next race
  // already fetched" retry logic doesn't spend the rest of the device's
  // uptime re-fetching a next race we already have (raceStartEpoch was
  // already populated by fetchNextRaceFromJolpica() above).
  if (raceFinished) nextRaceRefetched = (raceStartEpoch > 0);
  nanoReady = true;
  // FIX 3: drawMainScreen then applyMode (applyMode redraws team card correctly)
  drawMainScreen();
  applyMode(currentMode);
  if (raceFinished) {
    updateStatus("FINISHED", C_GREEN);
    updateInfoLine();
  }

  // Prepare the next race's current-race identity before the initial WSS gate.
  // This is required when booting inside the T-6h window: the first WSS
  // connection must know which race it is preparing for so it can subscribe
  // to SessionStatus before the scheduled start.
  prepareScheduledRaceForWSS();

  // Start direct F1 SignalR only inside the T-6h / current-race lifecycle gate.
  if (shouldConnectIntegratedF1()) {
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
  else if (raceIsLive && !raceFinished) {
    const char* gp = currentRaceName[0] ? currentRaceName : raceName;
    char label[48];
    snprintf(label, sizeof(label), "%s GP IN PROGRESS", gp[0] ? gp : "CURRENT");
    tft.print(label);
  }
  else if (raceSunday)
    tft.print("RACE TODAY");
  else                    tft.print("NO RACE TODAY");
}

void sendTestResponse(WiFiClient &client, int code, const String &body, const char* contentType) {
  client.printf("HTTP/1.1 %d %s\r\n", code, code == 200 ? "OK" : "Bad Request");
  client.print("Content-Type: "); client.print(contentType); client.print("\r\n");
  client.println("Connection: close");
  client.println();
  client.print(body);
  client.flush();
}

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


void handleIncoming() {
  WiFiClient client = server.available();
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
    if (wdcTeamS.length() > 0) isFinalRound = true;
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
        if (raceFinished) {
          finalizeWDCConfirmation(cid);
        } else {
          wdcConfirmationPending = true;
          pendingConfirmedTeamID = cid;
          Serial.println("WDC confirmed push received before race-finished — deferring celebration");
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
      raceFinished = false;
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
      raceCancelled = false; raceSunday = true; raceIsLive = false;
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
}

void loop() {
  checkButton();
  maintainWiFi();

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

      // SessionStatus is needed only until the first authoritative Started
      // event. Reconnect once so the old pre-race subscription is discarded
      // and the new socket subscribes to TopThree only.
      if (f1SwitchToTopThreeOnly) {
        f1SwitchToTopThreeOnly = false;
        Serial.println("F1: Started received — switching WSS to TopThree-only.");
        f1WebSocket.close();
        f1Connected = false;
        f1ConnectionToken = "";
        f1AwsCookie = "";
        lastF1Attempt = millis() - F1_RECONNECT_INTERVAL;
      }
    } else if (millis() - lastF1Attempt >= F1_RECONNECT_INTERVAL) {
      lastF1Attempt = millis();
      Serial.println();
      Serial.println("Attempting direct F1 reconnect...");
      startIntegratedF1();
    }
  }

  // ── Autonomous race-day detection ─────────────────────────────────────────
  // Do NOT depend solely on Pi push to set raceSunday.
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
  // Lights-out is now triggered only by F1 SignalR SessionStatus=Started.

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
  // ── Background Jolpica race-result polling: ONLY while a race is live ──
  // The schedule/next-GP logic is deliberately separate from result polling.
  // Once a race is confirmed finished, result polling stops completely.
  // When the next race actually begins, raceIsLive becomes true (including
  // after a reboot from currentRaceStartEpoch), and the 2-minute polling
  // automatically resumes for that new race.
  //
  // This means the lifecycle is: idle -> no result polling;
  // race starts -> poll every 2 min; race finishes -> stop polling;
  // next race starts -> poll again.
  // Only poll Jolpica for completion while the race is genuinely live.
  // currentRaceStartEpoch/currentRaceRound identify the race actually in
  // progress; raceStartEpoch may already refer to the NEXT GP.
  bool resultPollingAllowed =
      raceIsLive &&
      f1RaceActive &&
      !raceFinished &&
      currentRaceRound > 0 &&
      currentRaceStartEpoch > 0;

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
    Serial.println("Jolpica: background LIVE-race result check...");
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
      raceFinished &&
      !wdcConfirmed &&
      WiFi.status() == WL_CONNECTED &&
      millis() - lastJolpicaPoll > jolpicaPollInterval) {
    lastJolpicaPoll = millis();
    Serial.println("Jolpica: background final-round WDC confirmation check...");
    checkWDCViaJolpica();
  }

  // ── Continuous schedule/season refresh ──────────────────────────────────
  // This is independent of race-finish polling. It keeps the NEXT GP,
  // season length and current-race detection fresh while the device remains
  // powered continuously. It deliberately does not overwrite the separate
  // currentRace* state with the next GP.
  if (!jolpicaBusy &&
      WiFi.status() == WL_CONNECTED &&
      millis() - lastJolpicaScheduleRefresh >= jolpicaScheduleRefreshInterval) {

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
    bool seasonRolloverDetected =
      scheduledRound == 1 &&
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
  handleIncoming();
  delay(50);
}

void triggerRaceFinishAnimation(int teamID) {
  drawRaceFinishedScreen(teamID);
  sendToNano(CMD_CHECKERED);
  delay(9000);
  sendToNano(teamID);
  delay(500);
  raceAnimationPlayedThisBoot = true;
  // PATCH: removed flushPendingClients() here. It indiscriminately called
  // .stop() on any TCP client that had queued up during the preceding
  // 9.5s of blocking delay() — WITHOUT reading its request first. A Pi
  // push arriving during the animation (e.g. the actual wdc_status=
  // confirmed push, timed to land right after a finish) would be silently
  // discarded instead of processed, permanently losing that confirmation
  // (nothing re-sends it). handleIncoming() will pick up any queued
  // connection normally on the next loop() pass — no flush needed.
  drawMainScreen();
  updateTeamDisplay(teamID, true);
  // PATCH: previously always hardcoded "FINISHED" here, relying on a
  // follow-up correction in handleIncoming() to fix it to "WDC PENDING"
  // during a season finale. That correction only existed in the Pi-push
  // path — none of the autonomous paths (Jolpica fallback, boot replay,
  // deferred toggle replay) went through it, so they'd briefly show the
  // wrong status. Checking pendingWDC here makes this self-sufficient.
  updateStatus(pendingWDC ? "WDC PENDING" : "FINISHED",
               pendingWDC ? C_YELLOW      : C_GREEN);
}

void triggerSeasonEndCelebration(int champID) {
  if (seasonAnimationPlayedThisBoot) return;
  seasonAnimationPlayedThisBoot = true;
  for (int i = 0; i < 6; i++) {
    tft.fillScreen(C_GOLD); delay(180);
    tft.fillScreen(C_BLACK); delay(130);
  }
  drawSeasonEndScreen(champID);
  seasonScreenActive = true;
  sendToNano(champID); delay(300); sendToNano(CMD_CHECKERED);
}

void drawSeasonEndScreen(int champID) {
  tft.fillScreen(C_BLACK);
  tft.fillRect(0, 0, 160, 16, C_GOLD);
  tft.setTextColor(C_BLACK); tft.setTextSize(1);
  tft.setCursor(4, 4); tft.print("DRIVERS CHAMPION!");
  tft.fillRect(0, 18, 160, 55, teamTFTColor[champID]);
  tft.setTextColor(C_BLACK); tft.setTextSize(1); tft.setCursor(8, 23);
  char yearBuf[8];
  time_t n = time(nullptr) + IST_OFFSET_SEC; // PATCH: display-only offset
  struct tm* tm_ = gmtime(&n);
  snprintf(yearBuf, sizeof(yearBuf), "%d", 1900 + tm_->tm_year);
  tft.print("WDC "); tft.print(yearBuf); tft.print(" CHAMP'S TEAM");
  tft.setTextSize(2);
  int nl = strlen(teamNames[champID]);
  int cx = (160 - nl * 12) / 2; if (cx < 4) cx = 4;
  tft.setCursor(cx, 34); tft.print(teamNames[champID]);
  tft.setTextSize(1);
  char gpShort[14]; strncpy(gpShort, lastGPName, 13); gpShort[13] = '\0';
  char gpBuf[24]; snprintf(gpBuf, sizeof(gpBuf), "Final GP: %s", gpShort);
  tft.setCursor(8, 62); tft.print(gpBuf);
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
  for (int i = 0; i < 3; i++) {
    tft.fillRect(0, 0, 160, 16, C_WHITE); delay(200);
    tft.fillRect(0, 0, 160, 16, C_BLACK); delay(200);
  }
  tft.fillRect(0, 0, 160, 16, C_RED);
  tft.setTextColor(C_WHITE); tft.setTextSize(1);
  tft.setCursor(4, 4); tft.print("RACE FINISHED!"); updateClock();
  tft.fillRect(0, 29, 160, 44, teamTFTColor[teamID]);
  tft.setTextColor(C_BLACK); tft.setTextSize(1); tft.setCursor(8, 33);
  char gpShort[14]; strncpy(gpShort, lastGPName, 13); gpShort[13] = '\0';
  char label[27]; snprintf(label, sizeof(label), "WINNER | %s", gpShort); tft.print(label);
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
  delay(300);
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
    tft.print(wdcConfirmed ? "WDC CHAMPION" : "DEFENDING WDC");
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
  else if (raceSunday)
    tft.print("RACE TODAY");
  else                    tft.print("NO RACE TODAY");
  tft.drawFastHLine(0, 112, 160, C_BORDER);
  tft.fillRect(0, 113, 160, 15, C_PANEL);
  tft.setTextColor(C_DIM); tft.setCursor(4, 117);
  char rndBuf[16];
  if (currentRound >= 1) {
      snprintf(rndBuf, sizeof(rndBuf),
               "Rnd %d/%d",
               currentRound,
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
  if (seasonScreenActive) return;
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
  if (seasonScreenActive) return;
  tft.fillRect(64, 116, 96, 9, C_PANEL);
  tft.setTextColor(C_WHITE); tft.setTextSize(1);
  tft.setCursor(64, 117);

  // raceStartEpoch is the NEXT GP while a race is underway. Never display
  // that future countdown over a live/current race or a completed-race state.
  if (raceIsLive && !raceFinished) { tft.print("LIVE NOW"); return; }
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
    tft.print(wdcConfirmed ? "WDC CHAMPION" : "DEFENDING WDC");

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
  tft.setTextColor(teamTFTColor[teamID]); tft.setTextSize(2);
  tft.setCursor(8, 45); tft.print(teamNames[teamID]);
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

  // PATCH: the checkered-flag animation (if any) has now fully played, and
  // raceFinished is true — safe to act on a confirmation that arrived
  // before we got here, guaranteeing checkered-flag-then-gold-screen
  // ordering no matter which order the Pi's pushes actually arrived in.
  if (wdcConfirmationPending) {
    wdcConfirmationPending = false;
    finalizeWDCConfirmation(pendingConfirmedTeamID);
  }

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
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 30000) { delay(500); Serial.print("."); }
  Serial.println(WiFi.status() == WL_CONNECTED
    ? " Connected: " + WiFi.localIP().toString() : " FAILED");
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
  Serial.printf("-> Nano: %d\n", cmd);
}

void checkButton() {
  bool state = digitalRead(BUTTON_PIN);
  if (lastButtonState == HIGH && state == LOW) {
    if (millis() - lastDebounce > 300) {
      lastDebounce = millis();
      if (seasonScreenActive) {
        seasonScreenActive = false; drawMainScreen(); applyMode(currentMode);
      } else {
        currentMode = (currentMode + 1) % MODE_COUNT;
        EEPROM.write(EEPROM_SAVED_MODE, currentMode); EEPROM.commit();
        // PATCH: if we booted into a non-LIVE mode while a finish-animation
        // replay is still eligible, play it on the FIRST transition into LIVE.
        // The animation is consumed only for this boot via RAM.
        if (currentMode == MODE_LIVE) {
          int lastCompletedRound = EEPROM.read(EEPROM_LAST_RACE_ROUND);

          if (raceFinishAnimEligible(lastCompletedRound)) {
            triggerRaceFinishAnimation(lastRaceTeamID);
            raceAnimationPlayedThisBoot = true;
            bootFinishAnimEligible = false;
          } else {
            applyMode(MODE_LIVE);
          }
        } else {
          applyMode(currentMode);
        }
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
    updateStatus(wdcConfirmed ? "CHAMPIONS!" : "DEFENDING", C_YELLOW);
    updateModeDisplay();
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
    if      (raceFinished && pendingWDC)        updateStatus("WDC PENDING", C_YELLOW);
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
  secureClient.setBufferSizes(1024, 512);
  secureClient.setTimeout(12000);

  HTTPClient https;

  const char* responseHeaders[] = { "Set-Cookie" };
  https.collectHeaders(responseHeaders, 1);

  if (!https.begin(secureClient, F1_NEGOTIATE_URL)) {
    Serial.println("F1: HTTPS begin failed.");
    return false;
  }

  https.setTimeout(12000);
  https.addHeader("Content-Type", "application/json");
  https.addHeader("Origin", "https://www.formula1.com");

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
  if (testModeActive || persistentTestModeActive) return;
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

  // Reaching the scheduled start does not itself trigger lights-out.
  // SessionStatus=Started remains authoritative.
  raceSunday = true;
  raceFinished = false;
  raceCancelled = false;

  if (startedRound == currentRaceRound) {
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

  // Never connect to real F1 from the test harness.
  if (testModeActive || persistentTestModeActive) return false;

  // Once the current race is finished, its WSS stays closed.
  if (raceFinished) return false;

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
  if (testModeActive || persistentTestModeActive) return;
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

  Serial.print("F1 P1: ");
  Serial.println(team);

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
  }

  // DIRECT F1 -> EXISTING LED/NANO PATH
  // Do not rely on the Pi /update bridge for live P1.
  // The production NodeMCU itself owns the live LED state now.
  currentTeamID = teamID;

  Serial.print("F1: LIVE P1 -> ");
  Serial.print(team);
  Serial.print(" (team ID ");
  Serial.print(teamID);
  Serial.println(")");

  // Update the display immediately.
  updateTeamDisplay(teamID, true);
  updateInfoLine();

  // Send the new constructor to the Nano immediately.
  // Keep the existing lastSentTeam guard so repeated TopThree
  // frames do not spam the Nano.
  if (teamID != lastSentTeam) {
    sendToNano(teamID);
    lastSentTeam = teamID;
  }

  updateStatus("LIVE", C_GREEN);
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

  // Only Race/Started can trigger lights-out. Other session statuses are
  // deliberately ignored for race-start purposes.
  if (status != "Started") return;

  if (f1SessionType != "Race") {
    f1SessionStartedPending = true;
    Serial.println("F1: Started received; waiting for SessionInfo Type=Race...");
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

  // First Started for this race. Persist BEFORE the animation so a reboot
  // during/after the animation cannot replay it.
  EEPROM.write(EEPROM_RACE_STARTED_ROUND, (uint8_t)currentRaceRound);
  EEPROM.commit();

  Serial.printf(
    "F1: persisted RACE STARTED round=%d\n",
    currentRaceRound
  );

  f1RaceActive = true;
  raceIsLive = true;
  raceSunday = true;
  raceFinished = false;
  raceCancelled = false;
  lightsOutTriggered = true;

  // A real race start always enters LIVE mode. Persist that mode so a reboot
  // during the race restores live pulsing and does not return to a manual
  // team/display mode.
  currentMode = MODE_LIVE;
  EEPROM.write(EEPROM_SAVED_MODE, MODE_LIVE);
  EEPROM.commit();

  if (currentMode == MODE_LIVE) {
    sendToNano(CMD_LIGHTS_OUT);

    for (int i = 0; i < 5; i++) {
      tft.fillScreen(C_RED);
      delay(150);
      tft.fillScreen(C_BLACK);
      delay(150);
    }

    drawMainScreen();
    updateStatus("LIVE", C_GREEN);
  }

  // TopThree is deliberately not subscribed before Started, so there is no
  // cached pre-race leader to apply here. The new TopThree-only connection
  // will deliver the first legitimate live leader.
  f1CurrentLeader = "";

  // Replace the pre-race SessionStatus/SessionInfo subscription with a fresh
  // TopThree-only connection. This is intentionally a reconnect rather than
  // a second Subscribe call, so SessionStatus is genuinely removed.
  f1SwitchToTopThreeOnly = true;
}

void processF1TopThree(String data) {
  // Avoid ArduinoJson here. TopThree frames contain a large amount of driver
  // metadata and parsing the entire frame was contributing to ESP8266 heap
  // exhaustion. We only need the first Lines[].Team value.
  int linesPos = data.indexOf("\"Lines\"");
  if (linesPos < 0) return;

  int teamPos = data.indexOf("\"Team\":\"", linesPos);
  if (teamPos < 0) return;
  teamPos += 8;

  int end = data.indexOf('\"', teamPos);
  if (end <= teamPos) return;

  applyF1Leader(data.substring(teamPos, end));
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

    // Before lights-out, subscribe ONLY to SessionStatus + SessionInfo.
    // TopThree starts only after the authoritative Race/Started event. After
    // a persisted Started event (including after reboot), subscribe ONLY to
    // TopThree. This keeps both TopThree and SessionStatus out of the wrong
    // lifecycle phase.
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
        "\"arguments\":[[\"TopThree\"]],"
        "\"invocationId\":\"1\"}";
      Serial.println("F1: subscribing TopThree only...");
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
