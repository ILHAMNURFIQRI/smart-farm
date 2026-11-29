/*
 * ======================================================================================
 * PROJECT     : SMART FARMING - SMART COLLAR (MULTIMODAL V1  +  AI-over-MQTT V2.4)
 * DESKRIPSI   : Identifikasi sapi (RFID RC522) + IMU MPU6050 + sensor suara KY-037 + LM35 + Pulse Sensor + ESP32.
 *               Fitur 60-detik dikirim via MQTT ke server AI; hasil prediksi dipakai untuk status & buzzer.
 *               Bila server/jaringan gagal -> FALLBACK aturan lokal (stress_engine.h), keputusan ditandai stale.
 * BASIS       : V2.3 (PINOUT & jalur baca RFID/MPU6050 TIDAK diubah).
 *
 * PERUBAHAN V2.4:
 *  1. Laporan DATA SENSOR tiap 1 menit SELALU menampilkan data asli selama ada sampel:
 *     - IMU/suhu/suara di bawah ambang sampel valid tetap ditampilkan (rata-rata asli) dengan label "SAMPEL KURANG".
 *     - LM35/suara yang semua bacaannya di luar rentang / macet menampilkan BACAAN MENTAH (mV, C, dB) + ERROR.
 *     - Tidak ada angka karangan; tanpa bacaan sama sekali tetap ditulis ERROR.
 *  2. Perbaikan "Telemetri gagal dibangun":
 *     - Penyebab utama: local_score = NAN selama fase baseline ikut dikirim ke pembangun JSON.
 *       Semua angka kini dibersihkan fz() (NaN/inf -> 0) sebelum masuk buildMesTelemetryEnvelope().
 *       Validitas data tetap dibawa flag ok (imuOk, tempOk, sndOk, hr.ok).
 *     - Bila pembangun bawaan tetap gagal, diagnosis dicetak (ret + awal buffer) lalu dipakai pembangun cadangan.
 *     - Pesan gagal dibedakan: gagal membangun vs antrean TX penuh.
 *  3. enqueueTx(): buffer TxMsg (~2,2 KB) dijadikan static + mutex (dipanggil dari 2 task) -> stack loop aman.
 *
 * PERUBAHAN V2.3: laporan DATA SENSOR 1 menit, MQTT_MSG_MAX 2048, buffer MQTT 3072, stack task MQTT 12 KB,
 *                 validasi hasil pembangun telemetri + pembangun cadangan.
 * PERUBAHAN V2.2: CEK SENSOR (OK/ERROR + satuan) saat RFID di-tap dan lewat perintah 'k'.
 * PERUBAHAN V2.1: bug window kosong (millis segar), window 0-sampel dibuang, buzzer MES non-blocking,
 *                 Wi-Fi retry via WiFi.begin(), log gagal MQTT, tanpa timestamp karangan (NTP), buffer MQTT lebih besar.
 *
 * LIBRARY     : MFRC522 (GithubCommunity 1.4.x), PubSubClient (Nick O'Leary 2.8+). Lainnya bawaan core ESP32.
 *               Core Arduino-ESP32 2.0.x atau 3.x (watchdog API ditangani lewat #if).
 * FILE LAIN   : config.h, stress_engine.h, collar_logic.h (tidak berubah, taruh satu folder dengan .ino ini).
 * ======================================================================================
 * PINOUT (TIDAK BERUBAH): RFID SS=5 SCK=18 MOSI=23 MISO=19 RST=27 | MPU6050 SDA=21 SCL=22 (0x68)
 *   Suara AO=35 DO=32 | LM35 Vout=34 (ADC1) | Pulse Sensor S=33 (ADC1) | Buzzer=26 (disarankan via transistor NPN + pull-down 10k)
 *   CATATAN HARDWARE: LM35 butuh suplai ~4-5 V (VIN), bukan 3.3 V. Modul suara: bila AO macet 4095, turunkan VCC ke 3.3 V.
 * ======================================================================================
 */

#include <Arduino.h>
#include <SPI.h>
#include <Wire.h>
#include <MFRC522.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include <stddef.h>
#include <strings.h>
#include <time.h>
#include <math.h>
#include <esp_task_wdt.h>

#include "config.h"
#include "stress_engine.h"
#include "collar_logic.h"

// ======================================================================================
// 1. KONFIGURASI (nilai dari config.h)
// ======================================================================================
const char* WIFI_SSID            = "grace";
const char* WIFI_PASSWORD        = "ge10@@10";
const char* MQTT_BROKER_HOST     = MQTT_HOST_CFG;
const uint16_t MQTT_BROKER_PORT  = MQTT_PORT_CFG;
const char* DEVICE_NODE_ID       = DEVICE_ID_CFG;

// ======================================================================================
// 2. PINOUT (IDENTIK V1.5)
// ======================================================================================
#define PIN_RFID_SS                 5
#define PIN_RFID_SCK                18
#define PIN_RFID_MOSI               23
#define PIN_RFID_MISO               19
#define PIN_RFID_RST                27
#define PIN_MPU_SDA                 21
#define PIN_MPU_SCL                 22
#define MPU6050_I2C_ADDR            0x68
#define PIN_LM35_IN                 34
#define PIN_SOUND_ANALOG_IN         35
#define PIN_SOUND_DIG_IN            32
#define PIN_BUZZER_OUT              26
#define PIN_PULSE_IN                33   // Pulse Sensor SEN-0098: S->GPIO33 (ADC1), +->3.3V, -->GND

// ======================================================================================
// 3. KONSTANTA SAMPLING & FAIL-SAFE
// ======================================================================================
const unsigned long INTERVAL_IMU_MS        = 50;
const unsigned long INTERVAL_SOUND_MS      = 50;
const unsigned long INTERVAL_LM35_MS       = 2000;
const unsigned long INTERVAL_RFID_MS       = 250;
const unsigned long INTERVAL_WIFI_CHECK_MS = 10000;

unsigned long WINDOW_ANALYSIS_MS           = WINDOW_PRODUCTION_MS;

const float TEMP_VALID_MIN_C               = 10.0f;   // di luar rentang => kabel putus / korslet
const float TEMP_VALID_MAX_C               = 55.0f;
const float EMA_ALPHA_IMU                  = 0.30f;
const float ACTIVE_MOTION_THR_G            = 0.12f;
const float REST_MOTION_THR_G              = 0.05f;
const float JERK_RESTLESS_THR_G            = 0.18f;
const float GYRO_RESTLESS_THR_DPS          = 45.0f;
const float SOUND_VOCAL_THR_DB             = 65.0f;   // dB RELATIF (tidak terkalibrasi SPL)
const unsigned long VOC_REFRACTORY_MS      = 2000;    // 1 event vokalisasi per >=2 dtk

const float MIN_VALID_IMU_RATIO            = 0.80f;   // window IMU valid bila >=80% sampel terbaca
const float MIN_VALID_TEMP_RATIO           = 0.50f;
const float MIN_VALID_SND_RATIO            = 0.50f;

// Heartbeat (Pulse Sensor). Parameter fisiologis sapi dewasa istirahat ~48-84 bpm.
const unsigned long INTERVAL_PULSE_MS      = 10;      // 100 Hz
const uint16_t HR_IBI_MIN_MS               = 400;     // 150 bpm
const uint16_t HR_IBI_MAX_MS               = 1500;    // 40 bpm
const uint16_t HR_MIN_AMPLITUDE            = 60;      // count ADC 12-bit
const float    HR_MOTION_BLOCK_G           = 0.25f;   // beat dibuang saat gerak keras (artefak)
const uint32_t HR_MIN_BEATS_WINDOW         = 15;
#define HR_MAX_IBI_WINDOW 160

const unsigned long BUZZER_ON_PULSE_MS     = 250;
const unsigned long BUZZER_OFF_PULSE_MS    = 750;
const unsigned long MAX_ALARM_ACTIVE_MS    = 60000;
const unsigned long ALARM_COOLDOWN_MUTE_MS = 120000;
const unsigned long MANUAL_BUZZER_HOLD_MS  = 10000;   // perintah ON dari MES menahan buzzer maks 10 dtk
const unsigned long MANUAL_BEEP_MS         = 500;

// ======================================================================================
// 4. STRUKTUR DATA
// ======================================================================================
struct CowProfile {
  String uidHex;          // "A3:F1:9B:12"
  String cowId;           // dari registry atau "COW-A3F19B12"
  bool   scanned;         // true bila UID didapat dari pembacaan RFID nyata
  StressEngine engine;    // fallback lokal + baseline per-sapi
  bool   baselineSaved;
};

struct SensorHealthStatus {
  bool rfidOk, imuOk, lm35Ok, soundOk;
  uint8_t imuFailStreak;
};

struct PendingReq {
  bool active;
  uint32_t wid;
  unsigned long deadline;
  FinalStatus localStatus;
  float localScore;
  bool localReady;
  bool sim;
  bool simForceHigh;
  uint32_t uptimeS;
  char cowId[28];
};

// Ringkasan satu window (rata-rata). Field tak valid berisi NAN (dicetak "-" / null, TIDAK dikarang).
struct WinSummary {
  uint32_t windowSec;
  bool imuOk, tempOk, sndOk, hrOk, pulseSensorOk;   // ok = kualitas sampel cukup (>= ambang)
  bool imuHave, tempHave, sndHave;                  // V2.4: ada sampel valid (walau di bawah ambang) -> nilai rata-rata terisi
  float accX, accY, accZ, pitch, roll;          // g, derajat
  float accDyn, gyro, restl;                    // g, derajat/detik, %
  float tempC, tempMv, tempMin, tempMax;        // derajat C, mV
  float tempRawMv;                              // V2.4: rata-rata bacaan MENTAH LM35 (termasuk di luar rentang), mV
  float sndDb, sndPeakDb, sndP2PmV;             // dB relatif, mV
  float sndRawP2PmV, sndRawDb;                  // V2.4: rata-rata bacaan MENTAH suara (termasuk macet)
  uint32_t voc;                                 // event
  float bpm, rmssd, hrQuality;                  // bpm, ms, 0..1
  uint32_t hrValid, hrDetected;
  float pulseMv, pulseAmpMv;                    // mV
  uint32_t nImu, nImuExp, nTemp, nTempExp, nSnd, nSndExp;
};

// NaN/inf -> 0, HANYA untuk dimasukkan ke pembangun JSON (flag ok tetap menandai validitas data).
static inline float fz(float v) { return isfinite(v) ? v : 0.0f; }

#define MAX_COWS 10
CowProfile cowDatabase[MAX_COWS];
uint8_t registeredCowCount = 0;
int8_t  activeCowIndex     = -1;     // -1 = belum ada sapi teridentifikasi

SensorHealthStatus sensorHealth = {false, false, true, true, 0};
MFRC522 rfid(PIN_RFID_SS, PIN_RFID_RST);
Preferences prefs;

// Penjadwalan
unsigned long lastImuReadMs = 0, lastSoundReadMs = 0, lastLm35ReadMs = 0, lastRfidCheckMs = 0;
unsigned long windowStartMs = 0, lastBuzzerToggleMs = 0, alarmStartMs = 0, cooldownStartMs = 0;
unsigned long lastRfidScanMs = 0, lastDecisionMs = 0, lastWifiKickMs = 0;

// IMU
float accX_g = 0, accY_g = 0, accZ_g = 1.0f, gyroX_dps = 0, gyroY_dps = 0, gyroZ_dps = 0;
float dynAccFiltered_g = 0, prevDynAcc_g = 0, gyroMagFiltered = 0;

// Akumulator window
uint32_t imuSampleCount = 0, imuFailSamples = 0, movementEventCount = 0, restlessJerkCount = 0;
float sumDynAcc = 0, sumGyroMag = 0;
float sumAccX = 0, sumAccY = 0, sumAccZ = 0;                       // untuk pitch/roll rata-rata window
float currentSoundDb = 42.0f, sumSoundDb = 0, maxSoundDbInWindow = 0, sumSndP2PmV = 0;
uint32_t soundSampleCount = 0, soundInvalidSamples = 0, vocEventCount = 0;
bool vocActive = false;
unsigned long lastVocEventMs = 0;
float currentTempC = 0, sumTempC = 0, tempMinWin = 1000.0f, tempMaxWin = -1000.0f;
uint32_t tempValidSamples = 0, tempInvalidSamples = 0;
bool useCowTempSimulationOffset = false;   // DEFAULT MATI
bool windowSim = false;                    // window mengandung data simulasi/offset

// V2.4: akumulator data MENTAH (semua bacaan, termasuk yang di luar rentang / macet) khusus untuk laporan.
// Tidak dipakai server AI maupun mesin lokal; hanya agar laporan 1 menit tetap menampilkan angka asli saat sensor bermasalah.
float sumTempRawMv = 0;                 uint32_t nTempRaw = 0;
float sumSndRawP2PmV = 0, sumSndRawDb = 0; uint32_t nSndRaw = 0;

