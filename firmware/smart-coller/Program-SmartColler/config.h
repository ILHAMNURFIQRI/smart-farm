// ======================================================================================
// config.h - Konfigurasi Smart Collar DEV_001 (Smart Farm MES & EMQX Broker)
// ======================================================================================
#pragma once

// ---- Wi-Fi & MQTT Broker -------------------------------------------------------------
// Sesuaikan SSID dan Password Wi-Fi kandang / hotspot Anda
#define WIFI_SSID_CFG        "Hospot Mulu Anjing"
#define WIFI_PASS_CFG        "bismillah072"

// EMQX Broker Configuration
// Gunakan broker publik EMQX ("broker.emqx.io") atau IP lokal broker EMQX di laptop ("192.168.x.x")
#define MQTT_HOST_CFG        "broker.emqx.io"
#define MQTT_PORT_CFG        1883
#define MQTT_USER_CFG        ""
#define MQTT_PASS_CFG        ""

// ---- Smart Farm MES Envelope 1.0.0 Topology (Kelompok 1 - Smart Collar) --------------
#define TOPIC_PREFIX_CFG     "sf-kandang-sapih"
#define FARM_ID_CFG          "FARM_001"
#define BARN_ID_CFG          "BARN_001"
#define ZONE_ID_CFG          "ZONE_001"
#define DEVICE_ID_CFG        "DEV_001"
#define FIRMWARE_VER_CFG     "2.0.0-collar"

// ---- Dual-Mode: Kompatibilitas Legacy Topic Kelompok 1 -------------------------------
#define ENABLE_LEGACY_TOPICS 1
#define LEGACY_PREFIX_CFG    "smartfarming/smartcollar/v1"

// ---- Fitur & Window Analisis ---------------------------------------------------------
#ifndef WINDOW_PRODUCTION_MS
#define WINDOW_PRODUCTION_MS 60000UL   // 60 detik (standar produksi dataset)
#endif
#define BENCH_WINDOW_MS      10000UL   // 10 detik (uji cepat / demo meja)

#ifndef BASELINE_WINDOWS
#define BASELINE_WINDOWS     1440      // 1440 window = 24 jam @ 60s (turunkan misal ke 5 untuk uji meja)
#endif

// ---- Identitas Sapi & Tag RFID -------------------------------------------------------
// Default UID sapi aktif saat ESP32 menyala
#define DEFAULT_COW_UID_CFG  "0D:22:70:05"

struct CowRegistryEntry { const char* uid; const char* cowId; };
static const CowRegistryEntry COW_REGISTRY[] = {
  {"0D:22:70:05", "COW-0D227005"},
  {"CB:2A:DA:05", "COW-CB2ADA05"},
  {"07:4F:D5:05", "COW-074FD505"},
  {nullptr, nullptr}
};

// ---- Fail-Safe & Watchdog ------------------------------------------------------------
#define PREDICTION_TIMEOUT_MS      15000UL   // Timeout tunggu respons backend AI (15 detik)
#define ALARM_CONFIRM_WINDOWS      2         // Alarm berbunyi jika status TINGGI bertahan N window berturut-turut
#define ALARM_DECISION_MAX_AGE_MS  150000UL  // Keputusan kedaluwarsa jika lewat batas waktu ini
#define WDT_TIMEOUT_S              20        // Hardware Task Watchdog Timer (20 detik)

// ---- Mode Uji & FreeRTOS -------------------------------------------------------------
#ifndef ENABLE_WIFI_TELEMETRY
#define ENABLE_WIFI_TELEMETRY      1
#endif
#ifndef MQTT_USE_TASK
#define MQTT_USE_TASK              1         // 1 = Task MQTT non-blocking di Core 0 ESP32
#endif
#define ALLOW_SIM_COMMANDS         1         // Perintah serial 's' (stres simulasi) & 't' (offset suhu)
