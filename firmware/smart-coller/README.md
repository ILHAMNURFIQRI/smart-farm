# Panduan Firmware ESP32 DEV_001: Smart Collar (Kelompok 1)

Direktori ini berisi firmware resmi ESP32 untuk subsistem **Smart Collar (`DEV_001`)** yang telah terintegrasi penuh ke dalam arsitektur **Smart Farm MES 4 Kelompok** menggunakan standar **MQTT Envelope 1.0.0** dan broker **EMQX**.

---

## 1. Arsitektur 4 Kelompok Smart Farm MES
| Kelompok | Subsistem | Device ID | Komponen Utama |
|---|---|---|---|
| **Kelompok 1** | **Smart Collar** | **`DEV_001`** | **RFID RC522, IMU MPU6050, LM35, Sound Sensor, Pulse Sensor, Buzzer** |
| Kelompok 2 | Moo-nitoring Kandang | `DEV_002` | DHT22, MQ-135, INMP441 Sound, Relay Kipas, Relay LED |
| Kelompok 3 | Smart Feeding & Water | `DEV_003` | Ultrasonik Silo, Water Level, Relay Pompa, Motor DC Konveyor |
| Kelompok 4 | Smart Gate & AI Surveillance | `DEV_004` | RFID Gerbang, Kamera AI Edge, Servo Gerbang, Sirine |

---

## 2. Pinout Perangkat Keras ESP32
Seluruh pinout tetap dipertahankan 100% sesuai skematik fisik:

| Komponen | Pin ESP32 | Tipe / Keterangan |
|---|---|---|
| **RFID RC522 SS (SDA)** | GPIO 5 | VSPI Chip Select |
| **RFID RC522 SCK** | GPIO 18 | VSPI Clock |
| **RFID RC522 MOSI** | GPIO 23 | VSPI Data Out |
| **RFID RC522 MISO** | GPIO 19 | VSPI Data In |
| **RFID RC522 RST** | GPIO 27 | Reset (Bebas konflik I2C) |
| **MPU6050 SDA** | GPIO 21 | I2C Data (0x68) |
| **MPU6050 SCL** | GPIO 22 | I2C Clock |
| **Sensor Suhu LM35** | GPIO 34 | ADC1_CH6 (Input only, bebas interferensi Wi-Fi) |
| **Sensor Suara AO** | GPIO 35 | ADC1_CH7 (Amplitudo Analog) |
| **Sensor Suara DO** | GPIO 32 | Digital Input (Deteksi Ambang Suara) |
| **Pulse Sensor (SEN-0098)** | GPIO 33 | ADC1_CH5 (Sinyal Detak Jantung Analog) |
| **Active Buzzer** | GPIO 26 | Digital Output (Alarm Stres / Aktuator via NPN) |

---

## 3. Konfigurasi Wi-Fi & Broker EMQX
Buka file `config.h` dan sesuaikan parameter berikut:
```cpp
// Wi-Fi
#define WIFI_SSID_CFG        "NAMA_WIFI_ANDA"
#define WIFI_PASS_CFG        "PASSWORD_WIFI_ANDA"

// Broker EMQX (Pilih Publik atau Lokal)
#define MQTT_HOST_CFG        "broker.emqx.io"    // atau IP Laptop misal: "192.168.1.50"
#define MQTT_PORT_CFG        1883
#define MQTT_USER_CFG        ""
#define MQTT_PASS_CFG        ""
```

---

## 4. Topik MQTT & Standar Envelope 1.0.0

### Topik Standar Smart Farm MES:
* **Telemetri (Publish):**
  `sf-kandang-sapih/farm/FARM_001/barn/BARN_001/zone/ZONE_001/device/DEV_001/telemetry`
* **Status & LWT Offline (Publish):**
  `sf-kandang-sapih/farm/FARM_001/barn/BARN_001/zone/ZONE_001/device/DEV_001/status`
* **Perintah Aktuator (Subscribe):**
  `sf-kandang-sapih/farm/FARM_001/barn/BARN_001/zone/ZONE_001/device/DEV_001/command`
* **Konfirmasi Perintah ACK (Publish):**
  `sf-kandang-sapih/farm/FARM_001/barn/BARN_001/zone/ZONE_001/device/DEV_001/command/ack`
* **Event Tap RFID (Publish):**
  `sf-kandang-sapih/farm/FARM_001/barn/BARN_001/zone/ZONE_001/device/DEV_001/event`

### Contoh Payload Telemetri Envelope 1.0.0:
```json
{
  "schema_version": "1.0.0",
  "message_id": "c7a8b5e1-2244-4f81-9b0d-7b2498e4f1a2",
  "message_type": "telemetry",
  "timestamp": "2026-11-28T08:30:00Z",
  "farm_id": "FARM_001",
  "barn_id": "BARN_001",
  "zone_id": "ZONE_001",
  "device_id": "DEV_001",
  "payload": {
    "readings": [
      {"sensor_id": "SNS_PULSE_001", "parameter": "pulse_raw", "value": 2048, "unit": "adc", "quality": "GOOD"},
      {"sensor_id": "SNS_PULSE_001", "parameter": "heart_rate_bpm", "value": 72.0, "unit": "bpm", "quality": "GOOD"},
      {"sensor_id": "SNS_IMU_001", "parameter": "acc_g", "value": 0.0825, "unit": "g", "quality": "GOOD"},
      {"sensor_id": "SNS_IMU_001", "parameter": "gyro_dps", "value": 14.2, "unit": "dps", "quality": "GOOD"},
      {"sensor_id": "SNS_IMU_001", "parameter": "restlessness", "value": 18.0, "unit": "score", "quality": "GOOD"},
      {"sensor_id": "SNS_IMU_001", "parameter": "stress_score", "value": 24.5, "unit": "score", "quality": "GOOD"},
      {"sensor_id": "SNS_LM35_001", "parameter": "temperature_c", "value": 38.6, "unit": "degC", "quality": "GOOD"},
      {"sensor_id": "SNS_SOUND_001", "parameter": "sound_db", "value": 46.5, "unit": "dB", "quality": "GOOD"}
    ]
  }
}
```

---

## 5. Library Arduino IDE yang Dibutuhkan
1. **PubSubClient** by Nick O'Leary (v2.8.0+)
2. **MFRC522** by GithubCommunity (v1.4.11+)
3. Library bawaan Core ESP32: `WiFi.h`, `SPI.h`, `Wire.h`, `Preferences.h`, `time.h`, `esp_task_wdt.h`.

---

## 6. Verifikasi & Pengujian
1. Jalankan backend Smart Farm:
   ```powershell
   .\run.ps1
   ```
2. Pastikan `DEV_001` terdaftar di database:
   ```powershell
   flask --app backend/app.py seed-dev001
   ```
3. Buka dashboard di browser (`http://localhost:5000/` atau `frontend/dashboard_smart_farm.html`).
4. Klik tab **Smart Collar**: nilai denyut nadi, suhu ternak, skor stres, dan status online akan tersinkronisasi otomatis secara real-time dari ESP32 melalui broker EMQX.