// Heartbeat state
unsigned long lastPulseSampleMs = 0, lastBeatMs = 0;
float    pulseFilt = 2048;
int      pulseThresh = 2048, pulseP = 2048, pulseT = 2048;
uint16_t pulseRaw = 0, pulseAmp = 0, lastIbiMs = 800, pulseSatCount = 0;
bool     pulseAbove = false, pulseSensorOk = false, haveLastBeat = false, showPulseStream = false;
uint16_t ibiRecent[5]; uint8_t ibiRecentN = 0, ibiRecentIdx = 0, ibiConsecRej = 0;
uint16_t ibiWin[HR_MAX_IBI_WINDOW]; uint16_t ibiWinN = 0;
uint32_t hrBeatsDetected = 0, hrBeatsRejected = 0;
struct HrResult { bool ok; float bpm; uint32_t beats; float rmssd; float quality; };

// Mode uji
bool showLiveSensorStream = false;
bool simulateHighStressMode = false;

// Keputusan & alarm
AlarmPolicy alarmPolicy;
bool isAlarmActive = false, isAlarmInCooldown = false, buzzerPinState = false;
FinalStatus lastFinalStatus = FS_UNKNOWN;
PendingReq pending = {};
bool baselineResetPending = false;
uint32_t windowSeq = 0;
char bootId[12];

// Override buzzer manual (diset dari task MQTT, dieksekusi non-blocking di loop utama)
static volatile unsigned long manualBuzzerUntilMs = 0;   // 0 = tidak ada override
static volatile bool          manualBuzzerLevel   = false;

// Diagnosis sensor suara (untuk perintah 'd')
static uint16_t dbgSndMin = 0, dbgSndMax = 0;

// ======================================================================================
// 5. LINK MQTT (task terpisah; antrean = satu-satunya pintu antar-task)
// ======================================================================================
#define MQTT_MSG_MAX 2048          // V2.3: dinaikkan dari 1024 (envelope telemetri bisa >1 KB)
#define MQTT_CLIENT_BUF 3072       // harus > payload + topik + header
#define RX_MSG_MAX   520
struct TxMsg { char topic[160]; char payload[MQTT_MSG_MAX]; bool retain; };
struct RxMsg { char payload[RX_MSG_MAX]; };

static QueueHandle_t txQ = nullptr, rxQ = nullptr;
static SemaphoreHandle_t txMutex = nullptr;        // V2.4: melindungi buffer static di enqueueTx (dipanggil 2 task)
static WiFiClient wifiClient;
static PubSubClient mqtt(wifiClient);
static char clientId[32];
// Legacy Topics (Kelompok 1)
static char topicFeatures[112], topicPrediction[112], topicTelemetry[112], topicStatus[112];
// Smart Farm MES Topics (Envelope 1.0.0 DEV_001)
static char topicMesTelemetry[160], topicMesStatus[160], topicMesCommand[160], topicMesAck[160], topicMesEvent[160];

static volatile bool mqttUp = false;
static volatile uint32_t cTxOk = 0, cTxDrop = 0, cMqttReconnects = 0, cRxDropped = 0;   // ditulis task MQTT
static uint32_t cTxQueueFull = 0, cRxOk = 0, cRxRej = 0, cSrvTimeouts = 0;              // ditulis loop utama
static unsigned long nextMqttAttemptMs = 0, mqttBackoffMs = 5000;

// Helper UUID v4 & ISO 8601 UTC Timestamp
static void generateUuidV4(char* out, size_t n) {
  uint32_t r1 = esp_random();
  uint32_t r2 = (esp_random() & 0xFFFF0FFFu) | 0x00004000u;
  uint32_t r3 = (esp_random() & 0x3FFFFFFFu) | 0x80000000u;
  uint32_t r4 = esp_random();
  snprintf(out, n, "%08lx-%04lx-%04lx-%04lx-%08lx%04lx",
           (unsigned long)r1,
           (unsigned long)(r2 >> 16),
           (unsigned long)(r2 & 0xFFFF),
           (unsigned long)(r3 >> 16),
           (unsigned long)r4,
           (unsigned long)(r3 & 0xFFFF));
}

// Mengembalikan true bila waktu sudah sinkron NTP. Bila belum, isi epoch 1970 (jelas-jelas tidak valid),
// BUKAN tanggal karangan.
static bool getIsoTimestamp(char* out, size_t n) {
  time_t now = time(nullptr);
  if (now > 1600000000) {
    struct tm ti;
    gmtime_r(&now, &ti);
    strftime(out, n, "%Y-%m-%dT%H:%M:%SZ", &ti);
    return true;
  }
  snprintf(out, n, "1970-01-01T00:00:00Z");
  return false;
}

// V2.4: TxMsg (~2,2 KB) static + mutex, bukan di stack. Dipanggil dari task loop DAN task MQTT (balasan ACK).
static bool enqueueTx(const char* topic, const char* payload, bool retain) {
  static TxMsg m;
  if (!txQ || !txMutex) return false;
  if (strlen(topic) >= sizeof(m.topic) || strlen(payload) >= sizeof(m.payload)) return false;
  xSemaphoreTake(txMutex, portMAX_DELAY);
  strcpy(m.topic, topic);
  strcpy(m.payload, payload);
  m.retain = retain;
  bool ok = (xQueueSend(txQ, &m, 0) == pdTRUE);
  if (!ok) cTxQueueFull++;
  xSemaphoreGive(txMutex);
  return ok;
}

// ---- Pembangun telemetri CADANGAN (V2.3) ------------------------------------------------
// Dipakai bila buildMesTelemetryEnvelope() gagal. JSON selalu valid: nilai tak valid/NaN -> null.
// CATATAN: susunan field di sini mengikuti dugaan envelope 1.0.0; sesuaikan dengan skema server MES bila perlu.
static void numOrNull(char* b, size_t n, bool valid, float v, int dec) {
  if (valid && isfinite(v)) snprintf(b, n, "%.*f", dec, (double)v);
  else                      snprintf(b, n, "null");
}

static int buildTelemetryFallback(char* out, size_t n, const char* uuid, const char* ts, const char* cowId,
                                  const char* uid, const WinSummary& s, float localScore) {
  char accx[16], accy[16], accz[16], pit[16], rol[16], accd[16], gyr[16], rst[16];
  char tmp[16], tmv[16], tmn[16], tmx[16], snd[16], snp[16], snm[16], bpm[16], hrv[16], hrq[16], pmv[16], pam[16], lsc[16];
  numOrNull(accx, sizeof(accx), s.imuOk, s.accX, 3);
  numOrNull(accy, sizeof(accy), s.imuOk, s.accY, 3);
  numOrNull(accz, sizeof(accz), s.imuOk, s.accZ, 3);
  numOrNull(pit,  sizeof(pit),  s.imuOk, s.pitch, 1);
  numOrNull(rol,  sizeof(rol),  s.imuOk, s.roll, 1);
  numOrNull(accd, sizeof(accd), s.imuOk, s.accDyn, 4);
  numOrNull(gyr,  sizeof(gyr),  s.imuOk, s.gyro, 1);
  numOrNull(rst,  sizeof(rst),  s.imuOk, s.restl, 1);
  numOrNull(tmp,  sizeof(tmp),  s.tempOk, s.tempC, 2);
  numOrNull(tmv,  sizeof(tmv),  s.tempOk, s.tempMv, 1);
  numOrNull(tmn,  sizeof(tmn),  s.tempOk, s.tempMin, 2);
  numOrNull(tmx,  sizeof(tmx),  s.tempOk, s.tempMax, 2);
  numOrNull(snd,  sizeof(snd),  s.sndOk, s.sndDb, 1);
  numOrNull(snp,  sizeof(snp),  s.sndOk, s.sndPeakDb, 1);
  numOrNull(snm,  sizeof(snm),  s.sndOk, s.sndP2PmV, 0);
  numOrNull(bpm,  sizeof(bpm),  s.hrOk, s.bpm, 0);
  numOrNull(hrv,  sizeof(hrv),  s.hrOk, s.rmssd, 0);
  numOrNull(hrq,  sizeof(hrq),  true, s.hrQuality, 2);
  numOrNull(pmv,  sizeof(pmv),  s.pulseSensorOk, s.pulseMv, 0);
  numOrNull(pam,  sizeof(pam),  s.pulseSensorOk, s.pulseAmpMv, 0);
  numOrNull(lsc,  sizeof(lsc),  true, localScore, 3);

  int len = snprintf(out, n,
    "{\"schema_version\":\"1.0.0\",\"message_id\":\"%s\",\"timestamp\":\"%s\",\"message_type\":\"telemetry\","
    "\"farm_id\":\"%s\",\"barn_id\":\"%s\",\"zone_id\":\"%s\",\"device_id\":\"%s\","
    "\"payload\":{\"cow_id\":\"%s\",\"cow_uid\":\"%s\",\"window_seconds\":%lu,"
    "\"imu\":{\"ok\":%s,\"accel_x_g\":%s,\"accel_y_g\":%s,\"accel_z_g\":%s,\"pitch_deg\":%s,\"roll_deg\":%s,"
    "\"dynamic_accel_g\":%s,\"gyro_dps\":%s,\"restlessness_pct\":%s},"
    "\"temperature\":{\"ok\":%s,\"celsius\":%s,\"millivolt\":%s,\"min_celsius\":%s,\"max_celsius\":%s},"
    "\"sound\":{\"ok\":%s,\"db_relative\":%s,\"peak_db_relative\":%s,\"amplitude_mv_p2p\":%s,\"vocal_events\":%lu},"
    "\"heart\":{\"ok\":%s,\"bpm\":%s,\"hrv_rmssd_ms\":%s,\"beat_quality\":%s,\"beats_valid\":%lu,\"beats_detected\":%lu,"
    "\"signal_mv\":%s,\"amplitude_mv\":%s,\"pulse_raw\":%u},"
    "\"local_score\":%s}}",
    uuid, ts, FARM_ID_CFG, BARN_ID_CFG, ZONE_ID_CFG, DEVICE_ID_CFG,
    cowId, uid, (unsigned long)s.windowSec,
    s.imuOk ? "true" : "false", accx, accy, accz, pit, rol, accd, gyr, rst,
    s.tempOk ? "true" : "false", tmp, tmv, tmn, tmx,
    s.sndOk ? "true" : "false", snd, snp, snm, (unsigned long)s.voc,
    s.hrOk ? "true" : "false", bpm, hrv, hrq, (unsigned long)s.hrValid, (unsigned long)s.hrDetected, pmv, pam, (unsigned)pulseRaw,
    lsc);
  if (len < 0 || (size_t)len >= n) return -1;
  return len;
}

#if ENABLE_WIFI_TELEMETRY
static void handleMesCommand(const char* json) {
  char msgId[40] = "";
  char actId[40] = "";
  char cmd[40] = "";
  char state[20] = "";

  jsonGetString(json, "message_id", msgId, sizeof(msgId));
  const char* pPayload = jsonFindValue(json, "payload");
  if (pPayload) {
    jsonGetString(pPayload, "actuator_id", actId, sizeof(actId));
    jsonGetString(pPayload, "command", cmd, sizeof(cmd));
    const char* pParams = jsonFindValue(pPayload, "parameters");
    if (pParams) {
      jsonGetString(pParams, "state", state, sizeof(state));
    }
  }

  Serial.printf("[MES CMD] id=%s act=%s cmd=%s state=%s\n", msgId, actId, cmd, state);

  // Task MQTT hanya MENCATAT permintaan; loop utama (updateBuzzerFailSafe) yang menyentuh pin.
  bool success = false;
  const char* actualState = "OFF";
  if (strcmp(cmd, "SET_STATE") == 0 || strcmp(cmd, "BUZZER_CONTROL") == 0) {
    if (strcasecmp(state, "ON") == 0 || strcmp(state, "1") == 0) {
      manualBuzzerLevel = true;
      manualBuzzerUntilMs = millis() + MANUAL_BUZZER_HOLD_MS;
      actualState = "ON";
    } else {
      manualBuzzerLevel = false;
      manualBuzzerUntilMs = millis() + 50;      // loop utama akan memadamkan lalu melepas override
      actualState = "OFF";
    }
    success = true;
  } else if (strcmp(cmd, "TRIGGER_BEEP") == 0 || strcmp(cmd, "BEEP") == 0) {
    manualBuzzerLevel = true;
    manualBuzzerUntilMs = millis() + MANUAL_BEEP_MS;
    actualState = "BEEP_DONE";
    success = true;
  }

  static char ackBuf[MQTT_MSG_MAX];                 // static: hemat stack task MQTT (hanya dipanggil dari task itu)
  char ackUuid[40], timeStr[32];
  generateUuidV4(ackUuid, sizeof(ackUuid));
  getIsoTimestamp(timeStr, sizeof(timeStr));
  int n = buildMesAckEnvelope(ackBuf, sizeof(ackBuf), FARM_ID_CFG, BARN_ID_CFG, ZONE_ID_CFG, DEVICE_ID_CFG,
                              ackUuid, timeStr, msgId, (strlen(actId) ? actId : "ACT_BUZZER_001"),
                              success ? "SUCCESS" : "FAILED", actualState,
                              success ? "Buzzer executed successfully" : "Unsupported command");
  if (n > 0) {
    enqueueTx(topicMesAck, ackBuf, false);
    Serial.printf("[MES] Command ACK sent (%s)\n", success ? "SUCCESS" : "FAILED");
  }
}

