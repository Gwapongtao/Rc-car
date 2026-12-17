/*
  ESP32 WROOM-32 + the RC car's own BASIC REMOTE CONTROL (transmitter)
  (4 buttons: FORWARD, BACKWARD, LEFT, RIGHT)

  The car is NOT opened or changed. The ESP32 sits next to the car's
  handheld remote and "presses" the remote's buttons, either with wires
  straight to the buttons (DIRECT_WIRING true, 3 V remotes, shared GND)
  or through 4 PC817 optocouplers (DIRECT_WIRING false):

      Phone app --Wi-Fi UDP--> ESP32 --wires / PC817--> remote's buttons
                                                        |
                                    remote's own radio --> RC car

  - The ESP32 makes its own Wi-Fi:  ESP32_CAR / 12345678 / 192.168.4.1
  - Commands arrive over UDP port 4210.

  VOICE COMMANDS (built from the 4 buttons)
    START / ENGINE ON   engine on: commands are accepted. The front wheels
                        do a quick left-right wiggle to show it.
    FORWARD             a short move: forward for MOVE_MS (0.5 s), then stop
    BACKWARD            a short move: backward for MOVE_MS (0.5 s), then stop
    2s FORWARD          forward for TIMED_DRIVE_MS (2 s), then the brake
    2s BACKWARD         backward for TIMED_DRIVE_MS (2 s), then the brake
                        (the command names stay FWD5 / BACK5 so old apps work)
    FORWARD LEFT        forward + left for TIMED_TURN_MS (0.5 s), then stop
    FORWARD RIGHT       forward + right for TIMED_TURN_MS (0.5 s), then stop
    BACKWARD LEFT       backward + left for TIMED_TURN_MS (0.5 s), then stop
    BACKWARD RIGHT      backward + right for TIMED_TURN_MS (0.5 s), then stop
    DRIFT LEFT          turns the car's nose to the LEFT, a quick 3-point turn:
                        wheels to the left FIRST, then forward + left, coast
                        with the wheels still left, wheels to the right,
                        backward + right, coast. Both halves turn the nose
                        left, the backward half brings the car back.
    DRIFT RIGHT         the same to the right (also "spin left/right")
    TURN AROUND         a U-turn: drift left UTURN_CYCLES (3) times in a row
                        ("turn around right" = to the right)
    LITTLE FORWARD      a very short tap: forward for NUDGE_MS (0.2 s)
    LITTLE BACKWARD     the same backward
    FORWARD TWO..FIVE   that many short forward moves, with a pause between
    BACKWARD TWO..FIVE  the same backward
    WHEELS LEFT/RIGHT   only the front wheels turn, the car stays still, for
                        WHEELS_MS (3 s). WHEELS STRAIGHT lets them go.
    ZIGZAG              forward, steering left, right, left, right
    CIRCLE LEFT/RIGHT   forward with full steering for CIRCLE_MS (3 s)
    PARK (RIGHT/LEFT)   backward + right, backward + left, a little forward:
                        tucks the car in to the right (or left) and stops
    DANCE               wiggles, little forward/back, drift left, drift right
    TEST                runs EVERY command above, one at a time, in the order
                        of TEST_LIST, waiting TEST_GAP_MS (1 s) after each one
                        has finished. Starts with START, ends with OFF + START.
                        Say "stop" (or any command) to end the test.
                        (Serial Monitor: TESTALL. Serial TEST is the wiring test.)
  ("again" / "repeat" and "go back" are handled by the app: they send the
  last command again, or BACK.)
    STOP                releases every button: the car stops (always works).
                        If the car was driving, a short opposite BRAKE pulse
                        follows at once (see BRAKE_PERCENT), so it doesn't glide on.
                        Every push of every move ends with the same pulse, and a
                        command said during it waits until the car is still.
    TURN OFF / ENGINE OFF  stops the car, wiggles the wheels left-right, then
                        ignores every command from the phone until START.
  The engine is OFF when the ESP32 starts.

  CONTROLLER MODE (the on-screen arrows) needs the engine ON as well.
  Its Slow speed is made by tapping the drive button quickly (pulsing),
  Fast holds it down. Voice commands always hold the button (full speed).

  SAFETY
  - FAILSAFE: if no packet arrives from the phone for FAILSAFE_MS, every
    button is released, so the car stops (the engine stays ON).
  - Forward and backward are never pressed together, and neither are
    left and right.

  Board in Arduino IDE: "ESP32 Dev Module"
  Works with the "esp32 by Espressif Systems" board package 2.x or 3.x.

  ---------------- UDP protocol (phone -> ESP32) ----------------
    PING                      -> PONG
    HB                        heartbeat (voice mode), -> ST <state>
    V <seq> <CMD>             voice command, -> OK <seq> <CMD> <state>
                              or BLOCKED <seq> <CMD> <state> (engine off)
                              CMD = START OFF STOP FWD BACK FWD5 BACK5
                                    FWD_LEFT FWD_RIGHT BACK_LEFT BACK_RIGHT
                                    DRIFT_LEFT DRIFT_RIGHT UTURN_LEFT UTURN_RIGHT
                                    NUDGE_FWD NUDGE_BACK FWD_STEPS_2..5
                                    BACK_STEPS_2..5 WHEELS_LEFT WHEELS_RIGHT
                                    WHEELS_STRAIGHT ZIGZAG CIRCLE_LEFT
                                    CIRCLE_RIGHT PARK_LEFT PARK_RIGHT DANCE TEST_ALL
    M <dir> <steer> <speed>   controller mode, sent every 150 ms while
                              the controller screen is open, -> ST <state>
                              dir = F B S, steer = L R C, speed 0 = slow, 1 = fast
  <state> = "<FWD|BACK|STOP> <SLOW|FAST> <LEFT|RIGHT|STRAIGHT> <ON|OFF> <seconds left>
             <test>"   test = "-", or "3/28:ZIGZAG" while the TEST runs
  ---------------------------------------------------------------
*/

#include <WiFi.h>
#include <WiFiUdp.h>

// ======================= SETTINGS =======================

const char *AP_SSID     = "ESP32_CAR";   // Wi-Fi name the phone will see
const char *AP_PASSWORD = "12345678";    // at least 8 characters
const uint16_t UDP_PORT = 4210;          // must match the app

// How much of the time the drive button is pressed in the controller's
// SLOW and FAST. 100 = held down. Raise SLOW if the car stutters or
// doesn't move on Slow. Lower it if Slow is still too fast.
const int DRIVE_PERCENT[2] = { 55, 100 };   // SLOW, FAST
const char *SPEED_NAME[2]  = { "SLOW", "FAST" };
const int SLOW = 0, FAST = 1;

// One press + release cycle when pulsing, in ms. If the car jerks
// instead of driving slowly, try 60 or 200. 2.4 GHz remotes usually
// like longer cycles (150 to 250).
const unsigned long PULSE_PERIOD_MS = 120;

