/**
 * ============================================================================
 * SMART FARM MES - FIRMWARE TERINTEGRASI ESP32 DEV_003 (SMART FEEDING & WATER)
 * ============================================================================
 *
 * Perangkat : DEV_003 (FARM_001 / BARN_001 / ZONE_001)
 * Komponen  :
 *   1. Pompa Air 5V + Relay (GPIO 19, Aktif LOW) -> ACT_PUMP_003
 *   2. Motor DC + Relay (GPIO 4, Aktif LOW) -> ACT_FEEDER_MOTOR_003
 *   3. HC-SR04 Silo Pakan (TRIG 26, ECHO 27) -> SNS_ULTRASONIC_003
 *   4. Sensor Water Level Analog (GPIO 34) -> SNS_WATER_LEVEL_003
 *   5. RTC DS3231 I2C (SDA 21, SCL 22) + Fallback MQTT ("kelompoklain/rtc/data")
 *
 * Mendukung DUAL-MODE MQTT agar tidak ada data yang terlewat:
 *   - Mode Standar MES: sf-kandang-sapih/farm/FARM_001/barn/BARN_001/zone/ZONE_001/device/DEV_003/...
 *   - Mode Legacy: smartfeeding/*
 * ============================================================================
 */

#include <WiFi.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <RTClib.h>
#include <Preferences.h>
#include <time.h>

// =====================================================
// KONFIGURASI WIFI
// =====================================================
const char* WIFI_SSID     = "ESP";
const char* WIFI_PASSWORD = "esp322332";

// =====================================================
// KONFIGURASI MQTT
// =====================================================
const char* MQTT_SERVER = "broker.emqx.io";
const int   MQTT_PORT   = 1883;
const char* MQTT_USER   = "";
const char* MQTT_PASS   = "";

// Identitas Topologi Smart Farm MES
const char* TOPIC_PREFIX = "sf-kandang-sapih";
const char* FARM_ID      = "FARM_001";
const char* BARN_ID      = "BARN_001";
const char* ZONE_ID      = "ZONE_001";
const char* DEVICE_ID    = "DEV_003";

// Topik Standar Smart Farm MES (Otomatis Dibentuk di setup)
char TOPIC_TELEMETRY[160];
char TOPIC_STATUS[160];
char TOPIC_COMMAND[160];
char TOPIC_COMMAND_ACK[160];

// Topic RTC dari kelompok lain (Subscribe / Fallback)
const char* TOPIC_RTC_SUBSCRIBE = "kelompoklain/rtc/data";
const char* TOPIC_RTC_SET       = "smartfeeding/rtc/set";

// Topic sistem Smart Feeding & Water (Legacy / Kompatibilitas)
const char* TOPIC_DATA_SISTEM   = "smartfeeding/rtc/data";
const char* TOPIC_RTC_LOG       = "smartfeeding/rtc/log";
const char* TOPIC_PUMP_STATUS   = "smartfeeding/pump/status";
const char* TOPIC_PUMP_COMMAND  = "smartfeeding/pump/command";
const char* TOPIC_MOTOR_STATUS  = "smartfeeding/conveyor/status";
const char* TOPIC_MOTOR_COMMAND = "smartfeeding/conveyor/command";
const char* TOPIC_SCHEDULE      = "smartfeeding/rtc/schedule";
const char* TOPIC_SCHEDULE_SET  = "smartfeeding/rtc/schedule/set";
const char* TOPIC_FEED_LEVEL    = "smartfeeding/feed/level";
const char* TOPIC_WATER_LEVEL   = "smartfeeding/water/level";

// =====================================================
// PIN ESP32
// =====================================================
// Pompa Air 5V + Relay
#define PUMP1_PIN        19

// Motor DC + Relay (Pin D4 / GPIO 4)
#define MOTOR_RELAY_PIN  4

// HC-SR04 Silo Pakan (Pin 26 & 27)
#define TRIG_SILO_PIN    26
#define ECHO_SILO_PIN    27

// Sensor Water Level Analog (GPIO 34 - Input Only)
#define WATER_LEVEL_PIN  34

// RTC I2C (Default ESP32: SDA = 21, SCL = 22)
#define RTC_SDA_PIN      21
#define RTC_SCL_PIN      22

// Logika Relay (ubah ke HIGH jika modul relay Anda aktif HIGH)
const uint8_t RELAY_ON        = LOW;
const uint8_t RELAY_OFF       = HIGH;
const uint8_t MOTOR_RELAY_ON  = LOW;
const uint8_t MOTOR_RELAY_OFF = HIGH;

WiFiClient espClient;
PubSubClient mqtt(espClient);
RTC_DS3231 rtc;
Preferences preferences;
bool rtcTersedia = false;

// =====================================================
// STRUKTUR PENYIMPANAN WAKTU
// =====================================================
struct WaktuSistem {
  int hari = 0;
  int bulan = 0;
  int tahun = 0;
  int jam = 0;
  int menit = 0;
  int detik = 0;
  bool valid = false;
};

WaktuSistem waktuSekarang;

// =====================================================
// PENGATURAN SILO PAKAN & WATER LEVEL (PIN 34)
// =====================================================
const float TINGGI_SILO_CM     = 30.0;
const float BATAS_PAKAN_RENDAH = 20.0; // persen (%)

const int   ADC_AIR_KOSONG     = 0;    // Nilai ADC saat sensor kering
const int   ADC_AIR_PENUH      = 2200; // Nilai ADC saat air penuh (sesuaikan kalibrasi)
const float BATAS_AIR_RENDAH   = 20.0; // persen (%)

// =====================================================
// JADWAL PAKAN & DURASI MOTOR (5 DETIK)
// =====================================================
int jadwalJam[4]   = {6, 12, 15, 18};
int jadwalMenit[4] = {0, 0, 15, 0};
const int JUMLAH_JADWAL = 4;

bool jadwalSudahJalan[JUMLAH_JADWAL] = {false, false, false, false};