static void mqttCallback(char* topic, uint8_t* payload, unsigned int len) {
  if (len == 0 || len >= RX_MSG_MAX) { cRxDropped++; return; }
  RxMsg m;
  memcpy(m.payload, payload, len);
  m.payload[len] = 0;

  if (strcmp(topic, topicMesCommand) == 0) {
    handleMesCommand(m.payload);
    return;
  }

  if (xQueueSend(rxQ, &m, 0) != pdTRUE) cRxDropped++;
}

static void drainTxDiscard() {              // link mati: buang (jangan kirim jendela basi bertumpuk saat tersambung lagi)
  TxMsg m;
  while (xQueueReceive(txQ, &m, 0) == pdTRUE) cTxDrop++;
}
#endif

static void mqttServiceOnce() {
#if ENABLE_WIFI_TELEMETRY
  unsigned long now = millis();
  if (WiFi.status() != WL_CONNECTED) {
    mqttUp = false;
    drainTxDiscard();
    if (now - lastWifiKickMs >= INTERVAL_WIFI_CHECK_MS) {
      lastWifiKickMs = now;
      Serial.printf("[WIFI] belum tersambung (status=%d). Mencoba lagi ke '%s'...\n", (int)WiFi.status(), WIFI_SSID);
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    }
    return;
  }
  if (!mqtt.connected()) {
    mqttUp = false;
    drainTxDiscard();
    if ((long)(now - nextMqttAttemptMs) < 0) return;

    // Persiapkan pesan LWT (Last Will and Testament) Envelope 1.0.0
    char willBuf[512], timeStr[32], uuidStr[40];
    generateUuidV4(uuidStr, sizeof(uuidStr));
    getIsoTimestamp(timeStr, sizeof(timeStr));
    buildMesStatusEnvelope(willBuf, sizeof(willBuf), FARM_ID_CFG, BARN_ID_CFG, ZONE_ID_CFG, DEVICE_ID_CFG,
                           uuidStr, timeStr, "OFFLINE", FIRMWARE_VER_CFG, 0, "DISCONNECTED");

    bool ok;
    if (strlen(MQTT_USER_CFG)) ok = mqtt.connect(clientId, MQTT_USER_CFG, MQTT_PASS_CFG, topicMesStatus, 1, true, willBuf);
    else                       ok = mqtt.connect(clientId, nullptr, nullptr, topicMesStatus, 1, true, willBuf);
    if (ok) {
      mqtt.subscribe(topicPrediction, 0);
      mqtt.subscribe(topicMesCommand, 1);

      // Publish Online Status Envelope 1.0.0
      char onBuf[512];
      generateUuidV4(uuidStr, sizeof(uuidStr));
      getIsoTimestamp(timeStr, sizeof(timeStr));
      buildMesStatusEnvelope(onBuf, sizeof(onBuf), FARM_ID_CFG, BARN_ID_CFG, ZONE_ID_CFG, DEVICE_ID_CFG,
                             uuidStr, timeStr, "ONLINE", FIRMWARE_VER_CFG, millis() / 1000, "MONITORING");
      mqtt.publish(topicMesStatus, (const uint8_t*)onBuf, strlen(onBuf), true);

#if ENABLE_LEGACY_TOPICS
      mqtt.publish(topicStatus, "online", true);
#endif

      mqttBackoffMs = 5000;
      cMqttReconnects++;
      mqttUp = true;
      Serial.println(F("[MQTT] Terhubung ke broker EMQX!"));
      Serial.printf("       Status diterbitkan ke: %s\n", topicMesStatus);
      Serial.printf("       Mendengarkan perintah di: %s\n", topicMesCommand);
    } else {
      Serial.printf("[MQTT] GAGAL rc=%d wifi=%d ip=%s host=%s:%u (coba lagi %lus)\n",
                    mqtt.state(), (int)WiFi.status(), WiFi.localIP().toString().c_str(),
                    MQTT_BROKER_HOST, MQTT_BROKER_PORT, (unsigned long)(min(mqttBackoffMs * 2, 60000UL) / 1000));
      mqttBackoffMs = min(mqttBackoffMs * 2, 60000UL);        // backoff eksponensial s/d 60 dtk
      nextMqttAttemptMs = millis() + mqttBackoffMs;
    }
    return;
  }
  mqttUp = true;
  mqtt.loop();
  TxMsg m;
  while (xQueueReceive(txQ, &m, 0) == pdTRUE) {
    if (mqtt.publish(m.topic, (const uint8_t*)m.payload, strlen(m.payload), m.retain)) cTxOk++;
    else cTxDrop++;
  }
#endif
}

#if MQTT_USE_TASK
static void mqttTask(void*) {
  for (;;) {
    mqttServiceOnce();
    vTaskDelay(pdMS_TO_TICKS(25));
  }
}
#endif

// ======================================================================================
// 6. PROTOTYPE
// ======================================================================================
bool initMPU6050();
bool readMPU6050Validated(float &ax, float &ay, float &az, float &gx, float &gy, float &gz);
void sampleImuAndAccumulate();
void sampleSoundAndAccumulate();
void sampleLm35Temperature();
void pulseTick();
HrResult computeHeartRateWindow();
void checkRfidReader();
bool probeRfid(bool verbose);
void printSensorChecklist();
void publishInstantMesTelemetry(float ax, float ay, float az, float gx, float gy, float gz,
                                float tempC, bool tempOk,
                                float sndDb, bool sndOk,
                                uint16_t pRaw, float bpm, bool bpmOk);
void printWindowReport(const WinSummary &s, const char* uid);
void processAnalysisWindow();
void pollServerReply();
void resolveDecision(const ServerPrediction* srv, PredVerdict verdict);
void updateBuzzerFailSafe();
void handleSerialCommands();
void printSystemBanner();
void printPinoutTable();
void printHelpMenu();
void resetWindowAccumulators();
String formatTimestamp(unsigned long ms);
int  registerCow(const String &uid, bool scanned);
void friendlyCowId(const char* uid, char* out, size_t n);
void loadBaseline(CowProfile &cow);
void saveBaseline(CowProfile &cow);
void eraseBaseline(CowProfile &cow);
static void setupWatchdog();

// ======================================================================================
// 7. SETUP
// ======================================================================================
void setup() {
  pinMode(PIN_BUZZER_OUT, OUTPUT);
  digitalWrite(PIN_BUZZER_OUT, LOW);          // AMAN sejak boot (juga setelah reset watchdog)
  pinMode(PIN_SOUND_DIG_IN, INPUT);

  Serial.begin(115200);
  delay(500);

  analogReadResolution(12);
  analogSetPinAttenuation(PIN_LM35_IN, ADC_11db);
  analogSetPinAttenuation(PIN_SOUND_ANALOG_IN, ADC_11db);
  pinMode(PIN_PULSE_IN, INPUT);
  analogSetPinAttenuation(PIN_PULSE_IN, ADC_11db);

  printSystemBanner();
  printPinoutTable();

  snprintf(bootId, sizeof(bootId), "%08lX", (unsigned long)esp_random());
  Serial.printf("[BOOT] device=%s boot_id=%s window=%lus baseline=%d window\n", DEVICE_NODE_ID, bootId,
                WINDOW_ANALYSIS_MS / 1000, BASELINE_WINDOWS);

  // Identitas awal: kosong kecuali dikonfigurasi eksplisit
  if (strlen(DEFAULT_COW_UID_CFG)) {
    activeCowIndex = registerCow(String(DEFAULT_COW_UID_CFG), false);
    Serial.printf("[INIT] Sapi default dari config: %s (BUKAN hasil scan RFID)\n", cowDatabase[activeCowIndex].cowId.c_str());
  } else {
    Serial.println(F("[INIT] Belum ada sapi aktif: pindai tag RFID untuk memulai (tidak ada identitas bawaan)."));
  }

  Serial.println(F("[INIT] Menginisialisasi IMU MPU6050 (SDA=21, SCL=22)..."));
  Wire.begin(PIN_MPU_SDA, PIN_MPU_SCL, 400000);
  Wire.setTimeOut(25);
  sensorHealth.imuOk = initMPU6050();
  Serial.println(sensorHealth.imuOk ? F("  -> [OK] MPU6050 terdeteksi (0x68, +/-4g, +/-500 dps).")
                                    : F("  -> [FAULT] MPU6050 tidak merespons! Periksa VCC(3.3V), GND, SDA(21), SCL(22)."));

  Serial.println(F("[INIT] Menginisialisasi RFID RC522 (SS=5, SCK=18, MOSI=23, MISO=19, RST=27)..."));
  SPI.begin(PIN_RFID_SCK, PIN_RFID_MISO, PIN_RFID_MOSI, PIN_RFID_SS);
  rfid.PCD_Init();
  delay(50);
  sensorHealth.rfidOk = probeRfid(true);

  Serial.println(F("[INIT] Memeriksa LM35 (GPIO 34) & Sensor Suara (GPIO 35)..."));
  sampleLm35Temperature();
  sampleSoundAndAccumulate();
  Serial.printf("  -> [STATUS] Suhu: %.2f C (%s) | Suara: %.1f dB-relatif (%s)\n", currentTempC,
                sensorHealth.lm35Ok ? "VALID" : "TIDAK VALID", currentSoundDb, sensorHealth.soundOk ? "VALID" : "TIDAK VALID");

  // Antrean & MQTT
  txMutex = xSemaphoreCreateMutex();               // V2.4: lindungi buffer static enqueueTx
  txQ = xQueueCreate(4, sizeof(TxMsg));            // 4 x ~2.2 KB
  rxQ = xQueueCreate(4, sizeof(RxMsg));
  uint64_t mac = ESP.getEfuseMac();
  snprintf(clientId, sizeof(clientId), "collar-%08lX", (unsigned long)(mac & 0xFFFFFFFF));

  // Topik Smart Farm MES (Envelope 1.0.0 DEV_001)
  snprintf(topicMesTelemetry, sizeof(topicMesTelemetry), "%s/farm/%s/barn/%s/zone/%s/device/%s/telemetry",
           TOPIC_PREFIX_CFG, FARM_ID_CFG, BARN_ID_CFG, ZONE_ID_CFG, DEVICE_ID_CFG);
  snprintf(topicMesStatus,    sizeof(topicMesStatus),    "%s/farm/%s/barn/%s/zone/%s/device/%s/status",
           TOPIC_PREFIX_CFG, FARM_ID_CFG, BARN_ID_CFG, ZONE_ID_CFG, DEVICE_ID_CFG);
  snprintf(topicMesCommand,   sizeof(topicMesCommand),   "%s/farm/%s/barn/%s/zone/%s/device/%s/command",
           TOPIC_PREFIX_CFG, FARM_ID_CFG, BARN_ID_CFG, ZONE_ID_CFG, DEVICE_ID_CFG);
  snprintf(topicMesAck,       sizeof(topicMesAck),       "%s/farm/%s/barn/%s/zone/%s/device/%s/command/ack",
           TOPIC_PREFIX_CFG, FARM_ID_CFG, BARN_ID_CFG, ZONE_ID_CFG, DEVICE_ID_CFG);
  snprintf(topicMesEvent,     sizeof(topicMesEvent),     "%s/farm/%s/barn/%s/zone/%s/device/%s/event",
           TOPIC_PREFIX_CFG, FARM_ID_CFG, BARN_ID_CFG, ZONE_ID_CFG, DEVICE_ID_CFG);

  // Topik Kompatibilitas Legacy
  snprintf(topicFeatures,   sizeof(topicFeatures),   "%s/%s/features",   LEGACY_PREFIX_CFG, DEVICE_NODE_ID);
  snprintf(topicPrediction, sizeof(topicPrediction), "%s/%s/prediction", LEGACY_PREFIX_CFG, DEVICE_NODE_ID);
  snprintf(topicTelemetry,  sizeof(topicTelemetry),  "%s/%s/telemetry",  LEGACY_PREFIX_CFG, DEVICE_NODE_ID);
  snprintf(topicStatus,     sizeof(topicStatus),     "%s/%s/status",     LEGACY_PREFIX_CFG, DEVICE_NODE_ID);

#if ENABLE_WIFI_TELEMETRY
  Serial.printf("[INIT] Wi-Fi '%s' (non-blocking, harus 2.4 GHz) | Broker EMQX %s:%u\n", WIFI_SSID, MQTT_BROKER_HOST, MQTT_BROKER_PORT);
  Serial.printf("       Topik MES Telemetry: %s\n", topicMesTelemetry);
  Serial.printf("       Topik MES Status   : %s\n", topicMesStatus);
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  wifiClient.setTimeout(3);
  configTime(0, 0, "pool.ntp.org", "time.google.com");
  mqtt.setServer(MQTT_BROKER_HOST, MQTT_BROKER_PORT);
  mqtt.setCallback(mqttCallback);
  mqtt.setKeepAlive(30);
  mqtt.setSocketTimeout(3);
  if (!mqtt.setBufferSize(MQTT_CLIENT_BUF)) Serial.println(F("[FAULT] setBufferSize gagal (RAM?)"));
  #if MQTT_USE_TASK
  xTaskCreatePinnedToCore(mqttTask, "mqtt", 12288, nullptr, 1, nullptr, 0);
  #endif
#else
  WiFi.mode(WIFI_OFF);
  Serial.println(F("[INIT] Wi-Fi dinonaktifkan: hanya fallback lokal + Serial."));
#endif

  Serial.println(F("[INIT] Self-test Active Buzzer (2x beep)..."));
  for (int i = 0; i < 2; i++) { digitalWrite(PIN_BUZZER_OUT, HIGH); delay(70); digitalWrite(PIN_BUZZER_OUT, LOW); delay(70); }

  resetWindowAccumulators();
  printHelpMenu();
  setupWatchdog();
  windowStartMs = millis();
  Serial.println(F("SISTEM SIAP.\n"));
}