// ---- VOICE POWER: pulse the drive button so voice moves are slower ----
// Instead of holding FORWARD, the ESP32 presses it for part of every
// PULSE_MS cycle: VOICE_POWER 40 with PULSE_MS 200 = 80 ms on, 120 ms off.
// The car never reaches full speed, so moves go less far and stop easier.
// A 27 MHz receiver needs ~20-40 ms to notice a press, so an "on" part is
// never shorter than PULSE_MIN_ON_MS. RAMP_MS > 0 starts each push softer
// and raises the power to VOICE_POWER over that time.
//   Car doesn't move / stutters:  raise VOICE_POWER (50, 60) or PULSE_MS
//   Still too fast / too far:     lower VOICE_POWER (30)
//   Buzzes or shakes:             try PULSE_MS 150 or 250
//   Old behaviour (held down):    VOICE_POWER 100
unsigned long VOICE_POWER      = 100;   // % for voice moves (100 = held down, no stutter; try SET POWER 60)
unsigned long DRIFT_POWER      = 100;   // % for drift / turn around pushes (needs the push)
unsigned long PULSE_MS         = 200;   // one on + off cycle
unsigned long PULSE_MIN_ON_MS  = 50;    // shortest press the receiver still sees
unsigned long RAMP_MS          = 0;     // soft start: 0 = off, e.g. 300

// ---- Voice move times. The car can't be slowed (the ESP32 only presses
// the remote's buttons), but SHORT presses keep it slow: the car needs
// about 2 s to reach full speed, so a short press never gets there.
// You can also try other values WITHOUT uploading again: type for example
// "SET MOVE 400" in the Serial Monitor (see handleSerial). Copy the values
// you like here afterwards, they are forgotten when the ESP32 restarts.
unsigned long MOVE_MS          = 500;   // "forward" / "backward"
unsigned long TIMED_DRIVE_MS   = 2000;  // "2 seconds forward" / "2 seconds backward"
unsigned long TIMED_TURN_MS    = 500;   // "forward left" etc.

// ---- "drift left" / "drift right": a quick 3-point turn.
//   1. STEER  wheels turn to the side, car still     DRIFT_STEER_MS
//   2. PUSH   forward + that side                    DRIFT_FWD_MS
//   3. COAST  forward released, wheels still turned  DRIFT_COAST_MS
//   4. STEER  wheels turn to the other side          DRIFT_STEER_MS
//   5. BACK   backward + other side                  DRIFT_BACK_MS (0 = skip 4-6)
//   6. COAST  backward released                      DRIFT_COAST_MS
// The steering is turned BEFORE driving because toy steering needs time
// to swing and the car went straight while it was still moving. The coast
// is long because the car's receiver keeps driving ~0.5 s after release.
// Nose hardly turns: raise DRIFT_FWD_MS / DRIFT_BACK_MS, or DRIFT_CYCLES 2.
// Turns too far: lower them. Creeps forward: raise DRIFT_BACK_MS.
unsigned long DRIFT_STEER_MS   = 300;
unsigned long DRIFT_FWD_MS     = 600;
unsigned long DRIFT_COAST_MS   = 600;   // never below DIRECTION_GAP_MS
unsigned long DRIFT_BACK_MS    = 500;
unsigned long DRIFT_CYCLES     = 1;

// ---- the other moves ----
unsigned long UTURN_CYCLES     = 3;     // "turn around" = this many drifts
unsigned long NUDGE_MS         = 200;   // "little forward"
unsigned long STEP_GAP_MS      = 500;   // pause between "forward three" moves
unsigned long WHEELS_MS        = 3000;  // "wheels left": how long they stay turned
unsigned long ZIGZAG_LEG_MS    = 600;   // each left / right part of the zigzag
unsigned long ZIGZAG_LEGS      = 4;     // left, right, left, right
unsigned long CIRCLE_MS        = 3000;  // "circle left"
unsigned long PARK_BACK_MS     = 450;   // each backward part of "park"

// ---- "test": every command, one at a time ----
unsigned long TEST_GAP_MS      = 1000;  // pause after each command has finished

// ---- BRAKE: stop at once instead of gliding ----
// When a voice move ends (or you say "stop") while the motor is driving,
// the ESP32 switches STRAIGHT from the drive button to the OPPOSITE one
// (no gap, BRAKE_DELAY_MS = 0): a full-power reverse pulse. The motor fights
// the spinning wheels, so the car stops almost at once.
// The pulse is BRAKE_PERCENT of how long the car was driving, at least
// BRAKE_MIN_MS and at most BRAKE_MAX_MS: 0.5 s forward -> 0.2 s back pulse.
// Then everything is released for BRAKE_SETTLE_MS so the car comes to rest.
// A new command said during the pulse or the settle WAITS and starts right
// after, so every command starts from a car that stands still.
//   Still rolls a bit:       raise BRAKE_PERCENT (50) or BRAKE_MIN_MS
//   Car jumps backward:      lower BRAKE_PERCENT (30) or BRAKE_MAX_MS
//   No brake at all:         BRAKE_PERCENT = 0
unsigned long BRAKE_PERCENT    = 40;
unsigned long BRAKE_MIN_MS     = 80;
unsigned long BRAKE_MAX_MS     = 400;
unsigned long BRAKE_DELAY_MS   = 0;     // pause between letting go and the pulse
unsigned long BRAKE_SETTLE_MS  = 150;   // all released after the pulse, car at rest
// After BACKWARD the brake is a FORWARD pulse. Toy cars usually reverse
// slower and push forward harder, so the same pulse drives the car forward
// instead of stopping it. This brake has its own, weaker setting:
//   Car still rolls back:     raise BRAKE_BACK_PERCENT (25, 30)
//   Car jumps forward:        lower BRAKE_BACK_PERCENT (10) or BRAKE_BACK_MIN_MS
unsigned long BRAKE_BACK_PERCENT = 15;
unsigned long BRAKE_BACK_MIN_MS  = 40;
unsigned long BRAKE_BACK_SKIP_MS = 300; // backward pushes shorter than this get NO
                                        // forward pulse ("little backward" 0.2 s)
unsigned long BRAKE_BACK_TURN    = 0;   // "backward left/right": 0 = no forward
                                        // pulse (just let go), 1 = brake
const char *TEST_LIST[] = {
  "START",
  "FWD", "BACK", "FWD_LEFT", "FWD_RIGHT", "BACK_LEFT", "BACK_RIGHT",
  "FWD5", "BACK5", "NUDGE_FWD", "NUDGE_BACK", "FWD_STEPS_3", "BACK_STEPS_2",
  "WHEELS_LEFT", "WHEELS_RIGHT", "WHEELS_STRAIGHT",
  "DRIFT_LEFT", "DRIFT_RIGHT", "UTURN_LEFT", "ZIGZAG",
  "CIRCLE_LEFT", "CIRCLE_RIGHT", "PARK_RIGHT", "PARK_LEFT", "DANCE",
  "STOP", "OFF", "START",
};
const int TEST_COUNT = sizeof(TEST_LIST) / sizeof(TEST_LIST[0]);
const unsigned long WIGGLE_MS        = 300;   // engine on/off: left this long, then right
const unsigned long FAILSAFE_MS      = 600;   // release all if phone is silent this long
const unsigned long DIRECTION_GAP_MS = 150;   // pause between forward <-> backward

