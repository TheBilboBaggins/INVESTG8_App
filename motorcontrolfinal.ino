#include <WiFi.h>
#include <Firebase_ESP_Client.h>
#include <time.h>
#include "DHT.h"  // <-- added

// ---- DHT11 Setup ----
#define DHTPIN 4        // <-- connect DHT11 DATA to this GPIO (recommended: 4)
#define DHTTYPE DHT11
DHT dht(DHTPIN, DHTTYPE);
float temperatureC = 0.0;
float humidityPct  = 0.0;

// ---- Wi-Fi ----
const char* WIFI_SSID     = "Redmi Note 11";
const char* WIFI_PASSWORD = "123456789";

// ---- Firebase (your project) ----
const char* API_KEY      = "AIzaSyDBerQayU4MiXxsUZ09N_XcAbpcLNiP9xs";
const char* DATABASE_URL = "https://motor-control-c1402-default-rtdb.firebaseio.com";

// ================= L298N pins =================
// Channel A (was already in your code)
const int IN1 = 26;
const int IN2 = 27;
const int ENA = 25;   // PWM 0..255

// Channel B (NEW — set these to your actual wiring)
const int IN3 = 14;   // <-- change if needed
const int IN4 = 12;   // <-- change if needed
const int ENB = 33;   // <-- change if needed; must be PWM-capable
// =================================================

// ---- Speed behavior ----
const int DEFAULT_SPEED_PERCENT = 60;
const int MIN_RUN_PERCENT       = 15;

// ---- Firebase objects ----
FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig config;
bool signupOK = false;

// ---- Last state (to avoid repeating commands) ----
bool lastF = false, lastB = false, lastS = true;
int  lastSpeedPct = 0;
int  lastNonZeroPct = DEFAULT_SPEED_PERCENT;

// ------------------------------------------------------
// WiFi Connection
// ------------------------------------------------------
void connectWiFi() {
  Serial.printf("WiFi: connecting to %s", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED) {
    Serial.print(".");
    delay(300);
    if (millis() - start > 20000) {
      Serial.println("\nRebooting...");
      ESP.restart();
    }
  }
  Serial.println();
  Serial.printf("WiFi connected. IP: %s\n", WiFi.localIP().toString().c_str());
}

// ------------------------------------------------------
// NTP Time Sync (for Firebase JWT)
// ------------------------------------------------------
void syncTime() {
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  Serial.print("Syncing time");
  for (int i = 0; i < 30; i++) {
    time_t now = time(nullptr);
    if (now > 1700000000) {
      Serial.println(" ... OK");
      return;
    }
    Serial.print(".");
    delay(500);
  }
  Serial.println("\n(Warning: time not set, but continuing)");
}

// ------------------------------------------------------
// Motor control helpers
//   NOTE: ESP32's analogWrite() maps to LEDC under the hood.
// ------------------------------------------------------

// ---- Channel A (existing) ----
void setPWMSpeedPercentA(int percent) {
  percent = constrain(percent, 0, 100);
  int duty = map(percent, 0, 100, 0, 255);
  analogWrite(ENA, duty);
}
void runForwardA(int s) {
  digitalWrite(IN1, HIGH);
  digitalWrite(IN2, LOW);
  setPWMSpeedPercentA(s);
}
void runReverseA(int s) {
  digitalWrite(IN1, LOW);
  digitalWrite(IN2, HIGH);
  setPWMSpeedPercentA(s);
}
void stopMotorA() {
  digitalWrite(IN1, LOW);
  digitalWrite(IN2, LOW);
  analogWrite(ENA, 0);
}

// ---- Channel B (NEW) ----
void setPWMSpeedPercentB(int percent) {
  percent = constrain(percent, 0, 100);
  int duty = map(percent, 0, 100, 0, 255);
  analogWrite(ENB, duty);
}
void runForwardB(int s) {
  digitalWrite(IN3, HIGH);
  digitalWrite(IN4, LOW);
  setPWMSpeedPercentB(s);
}
void runReverseB(int s) {
  digitalWrite(IN3, LOW);
  digitalWrite(IN4, HIGH);
  setPWMSpeedPercentB(s);
}
void stopMotorB() {
  digitalWrite(IN3, LOW);
  digitalWrite(IN4, LOW);
  analogWrite(ENB, 0);
}

// ---- Group helpers: move BOTH motors in sync ----
void runForwardBoth(int s) { runForwardA(s); runForwardB(s); }
void runReverseBoth(int s) { runReverseA(s); runReverseB(s); }
void stopBoth()            { stopMotorA();  stopMotorB();  }