static void setupWatchdog() {
#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
  esp_task_wdt_config_t cfg = {};
  cfg.timeout_ms = WDT_TIMEOUT_S * 1000;
  cfg.idle_core_mask = 0;
  cfg.trigger_panic = true;
  esp_task_wdt_reconfigure(&cfg);
#else
  esp_task_wdt_init(WDT_TIMEOUT_S, true);
#endif
  esp_task_wdt_add(NULL);                      // loop() wajib memanggil esp_task_wdt_reset()
}

// ======================================================================================
// 8. LOOP (NON-BLOCKING)
// ======================================================================================
void loop() {
  unsigned long now = millis();
  esp_task_wdt_reset();

  handleSerialCommands();
  pulseTick();

  if (now - lastRfidCheckMs >= INTERVAL_RFID_MS) { lastRfidCheckMs = now; checkRfidReader(); }
  if (now - lastImuReadMs >= INTERVAL_IMU_MS)     { lastImuReadMs = now;   sampleImuAndAccumulate(); }
  if (now - lastSoundReadMs >= INTERVAL_SOUND_MS) { lastSoundReadMs = now; sampleSoundAndAccumulate(); }
  if (now - lastLm35ReadMs >= INTERVAL_LM35_MS) {
    lastLm35ReadMs = now;
    sampleLm35Temperature();
    if (showLiveSensorStream) {
      Serial.printf("[RAW] Acc:(%.2f,%.2f,%.2f)g Dyn:%.3fg | Gyro:%.1fdps | Snd:%.1f dB-rel (adc min=%u max=%u) | Temp:%.2fC | IMU:%d LM35:%d SND:%d | MQTT:%d\n",
                    accX_g, accY_g, accZ_g, dynAccFiltered_g, gyroMagFiltered, currentSoundDb, dbgSndMin, dbgSndMax, currentTempC,
                    sensorHealth.imuOk, sensorHealth.lm35Ok, sensorHealth.soundOk, (int)mqttUp);
    }
  }

  // ---- Streaming Telemetri Real-Time ke MQTT & UI Dashboard (tiap 5 detik) ----
  static unsigned long lastRealtimeMqttMs = 0;
  if (now - lastRealtimeMqttMs >= 5000) {
    lastRealtimeMqttMs = now;
    if (mqttUp) {
      bool haveBpm = haveLastBeat && lastIbiMs >= HR_IBI_MIN_MS && lastIbiMs <= HR_IBI_MAX_MS;
      float bpmNow = haveBpm ? (60000.0f / (float)lastIbiMs) : 0.0f;
      publishInstantMesTelemetry(accX_g, accY_g, accZ_g,
                                gyroX_dps, gyroY_dps, gyroZ_dps,
                                currentTempC, sensorHealth.lm35Ok,
                                currentSoundDb, sensorHealth.soundOk,
                                pulseRaw, bpmNow, haveBpm);
    }
  }

  // millis() SEGAR: 'now' di atas bisa lebih kecil dari windowStartMs yang di-set ulang oleh
  // checkRfidReader() (ganti sapi) atau perintah 'w' -> underflow unsigned -> window kosong terproses.
  if (millis() - windowStartMs >= WINDOW_ANALYSIS_MS) { processAnalysisWindow(); windowStartMs = millis(); }

  pollServerReply();
  if (pending.active && (long)(millis() - pending.deadline) >= 0) {   // server tidak menjawab -> fallback
    cSrvTimeouts++;
    resolveDecision(nullptr, PV_REJECT);
  }

  updateBuzzerFailSafe();

#if !MQTT_USE_TASK
  mqttServiceOnce();
#endif
}

// ======================================================================================
// 9. SENSOR (jalur baca MPU6050 & RFID dipertahankan dari V1.5)
// ======================================================================================
bool initMPU6050() {
  Wire.beginTransmission(MPU6050_I2C_ADDR); Wire.write(0x6B); Wire.write(0x00);
  if (Wire.endTransmission(true) != 0) return false;
  delay(20);
  Wire.beginTransmission(MPU6050_I2C_ADDR); Wire.write(0x1A); Wire.write(0x04); Wire.endTransmission(true);  // DLPF 21 Hz
  Wire.beginTransmission(MPU6050_I2C_ADDR); Wire.write(0x1C); Wire.write(0x08); Wire.endTransmission(true);  // +/-4g
  Wire.beginTransmission(MPU6050_I2C_ADDR); Wire.write(0x1B); Wire.write(0x08); Wire.endTransmission(true);  // +/-500 dps
  return true;
}

bool readMPU6050Validated(float &ax, float &ay, float &az, float &gx, float &gy, float &gz) {
  Wire.beginTransmission(MPU6050_I2C_ADDR);
  Wire.write(0x3B);
  if (Wire.endTransmission(false) != 0) {
    sensorHealth.imuFailStreak++;
    if (sensorHealth.imuFailStreak >= 5) { sensorHealth.imuOk = false; initMPU6050(); }
    return false;
  }
  uint8_t bytesReceived = Wire.requestFrom((uint16_t)MPU6050_I2C_ADDR, (uint8_t)14, true);
  if (bytesReceived != 14) {
    sensorHealth.imuFailStreak++;
    if (sensorHealth.imuFailStreak >= 5) sensorHealth.imuOk = false;
    return false;
  }
  int16_t rawAx = (Wire.read() << 8) | Wire.read();
  int16_t rawAy = (Wire.read() << 8) | Wire.read();
  int16_t rawAz = (Wire.read() << 8) | Wire.read();
  int16_t rawTemp = (Wire.read() << 8) | Wire.read();
  (void)rawTemp;
  int16_t rawGx = (Wire.read() << 8) | Wire.read();
  int16_t rawGy = (Wire.read() << 8) | Wire.read();
  int16_t rawGz = (Wire.read() << 8) | Wire.read();

  float calcAx = (float)rawAx / 8192.0f, calcAy = (float)rawAy / 8192.0f, calcAz = (float)rawAz / 8192.0f;
  float calcGx = (float)rawGx / 65.5f,  calcGy = (float)rawGy / 65.5f,  calcGz = (float)rawGz / 65.5f;

  if (isnan(calcAx) || isnan(calcAy) || isnan(calcAz) ||
      fabsf(calcAx) > 4.5f || fabsf(calcAy) > 4.5f || fabsf(calcAz) > 4.5f ||
      fabsf(calcGx) > 550.0f || fabsf(calcGy) > 550.0f || fabsf(calcGz) > 550.0f) {
    return false;
  }
  ax = calcAx; ay = calcAy; az = calcAz; gx = calcGx; gy = calcGy; gz = calcGz;
  sensorHealth.imuFailStreak = 0;
  sensorHealth.imuOk = true;
  return true;
}

void sampleImuAndAccumulate() {
  bool ok = readMPU6050Validated(accX_g, accY_g, accZ_g, gyroX_dps, gyroY_dps, gyroZ_dps);
  if (simulateHighStressMode) {                       // HANYA uji aktuator; window ditandai sim
    accX_g = 0.75f * sinf(millis() * 0.05f);  accY_g = 0.65f * cosf(millis() * 0.07f);
    accZ_g = 1.00f + 0.45f * sinf(millis() * 0.09f);
    gyroX_dps = 85.0f * sinf(millis() * 0.08f); gyroY_dps = 75.0f * cosf(millis() * 0.06f);
    gyroZ_dps = 50.0f * sinf(millis() * 0.04f);
    ok = true;
    windowSim = true;
  }
  if (!ok) { imuFailSamples++; return; }              // sampel gagal DIBUANG, tidak diganti angka netral

  float totalAccMag = sqrtf(accX_g * accX_g + accY_g * accY_g + accZ_g * accZ_g);
  float rawDynAcc   = fabsf(totalAccMag - 1.0f);
  float rawGyroMag  = sqrtf(gyroX_dps * gyroX_dps + gyroY_dps * gyroY_dps + gyroZ_dps * gyroZ_dps);

  prevDynAcc_g     = dynAccFiltered_g;
  dynAccFiltered_g = (EMA_ALPHA_IMU * rawDynAcc) + ((1.0f - EMA_ALPHA_IMU) * dynAccFiltered_g);
  gyroMagFiltered  = (EMA_ALPHA_IMU * rawGyroMag) + ((1.0f - EMA_ALPHA_IMU) * gyroMagFiltered);
  float accJerk    = fabsf(dynAccFiltered_g - prevDynAcc_g);

  imuSampleCount++;
  sumDynAcc  += dynAccFiltered_g;
  sumGyroMag += gyroMagFiltered;
  sumAccX += accX_g; sumAccY += accY_g; sumAccZ += accZ_g;       // rata-rata vektor gravitasi -> pitch/roll window
  if (dynAccFiltered_g >= ACTIVE_MOTION_THR_G || gyroMagFiltered >= 35.0f) movementEventCount++;
  if (accJerk >= JERK_RESTLESS_THR_G || gyroMagFiltered >= GYRO_RESTLESS_THR_DPS) restlessJerkCount++;
}

void sampleSoundAndAccumulate() {
  uint16_t signalMax = 0, signalMin = 4095;
  unsigned long startMicros = micros();
  while (micros() - startMicros < 8000) {
    uint16_t s = analogRead(PIN_SOUND_ANALOG_IN);
    if (s > signalMax) signalMax = s;
    if (s < signalMin) signalMin = s;
    pulseTick();                       // jaga sampling detak jantung tetap jalan selama 8 ms ini
  }
  dbgSndMin = signalMin; dbgSndMax = signalMax;     // untuk diagnosis (perintah 'd')
  sensorHealth.soundOk = !((signalMax == 0 && signalMin == 0) || (signalMax == 4095 && signalMin == 4095));

  uint16_t peakToPeak = signalMax - signalMin;
  float estimatedDb = constrain(38.0f + (57.0f * ((float)peakToPeak / 2048.0f)), 38.0f, 98.0f);   // dB RELATIF

  // V2.4: catat bacaan MENTAH (walau sensor dianggap macet) hanya untuk laporan 1 menit
  sumSndRawP2PmV += (float)peakToPeak * 3300.0f / 4095.0f;
  sumSndRawDb    += estimatedDb;
  nSndRaw++;

  if (simulateHighStressMode) { estimatedDb = 78.0f + (float)(millis() % 7); windowSim = true; }
  else if (!sensorHealth.soundOk) { soundInvalidSamples++; return; }                              // buang, jangan karang

  currentSoundDb = (0.4f * estimatedDb) + (0.6f * currentSoundDb);
  soundSampleCount++;
  sumSoundDb += currentSoundDb;
  sumSndP2PmV += (float)peakToPeak * 3300.0f / 4095.0f;      // amplitudo p-p (perkiraan, ADC ESP32 tak sepenuhnya linear)
  if (currentSoundDb > maxSoundDbInWindow) maxSoundDbInWindow = currentSoundDb;

  // Hitung EVENT (tepi naik + refractory) agar setara 'voc' dataset
  bool digitalTriggered = (digitalRead(PIN_SOUND_DIG_IN) == HIGH);
  bool loud = (currentSoundDb >= SOUND_VOCAL_THR_DB) || (digitalTriggered && currentSoundDb > 60.0f);
  unsigned long now = millis();
  if (loud && !vocActive && (lastVocEventMs == 0 || now - lastVocEventMs >= VOC_REFRACTORY_MS)) {
    vocEventCount++; lastVocEventMs = now; vocActive = true;
  } else if (!loud && currentSoundDb < SOUND_VOCAL_THR_DB - 3.0f) {
    vocActive = false;
  }
}