// ======================= WIRING TYPE =======================
// true  = DIRECT wiring: each GPIO goes straight to the "signal" side of a
//         button, and ESP32 GND is joined to the remote's V- (GND).
//         Pressed  = the GPIO pulls the button's signal to GND (OUTPUT LOW).
//         Released = the GPIO lets go completely (INPUT, high impedance).
//         Only for remotes powered by 3.3 V or less (2 x AA = 3 V).
// false = PC817 optocoupler wiring (GPIO -> 330 ohm -> PC817 pin 1).
//         Pressed = GPIO HIGH. Use this for 9 V or 4 x AA remotes.
#ifndef DIRECT_WIRING
#define DIRECT_WIRING true
#endif

// ======================= PINS =======================
const int PIN_FWD   = 26;    // remote's FORWARD button
const int PIN_BACK  = 27;    // remote's BACKWARD button
const int PIN_LEFT  = 19;    // remote's LEFT button  (D19, other side of the board)
const int PIN_RIGHT = 18;    // remote's RIGHT button (D18, next to D19)
// D18 / D19 were picked from the right-hand pin row because they are plain
// GPIOs: not TX/RX (USB serial), not boot-strapping pins (D2, D5, D15),
// not used by flash/PSRAM (D16, D17 on some modules), and they stay
// un-driven while the ESP32 boots, so no button is "pressed" at power-up.
const int PIN_LED   = 2;     // on-board blue LED: on = phone connected


// ======================= STATE =======================

enum Dir { STOPPED = 0, FORWARD = 1, BACKWARD = -1 };

WiFiUDP udp;
char packet[64];

bool engineOn = false;            // OFF until "start"
Dir driveDir = STOPPED;
int speedLevel = FAST;            // voice = FAST, controller chooses
bool voicePulse = false;          // true: drive uses VOICE_POWER pulses (voice moves)
unsigned long drivePower = 100;   // power of the current/last push (for the brake)
int steer = 0;                    // -1 left, 0 straight, 1 right
unsigned long actionUntil = 0;    // a timed command ends at this time
bool actionTimed = false;         // true while a timed command runs

// A move made of several steps (drift, zigzag, park ...) runs from a list.
const int SEQ_MAX = 60;
struct SeqStep { unsigned long ms; int dir; int steer; unsigned long power; };   // power 0 = VOICE_POWER
SeqStep steps[SEQ_MAX];
int seqLen = 0;
bool seqOn = false;
unsigned long seqStartedAt = 0;

void startTest();                 // below, in the TEST section
String runVoiceCommand(const String &cmd);   // below
int testIndex = -1;               // -1 = no test running, else next command
int testShown = 0;                // number of the command that runs now
unsigned long testNextAt = 0;

bool wiggling = false;            // engine on/off wheel wiggle running
unsigned long wiggleStartedAt = 0;

Dir lastPressedDir = STOPPED;     // direction whose button was last used
unsigned long driveStartedAt = 0; // start of the pulse cycle
unsigned long dirChangedAt = 0;   // for the forward <-> backward pause
unsigned long lastDriveAt = 0;    // last time a drive button was pressed
unsigned long driveRunStartedAt = 0;  // when the current drive press began

bool braking = false;             // a brake tap is running
Dir brakeDir = STOPPED;           // the button used for the tap
unsigned long brakeAt = 0, brakeUntil = 0;
String waitingCmd = "";           // said during the brake: runs when it ends

unsigned long lastPacketAt = 0;
bool phoneActive = false;         // true while phone packets keep arriving
bool serialTest = false;          // true while testing from the Serial Monitor
long lastVoiceSeq = -1;
String lastVoiceReply = "";
volatile bool stationLeft = false;  // set by the Wi-Fi event

// Last level written to each pin, so we only write when it changes.
int pinLevel[40];

// ======================= BUTTONS =======================

void setButton(int pin, bool pressed) {
  int level = pressed ? 1 : 0;
  if (pinLevel[pin] == level) return;
  pinLevel[pin] = level;
#if DIRECT_WIRING
  if (pressed) {
    digitalWrite(pin, LOW);       // set the level first, then drive it:
    pinMode(pin, OUTPUT);         // the button's signal is pulled to GND
  } else {
    pinMode(pin, INPUT);          // let go: the remote's own pull-up wins
  }
#else
  digitalWrite(pin, pressed ? HIGH : LOW);   // HIGH = PC817 LED on
#endif
}

void releaseAll() {
  setButton(PIN_FWD, false);
  setButton(PIN_BACK, false);
  setButton(PIN_LEFT, false);
  setButton(PIN_RIGHT, false);
}

// Changes the drive direction. Restarts the pulse cycle so the button
// is pressed right away (no delay before the car starts).
void setDrive(Dir d) {
  if (d == driveDir) return;
  if (d != STOPPED && lastPressedDir != STOPPED && d != lastPressedDir) {
    // Reversing: pause until DIRECTION_GAP_MS after the other button was
    // let go. If the car has been still for longer, no pause is needed.
    dirChangedAt = lastDriveAt;
  }
  driveDir = d;
  driveStartedAt = millis();
}

// Sets direction + steering. forMs = 0 means "until STOP".
void startMove(Dir d, int s, unsigned long forMs) {
  wiggling = false;
  seqOn = false;
  braking = false;
  waitingCmd = "";
  setDrive(d);
  steer = s;
  actionTimed = forMs > 0;
  actionUntil = actionTimed ? millis() + forMs : 0;
}

// Release everything: the car stops. The engine stays as it is.
void stopMotion() {
  seqOn = false;
  braking = false;
  waitingCmd = "";
  setDrive(STOPPED);
  steer = 0;
  actionTimed = false;
  actionUntil = 0;
  releaseAll();
}

// Is the drive button pressed now? power in %, tMs = time since the push began.
bool pulseOn(unsigned long power, unsigned long tMs) {
  if (RAMP_MS > 0 && tMs < RAMP_MS) power = power * (tMs + RAMP_MS / 4) / (RAMP_MS + RAMP_MS / 4);
  if (power >= 100 || PULSE_MS == 0) return true;
  unsigned long on = PULSE_MS * power / 100;
  if (on < PULSE_MIN_ON_MS) on = PULSE_MIN_ON_MS;
  return (tMs % PULSE_MS) < on;
}

// Remembers that a drive button is pressed now (for the brake).
void noteDrive(Dir d, unsigned long now) {
  if (d != lastPressedDir || now - lastDriveAt > 60) driveRunStartedAt = now;
  lastPressedDir = d;
  lastDriveAt = now;
}

// How long the brake tap is after driving for drivenMs.
// A slower (pulsed) car has less speed to kill, so the pulse scales with power.
// fromDir: the direction the car was driving (1 forward, -1 backward).
unsigned long brakeMsFor(unsigned long drivenMs, unsigned long power, int fromDir) {
  bool afterBack = fromDir < 0;
  unsigned long pct = afterBack ? BRAKE_BACK_PERCENT : BRAKE_PERCENT;
  unsigned long minMs = afterBack ? BRAKE_BACK_MIN_MS : BRAKE_MIN_MS;
  if (pct == 0) return 0;
  if (afterBack && drivenMs < BRAKE_BACK_SKIP_MS) return 0;   // short backward: just let go
  unsigned long ms = drivenMs * pct / 100 * (power > 100 ? 100 : power) / 100;
  if (ms < minMs) ms = minMs;
  if (ms > BRAKE_MAX_MS) ms = BRAKE_MAX_MS;
  return ms;
}

