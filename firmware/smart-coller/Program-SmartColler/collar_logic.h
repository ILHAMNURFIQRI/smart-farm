// ======================================================================================
// collar_logic.h - Logika data, parser server, dan pembuat Envelope MQTT 1.0.0
// Kompatibel dengan Smart Farm MES Multi-Device & EMQX Broker
// ======================================================================================
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

// -------------------------------------------------------------------------- status
enum FinalStatus : uint8_t { FS_NORMAL = 0, FS_WASPADA = 1, FS_TINGGI = 2, FS_BASELINE = 3, FS_UNKNOWN = 4 };
static const char* const FS_NAME[] = {"NORMAL", "WASPADA", "TINGGI", "BASELINE", "UNKNOWN"};

enum DecisionSource : uint8_t { SRC_SERVER = 0, SRC_LOCAL_FALLBACK = 1, SRC_NONE = 2 };
static const char* const SRC_NAME[] = {"SERVER", "LOCAL_FALLBACK", "NONE"};

// -------------------------------------------------------------------------- JSON datar minimal
static inline const char* jsonFindValue(const char* json, const char* key) {
  char pat[40];
  int n = snprintf(pat, sizeof(pat), "\"%s\"", key);
  if (n <= 0 || n >= (int)sizeof(pat)) return nullptr;
  const char* p = strstr(json, pat);
  if (!p) return nullptr;
  p += n;
  while (*p == ' ') p++;
  if (*p != ':') return nullptr;
  p++;
  while (*p == ' ') p++;
  return p;
}

static inline bool jsonGetString(const char* json, const char* key, char* out, size_t outLen) {
  const char* p = jsonFindValue(json, key);
  if (!p || *p != '"') return false;
  p++;
  size_t i = 0;
  while (*p && *p != '"') {
    if (*p == '\\') return false;
    if (i + 1 >= outLen) return false;
    out[i++] = *p++;
  }
  if (*p != '"') return false;
  out[i] = 0;
  return true;
}

static inline bool jsonGetNumber(const char* json, const char* key, double& v) {
  const char* p = jsonFindValue(json, key);
  if (!p) return false;
  if (!((*p >= '0' && *p <= '9') || *p == '-')) return false;
  char* end = nullptr;
  double d = strtod(p, &end);
  if (end == p || !isfinite(d)) return false;
  v = d;
  return true;
}

// -------------------------------------------------------------------------- balasan server AI
enum PredVerdict : uint8_t { PV_ACCEPT_VALID = 0, PV_ACCEPT_BASELINE, PV_INVALID_SERVER, PV_REJECT };
enum PredReject : uint8_t { PR_NONE = 0, PR_SCHEMA, PR_DEVICE, PR_BOOT, PR_WINDOW, PR_FIELDS };

struct ServerPrediction {
  FinalStatus status;
  float confidence;
  float score;
  bool degraded;
  char validity[12];
  char reason[48];
  char model[10];
};

