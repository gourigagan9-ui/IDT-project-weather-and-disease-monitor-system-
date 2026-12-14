/* Smart Weather and Disease Monitoring System for Tomato - Team 17
   Board: ESP32 Dev Module
   Libraries (Arduino Library Manager): "DHT sensor library", "Adafruit Unified Sensor",
   "Adafruit SSD1306", "Adafruit GFX Library"                                        */
#include <Wire.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DHT.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

#define DEMO_MODE 1   // 1 = one "hour" lasts 10 s (bench demo). Set 0 for the field.

// Pins (same as circuit diagram)
#define WET_A 34
#define WET_B 35
#define DHT1_PIN 32
#define DHT2_PIN 33
#define SDA_PIN 21
#define SCL_PIN 22
#define LED_GREEN 19
#define LED_RED 18
#define BUZZER 4

// Wetness calibration: read Serial Monitor, then edit these
const int RAW_DRY = 4095;         // dry plate
const int RAW_WET = 1500;         // wet plate
const int WET_PERCENT = 30;       // above this = leaf is wet

// Validation gate limits
const float MAX_T_DIFF = 2.0;     // deg C
const float MAX_RH_DIFF = 8.0;    // %RH
const int MAX_WET_DIFF = 30;      // % wetness

const unsigned long HOUR_MS = DEMO_MODE ? 10000UL : 3600000UL;

DHT dht1(DHT1_PIN, DHT22), dht2(DHT2_PIN, DHT22);
Adafruit_SSD1306 oled(128, 64, &Wire, -1);
WebServer server(80);
bool oledOk = false;

struct Disease {
  const char *name;
  float needHours;                // hours of favourable weather before warning
  unsigned long onMs, offMs;
  bool active;
};
// Late blight 10 h is from literature; the 6 h values are starting values to calibrate
Disease blight = {"Late blight", 10, 0, 0, false};
Disease mildew = {"Powdery mildew", 6, 0, 0, false};
Disease mold   = {"Leaf mold", 6, 0, 0, false};
Disease *all[] = {&blight, &mildew, &mold};

enum State { NORMAL, WATCH, FAVORABLE, LOW_CONF };
const char *STATE_TXT[] = {"NORMAL", "WATCH", "FAVORABLE", "LOW CONFIDENCE"};
State state = LOW_CONF;
String reason = "Starting";
float T = 0, RH = 0;
int wetA = 0, wetB = 0;

float last[4] = {-100, -100, -100, -100};
unsigned long same1 = 0, same2 = 0, dryAirWet = 0, lastRead = 0, lastLog = 0;

String history[96];
int histCount = 0, histNext = 0;

int readWet(int pin, int &raw) {
  long sum = 0;
  for (int i = 0; i < 10; i++) { sum += analogRead(pin); delay(2); }
  raw = sum / 10;
  return constrain(map(raw, RAW_DRY, RAW_WET, 0, 100), 0, 100);
}

float dewPoint(float t, float h) {
  float g = log(h / 100.0) + (17.62 * t) / (243.12 + t);
  return 243.12 * g / (17.62 - g);
}

void updateDisease(Disease &d, bool favourable, unsigned long dt) {
  if (favourable) {
    d.onMs += dt;
    d.offMs = 0;
  } else {
    d.offMs += dt;
    if (d.offMs >= HOUR_MS) d.onMs = 0;   // 1 h break restarts the count
  }
  d.active = favourable;
}

bool warned(const Disease &d) { return d.active && d.onMs >= d.needHours * HOUR_MS; }