// Stops like stopMotion(), but if the motor was driving just now, adds the
// short opposite tap so the car doesn't glide on.
void brakeStop() {
  unsigned long now = millis();
  bool driving = !braking && lastPressedDir != STOPPED && now - lastDriveAt <= 60;
  Dir from = lastPressedDir;
  unsigned long driven = now - driveRunStartedAt;
  bool backTurn = !seqOn && from == BACKWARD && steer != 0;   // "backward left/right"
  stopMotion();
  if (backTurn && BRAKE_BACK_TURN == 0) return;
  if (!driving || BRAKE_PERCENT == 0 || !engineOn) return;
  unsigned long tap = brakeMsFor(driven, drivePower, from == FORWARD ? 1 : -1);
  if (tap == 0) return;
  braking = true;
  brakeDir = from == FORWARD ? BACKWARD : FORWARD;
  brakeAt = now + BRAKE_DELAY_MS;
  brakeUntil = brakeAt + tap;
}

// ---- building a step list. dir: 1 forward, -1 backward, 0 none.
// steer: -1 left, 1 right, 0 straight.
void seqClear() { seqLen = 0; }

void seqAdd(unsigned long ms, int dir, int steer, unsigned long power = 0) {
  if (ms == 0 || seqLen >= SEQ_MAX) return;
  // Never forward straight after backward (or the reverse): if the steps
  // since the last drive are shorter than DIRECTION_GAP_MS, pause first.
  if (dir != 0) {
    unsigned long still = 0;
    for (int i = seqLen - 1; i >= 0; i--) {
      if (steps[i].dir == 0) { still += steps[i].ms; continue; }
      if (steps[i].dir == -dir && still < DIRECTION_GAP_MS && seqLen < SEQ_MAX) {
        steps[seqLen++] = { DIRECTION_GAP_MS - still, 0, steer, 0 };
      }
      break;
    }
  }
  if (seqLen < SEQ_MAX) steps[seqLen++] = { ms, dir, steer, power };
}

// Brake tap inside a step list, right after a push in direction dir that
// lasted drivenMs: let go BRAKE_DELAY_MS, then the opposite button.
// (Added straight to the list: the normal reverse pause must not apply.)
// power: the power of that push (0 = VOICE_POWER). The brake itself is full power.
void seqAddBrake(int dir, unsigned long drivenMs, int steer, unsigned long power = 0) {
  if (BRAKE_PERCENT == 0 || dir == 0 || seqLen + 2 > SEQ_MAX) return;
  unsigned long tap = brakeMsFor(drivenMs, power == 0 ? VOICE_POWER : power, dir);
  if (tap == 0) return;
  if (BRAKE_DELAY_MS > 0) steps[seqLen++] = { BRAKE_DELAY_MS, 0, steer, 0 };
  steps[seqLen++] = { tap, -dir, steer, 100 };
}

// One drift cycle (the 3-point turn). side -1 = nose left, 1 = right.
// Every push gets a brake tap, so the car stops instead of gliding on.
void seqAddDrift(int side) {
  unsigned long coast = DRIFT_COAST_MS < DIRECTION_GAP_MS ? DIRECTION_GAP_MS : DRIFT_COAST_MS;
  seqAdd(DRIFT_STEER_MS, 0, side);          // 1. wheels to the side first
  seqAdd(DRIFT_FWD_MS, 1, side, DRIFT_POWER);          // 2. push forward
  seqAddBrake(1, DRIFT_FWD_MS, side, DRIFT_POWER);     //    brake tap (backward)
  seqAdd(coast, 0, side);                   // 3. settle, wheels still turned
  if (DRIFT_BACK_MS == 0) return;           //    forward-only drift ends here
  seqAdd(DRIFT_STEER_MS, 0, -side);         // 4. wheels to the other side
  seqAdd(DRIFT_BACK_MS, -1, -side, DRIFT_POWER);       // 5. back
  seqAddBrake(-1, DRIFT_BACK_MS, -side, DRIFT_POWER);  //    brake tap (forward)
  seqAdd(coast, 0, -side);                  // 6. wheels stay turned, car still
}

unsigned long seqTotalMs() {
  unsigned long total = 0;
  for (int i = 0; i < seqLen; i++) total += steps[i].ms;
  return total;
}

// Starts the list built with seqAdd.
void startSequence() {
  bool any = seqLen > 0;
  int keep = seqLen;
  stopMotion();
  seqLen = keep;
  wiggling = false;
  if (!any) return;
  seqOn = true;
  seqStartedAt = millis();
  actionTimed = true;                        // so the app shows the seconds left
  actionUntil = seqStartedAt + seqTotalMs();
}

void startDrift(int side, unsigned long cycles) {
  seqClear();
  for (unsigned long c = 0; c < (cycles > 0 ? cycles : 1); c++) seqAddDrift(side);
  startSequence();
}

void startSteps(int dir, int count) {
  seqClear();
  for (int i = 0; i < count; i++) {
    seqAdd(MOVE_MS, dir, 0);
    if (i < count - 1) {
      // brake tap after each step (the last one gets the normal brake)
      unsigned long pause = STEP_GAP_MS;
      if (BRAKE_PERCENT > 0) {
        unsigned long tap = brakeMsFor(MOVE_MS, VOICE_POWER, dir);
        seqAddBrake(dir, MOVE_MS, 0);
        pause = STEP_GAP_MS > BRAKE_DELAY_MS + tap ? STEP_GAP_MS - BRAKE_DELAY_MS - tap : 0;
        if (pause < DIRECTION_GAP_MS) pause = DIRECTION_GAP_MS;
      }
      seqAdd(pause, 0, 0);
    }
  }
  startSequence();
}

void startZigzag() {
  seqClear();
  seqAdd(DRIFT_STEER_MS, 0, -1);            // wheels left before moving
  for (unsigned long i = 0; i < ZIGZAG_LEGS; i++) seqAdd(ZIGZAG_LEG_MS, 1, (i % 2 == 0) ? -1 : 1);
  startSequence();
}

void startCircle(int side) {
  seqClear();
  seqAdd(DRIFT_STEER_MS, 0, side);
  seqAdd(CIRCLE_MS, 1, side);
  startSequence();
}

// side 1 = tuck in to the right (like parking at a right-hand kerb).
void startPark(int side) {
  seqClear();
  seqAdd(DRIFT_STEER_MS, 0, side);
  seqAdd(PARK_BACK_MS, -1, side);           // back in, wheels to the side
  seqAdd(DRIFT_STEER_MS, 0, -side);
  seqAdd(PARK_BACK_MS, -1, -side);          // straighten up
  seqAddBrake(-1, 2 * PARK_BACK_MS, 0);     // stop sharply instead of coasting
  seqAdd(BRAKE_SETTLE_MS < DIRECTION_GAP_MS ? DIRECTION_GAP_MS : BRAKE_SETTLE_MS, 0, 0);
  seqAdd(NUDGE_MS, 1, 0);                   // a little forward
  startSequence();
}