// Applies the same command to BOTH motors
void applyMotor(bool forward, bool backward, bool stop, int speedPct) {
  if (stop) {
    stopBoth();
    Serial.println("[MOTOR] STOP (A+B)");
    return;
  }
  int eff = speedPct;
  if (eff <= 0) eff = lastNonZeroPct;
  if (MIN_RUN_PERCENT > 0 && eff < MIN_RUN_PERCENT) eff = MIN_RUN_PERCENT;

  if (forward && !backward) {
    runForwardBoth(eff);
    Serial.printf("[MOTOR] FORWARD (A+B) @ %d%%\n", eff);
  } else if (backward && !forward) {
    runReverseBoth(eff);
    Serial.printf("[MOTOR] REVERSE (A+B) @ %d%%\n", eff);
  } else {
    stopBoth();
    Serial.println("[MOTOR] AMBIGUOUS -> STOP (A+B)");
  }
}

bool stateChanged(bool f, bool b, bool s, int sp) {
  return (f != lastF) || (b != lastB) || (s != lastS) || (sp != lastSpeedPct);
}
void rememberState(bool f, bool b, bool s, int sp) {
  lastF = f;
  lastB = b;
  lastS = s;
  lastSpeedPct = sp;
  if (sp > 0) lastNonZeroPct = sp;
}

// ------------------------------------------------------
// Setup
// ------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(50);

  // Pins
  pinMode(IN1, OUTPUT);
  pinMode(IN2, OUTPUT);
  pinMode(ENA, OUTPUT);

  pinMode(IN3, OUTPUT); // NEW
  pinMode(IN4, OUTPUT); // NEW
  pinMode(ENB, OUTPUT); // NEW

  stopBoth(); // ensure everything is off

  // DHT
  dht.begin();
  Serial.println("DHT11 initialized.");

  connectWiFi();
  syncTime();

  // Firebase
  config.api_key = API_KEY;
  config.database_url = DATABASE_URL;
  config.timeout.serverResponse = 15000;
  fbdo.setBSSLBufferSize(4096, 1024);
  Firebase.reconnectWiFi(true);

  Serial.println("Signing in anonymously...");
  signupOK = Firebase.signUp(&config, &auth, "", "");
  if (!signupOK) {
    Serial.printf("Sign-up failed: %s\n", config.signer.signupError.message.c_str());
  }
  Firebase.begin(&config, &auth);

  unsigned long t0 = millis();
  while (!Firebase.ready() && millis() - t0 < 8000) {
    delay(100);
  }

  Serial.println("Setup complete.");
}

// ------------------------------------------------------
// Main Loop
// ------------------------------------------------------
void loop() {
  static unsigned long lastPoll = 0;
  const unsigned long POLL_MS = 250;

  if (millis() - lastPoll >= POLL_MS) {
    lastPoll = millis();

    if (WiFi.status() != WL_CONNECTED) connectWiFi();

    if (!Firebase.ready() || !signupOK) {
      Serial.println("[INFO] Firebase not ready; skipping.");
    } else {
      bool forward = false;
      bool backward = false;
      bool stop = false;
      int speed = DEFAULT_SPEED_PERCENT;

      // Read Stop flag
      if (Firebase.RTDB.getBool(&fbdo, "/Stop")) {
        stop = fbdo.boolData();
      }
      // Read Forward flag
      if (Firebase.RTDB.getBool(&fbdo, "/Forward")) {
        forward = fbdo.boolData();
      }
      // Determine backward based on your rule (same as before):
      if (!stop && !forward) {
        backward = true;
      }
      // Read Speed (kept as in your code—reads from /Temp, capital T)
      if (Firebase.RTDB.getInt(&fbdo, "/Temp")) {
        speed = fbdo.intData();
      }
      speed = constrain(speed, 0, 100);

      // Debug output
      Serial.printf("F:%d B:%d S:%d Speed:%d\n", forward, backward, stop, speed);

      if (stateChanged(forward, backward, stop, speed)) {
        applyMotor(forward, backward, stop, speed); // now drives BOTH motors
        rememberState(forward, backward, stop, speed);
      }

      // ====== DHT11 read & upload to Firebase ======
      static unsigned long lastDht = 0;
      if (millis() - lastDht > 2000) {  // every 2 seconds
        lastDht = millis();
        float h = dht.readHumidity();
        float t = dht.readTemperature(); // Celsius
        if (!isnan(h) && !isnan(t)) {
          humidityPct  = h;
          temperatureC = t;
          Serial.printf("DHT11 -> Temp: %.1f °C | Hum: %.1f %%\n", t, h);

          // Write to your Firebase paths:
          // Temperature to lowercase "/temp" as you requested
          if (!Firebase.RTDB.setFloat(&fbdo, "/temp", t)) {
            Serial.printf("[Firebase] /temp write failed: %s\n", fbdo.errorReason().c_str());
          }
          // (Optional) Humidity to "/hum"
          if (!Firebase.RTDB.setFloat(&fbdo, "/hum", h)) {
            Serial.printf("[Firebase] /hum write failed: %s\n", fbdo.errorReason().c_str());
          }
        } else {
          Serial.println("DHT11 read failed (NaN).");
        }
      }
      // =============================================
    }
  }

  delay(5);
}