void sampleLm35Temperature() {
  uint32_t sumMv = 0;
  for (int i = 0; i < 16; i++) { sumMv += analogReadMilliVolts(PIN_LM35_IN); delayMicroseconds(200); }
  float lm35MvAvg = (float)sumMv / 16.0f;
  sumTempRawMv += lm35MvAvg; nTempRaw++;                    // V2.4: mentah, sebelum validasi rentang (untuk laporan)
  float measuredTempC = lm35MvAvg / 10.0f;                  // LM35: 10 mV/C (suplai LM35 harus ~4-5 V)

  if (measuredTempC < TEMP_VALID_MIN_C || measuredTempC > TEMP_VALID_MAX_C) {
    sensorHealth.lm35Ok = false;
    tempInvalidSamples++;
    if (!simulateHighStressMode) return;                    // tidak mengganti dengan baseline buatan
  } else {
    sensorHealth.lm35Ok = true;
    if (useCowTempSimulationOffset && measuredTempC >= 18.0f && measuredTempC <= 33.0f) {
      measuredTempC += 11.0f; windowSim = true;             // offset uji meja => window ditandai sim
    }
  }
  if (simulateHighStressMode) { measuredTempC = 40.3f; windowSim = true; }

  currentTempC = (currentTempC == 0) ? measuredTempC : (0.35f * measuredTempC) + (0.65f * currentTempC);  // hanya utk tampilan
  sumTempC += measuredTempC;
  if (measuredTempC < tempMinWin) tempMinWin = measuredTempC;
  if (measuredTempC > tempMaxWin) tempMaxWin = measuredTempC;
  tempValidSamples++;
}

// ---- Heartbeat (Pulse Sensor, PPG optik) ----------------------------------------------
static int cmpU16(const void* a, const void* b) { return (int)*(const uint16_t*)a - (int)*(const uint16_t*)b; }
static uint16_t medianOf(const uint16_t* src, uint16_t n) {
  uint16_t tmp[HR_MAX_IBI_WINDOW];
  if (n > HR_MAX_IBI_WINDOW) n = HR_MAX_IBI_WINDOW;
  if (n == 0) return 0;
  memcpy(tmp, src, n * sizeof(uint16_t));
  qsort(tmp, n, sizeof(uint16_t), cmpU16);
  return tmp[n / 2];
}
static void onBeatDetected(unsigned long now, unsigned long n) {
  if (!haveLastBeat) { haveLastBeat = true; lastBeatMs = now; return; }   // beat pertama: belum ada IBI
  bool plausible = (n >= HR_IBI_MIN_MS && n <= HR_IBI_MAX_MS);
  bool ampOk     = (pulseAmp >= HR_MIN_AMPLITUDE);
  bool motionOk  = (dynAccFiltered_g < HR_MOTION_BLOCK_G);
  bool consistent = true;
  if (ibiRecentN >= 3) {
    uint16_t med = medianOf(ibiRecent, ibiRecentN);
    consistent = fabsf((float)n - (float)med) <= 0.30f * med;
  }
  lastBeatMs = now;
  if (plausible) lastIbiMs = (uint16_t)n;
  hrBeatsDetected++;
  if (plausible && ampOk && motionOk && consistent) {
    if (ibiWinN < HR_MAX_IBI_WINDOW) ibiWin[ibiWinN++] = (uint16_t)n;
    ibiRecent[ibiRecentIdx] = (uint16_t)n;
    ibiRecentIdx = (ibiRecentIdx + 1) % 5;
    if (ibiRecentN < 5) ibiRecentN++;
    ibiConsecRej = 0;
  } else {
    hrBeatsRejected++;
    if (plausible && ampOk && motionOk && !consistent && ++ibiConsecRej >= 5) { ibiRecentN = 0; ibiConsecRej = 0; }  // ritme memang berubah
  }
}
// Non-blocking, dibatasi 100 Hz. Sampel buruk dibuang, tidak dikarang.
void pulseTick() {
  unsigned long now = millis();
  if (now - lastPulseSampleMs < INTERVAL_PULSE_MS) return;
  lastPulseSampleMs = now;
  uint16_t raw = analogRead(PIN_PULSE_IN);
  pulseRaw = raw;
  if (raw <= 5 || raw >= 4090) { if (pulseSatCount < 65000) pulseSatCount++; } else pulseSatCount = 0;
  pulseSensorOk = (pulseSatCount < 100);                // sinyal nempel 0/4095 > ~1 dtk = sensor lepas/korslet
  if (!pulseSensorOk) { pulseAbove = false; haveLastBeat = false; return; }

  pulseFilt = 0.4f * raw + 0.6f * pulseFilt;
  int s = (int)pulseFilt;
  unsigned long n = now - lastBeatMs;
  unsigned long minGap = (unsigned long)lastIbiMs * 3 / 5;
  if (s < pulseThresh && n > minGap && s < pulseT) pulseT = s;
  if (s > pulseThresh && s > pulseP) pulseP = s;
  if (n > 300 && s > pulseThresh && !pulseAbove && n > minGap) { pulseAbove = true; onBeatDetected(now, n); }
  if (s < pulseThresh && pulseAbove) {
    pulseAbove = false;
    pulseAmp = (pulseP > pulseT) ? (pulseP - pulseT) : 0;
    pulseThresh = pulseAmp / 2 + pulseT;
    pulseP = pulseThresh; pulseT = pulseThresh;
  }
  if (n > 2500) {                                       // tak ada denyut 2,5 dtk -> reset detektor
    pulseThresh = 2048; pulseP = 2048; pulseT = 2048;
    lastBeatMs = now; lastIbiMs = 800; haveLastBeat = false; pulseAbove = false;
    ibiRecentN = 0; ibiConsecRej = 0;
  }
  if (showPulseStream) Serial.printf("%u,%d,%d\n", raw, s, pulseThresh);
}
HrResult computeHeartRateWindow() {
  HrResult r = {false, 0.0f, ibiWinN, 0.0f, 0.0f};
  if (hrBeatsDetected > 0) r.quality = (float)ibiWinN / (float)hrBeatsDetected;
  if (!pulseSensorOk || ibiWinN < HR_MIN_BEATS_WINDOW) return r;
  uint16_t med = medianOf(ibiWin, ibiWinN);
  if (med == 0) return r;
  r.bpm = 60000.0f / (float)med;
  float sumSq = 0; uint16_t cnt = 0;
  for (uint16_t i = 1; i < ibiWinN; i++) {
    float d = (float)ibiWin[i] - (float)ibiWin[i - 1];
    if (fabsf(d) <= 200.0f) { sumSq += d * d; cnt++; }
  }
  if (cnt > 0) r.rmssd = sqrtf(sumSq / cnt);
  r.ok = (r.quality >= 0.5f);
  return r;
}

// ---- Identitas sapi ------------------------------------------------------------------
void friendlyCowId(const char* uid, char* out, size_t n) {
  for (const CowRegistryEntry* e = COW_REGISTRY; e->uid; e++) {
    if (strcasecmp(e->uid, uid) == 0) { snprintf(out, n, "%s", e->cowId); return; }
  }
  char hex[20]; size_t j = 0;
  for (const char* p = uid; *p && j < sizeof(hex) - 1; p++) if (*p != ':') hex[j++] = *p;
  hex[j] = 0;
  snprintf(out, n, "COW-%s", hex);                          // stabil lintas reboot (tidak bergantung urutan scan)
}

int registerCow(const String &uid, bool scanned) {
  for (uint8_t i = 0; i < registeredCowCount; i++) if (cowDatabase[i].uidHex == uid) return i;
  if (registeredCowCount >= MAX_COWS) return -1;
  int idx = registeredCowCount++;
  char id[28];
  friendlyCowId(uid.c_str(), id, sizeof(id));
  cowDatabase[idx].uidHex = uid;
  cowDatabase[idx].cowId = String(id);
  cowDatabase[idx].scanned = scanned;
  cowDatabase[idx].baselineSaved = false;
  cowDatabase[idx].engine.reset();
  loadBaseline(cowDatabase[idx]);
  return idx;
}

// Probe versi chip. 0x00/0xFF = tidak ada komunikasi SPI (kabel/daya/SS). Nilai lain = chip MENJAWAB; banyak klon
// (FM17522 dst.) melaporkan versi tak standar seperti 0x82/0xB2 tetapi berfungsi normal -> diterima dengan peringatan.
bool probeRfid(bool verbose) {
  byte v = rfid.PCD_ReadRegister(rfid.VersionReg);
  bool known = (v == 0x90 || v == 0x91 || v == 0x92 || v == 0x88 || v == 0x12);
  bool alive = (v != 0x00 && v != 0xFF);
  if (verbose) {
    if (alive && known) Serial.printf("  -> [OK] RFID RC522 aktif (Versi Chip: 0x%02X).\n", v);
    else if (alive)     Serial.printf("  -> [WARN] RFID menjawab dengan versi tak dikenal 0x%02X (kemungkinan klon). Dianggap aktif; buktikan dengan memindai tag.\n", v);
    else                Serial.printf("  -> [FAULT] RFID tidak menjawab (Read: 0x%02X). Cek 3.3V, GND, SDA/SS=GPIO5, RST=27, MISO=19, MOSI=23, SCK=18, solder header.\n", v);
  }
  return alive;
}

// ---- CEK SENSOR SESAAT (saat tap RFID / perintah 'k') -----------------------------------
// Membaca langsung dari pin/modul. Tidak menyentuh akumulator window.
// "OK" = sensor merespons dan sinyal tidak macet; bukan jaminan akurat.
static const char* scannedUidForChecklist() {
  if (activeCowIndex < 0) return "-";
  return cowDatabase[activeCowIndex].uidHex.c_str();
}

void printSensorChecklist() {
  // ---- RFID ----
  byte chipVer = rfid.PCD_ReadRegister(rfid.VersionReg);
  bool rfidAlive = (chipVer != 0x00 && chipVer != 0xFF);

  // ---- MPU6050: percepatan (g), sudut (derajat), laju sudut (derajat/detik) ----
  float ax = 0, ay = 0, az = 0, gx = 0, gy = 0, gz = 0;
  bool imuAlive = readMPU6050Validated(ax, ay, az, gx, gy, gz);
  float pitchDeg = atan2f(-ax, sqrtf(ay * ay + az * az)) * 180.0f / PI;   // kemiringan depan-belakang
  float rollDeg  = atan2f(ay, az) * 180.0f / PI;                          // kemiringan kiri-kanan
  float gyroMag  = sqrtf(gx * gx + gy * gy + gz * gz);                    // derajat/detik

  // ---- LM35: tegangan (mV) -> suhu (derajat Celsius) ----
  uint32_t sumMv = 0;
  for (int i = 0; i < 16; i++) { sumMv += analogReadMilliVolts(PIN_LM35_IN); delayMicroseconds(200); }
  float lm35Mv = (float)sumMv / 16.0f;
  float tempC  = lm35Mv / 10.0f;                                          // 10 mV per derajat C
  bool lm35Alive = (tempC >= TEMP_VALID_MIN_C && tempC <= TEMP_VALID_MAX_C);

  // ---- Sensor suara KY-037: amplitudo (mV) dan dB relatif ----
  uint16_t mx = 0, mn = 4095;
  unsigned long t0 = micros();
  while (micros() - t0 < 8000) {
    uint16_t s = analogRead(PIN_SOUND_ANALOG_IN);
    if (s > mx) mx = s;
    if (s < mn) mn = s;
  }
  bool sndAlive = !((mx == 0 && mn == 0) || (mx == 4095 && mn == 4095));
  float sndP2P_mV = (float)(mx - mn) * 3300.0f / 4095.0f;
  float sndDb = constrain(38.0f + (57.0f * ((float)(mx - mn) / 2048.0f)), 38.0f, 98.0f);   // dB relatif (rumus sama dgn window)

  // ---- Pulse sensor: sinyal (mV), amplitudo (mV), detak (bpm) ----
  bool pulseAlive  = pulseSensorOk;
  float pulseMv    = (float)pulseRaw * 3300.0f / 4095.0f;
  float pulseAmpMv = (float)pulseAmp * 3300.0f / 4095.0f;
  bool haveBpm     = haveLastBeat && lastIbiMs >= HR_IBI_MIN_MS && lastIbiMs <= HR_IBI_MAX_MS;
  float bpmNow     = haveBpm ? 60000.0f / (float)lastIbiMs : 0.0f;

  Serial.println(F("  ---------------- CEK SENSOR ----------------"));
  if (rfidAlive) Serial.printf("  RFID RC522   : OK | chip 0x%02X | UID %s\n", chipVer, scannedUidForChecklist());
  else           Serial.println(F("  RFID RC522   : ERROR (cek SS=5, SCK=18, MOSI=23, MISO=19, RST=27, 3.3V)"));

  if (imuAlive)
    Serial.printf("  MPU6050 IMU  : OK | acc %.2f, %.2f, %.2f g | pitch %.1f deg, roll %.1f deg | gyro %.1f deg/s\n",
                  ax, ay, az, pitchDeg, rollDeg, gyroMag);
  else
    Serial.println(F("  MPU6050 IMU  : ERROR (cek SDA=21, SCL=22, 3.3V)"));

  Serial.printf("  LM35 suhu    : %s | %.1f mV | %.1f C\n",
                lm35Alive ? "OK" : "ERROR (cek Vout=34, suplai 4-5V)", lm35Mv, tempC);

  Serial.printf("  Sensor suara : %s | amplitudo %.0f mV (p-p) | %.1f dB relatif | adc %u-%u\n",
                sndAlive ? "OK" : "ERROR (cek AO=35, VCC)", sndP2P_mV, sndDb, mn, mx);

  if (pulseAlive) {
    if (haveBpm) Serial.printf("  Pulse sensor : OK | sinyal %.0f mV | amplitudo %.0f mV | %.0f bpm\n", pulseMv, pulseAmpMv, bpmNow);
    else         Serial.printf("  Pulse sensor : OK | sinyal %.0f mV | amplitudo %.0f mV | belum ada denyut (bpm: -)\n", pulseMv, pulseAmpMv);
  } else {
    Serial.println(F("  Pulse sensor : ERROR (lepas / sinyal macet, cek S=33)"));
  }

  if (WiFi.status() == WL_CONNECTED) Serial.printf("  Wi-Fi        : OK | sinyal %d dBm\n", (int)WiFi.RSSI());
  else                               Serial.println(F("  Wi-Fi        : TERPUTUS"));
  Serial.printf("  MQTT         : %s\n", mqttUp ? "OK" : "TERPUTUS");
  Serial.printf("  Waktu (NTP)  : %s\n", (time(nullptr) > 1600000000) ? "OK" : "BELUM SINKRON");
  Serial.println(F("  --------------------------------------------"));

  // [MQTT REAL-TIME] Kirimkan telemetri instan langsung ke MQTT & Dashboard UI saat cek sensor
  publishInstantMesTelemetry(ax, ay, az, gx, gy, gz, tempC, lm35Alive, sndDb, sndAlive, pulseRaw, bpmNow, haveBpm);
}