void startDance() {
  seqClear();
  for (int i = 0; i < 2; i++) { seqAdd(WIGGLE_MS, 0, -1); seqAdd(WIGGLE_MS, 0, 1); }
  seqAdd(300, 0, 0);
  seqAdd(NUDGE_MS, 1, 0);
  seqAddBrake(1, NUDGE_MS, 0);
  seqAdd(DRIFT_COAST_MS, 0, 0);
  seqAdd(NUDGE_MS, -1, 0);
  seqAddBrake(-1, NUDGE_MS, 0);
  seqAdd(DRIFT_COAST_MS, 0, 0);
  seqAddDrift(-1);
  seqAddDrift(1);
  startSequence();
}

void startWiggle() {
  wiggling = true;
  wiggleStartedAt = millis();
}

// Called every loop: works out which buttons should be pressed now.
void updateButtons() {
  unsigned long now = millis();

  if (actionTimed && (long)(now - actionUntil) >= 0) {   // timed command finished
    brakeStop();
  }

  // ---- brake tap: opposite drive button, steering straight ----
  if (braking) {
    int tapPin = brakeDir == FORWARD ? PIN_FWD : PIN_BACK;
    int otherPin = brakeDir == FORWARD ? PIN_BACK : PIN_FWD;
    bool on = (long)(now - brakeAt) >= 0 && (long)(now - brakeUntil) < 0;
    driveDir = STOPPED;
    steer = 0;
    setButton(otherPin, false);                 // never both
    setButton(PIN_LEFT, false);
    setButton(PIN_RIGHT, false);
    setButton(tapPin, on);
    if (on) { lastPressedDir = brakeDir; lastDriveAt = now; }
    if ((long)(now - brakeUntil - BRAKE_SETTLE_MS) < 0) return;   // pulse, then settle
    braking = false;
    releaseAll();
    if (waitingCmd.length() == 0) return;
    String cmd = waitingCmd;                    // the car is still: start what was said
    waitingCmd = "";
    String note = runVoiceCommand(cmd);
    Serial.println("Voice: " + cmd + " -> " + note + " (after the brake)");
    now = millis();
  }

  // ---- engine on/off wiggle: left, then right, then straight ----
  if (wiggling) {
    unsigned long t = now - wiggleStartedAt;
    setButton(PIN_FWD, false);
    setButton(PIN_BACK, false);
    if (t < WIGGLE_MS) {
      setButton(PIN_RIGHT, false);
      setButton(PIN_LEFT, true);
    } else if (t < 2 * WIGGLE_MS) {
      setButton(PIN_LEFT, false);
      setButton(PIN_RIGHT, true);
    } else {
      wiggling = false;
      setButton(PIN_LEFT, false);
      setButton(PIN_RIGHT, false);
    }
    return;
  }

  // ---- a step list (drift, zigzag, park ...) ----
  if (seqOn) {
    unsigned long t = now - seqStartedAt;
    Dir d = STOPPED;
    int s = 0;
    unsigned long power = 100;
    for (int i = 0; i < seqLen; i++) {
      if (t < steps[i].ms) {
        d = steps[i].dir > 0 ? FORWARD : steps[i].dir < 0 ? BACKWARD : STOPPED;
        s = steps[i].steer;
        power = steps[i].power == 0 ? VOICE_POWER : steps[i].power;
        break;
      }
      t -= steps[i].ms;
    }
    if (d != STOPPED) drivePower = power;
    bool pressed = d != STOPPED && pulseOn(power, t);   // t = time inside this step
    driveDir = d;                                  // for the app's display
    steer = s;
    // Release first, then press, so opposite buttons never overlap.
    if (d != FORWARD)  setButton(PIN_FWD, false);
    if (d != BACKWARD) setButton(PIN_BACK, false);
    if (s < 0) setButton(PIN_RIGHT, false);
    if (s > 0) setButton(PIN_LEFT, false);
    setButton(PIN_FWD, d == FORWARD && pressed);
    setButton(PIN_BACK, d == BACKWARD && pressed);
    setButton(PIN_LEFT, s < 0);
    setButton(PIN_RIGHT, s > 0);
    if (d != STOPPED) noteDrive(d, now);
    return;
  }

  // ---- drive (forward / backward) ----
  bool drivePressed = false;
  if (driveDir != STOPPED) {
    if (now - dirChangedAt < DIRECTION_GAP_MS) {
      drivePressed = false;                         // pause while reversing
      driveStartedAt = now;                         // start the cycle after the pause
    } else {
      int percent = DRIVE_PERCENT[speedLevel];
      if (voicePulse) {
        drivePressed = pulseOn(VOICE_POWER, now - driveStartedAt);
      } else if (percent >= 100) {
        drivePressed = true;
      } else {
        unsigned long phase = (now - driveStartedAt) % PULSE_PERIOD_MS;
        drivePressed = phase < (PULSE_PERIOD_MS * (unsigned long)percent) / 100;
      }
    }
  }
  // Release the old direction first, then press the new one, so
  // forward and backward are never pressed together.
  if (driveDir == FORWARD) {
    setButton(PIN_BACK, false);
    setButton(PIN_FWD, drivePressed);
  } else if (driveDir == BACKWARD) {
    setButton(PIN_FWD, false);
    setButton(PIN_BACK, drivePressed);
  } else {
    setButton(PIN_FWD, false);
    setButton(PIN_BACK, false);
  }
  // A pulsed voice push counts as driving also between its presses.
  if (drivePressed || (voicePulse && driveDir != STOPPED && now - dirChangedAt >= DIRECTION_GAP_MS))
    noteDrive(driveDir, now);

  // ---- steering (left / right) ----
  if (steer < 0) {
    setButton(PIN_RIGHT, false);
    setButton(PIN_LEFT, true);
  } else if (steer > 0) {
    setButton(PIN_LEFT, false);
    setButton(PIN_RIGHT, true);
  } else {
    setButton(PIN_LEFT, false);
    setButton(PIN_RIGHT, false);
  }
}

// ======================= COMMANDS =======================

String stateText() {
  String s = driveDir == FORWARD ? "FWD" : driveDir == BACKWARD ? "BACK" : "STOP";
  s += " ";
  s += SPEED_NAME[speedLevel];
  s += steer < 0 ? " LEFT" : steer > 0 ? " RIGHT" : " STRAIGHT";
  s += engineOn ? " ON" : " OFF";
  long left = 0;
  if (actionTimed) left = ((long)(actionUntil - millis()) + 999) / 1000;
  if (left < 0) left = 0;
  s += " ";
  s += String(left);
  s += " ";
  if (testIndex >= 0 && testShown > 0) {
    s += String(testShown) + "/" + String(TEST_COUNT) + ":" + TEST_LIST[testShown - 1];
  } else {
    s += "-";
  }
  return s;
}

