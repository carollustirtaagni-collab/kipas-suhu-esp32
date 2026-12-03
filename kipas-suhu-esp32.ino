/*
  Tugas Mekatronika - Kipas otomatis berbasis suhu (ESP32 DevKit V1)

  Wiring:
    LM35 OUT   -> D34 (ADC1; D27 = ADC2 tidak bisa dibaca saat WiFi aktif)
    BC547 basis-> D14 lewat 1k  (logika TERBALIK: duty 255 = motor mati, 0 = penuh)
    F249 DO    -> D25 (modul diberi 3.3V)
    OLED SSD1306 0.96" I2C -> SDA D21, SCL D22, alamat 0x3C
    Buzzer     -> D23 (alarm saat suhu >= 35 C)
    Motor 9V + dioda flyback, IRFZ44N, pull-up 1k ke 9V (sesuai gambar simulasi)

  WiFi: ESP32 jadi Access Point "Kipas-Mekatronika" (tanpa password).
  Saat HP terhubung, halaman monitoring muncul otomatis (captive portal).
  Kalau tidak muncul, buka http://192.168.4.1
*/
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// ---------- Pin ----------
const int PIN_LM35  = 34;
const int PIN_MOTOR = 14;
const int PIN_ENC   = 25;
const int PIN_BUZZER = 23;

// ---------- Kalibrasi (atur sesuai hardware) ----------
const float T_MULAI   = 30.0;  // di bawah suhu ini kipas idle pelan (PWM_MIN)
const float T_PENUH   = 40.0;  // mulai suhu ini kipas penuh
const int   PWM_MIN   = 80;    // duty terkecil (0-255) yang masih bisa memutar motor
const float T_OFFSET  = -5.7;  // koreksi LM35: kalibrasi ulang, terbaca 29 C saat ruangan 26 C (offset lama -2.7)
const int   SLOT      = 20;    // jumlah lubang piringan encoder
const uint32_t DEBOUNCE_US = 300;  // abaikan pulsa lebih rapat dari ini (maks ~10000 RPM @20 slot)
const int   PWM_FREQ  = 1000;  // Hz
const uint32_t INTERVAL_MS = 500;  // periode baca suhu, atur motor, hitung RPM
const float T_PANAS   = 35.0;  // mulai suhu ini: animasi api + alarm buzzer
const int   BUZZER_HZ = 2000;
const uint32_t FRAME_MS = 40;  // refresh OLED ~25 fps

float sudutKipas = 0;  // sudut baling-baling ikon kipas (radian)

const char *AP_SSID = "Kipas-Mekatronika";

Adafruit_SSD1306 oled(128, 64, &Wire, -1);
WebServer server(80);
DNSServer dns;

volatile uint32_t pulsa = 0;
volatile uint32_t tPulsaTerakhir = 0;

float suhu = 0;
int pwm = 0;      // kecepatan motor 0-255 (0 = mati), sebelum dibalik
float rpm = 0;

void IRAM_ATTR isrEncoder() {
  uint32_t t = micros();
  if (t - tPulsaTerakhir >= DEBOUNCE_US) {
    pulsa++;
    tPulsaTerakhir = t;
  }
}

float bacaSuhu() {
  uint32_t mv = 0;
  for (int i = 0; i < 32; i++) mv += analogReadMilliVolts(PIN_LM35);
  return mv / 32.0 / 10.0 + T_OFFSET;  // LM35: 10 mV per derajat C
}

int hitungPwm(float t) {
  if (t < T_MULAI) return PWM_MIN;  // idle: tetap berputar pelan
  if (t >= T_PENUH) return 255;
  return PWM_MIN + (t - T_MULAI) * (255 - PWM_MIN) / (T_PENUH - T_MULAI);
}

// Ikon kipas 3 baling-baling; berputar makin cepat sesuai PWM
void gambarKipas(int cx, int cy, int r) {
  oled.drawCircle(cx, cy, r, SSD1306_WHITE);
  for (int i = 0; i < 3; i++) {
    float a = sudutKipas + i * 2.0944f;  // 120 derajat antar baling-baling
    oled.fillTriangle(cx, cy,
                      cx + cos(a - 0.45f) * (r - 3), cy + sin(a - 0.45f) * (r - 3),
                      cx + cos(a + 0.45f) * (r - 3), cy + sin(a + 0.45f) * (r - 3), SSD1306_WHITE);
  }
  oled.fillCircle(cx, cy, 3, SSD1306_BLACK);
  oled.drawCircle(cx, cy, 3, SSD1306_WHITE);
}