void simpanJadwalKeFlash() {
  preferences.begin("smartfeed", false);
  for (int i = 0; i < JUMLAH_JADWAL; i++) {
    char keyJ[12], keyM[12];
    snprintf(keyJ, sizeof(keyJ), "jam_%d", i);
    snprintf(keyM, sizeof(keyM), "menit_%d", i);
    preferences.putInt(keyJ, jadwalJam[i]);
    preferences.putInt(keyM, jadwalMenit[i]);
  }
  preferences.end();
}

void muatJadwalDariFlash() {
  preferences.begin("smartfeed", true);
  for (int i = 0; i < JUMLAH_JADWAL; i++) {
    char keyJ[12], keyM[12];
    snprintf(keyJ, sizeof(keyJ), "jam_%d", i);
    snprintf(keyM, sizeof(keyM), "menit_%d", i);
    jadwalJam[i] = preferences.getInt(keyJ, jadwalJam[i]);
    jadwalMenit[i] = preferences.getInt(keyM, jadwalMenit[i]);
  }
  preferences.end();
}

void prosesUpdateJadwalCSV(const String& csv) {
  int j[4] = {0}, m[4] = {0};
  int parsed = sscanf(csv.c_str(), "%d:%d,%d:%d,%d:%d,%d:%d",
                      &j[0], &m[0], &j[1], &m[1], &j[2], &m[2], &j[3], &m[3]);
  if (parsed != 8) {
    Serial.println("[JADWAL] Format update jadwal tidak valid.");
    return;
  }
  for (int i = 0; i < JUMLAH_JADWAL; i++) {
    if (j[i] < 0 || j[i] > 23 || m[i] < 0 || m[i] > 59) {
      Serial.println("[JADWAL] Nilai jam/menit di luar rentang.");
      return;
    }
  }
  for (int i = 0; i < JUMLAH_JADWAL; i++) {
    jadwalJam[i] = j[i];
    jadwalMenit[i] = m[i];
    jadwalSudahJalan[i] = false;
  }
  simpanJadwalKeFlash();
  Serial.printf("[JADWAL] Diperbarui dari website: %02d:%02d, %02d:%02d, %02d:%02d, %02d:%02d\n",
                jadwalJam[0], jadwalMenit[0], jadwalJam[1], jadwalMenit[1],
                jadwalJam[2], jadwalMenit[2], jadwalJam[3], jadwalMenit[3]);
}

int hariTerakhir  = -1;
int bulanTerakhir = -1;
int tahunTerakhir = -1;

const unsigned long DURASI_MOTOR_JADWAL_MS = 5000UL; // 5 detik
bool motorJadwalAktif = false;
unsigned long waktuMulaiMotorJadwal = 0;

// Durasi pulse pompa air (< 500ms) setiap 1x klik dari website
const unsigned long DURASI_POMPA_PULSE_MS = 450UL; // 450 ms
bool pumpPulseAktif = false;
unsigned long waktuMulaiPumpPulse = 0;

// =====================================================
// STATUS SISTEM
// =====================================================
bool manualPumpOn                    = false;
bool statusPumpSebelumnya            = false;

bool manualMotorOn                   = false;
bool statusMotorAktifSebelumnya      = false;
bool statusMotorPublikasiSebelumnya  = false;

bool wifiSebelumnyaTerhubung         = false;
bool ntpSynced                       = false;

unsigned long waktuKirimTerakhir     = 0;
const unsigned long INTERVAL_KIRIM   = 1000;

unsigned long waktuCobaWiFiTerakhir  = 0;
const unsigned long INTERVAL_COBA_WIFI = 10000;

unsigned long waktuCobaMQTTTerakhir  = 0;
const unsigned long INTERVAL_COBA_MQTT = 5000;

uint32_t messageCounter = 0;

// =====================================================
// FUNGSI KONTROL OUTPUT POMPA & MOTOR RELAY (PIN 4)
// =====================================================
bool isMotorSedangMenyala() {
  return manualMotorOn || motorJadwalAktif;
}

void terapkanStatusOutput() {
  digitalWrite(PUMP1_PIN, manualPumpOn ? RELAY_ON : RELAY_OFF);
  digitalWrite(MOTOR_RELAY_PIN, isMotorSedangMenyala() ? MOTOR_RELAY_ON : MOTOR_RELAY_OFF);
}

void matikanSemuaAktuator() {
  manualPumpOn = false;
  pumpPulseAktif = false;
  manualMotorOn = false;
  motorJadwalAktif = false;
  terapkanStatusOutput();
}

// =====================================================
// GENERATOR ISO 8601 UTC TIMESTAMP & MESSAGE ID (MES)
// =====================================================
String getISOTimestampUTC() {
  struct tm ti;
  if (getLocalTime(&ti, 20)) {
    char buf[30];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
             ti.tm_year + 1900, ti.tm_mon + 1, ti.tm_mday,
             ti.tm_hour, ti.tm_min, ti.tm_sec);
    return String(buf);
  }

  // Fallback dari waktuSekarang (WIB UTC+7 -> konversi sederhana ke UTC)
  if (waktuSekarang.valid) {
    int utcHour = waktuSekarang.jam - 7;
    int day = waktuSekarang.hari;
    if (utcHour < 0) {
      utcHour += 24;
      if (day > 1) day -= 1;
    }
    char buf[30];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
             waktuSekarang.tahun, waktuSekarang.bulan, day,
             utcHour, waktuSekarang.menit, waktuSekarang.detik);
    return String(buf);
  }

  return "1970-01-01T00:00:00Z";
}

String generateMessageId() {
  char buf[40];
  snprintf(buf, sizeof(buf), "%08x-%04x-4%03x-%04x-%08x%04x",
           (uint32_t)ESP.getEfuseMac(),
           (uint16_t)random(0, 0xFFFF),
           (uint16_t)random(0, 0xFFF),
           (uint16_t)random(0x8000, 0xBFFF),
           (uint32_t)millis(),
           (uint16_t)(++messageCounter));
  return String(buf);
}