// "FWD_STEPS_3" -> 3, "BACK_STEPS_2" -> -2, anything else -> 0.
int stepsCount(const String &cmd) {
  int sign = cmd.startsWith("FWD_STEPS_") ? 1 : cmd.startsWith("BACK_STEPS_") ? -1 : 0;
  if (sign == 0) return 0;
  int n = cmd.substring(cmd.lastIndexOf('_') + 1).toInt();
  if (n < 2 || n > 5) return 0;
  return sign * n;
}

// Runs one voice command.
// Returns a short note for the Serial Monitor, "" if the command is
// unknown, or "BLOCKED" if the engine is off.
String runVoiceCommand(const String &cmd) {
  // These always work, engine on or off.
  if (cmd == "STOP") {
    if (braking) { waitingCmd = ""; return "stop (the brake finishes)"; }
    brakeStop();
    return "stop";
  }
  if (cmd == "TEST_ALL") { startTest(); return "test: all commands"; }
  if (cmd == "START") {
    if (engineOn) return "engine already on";
    stopMotion();
    engineOn = true;
    startWiggle();
    return "engine ON";
  }
  if (cmd == "OFF") {
    stopMotion();
    if (!engineOn) return "engine already off";
    engineOn = false;
    startWiggle();
    return "engine OFF, commands blocked";
  }

  bool known = cmd == "FWD" || cmd == "BACK" || cmd == "FWD5" || cmd == "BACK5" ||
               cmd == "FWD_LEFT" || cmd == "FWD_RIGHT" || cmd == "BACK_LEFT" ||
               cmd == "BACK_RIGHT" || cmd == "DRIFT_LEFT" || cmd == "DRIFT_RIGHT" ||
               cmd == "UTURN_LEFT" || cmd == "UTURN_RIGHT" || cmd == "NUDGE_FWD" ||
               cmd == "NUDGE_BACK" || cmd == "WHEELS_LEFT" || cmd == "WHEELS_RIGHT" ||
               cmd == "WHEELS_STRAIGHT" || cmd == "ZIGZAG" || cmd == "CIRCLE_LEFT" ||
               cmd == "CIRCLE_RIGHT" || cmd == "PARK_LEFT" || cmd == "PARK_RIGHT" ||
               cmd == "DANCE" || stepsCount(cmd) != 0;
  if (!known) return "";
  if (!engineOn) return "BLOCKED";

  if (braking) {                           // car still braking: run it right after
    waitingCmd = cmd;
    return "waits for the brake (" + String((long)(brakeUntil + BRAKE_SETTLE_MS - millis())) + " ms)";
  }
  voicePulse = true;                       // voice = pulsed at VOICE_POWER
  drivePower = VOICE_POWER;
  speedLevel = VOICE_POWER >= 100 ? FAST : SLOW;
  if (cmd == "FWD")        { startMove(FORWARD, 0, MOVE_MS);         return "forward short move"; }
  if (cmd == "BACK")       { startMove(BACKWARD, 0, MOVE_MS);        return "backward short move"; }
  if (cmd == "DRIFT_LEFT") { startDrift(-1, DRIFT_CYCLES);           return "drift: nose to the left"; }
  if (cmd == "DRIFT_RIGHT"){ startDrift(1, DRIFT_CYCLES);            return "drift: nose to the right"; }
  if (cmd == "UTURN_LEFT") { startDrift(-1, UTURN_CYCLES);           return "turn around (left)"; }
  if (cmd == "UTURN_RIGHT"){ startDrift(1, UTURN_CYCLES);            return "turn around (right)"; }
  if (cmd == "NUDGE_FWD")  { startMove(FORWARD, 0, NUDGE_MS);        return "little forward"; }
  if (cmd == "NUDGE_BACK") { startMove(BACKWARD, 0, NUDGE_MS);       return "little backward"; }
  if (cmd == "WHEELS_LEFT")  { startMove(STOPPED, -1, WHEELS_MS);    return "wheels left"; }
  if (cmd == "WHEELS_RIGHT") { startMove(STOPPED, 1, WHEELS_MS);     return "wheels right"; }
  if (cmd == "WHEELS_STRAIGHT") { stopMotion();                      return "wheels straight"; }
  if (cmd == "ZIGZAG")     { startZigzag();                          return "zigzag"; }
  if (cmd == "CIRCLE_LEFT")  { startCircle(-1);                      return "circle left"; }
  if (cmd == "CIRCLE_RIGHT") { startCircle(1);                       return "circle right"; }
  if (cmd == "PARK_LEFT")  { startPark(-1);                          return "park to the left"; }
  if (cmd == "PARK_RIGHT") { startPark(1);                           return "park to the right"; }
  if (cmd == "DANCE")      { startDance();                           return "dance"; }
  int n = stepsCount(cmd);
  if (n > 0) { startSteps(1, n);  return "forward " + String(n) + " steps"; }
  if (n < 0) { startSteps(-1, -n); return "backward " + String(-n) + " steps"; }
  if (cmd == "FWD5")       { startMove(FORWARD, 0, TIMED_DRIVE_MS);  return "forward 2 s"; }
  if (cmd == "BACK5")      { startMove(BACKWARD, 0, TIMED_DRIVE_MS); return "backward 2 s"; }
  if (cmd == "FWD_LEFT")   { startMove(FORWARD, -1, TIMED_TURN_MS);  return "forward left"; }
  if (cmd == "FWD_RIGHT")  { startMove(FORWARD, 1, TIMED_TURN_MS);   return "forward right"; }
  if (cmd == "BACK_LEFT")  { startMove(BACKWARD, -1, TIMED_TURN_MS); return "backward left"; }
  startMove(BACKWARD, 1, TIMED_TURN_MS);                             // BACK_RIGHT
  return "backward right";
}

// ======================= TEST (all commands) =======================

void startTest() {
  stopMotion();
  testIndex = 0;
  testShown = 0;
  testNextAt = millis();                   // first command at once
  Serial.println("TEST: running all " + String(TEST_COUNT) + " commands. Say STOP to end.");
}

void endTest(const char *why) {
  if (testIndex < 0) return;
  testIndex = -1;
  testShown = 0;
  Serial.println(String("TEST: ") + why);
}

// Called every loop: starts the next command once the last one is done.
void testTick() {
  if (testIndex < 0) return;
  unsigned long now = millis();
  bool busy = actionTimed || wiggling || seqOn || braking;
  if (busy) { testNextAt = now + TEST_GAP_MS; return; }   // 1 s after it ends
  if ((long)(now - testNextAt) < 0) return;
  if (testIndex >= TEST_COUNT) { endTest("done, every command ran"); return; }
  const char *cmd = TEST_LIST[testIndex];
  testShown = testIndex + 1;
  testIndex++;
  String note = runVoiceCommand(String(cmd));
  Serial.println("TEST " + String(testShown) + "/" + String(TEST_COUNT) + ": " + cmd + " -> " + note);
  testNextAt = now + TEST_GAP_MS;
  updateButtons();
}