// Api berkobar di bawah layar; makin panas makin tinggi
void gambarApi(uint32_t t) {
  float ekstra = constrain(suhu - T_PANAS, 0, 5) * 0.8f;
  for (int x = 0; x < 128; x++) {
    int h = 4 + ekstra + 2.5f * sin(x * 0.35f + t * 0.012f) + 1.5f * sin(x * 0.13f - t * 0.02f) + random(0, 3);
    if (h > 0) oled.drawFastVLine(x, 64 - h, h, SSD1306_WHITE);
  }
}

// Bar suhu 20-50 C dengan penanda batas panas
void gambarGauge() {
  oled.drawRect(0, 57, 128, 7, SSD1306_WHITE);
  oled.fillRect(2, 59, constrain((suhu - 20) * 124 / 30, 0, 124), 3, SSD1306_WHITE);
  int xPanas = 2 + (T_PANAS - 20) * 124 / 30;
  oled.drawFastVLine(xPanas, 54, 3, SSD1306_WHITE);
}

void gambarHeader(bool panas, uint32_t t) {
  bool kedip = panas && (t / 400) % 2;
  const char *teks = kedip ? "!! SUHU PANAS !!" : "TUGAS MEKATRONIKA";
  if (kedip) oled.drawRect(0, 0, 128, 10, SSD1306_WHITE);
  else oled.fillRect(0, 0, 128, 10, SSD1306_WHITE);
  oled.setTextSize(1);
  oled.setTextColor(kedip ? SSD1306_WHITE : SSD1306_BLACK);
  oled.setCursor((128 - strlen(teks) * 6) / 2, 1);
  oled.print(teks);
  oled.setTextColor(SSD1306_WHITE, SSD1306_BLACK);  // teks berikutnya menutupi api di belakangnya
}

void tampilOled(uint32_t t) {
  bool panas = suhu >= T_PANAS;
  oled.clearDisplay();
  if (panas) gambarApi(t); else gambarGauge();
  gambarHeader(panas, t);

  sudutKipas = fmodf(sudutKipas + pwm / 255.0f * 0.6f, 6.2832f);  // maks ~35 derajat/frame agar tidak terlihat mundur
  gambarKipas(20, 32, 18);

  oled.setTextSize(2);
  oled.setCursor(46, 13);
  oled.print(suhu, 1); oled.write(247); oled.print("C");
  oled.setTextSize(1);
  oled.setCursor(46, 31);
  oled.printf("PWM %3d%%", pwm * 100 / 255);
  oled.drawRect(46, 40, 80, 5, SSD1306_WHITE);
  oled.fillRect(46, 40, pwm * 80 / 255, 5, SSD1306_WHITE);
  oled.setCursor(46, 47);
  oled.printf("RPM %d", (int)rpm);
  oled.display();
}

// Alarm: 2 bunyi pendek tiap 1.2 detik selama panas
void aturBuzzer(bool panas, uint32_t t) {
  static bool bunyi = false;
  uint32_t fase = (t / 150) % 8;
  bool harus = panas && (fase == 0 || fase == 2);
  if (harus == bunyi) return;  // jangan panggil tone() tiap frame
  bunyi = harus;
  if (bunyi) tone(PIN_BUZZER, BUZZER_HZ); else noTone(PIN_BUZZER);
}

void splash() {
  for (int i = 0; i <= 100; i += 4) {
    oled.clearDisplay();
    oled.setTextSize(2);
    oled.setCursor(34, 6);  oled.print("KIPAS");
    oled.setCursor(16, 24); oled.print("OTOMATIS");
    oled.setTextSize(1);
    oled.setCursor(13, 44); oled.print("Tugas Mekatronika");
    oled.drawRect(14, 55, 100, 6, SSD1306_WHITE);
    oled.fillRect(14, 55, i, 6, SSD1306_WHITE);
    oled.display();
    delay(20);
  }
  tone(PIN_BUZZER, BUZZER_HZ, 120);  // bunyi "siap"
}

