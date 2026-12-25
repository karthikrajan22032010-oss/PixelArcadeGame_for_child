#include <WiFi.h>
#include <WebServer.h>
#include <WebSocketsServer.h>
#include <FastLED.h>

// ================= HARDWARE CONFIG (ESP32-C3 SuperMini) =================
#define DATA_PIN        3        // WS2812B DIN (via 330 ohm resistor)
#define BTN_RED_PIN     4        // Red push button -> GND
#define BTN_GREEN_PIN   5        // Green push button -> GND
#define BTN_BLUE_PIN    6        // Blue push button -> GND
#define MODE_BTN_PIN    7        // Mode cycle PUSH button -> GND
#define BUZZER_PIN      10       // GPIO 10 -> 1k resistor -> BC548 Base

#define NUM_LEDS        60       // 60-LED WS2812B strip
#define LED_TYPE        WS2812B
#define COLOR_ORDER     GRB
#define BRIGHTNESS      95       // 0-255

// ================= WIFI AP CONFIG ==================
const char* AP_SSID = "LED-Arcade-Game";
const char* AP_PASS = "12345678";

// ================= GAME CONSTANTS (Tuned for 60 LEDs) ==================
#define MAX_ENEMIES     20
#define MAX_BULLETS     10
#define ENEMY_LEN       3
#define BULLET_SPEED    75.0f
#define DEBOUNCE_MS     40
#define MAX_SIMON_LEN   25
#define MEM_TILES       6        // 6 tiles x 10 LEDs = 60 LEDs

CRGB leds[NUM_LEDS];
WebServer server(80);
WebSocketsServer webSocket(81);

enum GameMode  {
  MODE_SHOOTER = 0,
  MODE_CHASE   = 1,
  MODE_REFLEX  = 2,
  MODE_TUG     = 3,
  MODE_SIMON   = 4,
  MODE_MEMORY  = 5
};
enum GameState { IDLE, PLAYING, GAME_OVER };

const uint8_t NUM_MODES = 6;
GameMode  gameMode  = MODE_SHOOTER;
GameState gameState = IDLE;

// --- Non-Blocking Buzzer Sequencer (BC548 Low-Side Driver Safe) ---
struct Note { uint16_t freq; uint16_t durMs; };
Note sfxQueue[4];
uint8_t sfxLen = 0;
uint8_t sfxIdx = 0;
unsigned long sfxNextMs = 0;

void playSfx(const Note* notes, uint8_t count) {
  sfxLen = min(count, (uint8_t)4);
  for (uint8_t i = 0; i < sfxLen; i++) sfxQueue[i] = notes[i];
  sfxIdx = 0;
  sfxNextMs = 0;
}

void updateBuzzer() {
  unsigned long now = millis();
  if (sfxIdx >= sfxLen) {
    if (sfxLen > 0 && now >= sfxNextMs) {
      noTone(BUZZER_PIN);
      digitalWrite(BUZZER_PIN, LOW); // Keep BC548 completely OFF
      sfxLen = 0;
    }
    return;
  }
  if (now >= sfxNextMs) {
    uint16_t f = sfxQueue[sfxIdx].freq;
    uint16_t d = sfxQueue[sfxIdx].durMs;
    if (f > 0) tone(BUZZER_PIN, f, d);
    else { noTone(BUZZER_PIN); digitalWrite(BUZZER_PIN, LOW); }
    sfxNextMs = now + d + 15;
    sfxIdx++;
  }
}

void sfxShoot()    { const Note n[] = {{880, 45}}; playSfx(n, 1); }
void sfxHit()      { const Note n[] = {{700, 55}, {1100, 75}}; playSfx(n, 2); }
void sfxBullseye() { const Note n[] = {{880, 60}, {1320, 60}, {1760, 110}}; playSfx(n, 3); }
void sfxMiss()     { const Note n[] = {{220, 110}}; playSfx(n, 1); }
void sfxMode()     { const Note n[] = {{520, 50}, {780, 60}}; playSfx(n, 2); }
void sfxStart()    { const Note n[] = {{440, 60}, {660, 60}, {880, 90}}; playSfx(n, 3); }
void sfxGameOver() { const Note n[] = {{400, 140}, {300, 140}, {200, 260}}; playSfx(n, 3); }
void sfxTug()      { const Note n[] = {{600, 25}}; playSfx(n, 1); }
void sfxMove()     { const Note n[] = {{480, 25}}; playSfx(n, 1); }
void sfxFlip()     { const Note n[] = {{720, 35}}; playSfx(n, 1); }
void sfxSimonColor(uint8_t c, uint16_t dur = 240) {
  uint16_t freqs[3] = {523, 659, 784}; // C5, E5, G5
  const Note n[] = {{freqs[c % 3], dur}};
  playSfx(n, 1);
}

// --- Physical Input Debounce Struct ---
struct DebouncedInput {
  uint8_t pin;
  bool lastReading;
  bool stableState;
  unsigned long lastChangeMs;
};

DebouncedInput btnRed    = { BTN_RED_PIN,   HIGH, HIGH, 0 };
DebouncedInput btnGreen  = { BTN_GREEN_PIN, HIGH, HIGH, 0 };
DebouncedInput btnBlue   = { BTN_BLUE_PIN,  HIGH, HIGH, 0 };
DebouncedInput btnMode   = { MODE_BTN_PIN,  HIGH, HIGH, 0 };

// --- Shooter State ---
struct Enemy  { float pos; uint8_t color; bool active; };
struct Bullet { float pos; uint8_t color; bool active; };
Enemy  enemies[MAX_ENEMIES];
Bullet bullets[MAX_BULLETS];
unsigned long lastSpawnMs = 0;
int hitFlashPos = -1;
unsigned long hitFlashMs = 0;

// --- LED Chase State ---
float chasePos = 0.0f;
int   chaseDir = 1;
float chaseSpeed = 30.0f;
int   targetCenter = NUM_LEDS / 2;
int   targetRadius = 3;
int   chaseLives = 3;
unsigned long chasePauseUntil = 0;
int   chaseResult = 0;