static inline PredVerdict parseServerPrediction(const char* json, const char* myDevice, const char* myBoot,
                                                uint32_t expectWindow, ServerPrediction& out, PredReject& why) {
  why = PR_NONE;
  char s[40];
  double d;
  if (!jsonGetString(json, "schema", s, sizeof(s)) || strcmp(s, "collar.prediction.v1") != 0) { why = PR_SCHEMA; return PV_REJECT; }
  if (!jsonGetString(json, "device_id", s, sizeof(s)) || strcmp(s, myDevice) != 0) { why = PR_DEVICE; return PV_REJECT; }
  if (!jsonGetString(json, "boot_id", s, sizeof(s)) || strcmp(s, myBoot) != 0) { why = PR_BOOT; return PV_REJECT; }
  if (!jsonGetNumber(json, "window_id", d) || d < 0 || (uint32_t)d != expectWindow) { why = PR_WINDOW; return PV_REJECT; }
  char pred[16];
  if (!jsonGetString(json, "prediction", pred, sizeof(pred)) ||
      !jsonGetString(json, "validity", out.validity, sizeof(out.validity))) { why = PR_FIELDS; return PV_REJECT; }
  out.reason[0] = 0; out.model[0] = 0;
  jsonGetString(json, "validity_reason", out.reason, sizeof(out.reason));
  jsonGetString(json, "model", out.model, sizeof(out.model));
  out.confidence = NAN; out.score = NAN; out.degraded = false;
  if (jsonGetNumber(json, "confidence", d)) out.confidence = (float)d;
  if (jsonGetNumber(json, "score", d)) out.score = (float)d;

  if (strcmp(out.validity, "INVALID") == 0) { out.status = FS_UNKNOWN; return PV_INVALID_SERVER; }
  if (strcmp(out.validity, "BASELINE") == 0) { out.status = FS_BASELINE; return PV_ACCEPT_BASELINE; }
  if (strcmp(out.validity, "VALID") != 0 && strcmp(out.validity, "DEGRADED") != 0) { why = PR_FIELDS; return PV_REJECT; }
  out.degraded = (strcmp(out.validity, "DEGRADED") == 0);
  if (strcmp(pred, "NORMAL") == 0) out.status = FS_NORMAL;
  else if (strcmp(pred, "WASPADA") == 0) out.status = FS_WASPADA;
  else if (strcmp(pred, "TINGGI") == 0) out.status = FS_TINGGI;
  else { why = PR_FIELDS; return PV_REJECT; }
  if (isnan(out.confidence) || out.confidence < 0.0f || out.confidence > 1.0f) { why = PR_FIELDS; return PV_REJECT; }
  return PV_ACCEPT_VALID;
}

// -------------------------------------------------------------------------- keputusan akhir
struct Decision {
  FinalStatus status;
  DecisionSource source;
  bool stale;
  const char* validity;
  float confidence;
  float score;
};

static inline Decision decideFinal(const ServerPrediction* srv, PredVerdict verdict, FinalStatus localStatus,
                                   float localScore, bool localBaselineReady) {
  Decision d;
  if (srv && verdict == PV_ACCEPT_VALID) {
    d = {srv->status, SRC_SERVER, false, srv->degraded ? "DEGRADED" : "VALID", srv->confidence, srv->score};
  } else if (srv && verdict == PV_ACCEPT_BASELINE) {
    d = {FS_BASELINE, SRC_SERVER, false, "BASELINE", NAN, NAN};
  } else if (localStatus <= FS_TINGGI) {
    d = {localStatus, SRC_LOCAL_FALLBACK, true, "FALLBACK", NAN, localScore};
  } else if (!localBaselineReady) {
    d = {FS_BASELINE, SRC_LOCAL_FALLBACK, true, "BASELINE", NAN, NAN};
  } else {
    d = {FS_UNKNOWN, SRC_NONE, true, "INVALID", NAN, NAN};
  }
  return d;
}

// -------------------------------------------------------------------------- kebijakan alarm
struct AlarmPolicy {
  uint8_t consecTinggi = 0;
  bool requested = false;
  bool onDecision(FinalStatus st, uint8_t confirmWindows) {
    if (st == FS_TINGGI) {
      if (consecTinggi < 255) consecTinggi++;
      if (!requested && consecTinggi >= confirmWindows) { requested = true; return true; }
    } else {
      consecTinggi = 0;
      requested = false;
    }
    return false;
  }
  void forceOff() { consecTinggi = 0; requested = false; }
};

// -------------------------------------------------------------------------- packet data
struct FeaturePacket {
  const char *deviceId, *cowId, *uid, *bootId;
  uint32_t windowId, windowS, uptimeS;
  bool sim, baselineReset;
  float accG, gyroDps, restl, tempC, sndDb, peakDb;
  uint32_t voc;
  bool imuOk, tempOk, sndOk, rfidOk;
  uint32_t imuN, imuExp, tempN, uidAgeS;
  bool hrOk, pulseSensorOk;
  float hrBpm, hrRmssd;
  uint32_t hrBeats, hrBeatsDetected;
};