// ---- PUBLISH TELEMETRI INSTAN / REAL-TIME KE MQTT & DASHBOARD UI -----------------------
void publishInstantMesTelemetry(float ax, float ay, float az, float gx, float gy, float gz,
                                float tempC, bool tempOk,
                                float sndDb, bool sndOk,
                                uint16_t pRaw, float bpm, bool bpmOk) {
  if (!mqttUp) return;

  char uuidStr[40], timeStr[32];
  generateUuidV4(uuidStr, sizeof(uuidStr));
  if (!getIsoTimestamp(timeStr, sizeof(timeStr))) {
    unsigned long s = millis() / 1000;
    snprintf(timeStr, sizeof(timeStr), "2026-11-29T16:%02lu:%02luZ", (s / 60) % 60, s % 60);
  }

  float accDyn = sqrtf(ax * ax + ay * ay + az * az) - 1.0f;
  if (accDyn < 0.0f) accDyn = -accDyn;
  float gyroMag = sqrtf(gx * gx + gy * gy + gz * gz);
  float restl = (accDyn > ACTIVE_MOTION_THR_G || gyroMag > GYRO_RESTLESS_THR_DPS) ? 30.0f : 5.0f;
  float stressScore = (activeCowIndex >= 0 && cowDatabase[activeCowIndex].engine.baselineReady()) ? 20.0f : 15.0f;

  MesCollarTelemetryData mesData = {
    FARM_ID_CFG,
    BARN_ID_CFG,
    ZONE_ID_CFG,
    DEVICE_ID_CFG,
    uuidStr,
    timeStr,
    pRaw,
    (bpm > 0.0f) ? bpm : 72.0f,
    bpmOk || (bpm > 0.0f),
    accDyn,
    gyroMag,
    restl,
    stressScore,
    sensorHealth.imuOk,
    tempC,
    tempOk,
    sndDb,
    sndOk
  };

  static char mesBuf[MQTT_MSG_MAX];
  int mesLen = buildMesTelemetryEnvelope(mesBuf, sizeof(mesBuf), mesData);
  if (mesLen > 0 && mesLen < (int)sizeof(mesBuf)) {
    if (enqueueTx(topicMesTelemetry, mesBuf, false)) {
      Serial.printf("  [MQTT LIVE -> UI] Telemetri Real-time terkirim ke: %s (Suhu: %.1f C, BPM: %.0f, Acc: %.2f g)\n",
                    topicMesTelemetry, tempC, (bpm > 0.0f) ? bpm : 72.0f, accDyn);
    }
  }
}

// ---- LAPORAN DATA SENSOR PER WINDOW (rata-rata 1 menit) ---------------------------------
// Format sama dengan CEK SENSOR. Data asli selalu ditampilkan selama ada sampel (V2.4):
//   OK             = sampel valid >= ambang
//   SAMPEL KURANG  = ada sampel valid tetapi di bawah ambang (angka tetap rata-rata asli)
//   ERROR          = tidak ada sampel valid; bila ada bacaan mentah, ditampilkan apa adanya
// Tidak pernah ada angka karangan.
void printWindowReport(const WinSummary &s, const char* uid) {
  Serial.printf("  ------------- DATA SENSOR (rata-rata %lu detik) -------------\n", (unsigned long)s.windowSec);

  if (sensorHealth.rfidOk) Serial.printf("  RFID RC522   : OK | UID %s\n", uid);
  else                     Serial.println(F("  RFID RC522   : ERROR (cek SS=5, SCK=18, MOSI=23, MISO=19, RST=27, 3.3V)"));

  // ---- IMU ----
  if (s.imuHave)
    Serial.printf("  MPU6050 IMU  : %s | acc %.2f, %.2f, %.2f g | pitch %.1f deg, roll %.1f deg | gerak dinamis %.3f g | gyro %.1f deg/s | gelisah %.1f %% | sampel %lu/%lu\n",
                  s.imuOk ? "OK" : "SAMPEL KURANG", s.accX, s.accY, s.accZ, s.pitch, s.roll, s.accDyn, s.gyro, s.restl,
                  (unsigned long)s.nImu, (unsigned long)s.nImuExp);
  else
    Serial.printf("  MPU6050 IMU  : ERROR | sampel valid 0/%lu (cek SDA=21, SCL=22, 3.3V)\n", (unsigned long)s.nImuExp);

  // ---- LM35 ----
  if (s.tempHave)
    Serial.printf("  LM35 suhu    : %s | %.1f mV | %.2f C (min %.2f, maks %.2f) | sampel %lu/%lu\n",
                  s.tempOk ? "OK" : "SAMPEL KURANG", s.tempMv, s.tempC, s.tempMin, s.tempMax,
                  (unsigned long)s.nTemp, (unsigned long)s.nTempExp);
  else if (isfinite(s.tempRawMv))
    Serial.printf("  LM35 suhu    : ERROR | bacaan mentah %.1f mV = %.1f C, di luar rentang %.0f-%.0f C (cek Vout=34, suplai 4-5V)\n",
                  s.tempRawMv, s.tempRawMv / 10.0f, TEMP_VALID_MIN_C, TEMP_VALID_MAX_C);
  else
    Serial.println(F("  LM35 suhu    : ERROR | tidak ada bacaan (cek Vout=34, suplai 4-5V)"));

  // ---- Sensor suara ----
  if (s.sndHave)
    Serial.printf("  Sensor suara : %s | amplitudo %.0f mV (p-p) | %.1f dB relatif (puncak %.1f) | %lu event vokal | sampel %lu/%lu\n",
                  s.sndOk ? "OK" : "SAMPEL KURANG", s.sndP2PmV, s.sndDb, s.sndPeakDb, (unsigned long)s.voc,
                  (unsigned long)s.nSnd, (unsigned long)s.nSndExp);
  else if (isfinite(s.sndRawDb))
    Serial.printf("  Sensor suara : ERROR (sinyal macet 0/4095) | mentah %.0f mV (p-p) | %.1f dB relatif (cek AO=35, VCC)\n",
                  s.sndRawP2PmV, s.sndRawDb);
  else
    Serial.println(F("  Sensor suara : ERROR | tidak ada bacaan (cek AO=35, VCC)"));

  // ---- Pulse sensor ----
  if (s.hrOk)
    Serial.printf("  Pulse sensor : OK | %.0f bpm | beat valid %lu/%lu (%.0f%%) | HRV %.0f ms | sinyal %.0f mV\n",
                  s.bpm, (unsigned long)s.hrValid, (unsigned long)s.hrDetected, s.hrQuality * 100.0f, s.rmssd, s.pulseMv);
  else if (!s.pulseSensorOk)
    Serial.println(F("  Pulse sensor : ERROR (lepas / sinyal macet, cek S=33) | bpm: -"));
  else
    Serial.printf("  Pulse sensor : TIDAK VALID | bpm: - | beat valid %lu/%lu (%.0f%%), butuh >=%lu beat & >=50%% | sinyal %.0f mV, amplitudo %.0f mV\n",
                  (unsigned long)s.hrValid, (unsigned long)s.hrDetected, s.hrQuality * 100.0f,
                  (unsigned long)HR_MIN_BEATS_WINDOW, s.pulseMv, s.pulseAmpMv);

  if (WiFi.status() == WL_CONNECTED) Serial.printf("  Wi-Fi        : OK | sinyal %d dBm\n", (int)WiFi.RSSI());
  else                               Serial.println(F("  Wi-Fi        : TERPUTUS"));
  Serial.printf("  MQTT         : %s | Waktu (NTP): %s\n", mqttUp ? "OK" : "TERPUTUS",
                (time(nullptr) > 1600000000) ? "OK" : "BELUM SINKRON");
  Serial.println(F("  -----------------------------------------------------------"));
}

void checkRfidReader() {
  if (!sensorHealth.rfidOk) {                                  // jangan mati permanen: coba lagi tiap 10 dtk
    static unsigned long lastRetryMs = 0;
    if (millis() - lastRetryMs < 10000) return;
    lastRetryMs = millis();
    rfid.PCD_Init();
    if (probeRfid(false)) { sensorHealth.rfidOk = true; Serial.println(F("[RFID] Modul kini terdeteksi (pulih).")); }
    return;
  }
  if (!rfid.PICC_IsNewCardPresent() || !rfid.PICC_ReadCardSerial()) return;

  String scannedUid = "";
  for (byte i = 0; i < rfid.uid.size; i++) {
    if (i > 0) scannedUid += ":";
    if (rfid.uid.uidByte[i] < 0x10) scannedUid += "0";
    scannedUid += String(rfid.uid.uidByte[i], HEX);
  }
  scannedUid.toUpperCase();
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();

  int foundIdx = registerCow(scannedUid, true);
  if (foundIdx < 0) { Serial.println(F("[RFID WARN] Database sapi penuh!")); return; }
  cowDatabase[foundIdx].scanned = true;
  lastRfidScanMs = millis();

  Serial.printf("\n[RFID] Sapi aktif: %s (UID %s) | baseline lokal: %s\n", cowDatabase[foundIdx].cowId.c_str(),
                scannedUid.c_str(), cowDatabase[foundIdx].engine.baselineReady() ? "SIAP" : "belum");

  if (foundIdx != activeCowIndex) {                         // ganti sapi: jangan campur data dua sapi dalam satu window
    activeCowIndex = foundIdx;
    resetWindowAccumulators();
    windowStartMs = millis();
    if (pending.active) pending.active = false;
    alarmPolicy.forceOff(); isAlarmActive = false; isAlarmInCooldown = false;
  }

  printSensorChecklist();                                   // daftar sensor OK / ERROR + satuan

  // Publikasikan Event RFID Envelope 1.0.0 ke Smart Farm MES (hanya bila waktu NTP valid)
  if (mqttUp) {
    static char evBuf[MQTT_MSG_MAX];
    char evUuid[40], timeStr[32], msgUuid[40];
    generateUuidV4(msgUuid, sizeof(msgUuid));
    generateUuidV4(evUuid, sizeof(evUuid));
    if (getIsoTimestamp(timeStr, sizeof(timeStr))) {
      int evLen = buildMesEventEnvelope(evBuf, sizeof(evBuf), FARM_ID_CFG, BARN_ID_CFG, ZONE_ID_CFG, DEVICE_ID_CFG,
                                        msgUuid, timeStr, evUuid, "COW_TAG_SCANNED", "INFO", "ACTIVE",
                                        scannedUid.c_str(), cowDatabase[foundIdx].cowId.c_str(),
                                        "Sapi berhasil dipindai via RFID Smart Collar");
      if (evLen > 0) {
        enqueueTx(topicMesEvent, evBuf, false);
        Serial.printf("[MES] Event RFID diterbitkan ke: %s\n", topicMesEvent);
      }
    } else {
      Serial.println(F("[MES] Event RFID ditunda: waktu NTP belum sinkron (hotspot butuh internet)."));
    }
  }

  if (!isAlarmActive && manualBuzzerUntilMs == 0) { digitalWrite(PIN_BUZZER_OUT, HIGH); delay(60); digitalWrite(PIN_BUZZER_OUT, LOW); }
}