void sinkronisasiNTP() {
  if (WiFi.status() != WL_CONNECTED || ntpSynced) return;
  configTzTime("UTC0", "pool.ntp.org", "time.google.com");
  struct tm ti;
  if (getLocalTime(&ti, 3000)) {
    ntpSynced = true;
    Serial.println("[NTP] Sinkronisasi waktu UTC berhasil.");
  }
}

// =====================================================
// WIFI
// =====================================================
void mulaiKoneksiWiFi() {
  Serial.println();
  Serial.print("Mencoba menghubungkan Wi-Fi: ");
  Serial.println(WIFI_SSID);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  waktuCobaWiFiTerakhir = millis();
}

bool tungguWiFi(unsigned long batasWaktu) {
  unsigned long mulai = millis();

  while (WiFi.status() != WL_CONNECTED &&
         millis() - mulai < batasWaktu) {
    delay(250);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println();
    Serial.println("Wi-Fi terhubung!");
    Serial.print("IP ESP32: ");
    Serial.println(WiFi.localIP());
    return true;
  }

  Serial.println();
  Serial.println("Wi-Fi belum terhubung. Menunggu koneksi ulang...");
  return false;
}

// =====================================================
// BACA & SETEL WAKTU RTC (I2C SDA=21, SCL=22)
// =====================================================
void scanAlamatI2C() {
  Serial.println("Memindai perangkat I2C...");
  int jumlahPerangkat = 0;
  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      Serial.printf("Perangkat I2C ditemukan di alamat 0x%02X\n", addr);
      jumlahPerangkat++;
    }
  }
  if (jumlahPerangkat == 0) {
    Serial.println("Tidak ada perangkat I2C terdeteksi. Cek kabel SDA (21), SCL (22), VCC, dan GND.");
  }
}

void setWaktuRTCManual(int thn, int bln, int hr, int jm, int mn, int dt) {
  if (!rtcTersedia) {
    Serial.println("RTC tidak tersedia untuk disetel.");
    return;
  }
  rtc.adjust(DateTime(thn, bln, hr, jm, mn, dt));
  Serial.printf("RTC disetel ke: %02d/%02d/%04d %02d:%02d:%02d\n", hr, bln, thn, jm, mn, dt);
}

void sinkronkanRTCWaktuSaatIni() {
  if (!rtcTersedia) return;

  DateTime waktuKompilasi(F(__DATE__), F(__TIME__));
  DateTime sekarangRTC = rtc.now();

  if (rtc.lostPower() || !sekarangRTC.isValid() || sekarangRTC.year() < 2026) {
    rtc.adjust(waktuKompilasi);
    Serial.printf(
      "RTC disinkronkan ke waktu saat ini: %02d/%02d/%04d %02d:%02d:%02d\n",
      waktuKompilasi.day(), waktuKompilasi.month(), waktuKompilasi.year(),
      waktuKompilasi.hour(), waktuKompilasi.minute(), waktuKompilasi.second()
    );
  }
}

void perbaruiWaktuDariRTC() {
  if (!rtcTersedia) return;

  DateTime now = rtc.now();
  if (now.isValid() && now.year() >= 2020) {
    waktuSekarang.hari = now.day();
    waktuSekarang.bulan = now.month();
    waktuSekarang.tahun = now.year();
    waktuSekarang.jam = now.hour();
    waktuSekarang.menit = now.minute();
    waktuSekarang.detik = now.second();
    waktuSekarang.valid = true;
  } else {
    waktuSekarang.valid = false;
  }
}

// =====================================================
// PARSING WAKTU DARI PAYLOAD MQTT (FALLBACK / SET MANUAL)
// =====================================================
void parsingWaktuRTC(String payload) {
  int h = 0, b = 0, t = 0, jm = 0, mn = 0, dt = 0;
  bool berhasil = false;

  int idxTgl = payload.indexOf("\"tanggal\"");
  int idxWkt = payload.indexOf("\"waktu\"");

  if (idxTgl != -1 && idxWkt != -1) {
    int mulaiTgl = payload.indexOf(":", idxTgl) + 1;
    int akhirTgl = payload.indexOf(",", mulaiTgl);
    if (akhirTgl == -1) akhirTgl = payload.indexOf("}", mulaiTgl);
    String strTgl = payload.substring(mulaiTgl, akhirTgl);
    strTgl.replace("\"", "");
    strTgl.trim();

    int mulaiWkt = payload.indexOf(":", idxWkt) + 1;
    int akhirWkt = payload.indexOf(",", mulaiWkt);
    if (akhirWkt == -1) akhirWkt = payload.indexOf("}", mulaiWkt);
    String strWkt = payload.substring(mulaiWkt, akhirWkt);
    strWkt.replace("\"", "");
    strWkt.trim();

    if (sscanf(strTgl.c_str(), "%d/%d/%d", &h, &b, &t) == 3 ||
        sscanf(strTgl.c_str(), "%d-%d-%d", &t, &b, &h) == 3) {
      if (sscanf(strWkt.c_str(), "%d:%d:%d", &jm, &mn, &dt) >= 2) {
        berhasil = true;
      }
    }
  }
  else if (sscanf(payload.c_str(), "%d/%d/%d %d:%d:%d", &h, &b, &t, &jm, &mn, &dt) >= 5) {
    berhasil = true;
  }
  else if (sscanf(payload.c_str(), "%d-%d-%d %d:%d:%d", &t, &b, &h, &jm, &mn, &dt) >= 5) {
    berhasil = true;
  }

  if (berhasil && t >= 2020) {
    waktuSekarang.hari = h;
    waktuSekarang.bulan = b;
    waktuSekarang.tahun = t;
    waktuSekarang.jam = jm;
    waktuSekarang.menit = mn;
    waktuSekarang.detik = dt;
    waktuSekarang.valid = true;
  } else {
    Serial.println("Format waktu RTC tidak dikenali atau tahun tidak valid!");
  }
}

