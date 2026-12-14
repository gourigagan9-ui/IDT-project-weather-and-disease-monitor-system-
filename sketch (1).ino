/*
  Smart Weather - Disease Monitor System (Team 19)
  Measure -> Validate -> Warn        Board: ESP32 DevKit V1

  v1: duplicate T/RH + duplicate wetness, validation gate,
      wet-duration counters, 3 disease pathways, OLED + LEDs + buzzer.
  ALL THRESHOLDS ARE PROVISIONAL starting values from published
  forecasting research. Calibrate in the field before trusting them.
*/
#include <Wire.h>
#include <DHT.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// ---------------- MODE ----------------
#define SIM_MODE 1   // 1 = demo time (1 "hour" = 10 s). 0 = real time.

// ---------------- PINS ----------------
#define DHT1_PIN        4
#define DHT2_PIN        18
#define WET_A_PIN       34   // ADC1
#define WET_B_PIN       35   // ADC1
#define SENSOR_PWR_PIN  25   // drives transistor base (real hardware only)
#define GREEN_LED       26
#define RED_LED         27
#define BUZZER          13
#define SDA_PIN         21
#define SCL_PIN         22

// ---------------- SETTINGS ----------------
const unsigned long HOUR_MS   = SIM_MODE ? 10000UL : 3600000UL;
const unsigned long SAMPLE_MS = 2000UL;           // DHT22 needs >= 2 s
const unsigned long GAP_MS    = HOUR_MS / 2;      // short dry gap tolerated

// Validation limits (provisional)
const float MAX_DIFF_T  = 2.0;    // deg C between the two DHT22
const float MAX_DIFF_RH = 10.0;   // % RH between the two DHT22

// FC-37 / YL-83 analog calibration: dry reads HIGH, wet reads LOW
const int ADC_DRY = 4095;         // CALIBRATE: reading in dry air
const int ADC_WET = 1000;         // CALIBRATE: reading with water drops
const float WET_ON_PCT  = 60.0;   // wet when above this
const float WET_OFF_PCT = 40.0;   // dry when below this (hysteresis)

// Hours of continuous favourable conditions (provisional placeholders)
const float WATCH_H = 6.0;
const float FAV_H   = 10.0;

// ---------------- OBJECTS ----------------
DHT dht1(DHT1_PIN, DHT22);
DHT dht2(DHT2_PIN, DHT22);
Adafruit_SSD1306 display(128, 64, &Wire, -1);

struct Pathway {
  const char* name;
  unsigned long holdMs;
  unsigned long gapMs;
  int level;               // 0 normal, 1 watch, 2 favourable
};
Pathway lateBlight  = {"LATE BLIGHT",  0, 0, 0};
Pathway leafMold    = {"LEAF MOLD",    0, 0, 0};
Pathway powderyMild = {"POWDERY MILDEW", 0, 0, 0};

bool wetA = false, wetB = false;
unsigned long lastSample = 0;
bool blink = false;

// ---------------- HELPERS ----------------
int readAvg(int pin) {
  long s = 0;
  for (int i = 0; i < 10; i++) { s += analogRead(pin); delay(2); }
  return (int)(s / 10);
}

float toWetPct(int raw) {
  float p = (ADC_DRY - raw) * 100.0 / (float)(ADC_DRY - ADC_WET);
  return constrain(p, 0.0, 100.0);
}

bool updateWet(bool current, float pct) {   // hysteresis
  if (pct >= WET_ON_PCT)  return true;
  if (pct <= WET_OFF_PCT) return false;
  return current;
}

void updatePath(Pathway &p, bool cond, unsigned long dt) {
  if (cond) { p.holdMs += dt; p.gapMs = 0; }
  else {
    p.gapMs += dt;
    if (p.gapMs > GAP_MS) p.holdMs = 0;
  }
  float h = (float)p.holdMs / (float)HOUR_MS;
  p.level = (h >= FAV_H) ? 2 : (h >= WATCH_H) ? 1 : 0;
}

float hoursOf(const Pathway &p) { return (float)p.holdMs / (float)HOUR_MS; }

// ---------------- SETUP ----------------
void setup() {
  Serial.begin(115200);
  pinMode(GREEN_LED, OUTPUT);
  pinMode(RED_LED, OUTPUT);
  pinMode(BUZZER, OUTPUT);
  pinMode(SENSOR_PWR_PIN, OUTPUT);
  digitalWrite(SENSOR_PWR_PIN, LOW);

  dht1.begin();
  dht2.begin();

  Wire.begin(SDA_PIN, SCL_PIN);
  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    Serial.println("OLED not found (check wiring / address)");
  }
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.println("Smart Weather");
  display.println("Disease Monitor");
  display.println("Measure. Validate.");
  display.println("Then Warn.");
  display.display();
  delay(2500);
  lastSample = millis();
}