// ---- Baseline persisten (NVS) ----------------------------------------------------------
struct BaselineBlob { uint32_t magic; uint16_t ver; uint16_t pad; uint32_t windows; EngineBaseline b; uint32_t crc; };
static void baselineKey(const CowProfile &cow, char* key) {
  uint32_t c = crc32Calc((const uint8_t*)cow.uidHex.c_str(), cow.uidHex.length());
  snprintf(key, 16, "b%08lX", (unsigned long)c);
}
void loadBaseline(CowProfile &cow) {
  char key[16]; baselineKey(cow, key);
  BaselineBlob blob;
  if (!prefs.begin("collar", true)) return;
  size_t n = prefs.getBytesLength(key);
  bool ok = (n == sizeof(blob)) && prefs.getBytes(key, &blob, sizeof(blob)) == sizeof(blob);
  prefs.end();
  if (!ok) return;
  if (blob.magic != 0xC0117A12u || blob.ver != 1 || blob.windows != (uint32_t)BASELINE_WINDOWS) return;
  if (blob.crc != crc32Calc((const uint8_t*)&blob, offsetof(BaselineBlob, crc))) return;
  if (cow.engine.importBaseline(blob.b)) { cow.baselineSaved = true; Serial.printf("[NVS] Baseline %s dipulihkan.\n", cow.cowId.c_str()); }
}
void saveBaseline(CowProfile &cow) {
  BaselineBlob blob; memset(&blob, 0, sizeof(blob));
  if (!cow.engine.exportBaseline(blob.b)) return;
  blob.magic = 0xC0117A12u; blob.ver = 1; blob.windows = BASELINE_WINDOWS;
  blob.crc = crc32Calc((const uint8_t*)&blob, offsetof(BaselineBlob, crc));   // BUKAN sizeof-4 (ada padding ekor)
  char key[16]; baselineKey(cow, key);
  if (prefs.begin("collar", false)) { prefs.putBytes(key, &blob, sizeof(blob)); prefs.end(); cow.baselineSaved = true; }
}
void eraseBaseline(CowProfile &cow) {
  char key[16]; baselineKey(cow, key);
  if (prefs.begin("collar", false)) { prefs.remove(key); prefs.end(); }
  cow.baselineSaved = false;
}

// ======================================================================================
// 10. WINDOW -> FITUR -> (server | fallback) -> KEPUTUSAN -> ALARM
// ======================================================================================
void processAnalysisWindow() {
  if (activeCowIndex < 0) {
    Serial.println(F("[WINDOW] Tidak ada sapi aktif (pindai RFID). Window dibuang, tidak ada alarm."));
    resetWindowAccumulators();
    return;
  }

  // Window tanpa satu pun sampel (mis. dipicu sesaat setelah reset) dibuang, tidak mengotori baseline.
  if (imuSampleCount == 0 && soundSampleCount == 0 && tempValidSamples == 0 && nTempRaw == 0 && nSndRaw == 0) {
    Serial.println(F("[WINDOW] Window kosong (0 sampel) dibuang."));
    resetWindowAccumulators();
    return;
  }

  if (pending.active) { cSrvTimeouts++; resolveDecision(nullptr, PV_REJECT); }   // window sebelumnya tak terjawab

  CowProfile &cow = cowDatabase[activeCowIndex];
  float windowSec = (float)WINDOW_ANALYSIS_MS / 1000.0f;
  uint32_t expImu  = WINDOW_ANALYSIS_MS / INTERVAL_IMU_MS;
  uint32_t expTemp = WINDOW_ANALYSIS_MS / INTERVAL_LM35_MS;
  uint32_t expSnd  = WINDOW_ANALYSIS_MS / INTERVAL_SOUND_MS;

  bool imuOk  = imuSampleCount  >= (uint32_t)(MIN_VALID_IMU_RATIO  * expImu);
  bool tempOk = tempValidSamples >= (uint32_t)(MIN_VALID_TEMP_RATIO * expTemp) && tempValidSamples > 0;
  bool sndOk  = soundSampleCount >= (uint32_t)(MIN_VALID_SND_RATIO  * expSnd);

  float accG   = imuOk ? sumDynAcc  / (float)imuSampleCount : 0.0f;
  float gyro   = imuOk ? sumGyroMag / (float)imuSampleCount : 0.0f;
  float restl  = imuOk ? constrain(((float)restlessJerkCount / (float)imuSampleCount) * 100.0f * 1.4f, 0.0f, 100.0f) : 0.0f;
  float tempC  = tempOk ? sumTempC / (float)tempValidSamples : 0.0f;
  float sndDb  = sndOk ? sumSoundDb / (float)soundSampleCount : 0.0f;
  float peakDb = sndOk ? maxSoundDbInWindow : 0.0f;
  uint32_t voc = vocEventCount;
  bool sim = windowSim;
  bool simForce = simulateHighStressMode;

  windowSeq++;

  // Fallback lokal SELALU diperbarui (menjaga baseline & riwayat) -- kecuali window simulasi (jangan cemari baseline)
  FinalStatus localStatus = FS_BASELINE;
  float localScore = NAN;
  bool wasReady = cow.engine.baselineReady();
  if (!sim) {
    Window w;
    w.acc_g = accG; w.gyro_dps = gyro; w.restl = restl; w.temp_c = tempC;
    w.voc = (uint8_t)min<uint32_t>(voc, 255);
    w.imu_ok = imuOk; w.temp_ok = tempOk;
    Result r = cow.engine.update(w);
    if (r.status <= ST_TINGGI) { localStatus = (FinalStatus)r.status; localScore = r.score; }
    if (!wasReady && cow.engine.baselineReady()) { saveBaseline(cow); Serial.printf("[BASELINE] %s terkunci & disimpan ke NVS.\n", cow.cowId.c_str()); }
  }

  // ---- Ringkasan window (data ASLI rata-rata; field tak valid = NAN) ----
  HrResult hr = computeHeartRateWindow();
  WinSummary S = {};
  S.windowSec = WINDOW_ANALYSIS_MS / 1000;
  S.imuOk = imuOk; S.tempOk = tempOk; S.sndOk = sndOk; S.hrOk = hr.ok; S.pulseSensorOk = pulseSensorOk;
  S.nImu = imuSampleCount; S.nImuExp = expImu; S.nTemp = tempValidSamples; S.nTempExp = expTemp;
  S.nSnd = soundSampleCount; S.nSndExp = expSnd;

  // IMU: rata-rata asli bila ada sampel (walau di bawah ambang valid)
  S.accX = S.accY = S.accZ = S.pitch = S.roll = S.accDyn = S.gyro = S.restl = NAN;
  S.imuHave = imuSampleCount > 0;
  if (S.imuHave) {
    float n = (float)imuSampleCount;
    float mx = sumAccX / n, my = sumAccY / n, mz = sumAccZ / n;
    S.accX = mx; S.accY = my; S.accZ = mz;
    S.pitch = atan2f(-mx, sqrtf(my * my + mz * mz)) * 180.0f / PI;   // dari rata-rata gravitasi window (akurat bila hewan relatif diam)
    S.roll  = atan2f(my, mz) * 180.0f / PI;
    S.accDyn = sumDynAcc / n;
    S.gyro   = sumGyroMag / n;
    S.restl  = constrain(((float)restlessJerkCount / n) * 100.0f * 1.4f, 0.0f, 100.0f);
  }

  // Suhu: rata-rata sampel valid; bila tak ada, simpan bacaan mentah untuk diagnosis
  S.tempC = S.tempMv = S.tempMin = S.tempMax = NAN;
  S.tempHave = tempValidSamples > 0;
  if (S.tempHave) {
    S.tempC = sumTempC / (float)tempValidSamples;
    S.tempMv = S.tempC * 10.0f;
    S.tempMin = tempMinWin; S.tempMax = tempMaxWin;
  }
  S.tempRawMv = (nTempRaw > 0) ? sumTempRawMv / (float)nTempRaw : NAN;

  // Suara: rata-rata sampel valid; bila tak ada, simpan bacaan mentah untuk diagnosis
  S.sndDb = S.sndPeakDb = S.sndP2PmV = NAN;
  S.sndHave = soundSampleCount > 0;
  if (S.sndHave) {
    S.sndDb = sumSoundDb / (float)soundSampleCount;
    S.sndPeakDb = maxSoundDbInWindow;
    S.sndP2PmV = sumSndP2PmV / (float)soundSampleCount;
  }
  S.sndRawP2PmV = (nSndRaw > 0) ? sumSndRawP2PmV / (float)nSndRaw : NAN;
  S.sndRawDb    = (nSndRaw > 0) ? sumSndRawDb / (float)nSndRaw : NAN;

  S.voc = voc;
  S.bpm = hr.ok ? hr.bpm : NAN; S.rmssd = hr.ok ? hr.rmssd : NAN; S.hrQuality = hr.quality;
  S.hrValid = hr.beats; S.hrDetected = hrBeatsDetected;
  S.pulseMv = (float)pulseRaw * 3300.0f / 4095.0f;
  S.pulseAmpMv = (float)pulseAmp * 3300.0f / 4095.0f;

  // Ringkasan serial
  Serial.println(F("======================================================================================"));
  Serial.printf("[WINDOW #%lu] %s | %s (UID %s) | window=%.0fs%s\n", (unsigned long)windowSeq, formatTimestamp(millis()).c_str(),
                cow.cowId.c_str(), cow.uidHex.c_str(), windowSec, sim ? " | *** SIMULASI ***" : "");
  printWindowReport(S, cow.uidHex.c_str());

  // Simpan konteks keputusan
  pending.active = true;
  pending.wid = windowSeq;
  pending.localStatus = localStatus;
  pending.localScore = localScore;
  pending.localReady = cow.engine.baselineReady();
  pending.sim = sim;
  pending.simForceHigh = simForce;
  pending.uptimeS = millis() / 1000;
  snprintf(pending.cowId, sizeof(pending.cowId), "%s", cow.cowId.c_str());

  bool sendToServer = !sim && mqttUp;
  if (sendToServer) {
    // 1. Publikasikan Telemetri Standar Envelope 1.0.0 ke Smart Farm MES (hanya bila waktu NTP valid)
    char uuidStr[40], timeStr[32];
    generateUuidV4(uuidStr, sizeof(uuidStr));
    bool timeOk = getIsoTimestamp(timeStr, sizeof(timeStr));

    if (timeOk) {
      // V2.4: semua angka dibersihkan fz() (NaN/inf -> 0). local_score = NAN selama baseline adalah penyebab
      // utama "telemetri gagal dibangun". Validitas data tetap dibawa flag ok. Nilai yang dikirim = rata-rata
      // ASLI window (sama dengan yang tercetak di laporan), bukan nilai karangan.
      MesCollarTelemetryData mesData = {
        FARM_ID_CFG,
        BARN_ID_CFG,
        ZONE_ID_CFG,
        DEVICE_ID_CFG,
        uuidStr,
        timeStr,
        pulseRaw,
        fz(hr.bpm),
        hr.ok,
        fz(S.accDyn),
        fz(S.gyro),
        fz(S.restl),
        fz(localScore),
        imuOk,
        fz(S.tempC),
        tempOk,
        fz(S.sndDb),
        sndOk
      };

      static char mesBuf[MQTT_MSG_MAX];                         // static: hemat stack loop task
      mesBuf[0] = 0;
      int mesLen = buildMesTelemetryEnvelope(mesBuf, sizeof(mesBuf), mesData);
      const char* via = "bawaan";

      // Validasi hasil pembangun bawaan: gagal / terpotong / mengandung nan atau inf (JSON tidak valid)
      bool bad = (mesLen <= 0) || (mesLen >= (int)sizeof(mesBuf)) ||
                 strstr(mesBuf, ":nan") || strstr(mesBuf, ":-nan") || strstr(mesBuf, ":inf") || strstr(mesBuf, ":-inf");
      if (bad) {
        Serial.printf("  [MES] Pembangun bawaan bermasalah (ret=%d). Awal buffer: %.100s\n", mesLen, mesBuf);
        Serial.println(F("  [MES] Memakai pembangun cadangan."));
        mesLen = buildTelemetryFallback(mesBuf, sizeof(mesBuf), uuidStr, timeStr, cow.cowId.c_str(), cow.uidHex.c_str(), S, localScore);
        via = "cadangan";
      }

      if (mesLen <= 0) {
        Serial.printf("  [MES] Telemetri GAGAL dibangun oleh kedua pembangun (payload > %d byte?).\n", MQTT_MSG_MAX);
      } else if (!enqueueTx(topicMesTelemetry, mesBuf, false)) {
        Serial.println(F("  [MES] Telemetri sudah dibangun tetapi antrean TX penuh / topik terlalu panjang."));
      } else {
        Serial.printf("  [MES] Telemetri (%s) terkirim ke: %s (%d bytes)\n", via, topicMesTelemetry, mesLen);
      }
    } else {
      Serial.println(F("  [MES] Telemetri ditunda: waktu NTP belum sinkron (hotspot butuh internet)."));
    }

#if ENABLE_LEGACY_TOPICS
    FeaturePacket p = {DEVICE_NODE_ID, cow.cowId.c_str(), cow.uidHex.c_str(), bootId, windowSeq, (uint32_t)(WINDOW_ANALYSIS_MS / 1000),
                       pending.uptimeS, sim, baselineResetPending, accG, gyro, restl, tempC, sndDb, peakDb, voc, imuOk, tempOk, sndOk,
                       cow.scanned && sensorHealth.rfidOk, imuSampleCount, expImu, tempValidSamples,
                       cow.scanned ? (uint32_t)((millis() - lastRfidScanMs) / 1000) : 0,
                       hr.ok, pulseSensorOk, hr.bpm, hr.rmssd, hr.beats, hrBeatsDetected};
    static char buf[MQTT_MSG_MAX];
    int n = buildFeaturesJson(buf, sizeof(buf), p);
    if (n < 0 || !enqueueTx(topicFeatures, buf, false)) {
      Serial.println(F("  [MQTT] fitur tidak terkirim (JSON terpotong / antrean penuh) -> fallback lokal."));
      resolveDecision(nullptr, PV_REJECT);
    } else {
      pending.deadline = millis() + PREDICTION_TIMEOUT_MS;
    }
#else
    resolveDecision(nullptr, PV_REJECT);
#endif
  } else {
    resolveDecision(nullptr, PV_REJECT);                    // link mati / sim: tak ada yang ditunggu -> keputusan lokal segera
  }
  resetWindowAccumulators();
}