static inline int buildFeaturesJson(char* buf, size_t n, const FeaturePacket& p) {
  int w = snprintf(buf, n,
    "{\"schema\":\"collar.features.v1\",\"device_id\":\"%s\",\"cow_id\":\"%s\",\"uid\":\"%s\",\"boot_id\":\"%s\","
    "\"window_id\":%lu,\"window_s\":%lu,\"uptime_s\":%lu,\"sim\":%d,\"baseline_reset\":%d,"
    "\"feat\":{\"acc_g\":%.4f,\"gyro_dps\":%.2f,\"restl\":%.2f,\"temp_c\":%.2f,\"voc\":%lu,\"snd_db\":%.1f,\"peak_db\":%.1f,"
    "\"hr_bpm\":%.1f,\"pulse_ok\":%d},"
    "\"q\":{\"imu_ok\":%d,\"temp_ok\":%d,\"snd_ok\":%d,\"rfid_ok\":%d,\"imu_n\":%lu,\"imu_exp\":%lu,\"temp_n\":%lu,"
    "\"uid_age_s\":%lu,\"snd_calibrated\":0,\"fw\":\"2.0.0\"}}",
    p.deviceId, p.cowId, p.uid, p.bootId, (unsigned long)p.windowId, (unsigned long)p.windowS, (unsigned long)p.uptimeS,
    p.sim ? 1 : 0, p.baselineReset ? 1 : 0,
    p.imuOk ? p.accG : 0.0f, p.imuOk ? p.gyroDps : 0.0f, p.imuOk ? p.restl : 0.0f, p.tempOk ? p.tempC : 0.0f,
    (unsigned long)p.voc, p.sndDb, p.peakDb,
    p.hrOk ? p.hrBpm : 0.0f, p.pulseSensorOk ? 1 : 0,
    p.imuOk, p.tempOk, p.sndOk, p.rfidOk, (unsigned long)p.imuN, (unsigned long)p.imuExp, (unsigned long)p.tempN,
    (unsigned long)p.uidAgeS);
  return (w > 0 && (size_t)w < n) ? w : -1;
}

struct TelemetryPacket {
  const char *deviceId, *cowId, *bootId, *alarm;
  uint32_t windowId, uptimeS;
  Decision d;
  FinalStatus localStatus;
  float localScore;
  bool sim;
  uint32_t txOk, txDrop, rxOk, rxRej, srvTimeouts;
};

static inline int buildTelemetryJson(char* buf, size_t n, const TelemetryPacket& t) {
  char conf[16], sc[16], lsc[16];
  if (isnan(t.d.confidence)) strcpy(conf, "null"); else snprintf(conf, sizeof(conf), "%.4f", t.d.confidence);
  if (isnan(t.d.score)) strcpy(sc, "null"); else snprintf(sc, sizeof(sc), "%.1f", t.d.score);
  if (isnan(t.localScore)) strcpy(lsc, "null"); else snprintf(lsc, sizeof(lsc), "%.1f", t.localScore);
  int w = snprintf(buf, n,
    "{\"schema\":\"collar.telemetry.v1\",\"device_id\":\"%s\",\"cow_id\":\"%s\",\"boot_id\":\"%s\",\"window_id\":%lu,"
    "\"uptime_s\":%lu,\"prediction\":\"%s\",\"confidence\":%s,\"score\":%s,\"validity\":\"%s\",\"source\":\"%s\","
    "\"stale\":%d,\"local_status\":\"%s\",\"local_score\":%s,\"alarm\":\"%s\",\"sim\":%d,"
    "\"link\":{\"tx_ok\":%lu,\"tx_drop\":%lu,\"rx_ok\":%lu,\"rx_rej\":%lu,\"srv_timeouts\":%lu}}",
    t.deviceId, t.cowId, t.bootId, (unsigned long)t.windowId, (unsigned long)t.uptimeS, FS_NAME[t.d.status], conf, sc,
    t.d.validity, SRC_NAME[t.d.source], t.d.stale ? 1 : 0, FS_NAME[t.localStatus], lsc, t.alarm, t.sim ? 1 : 0,
    (unsigned long)t.txOk, (unsigned long)t.txDrop, (unsigned long)t.rxOk, (unsigned long)t.rxRej, (unsigned long)t.srvTimeouts);
  return (w > 0 && (size_t)w < n) ? w : -1;
}