void prosesPerintahSetWaktu(const String& input) {
  int thn = 0, bln = 0, hr = 0, jm = 0, mn = 0, dt = 0;
  if (sscanf(input.c_str(), "%d-%d-%d %d:%d:%d", &thn, &bln, &hr, &jm, &mn, &dt) >= 5 ||
      sscanf(input.c_str(), "%d/%d/%d %d:%d:%d", &hr, &bln, &thn, &jm, &mn, &dt) >= 5) {
    if (thn >= 2020 && bln >= 1 && bln <= 12 && hr >= 1 && hr <= 31 &&
        jm >= 0 && jm <= 23 && mn >= 0 && mn <= 59 && dt >= 0 && dt <= 59) {
      setWaktuRTCManual(thn, bln, hr, jm, mn, dt);
      perbaruiWaktuDariRTC();
      return;
    }
  }
  Serial.println("Format set waktu salah. Gunakan: YYYY-MM-DD HH:MM:SS");
}

void cekSerialInput() {
  if (!Serial.available()) return;
  String baris = Serial.readStringUntil('\n');
  baris.trim();
  if (baris.length() == 0) return;

  String upper = baris;
  upper.toUpperCase();
  if (upper == "NOW") {
    sinkronkanRTCWaktuSaatIni();
    perbaruiWaktuDariRTC();
  } else {
    prosesPerintahSetWaktu(baris);
  }
}

// =====================================================
// STATUS ONLINE & COMMAND ACK (STANDAR SMART FARM MES)
// =====================================================
void publikasikanStatusOnline() {
  if (!mqtt.connected()) return;
  String ts = getISOTimestampUTC();
  String msgId = generateMessageId();

  char payload[380];
  snprintf(payload, sizeof(payload),
    "{\"schema_version\":\"1.0.0\","
    "\"message_id\":\"%s\","
    "\"message_type\":\"status\","
    "\"timestamp\":\"%s\","
    "\"farm_id\":\"%s\","
    "\"barn_id\":\"%s\","
    "\"zone_id\":\"%s\","
    "\"device_id\":\"%s\","
    "\"payload\":{"
      "\"connection_state\":\"ONLINE\","
      "\"operational_state\":\"READY\","
      "\"firmware_version\":\"1.2.0\","
      "\"uptime_seconds\":%lu"
    "}}",
    msgId.c_str(), ts.c_str(), FARM_ID, BARN_ID, ZONE_ID, DEVICE_ID,
    (unsigned long)(millis() / 1000)
  );

  mqtt.publish(TOPIC_STATUS, payload, false);
  Serial.println("[MQTT] Status ONLINE (MES) terkirim ke backend.");
}

void kirimCommandAck(const String& cmdId, const String& actId, const String& result,
                     const String& state, const String& msg) {
  if (!mqtt.connected() || cmdId.length() == 0) return;
  String ts = getISOTimestampUTC();
  String msgId = generateMessageId();

  char payload[512];
  snprintf(payload, sizeof(payload),
    "{\"schema_version\":\"1.0.0\","
    "\"message_id\":\"%s\","
    "\"message_type\":\"command_ack\","
    "\"timestamp\":\"%s\","
    "\"farm_id\":\"%s\","
    "\"barn_id\":\"%s\","
    "\"zone_id\":\"%s\","
    "\"device_id\":\"%s\","
    "\"payload\":{"
      "\"command_id\":\"%s\","
      "\"actuator_id\":\"%s\","
      "\"result\":\"%s\","
      "\"actual_state\":{\"state\":\"%s\"},"
      "\"message\":\"%s\""
    "}}",
    msgId.c_str(), ts.c_str(), FARM_ID, BARN_ID, ZONE_ID, DEVICE_ID,
    cmdId.c_str(), actId.c_str(), result.c_str(), state.c_str(), msg.c_str()
  );

  mqtt.publish(TOPIC_COMMAND_ACK, payload, false);
  Serial.print("[MQTT] ACK terkirim untuk Command ID: ");
  Serial.println(cmdId);
}

String extractJsonStringValue(const String& json, const String& key) {
  String searchKey = "\"" + key + "\"";
  int keyIdx = json.indexOf(searchKey);
  if (keyIdx == -1) return "";
  int colonIdx = json.indexOf(":", keyIdx + searchKey.length());
  if (colonIdx == -1) return "";
  int firstQuote = json.indexOf("\"", colonIdx + 1);
  if (firstQuote == -1) return "";
  int secondQuote = json.indexOf("\"", firstQuote + 1);
  if (secondQuote == -1) return "";
  return json.substring(firstQuote + 1, secondQuote);
}