// --- Reflex Duel State ---
uint8_t reflexColor = 0;
unsigned long reflexStartMs = 0;
unsigned long reflexLimitMs = 2000;
unsigned long reflexPauseUntil = 0;
int reflexLives = 3;
int reflexResult = 0;

// --- Tug of War State ---
int tugPos = NUM_LEDS / 2;
uint8_t tugWinner = 0;

// --- Simon Says State ---
uint8_t simonSeq[MAX_SIMON_LEN];
uint8_t simonLen = 0;
uint8_t simonPlayIdx = 0;
uint8_t simonInputIdx = 0;
bool    simonShowing = false;
bool    simonLit = false;
unsigned long simonTimerMs = 0;
unsigned long simonPauseUntil = 0;
int     simonFlashColor = -1;

// --- Memory Brain State (6 tiles: 2 Red, 2 Green, 2 Blue) ---
uint8_t memColors[MEM_TILES];
bool    memMatched[MEM_TILES];
int     memCursor = 0;
int     memFirstPick = -1;
int     memSecondPick = -1;
int     memLives = 3;
int     memLevel = 1;
unsigned long memPeekUntil = 0;
unsigned long memResolveUntil = 0;

// --- Shared State ---
int score = 0;
int bests[6] = {0, 0, 0, 0, 0, 0};
unsigned long lastFrameMs = 0;
unsigned long gameOverMs = 0;
unsigned long modeFlashUntil = 0;