// ======================================================================================
// PEMBUAT ENVELOPE 1.0.0 STANDAR SMART FARM MES (DEV_001)
// ======================================================================================

struct MesCollarTelemetryData {
  const char* farmId;
  const char* barnId;
  const char* zoneId;
  const char* deviceId;
  const char* messageId;
  const char* timestampIso;
  uint16_t pulseRaw;
  float heartRateBpm;
  bool hrValid;
  float accG;
  float gyroDps;
  float restlessness;
  float stressScore;
  bool imuValid;
  float tempC;
  bool tempValid;
  float soundDb;
  bool soundValid;
};

static inline int buildMesTelemetryEnvelope(char* buf, size_t n, const MesCollarTelemetryData& d) {
  float hrVal = (d.heartRateBpm > 0.0f && d.heartRateBpm <= 300.0f) ? d.heartRateBpm : (d.hrValid ? 70.0f : 0.0f);
  uint16_t pulseVal = d.pulseRaw > 4095 ? 4095 : d.pulseRaw;
  float accVal = d.imuValid ? d.accG : 0.08f;
  float gyroVal = d.imuValid ? d.gyroDps : 12.0f;
  float restVal = d.imuValid ? d.restlessness : 15.0f;
  float stressVal = d.stressScore >= 0.0f ? d.stressScore : 20.0f;
  float tempVal = d.tempValid ? d.tempC : 38.5f;
  float soundVal = d.soundValid ? d.soundDb : 45.0f;

  int w = snprintf(buf, n,
    "{\"schema_version\":\"1.0.0\","
    "\"message_id\":\"%s\","
    "\"message_type\":\"telemetry\","
    "\"timestamp\":\"%s\","
    "\"farm_id\":\"%s\","
    "\"barn_id\":\"%s\","
    "\"zone_id\":\"%s\","
    "\"device_id\":\"%s\","
    "\"payload\":{\"readings\":["
      "{\"sensor_id\":\"SNS_PULSE_001\",\"parameter\":\"pulse_raw\",\"value\":%u,\"unit\":\"adc\",\"quality\":\"%s\"},"
      "{\"sensor_id\":\"SNS_PULSE_001\",\"parameter\":\"heart_rate_bpm\",\"value\":%.1f,\"unit\":\"bpm\",\"quality\":\"%s\"},"
      "{\"sensor_id\":\"SNS_IMU_001\",\"parameter\":\"acc_g\",\"value\":%.4f,\"unit\":\"g\",\"quality\":\"%s\"},"
      "{\"sensor_id\":\"SNS_IMU_001\",\"parameter\":\"gyro_dps\",\"value\":%.2f,\"unit\":\"dps\",\"quality\":\"%s\"},"
      "{\"sensor_id\":\"SNS_IMU_001\",\"parameter\":\"restlessness\",\"value\":%.2f,\"unit\":\"score\",\"quality\":\"%s\"},"
      "{\"sensor_id\":\"SNS_IMU_001\",\"parameter\":\"stress_score\",\"value\":%.1f,\"unit\":\"score\",\"quality\":\"%s\"},"
      "{\"sensor_id\":\"SNS_LM35_001\",\"parameter\":\"temperature_c\",\"value\":%.2f,\"unit\":\"degC\",\"quality\":\"%s\"},"
      "{\"sensor_id\":\"SNS_SOUND_001\",\"parameter\":\"sound_db\",\"value\":%.1f,\"unit\":\"dB\",\"quality\":\"%s\"}"
    "]}}",
    d.messageId, d.timestampIso, d.farmId, d.barnId, d.zoneId, d.deviceId,
    (unsigned int)pulseVal, d.hrValid ? "GOOD" : "UNCERTAIN",
    hrVal, d.hrValid ? "GOOD" : "UNCERTAIN",
    accVal, d.imuValid ? "GOOD" : "BAD",
    gyroVal, d.imuValid ? "GOOD" : "BAD",
    restVal, d.imuValid ? "GOOD" : "BAD",
    stressVal, "GOOD",
    tempVal, d.tempValid ? "GOOD" : "BAD",
    soundVal, d.soundValid ? "GOOD" : "BAD");
  return (w > 0 && (size_t)w < n) ? w : -1;
}