// =====================================================
// MQTT CALLBACK (STANDAR MES + LEGACY POMPA & MOTOR)
// =====================================================
void callback(char* topic, byte* payload, unsigned int length) {
  String pesan;
  pesan.reserve(length + 1);

  for (unsigned int i = 0; i < length; i++) {
    pesan += (char)payload[i];
  }

  pesan.trim();

  Serial.print("MQTT diterima [");
  Serial.print(topic);
  Serial.print("]: ");
  Serial.println(pesan);

  if (strcmp(topic, TOPIC_RTC_SET) == 0) {
    prosesPerintahSetWaktu(pesan);
    return;
  }

  if (strcmp(topic, TOPIC_SCHEDULE_SET) == 0) {
    prosesUpdateJadwalCSV(pesan);
    return;
  }

  if (!rtcTersedia && strcmp(topic, TOPIC_RTC_SUBSCRIBE) == 0) {
    parsingWaktuRTC(pesan);
    return;
  }

  // A. Perintah Standar Smart Farm MES (dari Web Dashboard -> Backend -> MQTT)
  if (strcmp(topic, TOPIC_COMMAND) == 0) {
    String cmdId = extractJsonStringValue(pesan, "command_id");
    String actId = extractJsonStringValue(pesan, "actuator_id");
    String stateVal = extractJsonStringValue(pesan, "state");
    stateVal.toUpperCase();

    if (actId == "ACT_PUMP_003") {
      if (stateVal == "ON") {
        manualPumpOn = true;
        pumpPulseAktif = true;
        waktuMulaiPumpPulse = millis();
        terapkanStatusOutput();
        mqtt.publish(TOPIC_PUMP_STATUS, "ON", true);
        statusPumpSebelumnya = true;
        Serial.println("Perintah MES: POMPA AIR PULSE 450ms (GPIO 19)");
        kirimCommandAck(cmdId, actId, "SUCCESS", "ON", "Pompa air pulse 450ms aktif");
      } else if (stateVal == "OFF") {
        manualPumpOn = false;
        pumpPulseAktif = false;
        terapkanStatusOutput();
        mqtt.publish(TOPIC_PUMP_STATUS, "OFF", true);
        statusPumpSebelumnya = false;
        Serial.println("Perintah MES: POMPA AIR OFF (GPIO 19)");
        kirimCommandAck(cmdId, actId, "SUCCESS", "OFF", "Pompa air nonaktif");
      } else {
        kirimCommandAck(cmdId, actId, "FAILED", manualPumpOn ? "ON" : "OFF", "State tidak dikenali");
      }
      return;
    }

    if (actId == "ACT_FEEDER_MOTOR_003") {
      if (stateVal == "ON") {
        manualMotorOn = true;
        terapkanStatusOutput();
        mqtt.publish(TOPIC_MOTOR_STATUS, "ON", true);
        statusMotorPublikasiSebelumnya = true;
        Serial.println("Perintah MES: MOTOR RELAY ON (GPIO 4)");
        kirimCommandAck(cmdId, actId, "SUCCESS", "ON", "Motor relay aktif");
      } else if (stateVal == "OFF") {
        manualMotorOn = false;
        motorJadwalAktif = false;
        terapkanStatusOutput();
        mqtt.publish(TOPIC_MOTOR_STATUS, "OFF", true);
        statusMotorPublikasiSebelumnya = false;
        Serial.println("Perintah MES: MOTOR RELAY OFF (GPIO 4)");
        kirimCommandAck(cmdId, actId, "SUCCESS", "OFF", "Motor relay nonaktif");
      } else {
        kirimCommandAck(cmdId, actId, "FAILED", isMotorSedangMenyala() ? "ON" : "OFF", "State tidak dikenali");
      }
      return;
    }

    Serial.print("Actuator ID tidak dikenali: ");
    Serial.println(actId);
    return;
  }

  // B. Perintah Legacy: Pompa Air (smartfeeding/pump/command)
  if (strcmp(topic, TOPIC_PUMP_COMMAND) == 0) {
    String cmd = pesan;
    cmd.toUpperCase();

    if (cmd == "ON" || cmd == "PUMP ON" || cmd == "PUMP_ON" || cmd == "PULSE") {
      manualPumpOn = true;
      pumpPulseAktif = true;
      waktuMulaiPumpPulse = millis();
      Serial.println("Kontrol manual (Legacy): POMPA AIR PULSE 450ms (GPIO 19)");
    }
    else if (cmd == "OFF" || cmd == "PUMP OFF" || cmd == "PUMP_OFF") {
      manualPumpOn = false;
      pumpPulseAktif = false;
      Serial.println("Kontrol manual (Legacy): POMPA AIR OFF (GPIO 19)");
    }
    else {
      Serial.println("Perintah pompa tidak dikenali.");
    }

    terapkanStatusOutput();
    return;
  }

  // C. Perintah Legacy: Motor Relay (smartfeeding/conveyor/command)
  if (strcmp(topic, TOPIC_MOTOR_COMMAND) == 0) {
    String cmd = pesan;
    cmd.toUpperCase();

    if (cmd == "ON" || cmd == "MOTOR ON" || cmd == "MOTOR_ON") {
      manualMotorOn = true;
      Serial.println("Kontrol manual (Legacy): MOTOR RELAY ON (GPIO 4)");
    }
    else if (cmd == "OFF" || cmd == "MOTOR OFF" || cmd == "MOTOR_OFF") {
      manualMotorOn = false;
      motorJadwalAktif = false;
      Serial.println("Kontrol manual (Legacy): MOTOR RELAY OFF (GPIO 4)");
    }
    else {
      Serial.println("Perintah motor tidak dikenali.");
    }

    terapkanStatusOutput();
  }
}

// =====================================================
// INISIALISASI & KONEKSI MQTT
// =====================================================
void inisialisasiMQTT() {
  mqtt.setServer(MQTT_SERVER, MQTT_PORT);
  mqtt.setCallback(callback);
  mqtt.setBufferSize(1024); // Cukup untuk payload JSON MES Envelope 1.0.0
  mqtt.setKeepAlive(30);
}

void cobaKoneksiMQTT() {
  if (WiFi.status() != WL_CONNECTED || mqtt.connected()) {
    return;
  }

  if (millis() - waktuCobaMQTTTerakhir < INTERVAL_COBA_MQTT) {
    return;
  }

  waktuCobaMQTTTerakhir = millis();

  Serial.print("Mencoba menghubungkan MQTT... ");

  String clientId = "DEV_003-SmartFeeding-";
  clientId += String((uint32_t)ESP.getEfuseMac(), HEX);

  bool connected = false;
  if (strlen(MQTT_USER) > 0) {
    connected = mqtt.connect(clientId.c_str(), MQTT_USER, MQTT_PASS);
  } else {
    connected = mqtt.connect(clientId.c_str());
  }

  if (connected) {
    Serial.println("Terhubung!");

    // Subscribe topik standar MES + topik legacy
    mqtt.subscribe(TOPIC_COMMAND, 1);
    mqtt.subscribe(TOPIC_PUMP_COMMAND);
    mqtt.subscribe(TOPIC_MOTOR_COMMAND);
    mqtt.subscribe(TOPIC_RTC_SET);
    mqtt.subscribe(TOPIC_SCHEDULE_SET);
    if (!rtcTersedia) {
      mqtt.subscribe(TOPIC_RTC_SUBSCRIBE);
    }

    Serial.print("Subscribed ke Command MES: ");
    Serial.println(TOPIC_COMMAND);

    matikanSemuaAktuator();
    statusPumpSebelumnya = false;
    statusMotorAktifSebelumnya = false;
    statusMotorPublikasiSebelumnya = false;

    mqtt.publish(TOPIC_PUMP_STATUS, "OFF", true);
    mqtt.publish(TOPIC_MOTOR_STATUS, "OFF", true);
    publikasikanStatusOnline();
  } else {
    Serial.print("Gagal, kode MQTT: ");
    Serial.println(mqtt.state());
  }
}