// "M F L 1": controller mode, the full state in every packet.
void runControllerPacket(const String &msg) {
  if (msg.length() < 7) return;
  endTest("ended, the controller is in use");
  if (!engineOn || wiggling) return;      // engine off: arrows do nothing
  char d = msg.charAt(2), s = msg.charAt(4), v = msg.charAt(6);
  speedLevel = (v == '0') ? SLOW : FAST;
  voicePulse = false;                     // the controller uses its own Slow/Fast
  drivePower = 100;
  startMove(d == 'F' ? FORWARD : d == 'B' ? BACKWARD : STOPPED,
            s == 'L' ? -1 : s == 'R' ? 1 : 0, 0);   // hold while the arrow is held
  updateButtons();                                  // let go = release right now
}

void reply(const String &text) {
  udp.beginPacket(udp.remoteIP(), udp.remotePort());
  udp.print(text);
  udp.endPacket();
}

// Handles one waiting packet. Returns false when none is waiting.
bool handleUdp() {
  int size = udp.parsePacket();
  if (size <= 0) return false;
  int len = udp.read(packet, sizeof(packet) - 1);
  if (len <= 0) return true;
  packet[len] = '\0';

  String msg = String(packet);
  msg.trim();
  msg.toUpperCase();

  lastPacketAt = millis();
  if (!phoneActive) {
    Serial.println("Phone connected");
    lastVoiceSeq = -1;                     // a restarted app counts from new numbers
  }
  phoneActive = true;
  serialTest = false;
  digitalWrite(PIN_LED, HIGH);

  if (msg == "PING") { reply("PONG"); return true; }
  if (msg == "HB")   { reply("ST " + stateText()); return true; }

  if (msg.startsWith("M ")) {
    runControllerPacket(msg);
    reply("ST " + stateText());
    return true;
  }

  if (msg.startsWith("V ")) {              // "V 17 FWD5"
    int space = msg.indexOf(' ', 2);
    if (space < 0) { reply("UNKNOWN"); return true; }
    long seq = msg.substring(2, space).toInt();
    String cmd = msg.substring(space + 1);

    // The app re-sends if the answer gets lost. Don't run it twice.
    if (seq == lastVoiceSeq) { reply(lastVoiceReply); return true; }

    if (cmd != "TEST_ALL") endTest("ended by a new command");
    String note = runVoiceCommand(cmd);
    if (note == "") { reply("UNKNOWN " + cmd); return true; }
    lastVoiceSeq = seq;
    String head = note == "BLOCKED" ? "BLOCKED " : "OK ";
    updateButtons();
    lastVoiceReply = head + String(seq) + " " + cmd + " " + stateText();
    reply(lastVoiceReply);
    Serial.println("Voice: " + cmd + " -> " + (note == "BLOCKED" ? String("ignored, engine is OFF") : note));
    return true;
  }

  reply("UNKNOWN");
  return true;
}

// Presses each button for 0.5 s, one after the other, so you can check
// the wiring. Watch the car's wheels (lift the car first!).
void wiringTest() {
  struct { int pin; const char *name; } buttons[] = {
    { PIN_FWD, "FORWARD" }, { PIN_BACK, "BACKWARD" },
    { PIN_LEFT, "LEFT" },   { PIN_RIGHT, "RIGHT" },
  };
  stopMotion();
  wiggling = false;
  for (auto &b : buttons) {
    Serial.print("Pressing ");
    Serial.print(b.name);
    Serial.print(" (GPIO ");
    Serial.print(b.pin);
    Serial.println(")");
    setButton(b.pin, true);
    delay(500);
    setButton(b.pin, false);
    delay(500);
  }
  Serial.println("Wiring test done.");
}

void showTimes() {
  Serial.println("MOVE " + String(MOVE_MS) + "  TURN " + String(TIMED_TURN_MS) +
                 "  LONG " + String(TIMED_DRIVE_MS) +
                 "  DSTEER " + String(DRIFT_STEER_MS) + "  DFWD " + String(DRIFT_FWD_MS) +
                 "  DCOAST " + String(DRIFT_COAST_MS) + "  DBACK " + String(DRIFT_BACK_MS) +
                 "  DCYCLES " + String(DRIFT_CYCLES));
  Serial.println("UTURN " + String(UTURN_CYCLES) + "  NUDGE " + String(NUDGE_MS) +
                 "  STEPGAP " + String(STEP_GAP_MS) + "  WHEELS " + String(WHEELS_MS) +
                 "  ZIGLEG " + String(ZIGZAG_LEG_MS) + "  ZIGLEGS " + String(ZIGZAG_LEGS) +
                 "  CIRCLE " + String(CIRCLE_MS) + "  PARK " + String(PARK_BACK_MS) +
                 "  TESTGAP " + String(TEST_GAP_MS));
  Serial.println("BRAKE " + String(BRAKE_PERCENT) + "%  BRAKEMIN " + String(BRAKE_MIN_MS) +
                 "  BRAKEMAX " + String(BRAKE_MAX_MS) + "  BRAKEDELAY " + String(BRAKE_DELAY_MS) +
                 "  BRAKESETTLE " + String(BRAKE_SETTLE_MS) +
                 "  BRAKEB " + String(BRAKE_BACK_PERCENT) + "%  BRAKEBMIN " + String(BRAKE_BACK_MIN_MS) +
                 "  BRAKEBSKIP " + String(BRAKE_BACK_SKIP_MS) + "  BRAKEBTURN " + String(BRAKE_BACK_TURN));
  Serial.println("POWER " + String(VOICE_POWER) + "%  DPOWER " + String(DRIFT_POWER) +
                 "%  PULSE " + String(PULSE_MS) + "  PULSEMIN " + String(PULSE_MIN_ON_MS) +
                 "  RAMP " + String(RAMP_MS));
}