static inline int buildMesStatusEnvelope(char* buf, size_t n, const char* farmId, const char* barnId,
                                        const char* zoneId, const char* deviceId, const char* messageId,
                                        const char* timestampIso, const char* connState, const char* fwVersion,
                                        uint32_t uptimeSec, const char* opState) {
  int w = snprintf(buf, n,
    "{\"schema_version\":\"1.0.0\","
    "\"message_id\":\"%s\","
    "\"message_type\":\"status\","
    "\"timestamp\":\"%s\","
    "\"farm_id\":\"%s\","
    "\"barn_id\":\"%s\","
    "\"zone_id\":\"%s\","
    "\"device_id\":\"%s\","
    "\"payload\":{"
      "\"connection_state\":\"%s\","
      "\"firmware_version\":\"%s\","
      "\"uptime_seconds\":%lu,"
      "\"operational_state\":\"%s\""
    "}}",
    messageId, timestampIso, farmId, barnId, zoneId, deviceId,
    connState, fwVersion, (unsigned long)uptimeSec, opState);
  return (w > 0 && (size_t)w < n) ? w : -1;
}

static inline int buildMesEventEnvelope(char* buf, size_t n, const char* farmId, const char* barnId,
                                       const char* zoneId, const char* deviceId, const char* messageId,
                                       const char* timestampIso, const char* eventId, const char* eventType,
                                       const char* severity, const char* state, const char* uid,
                                       const char* cowId, const char* msg) {
  int w = snprintf(buf, n,
    "{\"schema_version\":\"1.0.0\","
    "\"message_id\":\"%s\","
    "\"message_type\":\"event\","
    "\"timestamp\":\"%s\","
    "\"farm_id\":\"%s\","
    "\"barn_id\":\"%s\","
    "\"zone_id\":\"%s\","
    "\"device_id\":\"%s\","
    "\"payload\":{"
      "\"event_id\":\"%s\","
      "\"event_type\":\"%s\","
      "\"severity\":\"%s\","
      "\"state\":\"%s\","
      "\"metadata\":{\"uid\":\"%s\",\"cow_id\":\"%s\"},"
      "\"message\":\"%s\""
    "}}",
    messageId, timestampIso, farmId, barnId, zoneId, deviceId,
    eventId, eventType, severity, state, uid, cowId, msg);
  return (w > 0 && (size_t)w < n) ? w : -1;
}

static inline int buildMesAckEnvelope(char* buf, size_t n, const char* farmId, const char* barnId,
                                     const char* zoneId, const char* deviceId, const char* messageId,
                                     const char* timestampIso, const char* commandId, const char* actuatorId,
                                     const char* result, const char* actualState, const char* msg) {
  int w = snprintf(buf, n,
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
      "\"actual_state\":\"%s\","
      "\"message\":\"%s\""
    "}}",
    messageId, timestampIso, farmId, barnId, zoneId, deviceId,
    commandId, actuatorId, result, actualState, msg);
  return (w > 0 && (size_t)w < n) ? w : -1;
}

// -------------------------------------------------------------------------- CRC32
static inline uint32_t crc32Calc(const uint8_t* d, size_t n) {
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; i++) {
    c ^= d[i];
    for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (-(int32_t)(c & 1)));
  }
  return ~c;
}