// =====================================================
// BACA SENSOR HC-SR04 (SILO PAKAN)
// =====================================================
float bacaJarakSilo() {
  digitalWrite(TRIG_SILO_PIN, LOW);
  delayMicroseconds(3);

  digitalWrite(TRIG_SILO_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_SILO_PIN, LOW);

  unsigned long durasi = pulseIn(ECHO_SILO_PIN, HIGH, 30000UL);

  if (durasi == 0) {
    return -1.0;
  }

  float jarak = durasi * 0.0343 / 2.0;

  if (jarak < 2.0 || jarak > 400.0) {
    return -1.0;
  }

  return jarak;
}

float hitungLevelSilo(float jarak) {
  if (jarak < 0 || TINGGI_SILO_CM <= 0) {
    return -1.0;
  }

  float level = ((TINGGI_SILO_CM - jarak) / TINGGI_SILO_CM) * 100.0;
  return constrain(level, 0.0, 100.0);
}

// =====================================================
// BACA SENSOR WATER LEVEL ANALOG (GPIO 34)
// =====================================================
int bacaADCWaterLevel() {
  long total = 0;
  for (int i = 0; i < 10; i++) {
    total += analogRead(WATER_LEVEL_PIN);
    delay(2);
  }
  return total / 10;
}

float hitungLevelWater(int nilaiADC) {
  if (ADC_AIR_PENUH == ADC_AIR_KOSONG) {
    return -1.0;
  }

  float level = ((float)(nilaiADC - ADC_AIR_KOSONG) / (float)(ADC_AIR_PENUH - ADC_AIR_KOSONG)) * 100.0;
  return constrain(level, 0.0, 100.0);
}

String evaluasiStatusLevel(float level, float batasRendah) {
  if (level < 0) {
    return "ERROR";
  }

  if (level <= batasRendah) {
    return "LOW";
  }

  return "NORMAL";
}

// =====================================================
// KONTROL POMPA, MOTOR JADWAL (5 DETIK) & PUBLIKASI STATUS
// =====================================================
void perbaruiTimerMotorJadwal() {
  if (motorJadwalAktif && (millis() - waktuMulaiMotorJadwal >= DURASI_MOTOR_JADWAL_MS)) {
    motorJadwalAktif = false;
    Serial.println("Durasi jadwal pakan (5 detik) selesai. Motor jadwal dimatikan.");
  }
}

void perbaruiTimerPompaPulse() {
  if (pumpPulseAktif && (millis() - waktuMulaiPumpPulse >= DURASI_POMPA_PULSE_MS)) {
    pumpPulseAktif = false;
    manualPumpOn = false;
    terapkanStatusOutput();
    Serial.println("Durasi pulse pompa (450ms) selesai. Pompa dimatikan.");
  }
}

void kontrolAktuator() {
  if (!mqtt.connected()) {
    manualPumpOn = false;
    pumpPulseAktif = false;
    manualMotorOn = false;
  }

  perbaruiTimerMotorJadwal();
  perbaruiTimerPompaPulse();
  terapkanStatusOutput();

  bool motorMenyalaSekarang = isMotorSedangMenyala();

  if (motorMenyalaSekarang != statusMotorAktifSebelumnya) {
    statusMotorAktifSebelumnya = motorMenyalaSekarang;
    Serial.print("Status Motor Relay (Pin 4): ");
    Serial.println(motorMenyalaSekarang ? "ON" : "OFF");
  }

  if (mqtt.connected()) {
    if (manualPumpOn != statusPumpSebelumnya) {
      mqtt.publish(TOPIC_PUMP_STATUS, manualPumpOn ? "ON" : "OFF", true);
      statusPumpSebelumnya = manualPumpOn;
    }

    if (motorMenyalaSekarang != statusMotorPublikasiSebelumnya) {
      mqtt.publish(TOPIC_MOTOR_STATUS, motorMenyalaSekarang ? "ON" : "OFF", true);
      statusMotorPublikasiSebelumnya = motorMenyalaSekarang;
    }
  } else {
    statusPumpSebelumnya = false;
    statusMotorPublikasiSebelumnya = false;
  }
}

// =====================================================
// CEK PERUBAHAN TANGGAL & JADWAL PAKAN (MOTOR 5 DETIK)
// =====================================================
void periksaPergantianTanggal(const WaktuSistem& sekarang) {
  if (!sekarang.valid) return;

  if (sekarang.hari != hariTerakhir ||
      sekarang.bulan != bulanTerakhir ||
      sekarang.tahun != tahunTerakhir) {

    hariTerakhir = sekarang.hari;
    bulanTerakhir = sekarang.bulan;
    tahunTerakhir = sekarang.tahun;

    for (int i = 0; i < JUMLAH_JADWAL; i++) {
      jadwalSudahJalan[i] = false;
    }

    Serial.println("Tanggal berubah. Status jadwal pakan direset.");
  }
}