// "SET DFWD 700": changes a time until the ESP32 restarts, for tuning.
void setTime(const String &cmd) {
  int sp = cmd.indexOf(' ', 4);
  String name = sp > 0 ? cmd.substring(4, sp) : "";
  long v = sp > 0 ? cmd.substring(sp + 1).toInt() : -1;
  unsigned long *target = nullptr;
  if (name == "MOVE") target = &MOVE_MS;
  else if (name == "TURN") target = &TIMED_TURN_MS;
  else if (name == "LONG") target = &TIMED_DRIVE_MS;
  else if (name == "DSTEER") target = &DRIFT_STEER_MS;
  else if (name == "DFWD") target = &DRIFT_FWD_MS;
  else if (name == "DCOAST") target = &DRIFT_COAST_MS;
  else if (name == "DBACK") target = &DRIFT_BACK_MS;
  else if (name == "DCYCLES") target = &DRIFT_CYCLES;
  else if (name == "UTURN") target = &UTURN_CYCLES;
  else if (name == "NUDGE") target = &NUDGE_MS;
  else if (name == "STEPGAP") target = &STEP_GAP_MS;
  else if (name == "WHEELS") target = &WHEELS_MS;
  else if (name == "ZIGLEG") target = &ZIGZAG_LEG_MS;
  else if (name == "ZIGLEGS") target = &ZIGZAG_LEGS;
  else if (name == "CIRCLE") target = &CIRCLE_MS;
  else if (name == "PARK") target = &PARK_BACK_MS;
  else if (name == "TESTGAP") target = &TEST_GAP_MS;
  else if (name == "BRAKE") target = &BRAKE_PERCENT;
  else if (name == "BRAKEMIN") target = &BRAKE_MIN_MS;
  else if (name == "BRAKEMAX") target = &BRAKE_MAX_MS;
  else if (name == "BRAKEDELAY") target = &BRAKE_DELAY_MS;
  else if (name == "BRAKESETTLE") target = &BRAKE_SETTLE_MS;
  else if (name == "BRAKEB") target = &BRAKE_BACK_PERCENT;
  else if (name == "BRAKEBMIN") target = &BRAKE_BACK_MIN_MS;
  else if (name == "BRAKEBSKIP") target = &BRAKE_BACK_SKIP_MS;
  else if (name == "BRAKEBTURN") target = &BRAKE_BACK_TURN;
  else if (name == "POWER") target = &VOICE_POWER;
  else if (name == "DPOWER") target = &DRIFT_POWER;
  else if (name == "PULSE") target = &PULSE_MS;
  else if (name == "PULSEMIN") target = &PULSE_MIN_ON_MS;
  else if (name == "RAMP") target = &RAMP_MS;
  long maxV = name == "BRAKEBTURN" ? 1 : (name == "DCYCLES" || name == "UTURN") ? 5 : name == "ZIGLEGS" ? 10 :
              name == "BRAKE" || name == "BRAKEB" || name == "POWER" || name == "DPOWER" ? 100 : name == "BRAKEMAX" || name == "BRAKEMIN" || name == "BRAKEBMIN" ? 1000 : 5000;
  if (!target || v < 0 || v > maxV) {
    Serial.println("Use: SET <MOVE|TURN|LONG|DSTEER|DFWD|DCOAST|DBACK|DCYCLES|UTURN|NUDGE|STEPGAP|WHEELS|ZIGLEG|ZIGLEGS|CIRCLE|PARK|TESTGAP|BRAKE|BRAKEMIN|BRAKEMAX|BRAKEDELAY|BRAKESETTLE|BRAKEB|BRAKEBMIN|BRAKEBSKIP|BRAKEBTURN|POWER|DPOWER|PULSE|PULSEMIN|RAMP> <value>, e.g. SET DFWD 700");
    return;
  }
  *target = (unsigned long)v;
  Serial.print("OK. ");
  showTimes();
}

// Type a command in the Serial Monitor to test without the phone
// (lift the car first!): START, FWD, FWD5, BACK, BACK5, FWD_LEFT,
// FWD_RIGHT, BACK_LEFT, BACK_RIGHT, DRIFT_LEFT, DRIFT_RIGHT, STOP, OFF, TEST.
// Tuning: SHOW lists the times, SET <name> <ms> changes one (see setTime).
void handleSerial() {
  if (!Serial.available()) return;
  String cmd = Serial.readStringUntil('\n');
  cmd.trim();
  cmd.toUpperCase();
  if (cmd == "") return;
  if (cmd == "TEST") { endTest("ended"); serialTest = false; wiringTest(); return; }
  if (cmd == "TESTALL") cmd = "TEST_ALL";
  if (cmd != "TEST_ALL") endTest("ended by a new command");
  if (cmd == "SHOW") { showTimes(); return; }
  if (cmd.startsWith("SET ")) { setTime(cmd); return; }
  String note = runVoiceCommand(cmd);
  if (note == "") {
    Serial.println("Unknown. Try START FWD FWD5 BACK BACK5 FWD_LEFT FWD_RIGHT BACK_LEFT "
                   "BACK_RIGHT DRIFT_LEFT DRIFT_RIGHT UTURN_LEFT NUDGE_FWD FWD_STEPS_3 WHEELS_LEFT "
                   "ZIGZAG CIRCLE_LEFT PARK_RIGHT DANCE STOP OFF TEST, or SHOW / SET <name> <ms>");
    return;
  }
  if (note == "BLOCKED") note = "ignored, engine is OFF. Type START first";
  serialTest = driveDir != STOPPED || seqOn || steer != 0 || testIndex >= 0;  // failsafe paused while testing from the PC
  Serial.println("Test: " + note + "  -> " + stateText());
}

// ======================= FAILSAFE =======================

void onWifiEvent(WiFiEvent_t event) {
  if (event == ARDUINO_EVENT_WIFI_AP_STADISCONNECTED) stationLeft = true;
}

void checkFailsafe() {
  if (stationLeft) {                       // phone left the Wi-Fi
    stationLeft = false;
    if (!serialTest) {
      stopMotion();
      wiggling = false;
      phoneActive = false;
      digitalWrite(PIN_LED, LOW);
      endTest("ended, the phone left the Wi-Fi");
      Serial.println("FAILSAFE: phone left the Wi-Fi, all buttons released");
    }
  }
  if (phoneActive && millis() - lastPacketAt > FAILSAFE_MS) {
    phoneActive = false;
    digitalWrite(PIN_LED, LOW);
    if (!serialTest) {
      stopMotion();
      wiggling = false;
      endTest("ended, no signal from the phone");
      Serial.println("FAILSAFE: no signal from phone, all buttons released");
    }
  }
}

// ======================= SETUP / LOOP =======================

void setup() {
  // Release every button first, so nothing is pressed while starting.
  for (int i = 0; i < 40; i++) pinLevel[i] = -1;
  const int outs[] = { PIN_FWD, PIN_BACK, PIN_LEFT, PIN_RIGHT };
  for (int pin : outs) {
#if DIRECT_WIRING
    pinMode(pin, INPUT);          // released = not driven at all
#else
    digitalWrite(pin, LOW);       // released = PC817 LED off
    pinMode(pin, OUTPUT);
#endif
    setButton(pin, false);
  }
  pinMode(PIN_LED, OUTPUT);
  digitalWrite(PIN_LED, LOW);

  Serial.begin(115200);
  Serial.setTimeout(20);

  WiFi.onEvent(onWifiEvent);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASSWORD);
  WiFi.setSleep(false);                    // lowest latency
  udp.begin(UDP_PORT);

  Serial.print("Wi-Fi \"");
  Serial.print(AP_SSID);
  Serial.print("\" started at ");
  Serial.print(WiFi.softAPIP());
  Serial.print(", UDP port ");
  Serial.println(UDP_PORT);
  Serial.println(DIRECT_WIRING ? "Wiring: DIRECT (pressed = pin to GND)" : "Wiring: PC817 optocouplers (pressed = pin HIGH)");
  Serial.println("Remote buttons: FWD=26 BACK=27 LEFT=19 RIGHT=18. Engine is OFF.");
  Serial.println("Type START, then FWD5, STOP, OFF ... or TEST to check the wiring.");
}

void loop() {
  // Handle EVERY packet that is waiting, not just one, so a voice command
  // never waits behind heartbeats. The loop has no delay() anywhere: a
  // command presses the remote's button well under 1 ms after it arrives.
  for (int i = 0; i < 8 && handleUdp(); i++) {}
  handleSerial();
  checkFailsafe();
  testTick();
  updateButtons();
}