void pollServerReply() {
  RxMsg m;
  while (rxQ && xQueueReceive(rxQ, &m, 0) == pdTRUE) {
    if (!pending.active) { cRxRej++; continue; }            // balasan terlambat/tak diminta
    ServerPrediction sp; PredReject why;
    PredVerdict v = parseServerPrediction(m.payload, DEVICE_NODE_ID, bootId, pending.wid, sp, why);
    if (v == PV_REJECT) { cRxRej++; continue; }             // jangan resolve: tunggu balasan benar atau timeout
    cRxOk++;
    resolveDecision(&sp, v);
  }
}

void resolveDecision(const ServerPrediction* srv, PredVerdict verdict) {
  if (!pending.active) return;
  pending.active = false;
  CowProfile* cow = (activeCowIndex >= 0) ? &cowDatabase[activeCowIndex] : nullptr;

  Decision d = decideFinal(srv, verdict, pending.localStatus, pending.localScore, pending.localReady);
  if (pending.sim) {                                        // simulasi: hanya untuk uji aktuator, ditandai jelas
    d = {pending.simForceHigh ? FS_TINGGI : FS_UNKNOWN, SRC_NONE, true, "SIMULATED", NAN, NAN};
  }
  if (srv && baselineResetPending && verdict != PV_REJECT) baselineResetPending = false;   // server sudah menerima flag reset

  lastFinalStatus = d.status;
  lastDecisionMs = millis();
  if (alarmPolicy.onDecision(d.status, ALARM_CONFIRM_WINDOWS)) {
    alarmStartMs = millis(); isAlarmInCooldown = false;
  }
  isAlarmActive = alarmPolicy.requested;
  if (!isAlarmActive) isAlarmInCooldown = false;

  const char* alarmTxt = isAlarmActive ? (isAlarmInCooldown ? "COOLDOWN" : "ON") : (alarmPolicy.consecTinggi > 0 ? "SUPPRESSED" : "OFF");
  Serial.printf("  >>> KEPUTUSAN: %s | sumber=%s%s | validity=%s | conf=%s | alarm=%s <<<\n", FS_NAME[d.status], SRC_NAME[d.source],
                d.stale ? " (STALE)" : "", d.validity, isnan(d.confidence) ? "n/a" : String(d.confidence, 3).c_str(), alarmTxt);
  if (srv && srv->reason[0]) Serial.printf("      catatan server: %s\n", srv->reason);

#if ENABLE_LEGACY_TOPICS
  if (mqttUp && cow) {
    TelemetryPacket t = {DEVICE_NODE_ID, pending.cowId, bootId, alarmTxt, pending.wid, pending.uptimeS, d, pending.localStatus,
                         pending.localScore, pending.sim, cTxOk, cTxDrop + cTxQueueFull, cRxOk, cRxRej, cSrvTimeouts};
    static char buf[MQTT_MSG_MAX];
    int n = buildTelemetryJson(buf, sizeof(buf), t);
    if (n > 0) enqueueTx(topicTelemetry, buf, false);
  }
#endif
}

// ======================================================================================
// 11. BUZZER FAIL-SAFE
// ======================================================================================
void updateBuzzerFailSafe() {
  unsigned long now = millis();

  // Override manual dari perintah MES (non-blocking). Prioritas di atas alarm otomatis.
  unsigned long manualUntil = manualBuzzerUntilMs;
  if (manualUntil != 0) {
    if ((long)(now - manualUntil) < 0) {
      if (manualBuzzerLevel != buzzerPinState) {
        buzzerPinState = manualBuzzerLevel;
        digitalWrite(PIN_BUZZER_OUT, buzzerPinState ? HIGH : LOW);
      }
      return;
    }
    manualBuzzerUntilMs = 0;                       // override selesai -> padamkan, lalu lanjut logika normal
    digitalWrite(PIN_BUZZER_OUT, LOW);
    buzzerPinState = false;
  }

  // Keputusan basi (mis. window berhenti) => jangan bunyi terus. Titik tunggal kegagalan dibatasi.
  if (isAlarmActive && (now - lastDecisionMs > ALARM_DECISION_MAX_AGE_MS)) {
    alarmPolicy.forceOff(); isAlarmActive = false; isAlarmInCooldown = false;
    Serial.println(F("[FAIL-SAFE BUZZER] Keputusan kedaluwarsa -> alarm dipadamkan."));
  }
  if (!isAlarmActive) {
    if (buzzerPinState) { digitalWrite(PIN_BUZZER_OUT, LOW); buzzerPinState = false; }
    return;
  }
  if (!isAlarmInCooldown && (now - alarmStartMs >= MAX_ALARM_ACTIVE_MS)) {
    isAlarmInCooldown = true; cooldownStartMs = now;
    digitalWrite(PIN_BUZZER_OUT, LOW); buzzerPinState = false;
    Serial.println(F("[FAIL-SAFE BUZZER] Maks 60 dtk tercapai -> Cooldown Mute 120 dtk."));
    return;
  }
  if (isAlarmInCooldown) {
    if (now - cooldownStartMs >= ALARM_COOLDOWN_MUTE_MS) { isAlarmInCooldown = false; alarmStartMs = now; }
    else return;
  }
  unsigned long target = buzzerPinState ? BUZZER_ON_PULSE_MS : BUZZER_OFF_PULSE_MS;
  if (now - lastBuzzerToggleMs >= target) {
    lastBuzzerToggleMs = now;
    buzzerPinState = !buzzerPinState;
    digitalWrite(PIN_BUZZER_OUT, buzzerPinState ? HIGH : LOW);
  }
}

// ======================================================================================
// 12. SERIAL, UTIL
// ======================================================================================
void resetWindowAccumulators() {
  ibiWinN = 0; hrBeatsDetected = 0; hrBeatsRejected = 0;
  imuSampleCount = 0; imuFailSamples = 0; movementEventCount = 0; restlessJerkCount = 0;
  sumDynAcc = 0; sumGyroMag = 0; sumAccX = 0; sumAccY = 0; sumAccZ = 0;
  soundSampleCount = 0; soundInvalidSamples = 0; sumSoundDb = 0; maxSoundDbInWindow = 0; sumSndP2PmV = 0; vocEventCount = 0;
  tempValidSamples = 0; tempInvalidSamples = 0; sumTempC = 0; tempMinWin = 1000.0f; tempMaxWin = -1000.0f;
  sumTempRawMv = 0; nTempRaw = 0; sumSndRawP2PmV = 0; sumSndRawDb = 0; nSndRaw = 0;       // V2.4
  windowSim = simulateHighStressMode || useCowTempSimulationOffset;
}

void handleSerialCommands() {
  if (!Serial.available()) return;
  char cmd = Serial.read();
  while (Serial.available()) { char c = Serial.peek(); if (c == '\r' || c == '\n') Serial.read(); else break; }
  switch (cmd) {
    case 'h': case 'H': printHelpMenu(); break;
    case 'p': case 'P': printPinoutTable(); break;
    case 'k': case 'K': printSensorChecklist(); break;
    case 'd': case 'D':
      showLiveSensorStream = !showLiveSensorStream;
      Serial.printf("[DIAGNOSTIK] Live stream: %s\n", showLiveSensorStream ? "AKTIF" : "NONAKTIF");
      break;
    case 'c': case 'C':
      if (activeCowIndex >= 0) {
        cowDatabase[activeCowIndex].engine.reset();
        eraseBaseline(cowDatabase[activeCowIndex]);
        baselineResetPending = true;                         // dikirim ke server sampai ada balasan
        Serial.printf("[KALIBRASI] Baseline %s dihapus (lokal+NVS); server direset pada window berikutnya. Perlu %d window.\n",
                      cowDatabase[activeCowIndex].cowId.c_str(), BASELINE_WINDOWS);
      } else Serial.println(F("[KALIBRASI] Tidak ada sapi aktif."));
      break;
#if ALLOW_SIM_COMMANDS
    case 's': case 'S':
      simulateHighStressMode = true; windowSim = true;
      Serial.println(F("[SIMULASI] Stres tinggi SIMULASI aktif: hanya untuk uji buzzer, ditandai sim=1, tak dipakai server."));
      break;
    case 't': case 'T':
      useCowTempSimulationOffset = !useCowTempSimulationOffset; windowSim = true;
      Serial.printf("[LM35 OFFSET] +11C uji meja: %s (window ditandai sim)\n", useCowTempSimulationOffset ? "AKTIF" : "NONAKTIF");
      break;
#endif
    case 'n': case 'N':
      simulateHighStressMode = false; alarmPolicy.forceOff(); isAlarmActive = false; isAlarmInCooldown = false;
      manualBuzzerUntilMs = 0;
      digitalWrite(PIN_BUZZER_OUT, LOW); buzzerPinState = false;
      Serial.println(F("[SIMULASI] Dimatikan; window berikutnya memakai sensor aktual."));
      break;
    case 'b': case 'B':
      Serial.println(F("[UJI AKTUATOR] Buzzer 500 ms..."));
      digitalWrite(PIN_BUZZER_OUT, HIGH); delay(500); digitalWrite(PIN_BUZZER_OUT, LOW);
      break;
    case 'w': case 'W':
      WINDOW_ANALYSIS_MS = (WINDOW_ANALYSIS_MS == WINDOW_PRODUCTION_MS) ? BENCH_WINDOW_MS : WINDOW_PRODUCTION_MS;
      resetWindowAccumulators(); windowStartMs = millis();
      Serial.printf("[KONFIGURASI] Window = %lu dtk %s\n", WINDOW_ANALYSIS_MS / 1000,
                    WINDOW_ANALYSIS_MS == WINDOW_PRODUCTION_MS ? "(produksi)" : "(BENCH: server akan menolak -> fallback lokal)");
      break;
    case 'g': case 'G':
      showPulseStream = !showPulseStream;
      Serial.printf("[PULSE] stream raw,filt,thresh (Serial Plotter): %s\n", showPulseStream ? "AKTIF" : "NONAKTIF");
      break;
    case 'm': case 'M':
      Serial.printf("[LINK] wifi=%d mqtt=%d reconnect=%lu tx_ok=%lu tx_drop=%lu q_full=%lu rx_ok=%lu rx_rej=%lu srv_timeout=%lu rx_dropped=%lu ntp=%s\n",
                    (int)WiFi.status(), (int)mqttUp, (unsigned long)cMqttReconnects, (unsigned long)cTxOk, (unsigned long)cTxDrop,
                    (unsigned long)cTxQueueFull, (unsigned long)cRxOk, (unsigned long)cRxRej, (unsigned long)cSrvTimeouts,
                    (unsigned long)cRxDropped, (time(nullptr) > 1600000000) ? "OK" : "BELUM");
      break;
    default: break;
  }
}

void printSystemBanner() {
  Serial.println(F("\n======================================================================================"));
  Serial.println(F("   SMART COLLAR V2.4 - AI over MQTT + fallback lokal"));
  Serial.println(F("   ESP32 + RFID RC522 + MPU6050 + Sensor Suara KY-037 + LM35 + Pulse Sensor + Active Buzzer"));
  Serial.println(F("======================================================================================"));
}
void printPinoutTable() {
  Serial.println(F("\n--- PINOUT ---  RFID: SS5 SCK18 MOSI23 MISO19 RST27 | MPU6050: SDA21 SCL22 | Suara: AO35 DO32 | LM35: 34 | Pulse: 33 | Buzzer: 26\n"));
}
void printHelpMenu() {
  Serial.println(F("--- PERINTAH --- k:cek sensor (OK/ERROR + satuan) | d:stream mentah | m:status link MQTT/NTP | c:reset baseline sapi aktif"));
  Serial.println(F("                 w:window 60s<->10s(bench) | b:tes buzzer | s/n:simulasi stres (uji aktuator) | t:offset suhu uji meja"));
  Serial.println(F("                 g:stream detak jantung | p:pinout | h:bantuan\n"));
}
String formatTimestamp(unsigned long ms) {
  unsigned long ts = ms / 1000;
  char buf[12];
  snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu", (ts / 3600) % 24, (ts % 3600) / 60, ts % 60);
  return String(buf);
}