// ---------------- LOOP ----------------
void loop() {
  unsigned long now = millis();
  if (now - lastSample < SAMPLE_MS) return;
  unsigned long dt = now - lastSample;
  lastSample = now;

  // 1) MEASURE
  float t1 = dht1.readTemperature(), h1 = dht1.readHumidity();
  float t2 = dht2.readTemperature(), h2 = dht2.readHumidity();

  digitalWrite(SENSOR_PWR_PIN, HIGH);        // power wetness boards only while reading
  delay(50);
  float pA = toWetPct(readAvg(WET_A_PIN));
  float pB = toWetPct(readAvg(WET_B_PIN));
  digitalWrite(SENSOR_PWR_PIN, LOW);

  wetA = updateWet(wetA, pA);
  wetB = updateWet(wetB, pB);

  // 2) VALIDATE
  bool valid = true;
  const char* reason = "Data trusted";
  float t = 0, rh = 0;

  if (isnan(t1) || isnan(t2) || isnan(h1) || isnan(h2)) {
    valid = false; reason = "DHT ERROR";
  } else {
    t = (t1 + t2) / 2.0;
    rh = (h1 + h2) / 2.0;
    if (fabs(t1 - t2) > MAX_DIFF_T || fabs(h1 - h2) > MAX_DIFF_RH) {
      valid = false; reason = "T/RH DISAGREE";
    } else if (wetA != wetB) {
      valid = false; reason = "WETNESS DISAGREE";
    } else if (wetA && wetB && rh < 60.0) {
      valid = false; reason = "WET vs RH?";   // wet leaf but dry air: check sensor / irrigation / rain
    }
  }

  // 3) INTERPRET (only trusted data updates the counters; untrusted data is held)
  if (valid) {
    bool wet = wetA && wetB;
    updatePath(lateBlight,  (t >= 10 && t <= 27) && (wet || rh >= 90), dt);
    updatePath(leafMold,    (rh >= 85) && (t >= 15 && t <= 30), dt);
    updatePath(powderyMild, (t >= 15 && t <= 27) && (rh >= 60 && rh <= 90), dt);
  }

  // 4) WARN
  Pathway* worst = &lateBlight;
  if (leafMold.level > worst->level) worst = &leafMold;
  if (powderyMild.level > worst->level) worst = &powderyMild;
  int level = worst->level;

  blink = !blink;
  digitalWrite(BUZZER, LOW);
  if (!valid) {                       // warning suppressed
    digitalWrite(RED_LED, LOW);
    digitalWrite(GREEN_LED, blink);
  } else if (level == 2) {            // favourable: red + buzzer
    digitalWrite(GREEN_LED, LOW);
    digitalWrite(RED_LED, HIGH);
    digitalWrite(BUZZER, HIGH);
    delay(200);
    digitalWrite(BUZZER, LOW);
  } else if (level == 1) {            // watch: red blinks
    digitalWrite(GREEN_LED, LOW);
    digitalWrite(RED_LED, blink);
  } else {                            // normal
    digitalWrite(RED_LED, LOW);
    digitalWrite(GREEN_LED, HIGH);
  }

  // OLED
  char buf[32];
  display.clearDisplay();
  display.setCursor(0, 0);
  if (!valid)          display.println("LOW CONFIDENCE");
  else if (level == 2) { snprintf(buf, sizeof(buf), "FAVORABLE-INSPECT"); display.println(buf); }
  else if (level == 1) display.println("WATCH");
  else                 display.println("NORMAL");

  if (valid && level >= 1) display.println(worst->name);
  else                     display.println(reason);

  snprintf(buf, sizeof(buf), "T %.1f/%.1f C", t1, t2);        display.println(buf);
  snprintf(buf, sizeof(buf), "RH %.0f/%.0f %%", h1, h2);      display.println(buf);
  snprintf(buf, sizeof(buf), "Wet A:%s B:%s", wetA ? "Y" : "N", wetB ? "Y" : "N");
  display.println(buf);
  snprintf(buf, sizeof(buf), "LB %.1fh LM %.1fh", hoursOf(lateBlight), hoursOf(leafMold));
  display.println(buf);
  snprintf(buf, sizeof(buf), "PM %.1fh", hoursOf(powderyMild));
  display.println(buf);
  display.display();

  // Serial log
  Serial.printf("T1=%.1f T2=%.1f RH1=%.0f RH2=%.0f | wetA=%.0f%% wetB=%.0f%% | valid=%d (%s) | LB=%.1fh LM=%.1fh PM=%.1fh | level=%d\n",
                t1, t2, h1, h2, pA, pB, valid, reason,
                hoursOf(lateBlight), hoursOf(leafMold), hoursOf(powderyMild), level);
}