// ================= EMBEDDED MOBILE WEB UI =================
const char index_html[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0, maximum-scale=1.0, user-scalable=no">
<title>LED Arcade</title>
<style>
  * { box-sizing: border-box; user-select: none; -webkit-user-select: none; -webkit-tap-highlight-color: transparent; }
  body {
    margin: 0; padding: 14px;
    font-family: system-ui, -apple-system, sans-serif;
    background: linear-gradient(135deg, #0f172a, #1e1b4b, #0f172a);
    color: #fff; min-height: 100vh;
    display: flex; flex-direction: column; justify-content: space-between; align-items: center;
  }
  .wrap { width: 100%; max-width: 420px; }
  .header { display: flex; justify-content: space-between; align-items: center; margin-bottom: 12px; }
  .title { font-size: 1.25rem; font-weight: 900; letter-spacing: 1px; background: linear-gradient(90deg, #ff4d4d, #4ade80, #38bdf8); -webkit-background-clip: text; -webkit-text-fill-color: transparent; }
  .status { font-size: 0.75rem; padding: 4px 10px; border-radius: 999px; background: #334155; display: flex; align-items: center; gap: 6px; }
  .dot { width: 8px; height: 8px; border-radius: 50%; background: #ef4444; }
  .dot.ok { background: #22c55e; box-shadow: 0 0 8px #22c55e; }

  .tabs { display: grid; grid-template-columns: repeat(3, 1fr); gap: 6px; background: rgba(255,255,255,0.06); padding: 5px; border-radius: 14px; margin-bottom: 12px; }
  .tab {
    border: none; border-radius: 10px; padding: 9px 4px; font-weight: 800; font-size: 0.72rem;
    background: transparent; color: #94a3b8; cursor: pointer; letter-spacing: 0.3px;
  }
  .tab.active { background: linear-gradient(90deg, #6366f1, #06b6d4); color: #fff; box-shadow: 0 4px 12px rgba(99,102,241,0.35); }

  .scoreboard {
    background: rgba(255,255,255,0.07); border: 1px solid rgba(255,255,255,0.12);
    border-radius: 18px; padding: 16px; text-align: center; margin-bottom: 12px;
  }
  .score-label { font-size: 0.75rem; text-transform: uppercase; letter-spacing: 2px; color: #94a3b8; }
  .score-val { font-size: 3.2rem; font-weight: 900; line-height: 1.05; margin: 4px 0; }
  .meta { display: flex; justify-content: center; gap: 16px; font-size: 0.9rem; color: #cbd5e1; margin-top: 4px; }
  .lives { color: #f43f5e; letter-spacing: 2px; }
  .msg { margin-top: 8px; font-size: 0.95rem; font-weight: 700; min-height: 22px; color: #fbbf24; }

  .start-btn {
    width: 100%; padding: 14px; border: none; border-radius: 14px;
    font-size: 1.05rem; font-weight: 800; letter-spacing: 1px; color: #0f172a;
    background: linear-gradient(90deg, #facc15, #fb923c);
    box-shadow: 0 6px 20px rgba(250,204,21,0.35); cursor: pointer; margin-bottom: 14px;
  }
  .start-btn:active { transform: scale(0.97); }

  .rgb-controls { display: grid; grid-template-columns: repeat(3, 1fr); gap: 12px; }
  .fire-btn {
    height: 135px; border: none; border-radius: 20px;
    font-size: 1.0rem; font-weight: 900; color: #fff; letter-spacing: 1px;
    cursor: pointer; touch-action: manipulation; transition: transform 0.06s ease;
  }
  .fire-btn:active { transform: scale(0.93); filter: brightness(1.25); }
  .red   { background: linear-gradient(180deg, #ef4444, #b91c1c); box-shadow: 0 8px 24px rgba(239,68,68,0.45); }
  .green { background: linear-gradient(180deg, #22c55e, #15803d); box-shadow: 0 8px 24px rgba(34,197,94,0.45); }
  .blue  { background: linear-gradient(180deg, #3b82f6, #1d4ed8); box-shadow: 0 8px 24px rgba(59,130,246,0.45); }

  .chase-controls { display: none; }
  .stop-btn {
    width: 100%; height: 145px; border: none; border-radius: 24px;
    font-size: 1.6rem; font-weight: 900; color: #fff; letter-spacing: 2px;
    background: linear-gradient(180deg, #06b6d4, #2563eb);
    box-shadow: 0 10px 28px rgba(6,182,212,0.45);
    cursor: pointer; touch-action: manipulation; transition: transform 0.05s ease;
  }
  .stop-btn:active { transform: scale(0.94); filter: brightness(1.25); }

  .tug-controls { display: none; grid-template-columns: 1fr 1fr; gap: 12px; }
  .tug-btn {
    height: 145px; border: none; border-radius: 22px;
    font-size: 1.25rem; font-weight: 900; color: #fff; letter-spacing: 1px;
    cursor: pointer; touch-action: manipulation; transition: transform 0.05s ease;
  }
  .tug-btn:active { transform: scale(0.93); filter: brightness(1.25); }
</style>
</head>
<body>
  <div class="wrap">
    <div class="header">
      <div class="title">LED ARCADE</div>
      <div class="status"><span id="dot" class="dot"></span><span id="st">Connecting...</span></div>
    </div>

    <div class="tabs">
      <button id="tab0" class="tab active" onclick="setMode(0)">SHOOTER</button>
      <button id="tab1" class="tab" onclick="setMode(1)">LED CHASE</button>
      <button id="tab2" class="tab" onclick="setMode(2)">REFLEX</button>
      <button id="tab3" class="tab" onclick="setMode(3)">TUG WAR</button>
      <button id="tab4" class="tab" onclick="setMode(4)">SIMON</button>
      <button id="tab5" class="tab" onclick="setMode(5)">MEMORY</button>
    </div>

    <div class="scoreboard">
      <div id="scoreLabel" class="score-label">Score</div>
      <div id="score" class="score-val">0</div>
      <div class="meta">
        <span id="bestWrap">Best: <strong id="best">0</strong></span>
        <span id="livesBox" class="lives" style="display:none;">&#10084;&#10084;&#10084;</span>
      </div>
      <div id="msg" class="msg">Tap START or press any button</div>
    </div>

    <button id="startBtn" class="start-btn" onclick="startGame()">START GAME</button>

    <div id="rgbCtrl" class="rgb-controls">
      <button id="btnR" class="fire-btn red"   onpointerdown="act(0)">RED</button>
      <button id="btnG" class="fire-btn green" onpointerdown="act(1)">GREEN</button>
      <button id="btnB" class="fire-btn blue"  onpointerdown="act(2)">BLUE</button>
    </div>

    <div id="chaseCtrl" class="chase-controls">
      <button class="stop-btn" onpointerdown="stopChase()">STOP LIGHT</button>
    </div>

    <div id="tugCtrl" class="tug-controls">
      <button class="tug-btn red"  onpointerdown="act(0)">P1 RED<br>MASH!</button>
      <button class="tug-btn blue" onpointerdown="act(2)">P2 BLUE<br>MASH!</button>
    </div>
  </div>

<script>
  let ws;
  let currentMode = 0;
  let bests = [0, 0, 0, 0, 0, 0];
  const AudioCtx = window.AudioContext || window.webkitAudioContext;
  let audioCtx = null;

  function initAudio() {
    if (!audioCtx) audioCtx = new AudioCtx();
    if (audioCtx.state === 'suspended') audioCtx.resume();
  }

  function playTone(f1, f2, dur, type = 'square', vol = 0.14) {
    if (!audioCtx) return;
    const osc = audioCtx.createOscillator();
    const gain = audioCtx.createGain();
    osc.type = type;
    osc.frequency.setValueAtTime(f1, audioCtx.currentTime);
    osc.frequency.exponentialRampToValueAtTime(f2, audioCtx.currentTime + dur);
    gain.gain.setValueAtTime(vol, audioCtx.currentTime);
    gain.gain.exponentialRampToValueAtTime(0.001, audioCtx.currentTime + dur);
    osc.connect(gain); gain.connect(audioCtx.destination);
    osc.start(); osc.stop(audioCtx.currentTime + dur);
  }

  function sfxShoot()    { playTone(750, 220, 0.08, 'triangle', 0.14); }
  function sfxHit()      { playTone(520, 1040, 0.11, 'sine', 0.18); }
  function sfxBullseye() {
    playTone(660, 1320, 0.10, 'sine', 0.2);
    setTimeout(() => playTone(880, 1760, 0.14, 'sine', 0.2), 90);
  }
  function sfxMiss()     { playTone(190, 105, 0.14, 'sawtooth', 0.14); }
  function sfxOver()     {
    playTone(400, 180, 0.2, 'sawtooth', 0.15);
    setTimeout(() => playTone(260, 90, 0.35, 'sawtooth', 0.15), 180);
  }

  function updateModeUI(m) {
    currentMode = m;
    for (let i = 0; i < 6; i++) {
      document.getElementById('tab' + i).classList.toggle('active', i === m);
    }
    const isRgb = (m === 0 || m === 2 || m === 4 || m === 5);
    document.getElementById('rgbCtrl').style.display   = isRgb ? 'grid' : 'none';
    document.getElementById('chaseCtrl').style.display = (m === 1) ? 'block' : 'none';
    document.getElementById('tugCtrl').style.display   = (m === 3) ? 'grid' : 'none';
    document.getElementById('livesBox').style.display  = (m === 1 || m === 2 || m === 5) ? 'inline' : 'none';
    document.getElementById('bestWrap').style.display  = (m === 3) ? 'none' : 'inline';
    document.getElementById('scoreLabel').textContent  = (m === 3) ? 'Position' : 'Score';
    document.getElementById('btnR').innerHTML = (m === 5) ? '&larr; LEFT' : 'RED';
    document.getElementById('btnG').innerHTML = (m === 5) ? 'FLIP' : 'GREEN';
    document.getElementById('btnB').innerHTML = (m === 5) ? 'RIGHT &rarr;' : 'BLUE';
    document.getElementById('best').textContent = bests[m];
    document.getElementById('score').textContent = (m === 3) ? '30' : '0';
    document.getElementById('startBtn').textContent = 'START GAME';
    document.getElementById('msg').textContent = 'Tap START or press any button';
  }

  function renderLives(n) {
    document.getElementById('livesBox').innerHTML = '&#10084;'.repeat(Math.max(0, n));
  }

  function connectWS() {
    ws = new WebSocket('ws://' + location.hostname + ':81/');
    ws.onopen = () => {
      document.getElementById('dot').classList.add('ok');
      document.getElementById('st').textContent = 'Connected';
    };
    ws.onclose = () => {
      document.getElementById('dot').classList.remove('ok');
      document.getElementById('st').textContent = 'Reconnecting...';
      setTimeout(connectWS, 1500);
    };
    ws.onmessage = (e) => {
      const p = e.data.split(':');
      if (p[0] === 'SYNC') {
        bests = [parseInt(p[3])||0, parseInt(p[4])||0, parseInt(p[5])||0, 0, parseInt(p[6])||0, parseInt(p[7])||0];
        updateModeUI(parseInt(p[1]) || 0);
        document.getElementById('score').textContent = p[2];
        renderLives(3);
      } else if (p[0] === 'MODE') {
        updateModeUI(parseInt(p[1]) || 0);
        renderLives(3);
      } else if (p[0] === 'START') {
        updateModeUI(parseInt(p[1]) || 0);
        renderLives(3);
        const hints = [
          'Shoot matching colors!',
          'Stop light on GREEN zone!',
          'Press the strip color fast!',
          'Mash RED vs BLUE!',
          'Watch the color sequence...',
          'Memorize the 6 color tiles!'
        ];
        document.getElementById('msg').textContent = hints[currentMode];
        document.getElementById('startBtn').textContent = 'RESTART';
      } else if (p[0] === 'SIMON') {
        document.getElementById('msg').textContent = (p[1] === 'WATCH') ? 'Watch the strip...' : 'Your turn! Repeat it';
      } else if (p[0] === 'MEM') {
        document.getElementById('msg').textContent = (p[1] === 'PEEK') ? 'Memorize the colors!' : 'Find matching pairs!';
      } else if (p[0] === 'HIT') {
        document.getElementById('score').textContent = p[1];
        if (p[2] === 'BULLSEYE') {
          document.getElementById('msg').textContent = 'BULLSEYE! +2';
          sfxBullseye();
        } else if (p[2] === 'PAIR') {
          document.getElementById('msg').textContent = 'PAIR MATCHED! +1';
          sfxHit();
        } else if (p[2] === 'CLEAR') {
          document.getElementById('msg').textContent = 'BOARD CLEARED! +2';
          sfxBullseye();
        } else {
          if (currentMode === 1) document.getElementById('msg').textContent = 'NICE CATCH! +1';
          if (currentMode === 2) document.getElementById('msg').textContent = 'FAST! +1';
          if (currentMode === 4) document.getElementById('msg').textContent = 'ROUND CLEARED! +1';
          sfxHit();
        }
      } else if (p[0] === 'TUG') {
        document.getElementById('score').textContent = p[1];
      } else if (p[0] === 'MISS') {
        sfxMiss();
        if ((currentMode === 1 || currentMode === 2 || currentMode === 5) && p[1] !== undefined) {
          renderLives(parseInt(p[1]));
          document.getElementById('msg').textContent = (currentMode === 5) ? 'NOT A MATCH!' : 'MISSED!';
        }
      } else if (p[0] === 'OVER') {
        if (currentMode === 3) {
          document.getElementById('msg').textContent = (p[1] === '0') ? 'RED WINS!' : 'BLUE WINS!';
        } else {
          document.getElementById('score').textContent = p[1];
          bests[currentMode] = parseInt(p[2]) || bests[currentMode];
          document.getElementById('best').textContent = bests[currentMode];
          if (currentMode === 1 || currentMode === 2 || currentMode === 5) renderLives(0);
          document.getElementById('msg').textContent = 'GAME OVER!';
        }
        document.getElementById('startBtn').textContent = 'PLAY AGAIN';
        sfxOver();
      }
    };
  }

  function setMode(m) {
    initAudio();
    if (ws && ws.readyState === 1) ws.send('MODE:' + m);
  }

  function startGame() {
    initAudio();
    if (ws && ws.readyState === 1) ws.send('START');
  }

  function act(c) {
    initAudio();
    if (currentMode === 0) sfxShoot();
    if (ws && ws.readyState === 1) ws.send('ACT:' + c);
  }

  function stopChase() {
    initAudio();
    if (ws && ws.readyState === 1) ws.send('STOP');
  }

  connectWS();
</script>
</body>
</html>
)rawliteral";

// ================= HELPER FUNCTIONS =================
CRGB getColor(uint8_t c) {
  if (c == 0) return CRGB::Red;
  if (c == 1) return CRGB::Green;
  return CRGB::Blue;
}

void pickNewTarget() {
  targetCenter = random(7, NUM_LEDS - 7);
}

void setGameMode(GameMode newMode) {
  gameMode = newMode;
  gameState = IDLE;
  score = 0;
  modeFlashUntil = millis() + 380;
  sfxMode();
  webSocket.broadcastTXT("MODE:" + String((int)gameMode));
}

void cycleGameMode() {
  GameMode nextMode = (GameMode)(((int)gameMode + 1) % NUM_MODES);
  setGameMode(nextMode);
}

void pickNextReflex() {
  reflexColor = random(0, 3);
  reflexStartMs = millis();
  reflexLimitMs = max(650, 2200 - (score * 90));
}

void startSimonRound() {
  if (simonLen < MAX_SIMON_LEN) {
    simonSeq[simonLen++] = random(0, 3);
  }
  simonShowing = true;
  simonLit = false;
  simonPlayIdx = 0;
  simonInputIdx = 0;
  simonTimerMs = millis() + 500;
  simonFlashColor = -1;
  webSocket.broadcastTXT("SIMON:WATCH");
}

void startMemoryRound() {
  uint8_t deck[MEM_TILES] = {0, 0, 1, 1, 2, 2};
  for (int i = MEM_TILES - 1; i > 0; i--) {
    int j = random(0, i + 1);
    uint8_t tmp = deck[i];
    deck[i] = deck[j];
    deck[j] = tmp;
  }
  for (int i = 0; i < MEM_TILES; i++) {
    memColors[i] = deck[i];
    memMatched[i] = false;
  }
  memCursor = 0;
  memFirstPick = -1;
  memSecondPick = -1;
  memResolveUntil = 0;
  unsigned long peekMs = max(900, 2600 - (memLevel - 1) * 350);
  memPeekUntil = millis() + peekMs;
  webSocket.broadcastTXT("MEM:PEEK");
}

void resetGame() {
  score = 0;
  gameState = PLAYING;
  lastFrameMs = millis();

  if (gameMode == MODE_SHOOTER) {
    for (int i = 0; i < MAX_ENEMIES; i++) enemies[i].active = false;
    for (int i = 0; i < MAX_BULLETS; i++) bullets[i].active = false;
    hitFlashPos = -1;
    lastSpawnMs = millis() - 1200;
  } else if (gameMode == MODE_CHASE) {
    chasePos = 0.0f;
    chaseDir = 1;
    chaseSpeed = 30.0f;
    targetCenter = NUM_LEDS / 2;
    targetRadius = 3;
    chaseLives = 3;
    chasePauseUntil = 0;
    chaseResult = 0;
  } else if (gameMode == MODE_REFLEX) {
    reflexLives = 3;
    reflexPauseUntil = 0;
    reflexResult = 0;
    pickNextReflex();
  } else if (gameMode == MODE_TUG) {
    tugPos = NUM_LEDS / 2;
    tugWinner = 0;
  } else if (gameMode == MODE_SIMON) {
    simonLen = 0;
    simonPauseUntil = 0;
    startSimonRound();
  } else if (gameMode == MODE_MEMORY) {
    memLives = 3;
    memLevel = 1;
    startMemoryRound();
  }

  sfxStart();
  webSocket.broadcastTXT("START:" + String((int)gameMode));
}

// ================= GAME 1: COLOR SHOOTER =================
void spawnEnemy() {
  for (int i = 0; i < MAX_ENEMIES; i++) {
    if (enemies[i].active && enemies[i].pos > (NUM_LEDS - ENEMY_LEN - 3)) return;
  }
  for (int i = 0; i < MAX_ENEMIES; i++) {
    if (!enemies[i].active) {
      enemies[i].active = true;
      enemies[i].pos = NUM_LEDS - 1;
      enemies[i].color = random(0, 3);
      break;
    }
  }
}

void fireBullet(uint8_t color) {
  if (gameState != PLAYING || gameMode != MODE_SHOOTER) return;
  for (int i = 0; i < MAX_BULLETS; i++) {
    if (!bullets[i].active) {
      bullets[i].active = true;
      bullets[i].pos = 0.0f;
      bullets[i].color = color;
      sfxShoot();
      break;
    }
  }
}

void updateShooter(unsigned long now, float dt) {
  float enemySpeed = min(4.5f + (score * 0.25f), 15.0f);
  unsigned long spawnInterval = max((int)(1650 - (score * 35)), 550);

  if (now - lastSpawnMs >= spawnInterval) {
    spawnEnemy();
    lastSpawnMs = now;
  }

  for (int i = 0; i < MAX_ENEMIES; i++) {
    if (enemies[i].active) {
      enemies[i].pos -= enemySpeed * dt;
      if (enemies[i].pos <= 0.0f) {
        gameState = GAME_OVER;
        gameOverMs = now;
        if (score > bests[MODE_SHOOTER]) bests[MODE_SHOOTER] = score;
        sfxGameOver();
        webSocket.broadcastTXT("OVER:" + String(score) + ":" + String(bests[MODE_SHOOTER]));
        return;
      }
    }
  }

  for (int b = 0; b < MAX_BULLETS; b++) {
    if (!bullets[b].active) continue;
    bullets[b].pos += BULLET_SPEED * dt;
    if (bullets[b].pos >= NUM_LEDS) { bullets[b].active = false; continue; }

    int frontIdx = -1;
    float minPos = NUM_LEDS + 10.0f;
    for (int e = 0; e < MAX_ENEMIES; e++) {
      if (enemies[e].active && enemies[e].pos < minPos) {
        minPos = enemies[e].pos;
        frontIdx = e;
      }
    }

    if (frontIdx != -1 && bullets[b].pos >= enemies[frontIdx].pos) {
      if (bullets[b].color == enemies[frontIdx].color) {
        hitFlashPos = (int)enemies[frontIdx].pos;
        hitFlashMs = now;
        enemies[frontIdx].active = false;
        score++;
        sfxHit();
        webSocket.broadcastTXT("HIT:" + String(score) + ":OK");
      } else {
        sfxMiss();
        webSocket.broadcastTXT("MISS");
      }
      bullets[b].active = false;
    }
  }

  FastLED.clear();
  for (int i = 0; i < MAX_ENEMIES; i++) {
    if (!enemies[i].active) continue;
    int s = (int)enemies[i].pos;
    CRGB col = getColor(enemies[i].color);
    for (int k = 0; k < ENEMY_LEN; k++) {
      if (s + k >= 0 && s + k < NUM_LEDS) leds[s + k] = col;
    }
  }
  for (int b = 0; b < MAX_BULLETS; b++) {
    if (!bullets[b].active) continue;
    int idx = (int)bullets[b].pos;
    CRGB col = getColor(bullets[b].color);
    if (idx >= 0 && idx < NUM_LEDS) leds[idx] = col;
    if (idx - 1 >= 0 && idx - 1 < NUM_LEDS) leds[idx - 1] = col.nscale8(120);
  }
  if (hitFlashPos >= 0 && (now - hitFlashMs < 80)) {
    for (int k = -1; k <= 1; k++) {
      int idx = hitFlashPos + k;
      if (idx >= 0 && idx < NUM_LEDS) leds[idx] = CRGB::White;
    }
  }
  FastLED.show();
}

// ================= GAME 2: LED CHASE =================
void handleChaseStop() {
  if (gameState != PLAYING || gameMode != MODE_CHASE) return;
  unsigned long now = millis();
  if (now < chasePauseUntil) return;

  int posIdx = round(chasePos);
  int dist = abs(posIdx - targetCenter);

  if (dist == 0) {
    score += 2;
    chaseResult = 2;
    chasePauseUntil = now + 500;
    chaseSpeed = min(chaseSpeed + 5.5f, 95.0f);
    sfxBullseye();
    webSocket.broadcastTXT("HIT:" + String(score) + ":BULLSEYE");
  } else if (dist <= targetRadius) {
    score += 1;
    chaseResult = 1;
    chasePauseUntil = now + 450;
    chaseSpeed = min(chaseSpeed + 4.0f, 95.0f);
    sfxHit();
    webSocket.broadcastTXT("HIT:" + String(score) + ":OK");
  } else {
    chaseLives--;
    chaseResult = -1;
    if (chaseLives <= 0) {
      gameState = GAME_OVER;
      gameOverMs = now;
      if (score > bests[MODE_CHASE]) bests[MODE_CHASE] = score;
      sfxGameOver();
      webSocket.broadcastTXT("OVER:" + String(score) + ":" + String(bests[MODE_CHASE]));
    } else {
      chasePauseUntil = now + 500;
      sfxMiss();
      webSocket.broadcastTXT("MISS:" + String(chaseLives));
    }
  }
}

void updateChase(unsigned long now, float dt) {
  if (chasePauseUntil > 0 && now >= chasePauseUntil) {
    chasePauseUntil = 0;
    if (chaseResult > 0) {
      if (score >= 3) pickNewTarget();
      if (score >= 12) targetRadius = 1;
      else if (score >= 6) targetRadius = 2;
    }
    chaseResult = 0;
  }

  if (chasePauseUntil == 0) {
    chasePos += chaseDir * chaseSpeed * dt;
    if (chasePos >= NUM_LEDS - 1) { chasePos = NUM_LEDS - 1; chaseDir = -1; }
    else if (chasePos <= 0.0f)    { chasePos = 0.0f;         chaseDir = 1;  }
  }

  FastLED.clear();
  for (int i = targetCenter - targetRadius; i <= targetCenter + targetRadius; i++) {
    if (i >= 0 && i < NUM_LEDS) {
      leds[i] = (i == targetCenter) ? CRGB(255, 200, 0) : CRGB(0, 140, 0);
    }
  }

  int head = round(chasePos);
  if (chasePauseUntil > 0) {
    CRGB flashCol = (chaseResult == 2) ? CRGB::Gold : (chaseResult == 1 ? CRGB::Green : CRGB::Red);
    if (((now / 80) % 2) == 0) {
      for (int k = -1; k <= 1; k++) {
        int idx = head + k;
        if (idx >= 0 && idx < NUM_LEDS) leds[idx] = flashCol;
      }
    }
  } else {
    for (int t = 0; t < 4; t++) {
      int idx = head - (t * chaseDir);
      if (idx >= 0 && idx < NUM_LEDS) {
        if (t == 0)      leds[idx] = CRGB::White;
        else if (t == 1) leds[idx] = CRGB::Aqua;
        else if (t == 2) leds[idx] = CRGB(0, 90, 130);
        else             leds[idx] = CRGB(0, 30, 50);
      }
    }
  }
  FastLED.show();
}

// ================= GAME 3: REFLEX DUEL =================
void handleReflexInput(uint8_t color) {
  if (gameState != PLAYING || gameMode != MODE_REFLEX) return;
  unsigned long now = millis();
  if (now < reflexPauseUntil) return;

  if (color == reflexColor) {
    score++;
    reflexResult = 1;
    reflexPauseUntil = now + 260;
    sfxHit();
    webSocket.broadcastTXT("HIT:" + String(score) + ":OK");
  } else {
    reflexLives--;
    reflexResult = -1;
    if (reflexLives <= 0) {
      gameState = GAME_OVER;
      gameOverMs = now;
      if (score > bests[MODE_REFLEX]) bests[MODE_REFLEX] = score;
      sfxGameOver();
      webSocket.broadcastTXT("OVER:" + String(score) + ":" + String(bests[MODE_REFLEX]));
    } else {
      reflexPauseUntil = now + 380;
      sfxMiss();
      webSocket.broadcastTXT("MISS:" + String(reflexLives));
    }
  }
}

void updateReflex(unsigned long now) {
  if (reflexPauseUntil > 0) {
    if (now >= reflexPauseUntil) {
      reflexPauseUntil = 0;
      pickNextReflex();
    } else {
      fill_solid(leds, NUM_LEDS, (reflexResult > 0) ? CRGB::White : CRGB::Red);
      FastLED.show();
      return;
    }
  }

  unsigned long elapsed = now - reflexStartMs;
  if (elapsed >= reflexLimitMs) {
    reflexLives--;
    reflexResult = -1;
    if (reflexLives <= 0) {
      gameState = GAME_OVER;
      gameOverMs = now;
      if (score > bests[MODE_REFLEX]) bests[MODE_REFLEX] = score;
      sfxGameOver();
      webSocket.broadcastTXT("OVER:" + String(score) + ":" + String(bests[MODE_REFLEX]));
    } else {
      reflexPauseUntil = now + 380;
      sfxMiss();
      webSocket.broadcastTXT("MISS:" + String(reflexLives));
    }
    return;
  }

  int litCount = map(reflexLimitMs - elapsed, 0, reflexLimitMs, 0, NUM_LEDS);
  CRGB col = getColor(reflexColor);
  FastLED.clear();
  for (int i = 0; i < litCount; i++) {
    leds[i] = col;
  }
  FastLED.show();
}

// ================= GAME 4: TUG OF WAR =================
void handleTugInput(uint8_t color) {
  if (gameState != PLAYING || gameMode != MODE_TUG) return;
  if (color == 0) {
    tugPos--;
    sfxTug();
  } else if (color == 2) {
    tugPos++;
    sfxTug();
  } else {
    return;
  }

  tugPos = constrain(tugPos, 0, NUM_LEDS - 1);
  webSocket.broadcastTXT("TUG:" + String(tugPos));

  if (tugPos == 0 || tugPos == NUM_LEDS - 1) {
    tugWinner = (tugPos == 0) ? 0 : 2;
    gameState = GAME_OVER;
    gameOverMs = millis();
    sfxBullseye();
    webSocket.broadcastTXT("OVER:" + String(tugWinner) + ":0");
  }
}

void updateTug() {
  FastLED.clear();
  for (int i = 0; i < tugPos; i++)            leds[i] = CRGB(180, 0, 0);
  for (int i = tugPos + 1; i < NUM_LEDS; i++) leds[i] = CRGB(0, 0, 180);
  leds[tugPos] = CRGB::White;
  if (tugPos - 1 >= 0)       leds[tugPos - 1] = CRGB(255, 80, 80);
  if (tugPos + 1 < NUM_LEDS) leds[tugPos + 1] = CRGB(80, 80, 255);
  FastLED.show();
}

// ================= GAME 5: SIMON SAYS =================
void handleSimonInput(uint8_t color) {
  if (gameState != PLAYING || gameMode != MODE_SIMON) return;
  if (simonShowing || millis() < simonPauseUntil) return;

  simonFlashColor = color;
  simonPauseUntil = millis() + 200;
  sfxSimonColor(color, 180);

  if (color == simonSeq[simonInputIdx]) {
    simonInputIdx++;
    if (simonInputIdx >= simonLen) {
      score++;
      sfxHit();
      webSocket.broadcastTXT("HIT:" + String(score) + ":OK");
      startSimonRound();
    }
  } else {
    gameState = GAME_OVER;
    gameOverMs = millis();
    if (score > bests[MODE_SIMON]) bests[MODE_SIMON] = score;
    sfxGameOver();
    webSocket.broadcastTXT("OVER:" + String(score) + ":" + String(bests[MODE_SIMON]));
  }
}

void updateSimon(unsigned long now) {
  if (simonShowing) {
    if (now >= simonTimerMs) {
      if (!simonLit) {
        if (simonPlayIdx >= simonLen) {
          simonShowing = false;
          simonFlashColor = -1;
          webSocket.broadcastTXT("SIMON:INPUT");
          FastLED.clear();
          FastLED.show();
          return;
        }
        uint8_t c = simonSeq[simonPlayIdx];
        simonLit = true;
        simonTimerMs = now + 380;
        sfxSimonColor(c, 320);
        fill_solid(leds, NUM_LEDS, getColor(c));
        FastLED.show();
      } else {
        simonLit = false;
        simonPlayIdx++;
        simonTimerMs = now + 180;
        FastLED.clear();
        FastLED.show();
      }
    }
    return;
  }

  if (simonFlashColor >= 0 && now < simonPauseUntil) {
    fill_solid(leds, NUM_LEDS, getColor((uint8_t)simonFlashColor));
  } else {
    simonFlashColor = -1;
    FastLED.clear();
    for (int i = 0; i < 20; i++)  leds[i] = CRGB(25, 0, 0);
    for (int i = 20; i < 40; i++) leds[i] = CRGB(0, 25, 0);
    for (int i = 40; i < 60; i++) leds[i] = CRGB(0, 0, 25);
  }
  FastLED.show();
}

// ================= GAME 6: MEMORY BRAIN (PAIR MATCH) =================
void handleMemoryInput(uint8_t btn) {
  if (gameState != PLAYING || gameMode != MODE_MEMORY) return;
  unsigned long now = millis();
  if (now < memPeekUntil || memResolveUntil > 0) return;

  if (btn == 0) { // RED = Move Left
    memCursor = (memCursor - 1 + MEM_TILES) % MEM_TILES;
    sfxMove();
  } else if (btn == 2) { // BLUE = Move Right
    memCursor = (memCursor + 1) % MEM_TILES;
    sfxMove();
  } else if (btn == 1) { // GREEN = Flip Tile
    if (memMatched[memCursor] || memCursor == memFirstPick) return;
    sfxFlip();
    if (memFirstPick < 0) {
      memFirstPick = memCursor;
    } else {
      memSecondPick = memCursor;
      memResolveUntil = now + 700;
    }
  }
}

void updateMemory(unsigned long now) {
  bool peeking = (now < memPeekUntil);
  static bool wasPeeking = false;
  if (wasPeeking && !peeking) {
    webSocket.broadcastTXT("MEM:FIND");
  }
  wasPeeking = peeking;

  if (memResolveUntil > 0 && now >= memResolveUntil) {
    if (memColors[memFirstPick] == memColors[memSecondPick]) {
      memMatched[memFirstPick] = true;
      memMatched[memSecondPick] = true;
      score++;
      sfxHit();

      bool allDone = true;
      for (int i = 0; i < MEM_TILES; i++) {
        if (!memMatched[i]) { allDone = false; break; }
      }
      if (allDone) {
        score += 2;
        memLevel++;
        sfxBullseye();
        webSocket.broadcastTXT("HIT:" + String(score) + ":CLEAR");
        startMemoryRound();
      } else {
        webSocket.broadcastTXT("HIT:" + String(score) + ":PAIR");
      }
    } else {
      memLives--;
      if (memLives <= 0) {
        gameState = GAME_OVER;
        gameOverMs = now;
        if (score > bests[MODE_MEMORY]) bests[MODE_MEMORY] = score;
        sfxGameOver();
        webSocket.broadcastTXT("OVER:" + String(score) + ":" + String(bests[MODE_MEMORY]));
        return;
      } else {
        sfxMiss();
        webSocket.broadcastTXT("MISS:" + String(memLives));
      }
    }
    memFirstPick = -1;
    memSecondPick = -1;
    memResolveUntil = 0;
  }

  FastLED.clear();
  int tileSize = NUM_LEDS / MEM_TILES; // 10 LEDs per tile
  bool cursorBlink = ((now / 160) % 2) == 0;

  for (int t = 0; t < MEM_TILES; t++) {
    int start = t * tileSize;
    bool reveal = peeking || memMatched[t] || (t == memFirstPick) || (t == memSecondPick);
    CRGB col = reveal ? getColor(memColors[t]) : CRGB(28, 28, 36);
    if (memMatched[t]) col.nscale8(70); // Dim matched pairs

    for (int i = start + 1; i < start + tileSize - 1; i++) {
      leds[i] = col;
    }

    if (!peeking && t == memCursor && cursorBlink) {
      leds[start] = CRGB::White;
      leds[start + tileSize - 1] = CRGB::White;
    }
  }
  FastLED.show();
}

// ================= PHYSICAL INPUTS HANDLER =================
bool updateInput(struct DebouncedInput &in) {
  bool reading = digitalRead(in.pin);
  unsigned long now = millis();
  if (reading != in.lastReading) {
    in.lastChangeMs = now;
    in.lastReading = reading;
  }
  if ((now - in.lastChangeMs) > DEBOUNCE_MS && reading != in.stableState) {
    in.stableState = reading;
    return true;
  }
  return false;
}

void handleAction(uint8_t colorIdx) {
  unsigned long now = millis();
  if (gameState == IDLE || (gameState == GAME_OVER && (now - gameOverMs) > 600)) {
    resetGame();
  } else if (gameState == PLAYING) {
    if (gameMode == MODE_SHOOTER)     fireBullet(colorIdx);
    else if (gameMode == MODE_CHASE)  handleChaseStop();
    else if (gameMode == MODE_REFLEX) handleReflexInput(colorIdx);
    else if (gameMode == MODE_TUG)    handleTugInput(colorIdx);
    else if (gameMode == MODE_SIMON)  handleSimonInput(colorIdx);
    else if (gameMode == MODE_MEMORY) handleMemoryInput(colorIdx);
  }
}

void checkPhysicalInputs() {
  if (updateInput(btnMode)  && btnMode.stableState  == LOW) cycleGameMode();
  if (updateInput(btnRed)   && btnRed.stableState   == LOW) handleAction(0);
  if (updateInput(btnGreen) && btnGreen.stableState == LOW) handleAction(1);
  if (updateInput(btnBlue)  && btnBlue.stableState  == LOW) handleAction(2);
}

// ================= WEBSOCKET HANDLER =================
void onWebSocketEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
  if (type == WStype_CONNECTED) {
    String syncMsg = "SYNC:" + String((int)gameMode) + ":" + String(score) + ":" +
                     String(bests[0]) + ":" + String(bests[1]) + ":" +
                     String(bests[2]) + ":" + String(bests[4]) + ":" +
                     String(bests[5]);
    webSocket.sendTXT(num, syncMsg);
  } else if (type == WStype_TEXT) {
    String msg = String((char*)payload);
    if (msg.startsWith("MODE:")) {
      int m = msg.substring(5).toInt();
      if (m >= 0 && m < NUM_MODES) setGameMode((GameMode)m);
    } else if (msg == "START") {
      resetGame();
    } else if (msg.startsWith("ACT:")) {
      uint8_t c = msg.substring(4).toInt();
      if (c <= 2) handleAction(c);
    } else if (msg == "STOP") {
      handleChaseStop();
    }
  }
}

// ================= MAIN ENGINE =================
void updateGame() {
  unsigned long now = millis();
  float dt = (now - lastFrameMs) / 1000.0f;
  if (dt < 0.014f) return; // ~70 FPS
  lastFrameMs = now;

  if (now < modeFlashUntil) {
    CRGB mCol = (gameMode == MODE_SHOOTER) ? CRGB::Purple :
                (gameMode == MODE_CHASE)   ? CRGB::Cyan :
                (gameMode == MODE_REFLEX)  ? CRGB::Yellow :
                (gameMode == MODE_TUG)     ? CRGB::Orange :
                (gameMode == MODE_SIMON)   ? CRGB::Magenta : CRGB::Chartreuse;
    fill_solid(leds, NUM_LEDS, mCol);
    FastLED.show();
    return;
  }

  if (gameState == IDLE) {
    static uint8_t hue = 0;
    fill_rainbow(leds, NUM_LEDS, hue++, 5);
    FastLED.show();
    return;
  }

  if (gameState == GAME_OVER) {
    unsigned long elapsed = now - gameOverMs;
    if (elapsed < 1800) {
      bool on = ((elapsed / 180) % 2) == 0;
      CRGB overCol = CRGB::Red;
      if (gameMode == MODE_TUG) overCol = (tugWinner == 0) ? CRGB::Red : CRGB::Blue;
      fill_solid(leds, NUM_LEDS, on ? overCol : CRGB::Black);
    } else {
      fill_solid(leds, NUM_LEDS, CRGB::Black);
    }
    FastLED.show();
    return;
  }

  if (gameMode == MODE_SHOOTER)     updateShooter(now, dt);
  else if (gameMode == MODE_CHASE)  updateChase(now, dt);
  else if (gameMode == MODE_REFLEX) updateReflex(now);
  else if (gameMode == MODE_TUG)    updateTug();
  else if (gameMode == MODE_SIMON)  updateSimon(now);
  else if (gameMode == MODE_MEMORY) updateMemory(now);
}

// ================= SETUP & LOOP =================
void setup() {
  Serial.begin(115200);
  randomSeed(esp_random());

  pinMode(BTN_RED_PIN,   INPUT_PULLUP);
  pinMode(BTN_GREEN_PIN, INPUT_PULLUP);
  pinMode(BTN_BLUE_PIN,  INPUT_PULLUP);
  pinMode(MODE_BTN_PIN,  INPUT_PULLUP);
  pinMode(BUZZER_PIN,    OUTPUT);
  digitalWrite(BUZZER_PIN, LOW); // Keep BC548 OFF on boot

  FastLED.addLeds<LED_TYPE, DATA_PIN, COLOR_ORDER>(leds, NUM_LEDS);
  FastLED.setBrightness(BRIGHTNESS);
  FastLED.setMaxPowerInVoltsAndMilliamps(5, 2000);
  FastLED.clear(true);

  WiFi.softAP(AP_SSID, AP_PASS);
  Serial.print("AP IP: ");
  Serial.println(WiFi.softAPIP());

  server.on("/", []() {
    server.send_P(200, "text/html", index_html);
  });
  server.begin();

  webSocket.begin();
  webSocket.onEvent(onWebSocketEvent);
}

void loop() {
  server.handleClient();
  webSocket.loop();
  checkPhysicalInputs();
  updateBuzzer();
  updateGame();
}