void measure(unsigned long dt) {
  float t1 = dht1.readTemperature(), h1 = dht1.readHumidity();
  float t2 = dht2.readTemperature(), h2 = dht2.readHumidity();
  int rawA, rawB;
  wetA = readWet(WET_A, rawA);
  wetB = readWet(WET_B, rawB);
  Serial.printf("T %.1f/%.1f  RH %.1f/%.1f  wetRaw %d/%d\n", t1, t2, h1, h2, rawA, rawB);

  // ---------- Validation gate ----------
  String fault = "";
  if (isnan(t1) || isnan(h1)) fault = "DHT1 no data";
  else if (isnan(t2) || isnan(h2)) fault = "DHT2 no data";
  else {
    same1 = (t1 == last[0] && h1 == last[1]) ? same1 + dt : 0;
    same2 = (t2 == last[2] && h2 == last[3]) ? same2 + dt : 0;
    last[0] = t1; last[1] = h1; last[2] = t2; last[3] = h2;
    T = (t1 + t2) / 2;
    RH = (h1 + h2) / 2;
    if (fabs(t1 - t2) > MAX_T_DIFF) fault = "Temp mismatch";
    else if (fabs(h1 - h2) > MAX_RH_DIFF) fault = "RH mismatch";
    else if (same1 > 7200000UL || same2 > 7200000UL) fault = "DHT stuck";
    else if (rawA < 50 || rawB < 50) fault = "Wetness short";
    else if (abs(wetA - wetB) > MAX_WET_DIFF) fault = "Wetness mismatch";
  }
  bool wet = (wetA + wetB) / 2 > WET_PERCENT;

  // Physics check: leaf staying wet for over 2 h in dry air is suspicious
  if (fault == "") {
    bool odd = wet && (T - dewPoint(T, RH)) > 8.0;
    dryAirWet = odd ? dryAirWet + dt : 0;
    if (dryAirWet > 2 * HOUR_MS) fault = "Wet vs dew point";
  }

  // ---------- Disease rules ----------
  bool ok = (fault == "");
  updateDisease(blight, ok && T >= 16 && T <= 26 && (wet || RH > 90), dt);
  updateDisease(mildew, ok && T >= 15 && T <= 27 && RH >= 60 && RH <= 95, dt);
  updateDisease(mold,   ok && T >= 20 && T <= 25 && RH > 85, dt);

  if (!ok) { state = LOW_CONF; reason = fault; return; }   // warning suppressed

  state = NORMAL;
  reason = "No risk now";
  for (Disease *d : all) {
    if (warned(*d)) {
      if (state != FAVORABLE) reason = d->name;
      state = FAVORABLE;
    } else if (d->active && state == NORMAL) {
      state = WATCH;
      reason = d->name;
    }
  }
}

void showOled() {
  if (!oledOk) return;
  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  oled.setTextSize(1);
  oled.setCursor(0, 0);
  oled.printf("T %.1fC  RH %.0f%%\n", T, RH);
  oled.printf("Wet A %d%% B %d%%\n\n", wetA, wetB);
  oled.println(STATE_TXT[state]);
  oled.println(reason);
  if (state == FAVORABLE) oled.println("-> INSPECT CROP");
  else if (state == LOW_CONF) oled.println("-> CHECK SENSORS");
  oled.display();
}

void driveOutputs() {
  unsigned long m = millis();
  bool blink = (m / 500) % 2;
  digitalWrite(LED_GREEN, state == NORMAL || (state != FAVORABLE && blink));
  digitalWrite(LED_RED, state == FAVORABLE || (state == LOW_CONF && !blink));
  digitalWrite(BUZZER, state == FAVORABLE && (m % 3000) < 200);
}

void handleRoot() {
  String p = "<meta http-equiv='refresh' content='5'><meta name='viewport' content='width=device-width'>";
  p += "<h2>Tomato Monitor</h2><h3>" + String(STATE_TXT[state]) + ": " + reason + "</h3>";
  p += "<p>T " + String(T, 1) + " C, RH " + String(RH, 0) + " %, Wet " + wetA + "/" + wetB + " %</p>";
  for (Disease *d : all)
    p += "<p>" + String(d->name) + ": " + String((float)d->onMs / HOUR_MS, 1) + " / " + String(d->needHours, 0) + " h</p>";
  p += "<h3>History (newest first)</h3>";
  for (int i = 1; i <= histCount; i++) p += history[(histNext - i + 96) % 96] + "<br>";
  server.send(200, "text/html", p);
}

void setup() {
  Serial.begin(115200);
  pinMode(LED_GREEN, OUTPUT);
  pinMode(LED_RED, OUTPUT);
  pinMode(BUZZER, OUTPUT);
  dht1.begin();
  dht2.begin();
  Wire.begin(SDA_PIN, SCL_PIN);
  oledOk = oled.begin(SSD1306_SWITCHCAPVCC, 0x3C);
  if (!oledOk) Serial.println("OLED not found");
  WiFi.softAP("TrustCrop", "tomato123");   // open 192.168.4.1 on phone
  server.on("/", handleRoot);
  server.begin();
  delay(2000);
  lastRead = millis();
}

void loop() {
  server.handleClient();
  driveOutputs();

  unsigned long now = millis();
  if (now - lastRead >= 3000) {
    unsigned long dt = now - lastRead;
    lastRead = now;
    measure(dt);
    showOled();
    if (histCount == 0 || now - lastLog >= HOUR_MS / 6) {   // every 10 "minutes"
      lastLog = now;
      history[histNext] = String((float)now / HOUR_MS, 1) + " h: " + STATE_TXT[state] +
                          ", " + String(T, 1) + " C, " + String(RH, 0) + " %";
      histNext = (histNext + 1) % 96;
      if (histCount < 96) histCount++;
    }
  }
}