void periksaJadwal(const WaktuSistem& sekarang) {
  if (!sekarang.valid) return;

  for (int i = 0; i < JUMLAH_JADWAL; i++) {
    if (sekarang.jam == jadwalJam[i] &&
        sekarang.menit == jadwalMenit[i] &&
        !jadwalSudahJalan[i]) {

      jadwalSudahJalan[i] = true;
      motorJadwalAktif = true;
      waktuMulaiMotorJadwal = millis();
      terapkanStatusOutput();

      char pesanJadwal[100];
      snprintf(
        pesanJadwal,
        sizeof(pesanJadwal),
        "JADWAL_PAKAN|%02d:%02d|MOTOR_5S",
        jadwalJam[i],
        jadwalMenit[i]
      );

      Serial.println(">>> JADWAL PAKAN TERDETEKSI -> MOTOR RELAY MENYALA 5 DETIK <<<");

      if (mqtt.connected()) {
        mqtt.publish(TOPIC_SCHEDULE, pesanJadwal);
        mqtt.publish(TOPIC_RTC_LOG, pesanJadwal);
      } else {
        Serial.println("MQTT offline; notifikasi jadwal belum terkirim.");
      }
    }
  }
}

// =====================================================
// KIRIM DATA SILO PAKAN & WATER LEVEL KE MQTT (MES + LEGACY)
// =====================================================
void kirimData(float jarakSilo, float levelSilo, const String& statusSilo,
               int adcWater, float levelWater, const String& statusWater,
               const WaktuSistem& sekarang) {
  char tanggal[16];
  char waktu[16];

  if (sekarang.valid) {
    snprintf(tanggal, sizeof(tanggal), "%02d/%02d/%04d", sekarang.hari, sekarang.bulan, sekarang.tahun);
    snprintf(waktu, sizeof(waktu), "%02d:%02d:%02d", sekarang.jam, sekarang.menit, sekarang.detik);
  } else {
    snprintf(tanggal, sizeof(tanggal), "MENUNGGU_RTC");
    snprintf(waktu, sizeof(waktu), "00:00:00");
  }

  String strJarakSilo  = (levelSilo >= 0)  ? String(jarakSilo, 2)  : "null";
  String strLevelSilo  = (levelSilo >= 0)  ? String(levelSilo, 1)  : "null";
  String strLevelWater = (levelWater >= 0) ? String(levelWater, 1) : "null";

  const char* strPump  = manualPumpOn ? "ON" : "OFF";
  const char* strMotor = isMotorSedangMenyala() ? "ON" : "OFF";

  Serial.println("=================================");
  Serial.printf("Waktu RTC     : %s %s\n", tanggal, waktu);
  Serial.printf("Silo Pakan    : %s cm | %s%% (%s)\n", strJarakSilo.c_str(), strLevelSilo.c_str(), statusSilo.c_str());
  Serial.printf("Tangki Air    : ADC %d | %s%% (%s)\n", adcWater, strLevelWater.c_str(), statusWater.c_str());
  Serial.printf("Pompa / Motor : %s / %s\n", strPump, strMotor);
  Serial.println("=================================");

  if (!mqtt.connected()) {
    return;
  }

  // A. Payload Standar Smart Farm MES Envelope 1.0.0
  String ts = getISOTimestampUTC();
  String msgId = generateMessageId();

  char payloadMes[768];
  snprintf(payloadMes, sizeof(payloadMes),
    "{\"schema_version\":\"1.0.0\","
    "\"message_id\":\"%s\","
    "\"message_type\":\"telemetry\","
    "\"timestamp\":\"%s\","
    "\"farm_id\":\"%s\","
    "\"barn_id\":\"%s\","
    "\"zone_id\":\"%s\","
    "\"device_id\":\"%s\","
    "\"payload\":{"
      "\"readings\":["
        "{\"sensor_id\":\"SNS_ULTRASONIC_003\",\"parameter\":\"distance_cm\",\"value\":%.2f,\"unit\":\"cm\",\"quality\":\"%s\"},"
        "{\"sensor_id\":\"SNS_ULTRASONIC_003\",\"parameter\":\"feed_level_percent\",\"value\":%.1f,\"unit\":\"%%\",\"quality\":\"%s\"},"
        "{\"sensor_id\":\"SNS_ULTRASONIC_003\",\"parameter\":\"feed_status\",\"value\":\"%s\",\"unit\":\"state\",\"quality\":\"%s\"},"
        "{\"sensor_id\":\"SNS_WATER_LEVEL_003\",\"parameter\":\"water_level_percent\",\"value\":%.1f,\"unit\":\"%%\",\"quality\":\"%s\"}"
      "]"
    "}}",
    msgId.c_str(), ts.c_str(), FARM_ID, BARN_ID, ZONE_ID, DEVICE_ID,
    jarakSilo >= 0 ? jarakSilo : 0.0, jarakSilo >= 0 ? "GOOD" : "BAD",
    levelSilo >= 0 ? levelSilo : 0.0, levelSilo >= 0 ? "GOOD" : "BAD",
    statusSilo.c_str(), statusSilo != "ERROR" ? "GOOD" : "BAD",
    levelWater >= 0 ? levelWater : 0.0, levelWater >= 0 ? "GOOD" : "BAD"
  );
  mqtt.publish(TOPIC_TELEMETRY, payloadMes, false);

  // B. Payload Legacy (smartfeeding/*)
  char payloadFeed[280];
  snprintf(
    payloadFeed, sizeof(payloadFeed),
    "{\"tanggal\":\"%s\",\"waktu\":\"%s\",\"jarak_cm\":%s,\"feed_level\":%s,\"feed_status\":\"%s\",\"pump_status\":\"%s\",\"motor_status\":\"%s\"}",
    tanggal, waktu,
    strJarakSilo.c_str(), strLevelSilo.c_str(), statusSilo.c_str(),
    strPump, strMotor
  );
  mqtt.publish(TOPIC_FEED_LEVEL, payloadFeed);

  char payloadWater[260];
  snprintf(
    payloadWater, sizeof(payloadWater),
    "{\"tanggal\":\"%s\",\"waktu\":\"%s\",\"water_adc\":%d,\"water_level\":%s,\"water_status\":\"%s\",\"pump_status\":\"%s\"}",
    tanggal, waktu,
    adcWater, strLevelWater.c_str(), statusWater.c_str(),
    strPump
  );
  mqtt.publish(TOPIC_WATER_LEVEL, payloadWater);

  char payloadGabungan[500];
  snprintf(
    payloadGabungan, sizeof(payloadGabungan),
    "{\"tanggal\":\"%s\",\"waktu\":\"%s\","
    "\"silo_jarak_cm\":%s,\"feed_level\":%s,\"feed_status\":\"%s\","
    "\"water_adc\":%d,\"water_level\":%s,\"water_status\":\"%s\","
    "\"pump_status\":\"%s\",\"motor_status\":\"%s\"}",
    tanggal, waktu,
    strJarakSilo.c_str(), strLevelSilo.c_str(), statusSilo.c_str(),
    adcWater, strLevelWater.c_str(), statusWater.c_str(),
    strPump, strMotor
  );
  mqtt.publish(TOPIC_DATA_SISTEM, payloadGabungan);

  if (statusSilo == "LOW") {
    mqtt.publish(TOPIC_RTC_LOG, "PERINGATAN: LEVEL SILO PAKAN RENDAH");
  }
  if (statusWater == "LOW") {
    mqtt.publish(TOPIC_RTC_LOG, "PERINGATAN: LEVEL AIR RENDAH");
  }
}