const char HALAMAN[] PROGMEM = R"html(<!DOCTYPE html><html><head>
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Tugas Mekatronika</title>
<style>body{font-family:sans-serif;text-align:center;background:#111;color:#eee;margin:0;padding:20px}
.k{background:#222;border-radius:12px;margin:12px auto;padding:14px;max-width:320px}
.v{font-size:2.4em;font-weight:bold}.l{color:#aaa}
.bar{height:12px;background:#333;border-radius:6px;overflow:hidden}
#b{height:100%;width:0;background:#4caf50;transition:width .4s}</style></head><body>
<h2>Tugas Mekatronika</h2><p class="l">Kipas otomatis berbasis suhu</p>
<div class="k"><div class="l">Suhu</div><div class="v"><span id="s">-</span> &deg;C</div></div>
<div class="k"><div class="l">PWM</div><div class="v"><span id="p">-</span> %</div><div class="bar"><div id="b"></div></div></div>
<div class="k"><div class="l">Kecepatan</div><div class="v"><span id="r">-</span> RPM</div></div>
<script>
setInterval(()=>fetch('/data').then(r=>r.json()).then(d=>{
s.textContent=d.suhu.toFixed(1);p.textContent=d.pwm;b.style.width=d.pwm+'%';r.textContent=d.rpm;
}).catch(()=>{}),1000);
</script></body></html>)html";

void kirimHalaman() { server.send_P(200, "text/html", HALAMAN); }

void kirimData() {
  char json[64];
  snprintf(json, sizeof(json), "{\"suhu\":%.1f,\"pwm\":%d,\"rpm\":%d}", suhu, pwm * 100 / 255, (int)rpm);
  server.send(200, "application/json", json);
}

// Semua URL lain (cek internet milik Android/iOS/Windows) dialihkan ke halaman utama
// -> HP menganggap ini jaringan login dan memunculkan popup.
void alihkan() {
  server.sendHeader("Location", "http://192.168.4.1/", true);
  server.send(302, "text/plain", "");
}

void setup() {
  // Matikan motor secepatnya (selama boot pin mengambang = motor nyala penuh)
  ledcAttach(PIN_MOTOR, PWM_FREQ, 8);
  ledcWrite(PIN_MOTOR, 255);

  Serial.begin(115200);
  analogSetPinAttenuation(PIN_LM35, ADC_0db);  // rentang ~0-950 mV, cukup untuk LM35 s/d ~90 C

  pinMode(PIN_ENC, INPUT);
  attachInterrupt(digitalPinToInterrupt(PIN_ENC), isrEncoder, FALLING);

  if (!oled.begin(SSD1306_SWITCHCAPVCC, 0x3C)) Serial.println("OLED tidak terdeteksi");
  oled.setTextColor(SSD1306_WHITE);
  oled.cp437(true);
  bacaSuhu();  // buang bacaan ADC pertama (tadi sempat terbaca 62 C saat boot)
  splash();

  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID);
  dns.start(53, "*", WiFi.softAPIP());
  server.on("/", kirimHalaman);
  server.on("/data", kirimData);
  server.onNotFound(alihkan);
  server.begin();
  Serial.printf("AP %s siap di %s\n", AP_SSID, WiFi.softAPIP().toString().c_str());
}

void loop() {
  dns.processNextRequest();
  server.handleClient();

  uint32_t now = millis();
  static uint32_t tFrame = 0;
  if (now - tFrame >= FRAME_MS) {
    tFrame = now;
    tampilOled(now);
    aturBuzzer(suhu >= T_PANAS, now);
  }

  static uint32_t tLama = 0, pulsaLama = 0;
  if (now - tLama < INTERVAL_MS) return;

  uint32_t p = pulsa;  // baca 32-bit atomik, tidak perlu matikan interrupt
  rpm = (p - pulsaLama) * 60000.0 / SLOT / (now - tLama);
  pulsaLama = p;
  tLama = now;

  suhu = bacaSuhu();
  pwm = hitungPwm(suhu);
  ledcWrite(PIN_MOTOR, 255 - pwm);  // dibalik karena BC547 menarik gate ke ground

  Serial.printf("Suhu %.1f C | PWM %d (%d%%) | RPM %d\n", suhu, pwm, pwm * 100 / 255, (int)rpm);
}