// =====================================================
// SETUP
// =====================================================
void setup() {
  Serial.begin(115200);
  delay(500);

  // Bentuk Nama Topik Standar Smart Farm MES
  snprintf(TOPIC_TELEMETRY, sizeof(TOPIC_TELEMETRY),
           "%s/farm/%s/barn/%s/zone/%s/device/%s/telemetry",
           TOPIC_PREFIX, FARM_ID, BARN_ID, ZONE_ID, DEVICE_ID);
  snprintf(TOPIC_STATUS, sizeof(TOPIC_STATUS),
           "%s/farm/%s/barn/%s/zone/%s/device/%s/status",
           TOPIC_PREFIX, FARM_ID, BARN_ID, ZONE_ID, DEVICE_ID);
  snprintf(TOPIC_COMMAND, sizeof(TOPIC_COMMAND),
           "%s/farm/%s/barn/%s/zone/%s/device/%s/command",
           TOPIC_PREFIX, FARM_ID, BARN_ID, ZONE_ID, DEVICE_ID);
  snprintf(TOPIC_COMMAND_ACK, sizeof(TOPIC_COMMAND_ACK),
           "%s/farm/%s/barn/%s/zone/%s/device/%s/command/ack",
           TOPIC_PREFIX, FARM_ID, BARN_ID, ZONE_ID, DEVICE_ID);

  // Pompa (GPIO 19) & Motor Relay (GPIO 4)
  pinMode(PUMP1_PIN, OUTPUT);
  pinMode(MOTOR_RELAY_PIN, OUTPUT);

  matikanSemuaAktuator();
  muatJadwalDariFlash();

  // HC-SR04 Silo Pakan (TRIG = 26, ECHO = 27)
  pinMode(TRIG_SILO_PIN, OUTPUT);
  pinMode(ECHO_SILO_PIN, INPUT);
  digitalWrite(TRIG_SILO_PIN, LOW);

  // Sensor Water Level Analog (GPIO 34)
  pinMode(WATER_LEVEL_PIN, INPUT);
  analogReadResolution(12);
  analogSetPinAttenuation(WATER_LEVEL_PIN, ADC_11db);

  // Inisialisasi I2C & RTC
  Wire.begin(RTC_SDA_PIN, RTC_SCL_PIN);
  scanAlamatI2C();

  if (rtc.begin()) {
    rtcTersedia = true;
    Serial.println("Modul RTC terdeteksi di I2C (SDA=21, SCL=22).");
    sinkronkanRTCWaktuSaatIni();
    perbaruiWaktuDariRTC();
  } else {
    rtcTersedia = false;
    Serial.println("Modul RTC tidak terdeteksi oleh RTClib. Menunggu waktu dari MQTT jika tersedia.");
  }

  Serial.println();
  Serial.println("=== SMART FEEDING SYSTEM (DEV_003 MES + RTC + MOTOR PIN 4 + PUMP PIN 19) ===");

  mulaiKoneksiWiFi();
  wifiSebelumnyaTerhubung = tungguWiFi(15000);
  if (wifiSebelumnyaTerhubung) {
    sinkronisasiNTP();
  }

  inisialisasiMQTT();
}

// =====================================================
// LOOP
// =====================================================
void loop() {
  cekSerialInput();
  perbaruiWaktuDariRTC();

  if (WiFi.status() != WL_CONNECTED) {
    if (wifiSebelumnyaTerhubung) {
      Serial.println("Wi-Fi terputus. Aktuator dimatikan demi keamanan.");
      wifiSebelumnyaTerhubung = false;
      matikanSemuaAktuator();
      mqtt.disconnect();
    }

    if (millis() - waktuCobaWiFiTerakhir >= INTERVAL_COBA_WIFI) {
      mulaiKoneksiWiFi();
    }
  } else if (!wifiSebelumnyaTerhubung) {
    wifiSebelumnyaTerhubung = true;
    Serial.println("Wi-Fi tersambung kembali.");
    sinkronisasiNTP();
  }

  if (WiFi.status() == WL_CONNECTED) {
    cobaKoneksiMQTT();

    if (mqtt.connected()) {
      mqtt.loop();
    }
  }

  kontrolAktuator();

  periksaPergantianTanggal(waktuSekarang);
  periksaJadwal(waktuSekarang);

  if (millis() - waktuKirimTerakhir >= INTERVAL_KIRIM) {
    waktuKirimTerakhir = millis();

    float jarakSilo = bacaJarakSilo();
    float levelSilo = hitungLevelSilo(jarakSilo);
    String statusSilo = evaluasiStatusLevel(levelSilo, BATAS_PAKAN_RENDAH);

    int adcWater = bacaADCWaterLevel();
    float levelWater = hitungLevelWater(adcWater);
    String statusWater = evaluasiStatusLevel(levelWater, BATAS_AIR_RENDAH);

    kirimData(jarakSilo, levelSilo, statusSilo, adcWater, levelWater, statusWater, waktuSekarang);
  }

  delay(10);
}
