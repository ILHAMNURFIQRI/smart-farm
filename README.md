# Smart Farm IoT — Sistem Integrasi MES Kandang Sapi Terpadu

Platform **Manufacturing Execution System (MES)** dan **Internet of Things (IoT)** terintegrasi untuk manajemen peternakan sapi modern. Proyek ini menyatukan 4 subsistem perangkat keras ESP32, broker MQTT (EMQX), backend Flask + Machine Learning, serta dashboard web real-time dalam satu arsitektur terpadu.

---

## Subsistem & Perangkat (4 Kelompok)

| Kelompok | Subsistem | Device ID | Sensor & Aktuator Utama | Fungsi |
| :--- | :--- | :--- | :--- | :--- |
| **Kelompok 1** | **Smart Collar** | `DEV_001` | IMU MPU6050, Pulse Sensor (GPIO 33), LM35, Sound Sensor, RFID RC522, Active Buzzer | Pemantauan detak jantung, aktivitas ternak, kalkulasi *stress score*, identifikasi RFID, dan alarm stres |
| **Kelompok 2** | **Moo-nitoring Kandang** | `DEV_002` | DHT22 (Suhu & Kelembapan), MQ-135 (Kualitas Gas/NH₃), INMP441 (Suara), RTC DS3231, Relay Kipas & LED Sirkadian | Pemantauan mikroklimat kandang & klasifikasi kondisi otomatis (*Normal / Warning / Kritis*) berbasis **Random Forest** |
| **Kelompok 3** | **Smart Feeding & Water** | `DEV_003` | Sensor Ultrasonik HC-SR04 (Level Silo), Water Level Sensor, RTC DS3231, Motor DC L298N, Relay Pompa Air | Otomatisasi jadwal pemberian pakan, monitoring kapasitas silo & air minum, serta kontrol dispenser/pompa jarak jauh |
| **Kelompok 4** | **Smart Gate & AI Surveillance** | `DEV_004` | RFID Reader MFRC522, Servo MG996R, Buzzer/LED Operator, Kamera Edge AI (**YOLOv8**) | Kontrol akses gerbang otomatis berbasis kartu RFID terdaftar, deteksi penyusup/ternak real-time, dan sistem alarm keamanan |

---

## Fitur Utama

- **Dashboard Web Interaktif (`frontend/dashboard_smart_farm.html`)**
  - Visualisasi data real-time untuk seluruh 4 subsistem (*Dashboard Utama, Smart Collar, Moo-nitoring Kandang, Smart Feeding, Smart Gate*).
  - **Hybrid Live & Demo Mode**: Otomatis menampilkan data langsung dari backend saat terhubung, dan beralih ke simulasi demo apabila server offline.
  - **SmartFarm AI Copilot & Notifikasi**: Asisten interaktif untuk ringkasan kondisi kandang, stok silo, dan log insiden keamanan.
  - **Kontrol Aktuator Langsung**: Buka/kunci gerbang servo, aktifkan/matikan alarm operator, jalankan motor konveyor pakan, dan kontrol pompa air minum dari browser.
- **Backend REST API & MQTT Bridge (`backend/`)**
  - Dibangun dengan **Flask**, **SQLAlchemy** (mendukung SQLite untuk lokal dan PostgreSQL untuk produksi), serta **Paho-MQTT**.
  - Kontrak pesan standar **MQTT Envelope `1.0.0`** dengan validasi skema, status `ONLINE`/`OFFLINE` (LWT), deduplikasi `message_id`, serta pelacakan command & ACK (`PENDING` → `ACKED`/`FAILED`/`EXPIRED`).
  - Integrasi model **Random Forest Classifier** (`backend/model/rf_kandang.pkl`) untuk prediksi kondisi mikroklimat kandang serta analisis *Temperature-Humidity Index* (THI) dan sanitasi kandang.
  - Manajemen kartu RFID terdaftar (`/api/v1/rfid-cards`) untuk autentikasi akses gerbang `DEV_004`.
- **Firmware ESP32 Siap Pakai (`firmware/`)**
  - Tersedia sketsa Arduino/ESP32 terstruktur untuk node `DEV_001`, `DEV_002`, dan `DEV_003` dengan dukungan MQTT Envelope 1.0.0 serta fail-safe lokal.

---

## Struktur Direktori

```text
smart-farm/
├── backend/                    # Server Flask, model DB, layanan MQTT, & model ML
│   ├── app.py                  # Entrypoint REST API (/api/v1/*) & static server dashboard
│   ├── moo_nitoring.py         # Blueprint khusus analitik & ML Moo-nitoring (DEV_002)
│   ├── mqtt_service.py         # MQTT client (EMQX) & pemrosesan Envelope 1.0.0
│   ├── models.py               # Skema tabel SQLAlchemy (Device, Telemetry, Event, Command, dll.)
│   ├── schemas.py              # Validasi payload JSON, timestamp, & kontrak envelope
│   ├── group2_model.py         # Loader model Random Forest & scaler Kelompok 2
│   ├── model/                  # Artefak model ML (.pkl, metadata, dataset)
│   ├── migrations/             # Skrip migrasi SQL PostgreSQL
│   ├── tests/                  # Unit test backend (unittest)
│   ├── .env.example            # Template konfigurasi environment
│   └── requirements.txt        # Daftar dependensi Python
├── firmware/                   # Source code ESP32 (Arduino .ino & header)
│   ├── smart-coller/           # Firmware Kelompok 1 (DEV_001)
│   ├── esp32_moo_nitoring/     # Firmware Kelompok 2 (DEV_002)
│   └── smart_feeding/          # Firmware Kelompok 3 (DEV_003)
├── frontend/                   # Antarmuka Web Dashboard
│   ├── dashboard_smart_farm.html
│   ├── moo_nitoring.html
│   ├── index.html
│   ├── css/style.css
│   ├── js/api.js               # Klien API terpusat (polling & pengiriman command)
│   └── img/
├── run.ps1                     # Skrip cepat menjalankan server di PowerShell
├── run.bat                     # Skrip cepat menjalankan server di Windows CMD
└── README.md                   # Dokumentasi utama proyek
```

---

## Cara Menjalankan di Lokal

### 1. Persiapan Awal (Setup Backend & Database)

Pastikan **Python 3.10+** sudah terpasang. Masuk ke folder `backend`:

```powershell
cd backend
python -m venv .venv
.\.venv\Scripts\Activate.ps1
pip install -r requirements.txt
Copy-Item .env.example .env
```

Sesuaikan file `backend/.env` sesuai kebutuhan:
- Untuk uji coba lokal cepat tanpa PostgreSQL, gunakan `DATABASE_URL=sqlite:///smart_farm.db`.
- Jika belum menjalankan broker MQTT/EMQX, set `MQTT_ENABLED=false` (API dan dashboard tetap berjalan normal).
- Jika menggunakan kamera Edge AI (YOLOv8), isi `SMART_GATE_STREAM_URL` (contoh: `http://192.168.1.50:5001/video_feed`).

### 2. Inisialisasi Tabel & Registrasi Perangkat (Seed)

Masih di dalam folder `backend` dengan virtual environment aktif:

```powershell
flask --app app init-db
flask --app app seed-dev001
flask --app app seed-dev002
flask --app app seed-dev003
flask --app app seed-dev004
```

### 3. Menjalankan Server & Membuka Dashboard

Anda dapat langsung menjalankan salah satu dari opsi berikut dari root folder proyek:

* **PowerShell:** `.\run.ps1`
* **Command Prompt / Explorer:** klik ganda `run.bat`
* **Manual dari `backend/`:** `python app.py`

Setelah server aktif, buka browser dan akses:
- **Dashboard Utama:** [http://localhost:5000](http://localhost:5000)
- **Halaman Khusus Moo-nitoring:** [http://localhost:5000/moo-nitoring](http://localhost:5000/moo-nitoring)

> Indikator **`Backend: LIVE (5000)`** di pojok kanan atas dashboard akan menyala hijau saat koneksi berhasil. Anda juga dapat menekan tombol **Setting** pada dashboard untuk mengubah Base URL atau *Control Bearer Token* (`API_CONTROL_TOKEN`).

---

## Ringkasan API Endpoint

| Method | Endpoint | Keterangan |
| :--- | :--- | :--- |
| `GET` | `/api/v1/health` | Status kesehatan server |
| `GET`, `POST` | `/api/v1/devices` | Daftar perangkat & registrasi perangkat baru (`API_ADMIN_TOKEN`) |
| `GET` | `/api/v1/devices/{device_id}` | Detail perangkat, status koneksi, & `stream_url` kamera |
| `GET` | `/api/v1/telemetry` | Riwayat pembacaan sensor (`?device_id=...&page=1&per_page=50`) |
| `GET` | `/api/v1/events` | Daftar alarm, akses RFID, & event keamanan |
| `GET` | `/api/v1/dashboard/summary` | Ringkasan jumlah perangkat online & event aktif |
| `POST` | `/api/v1/devices/{device_id}/commands` | Kirim perintah aktuator via MQTT (`API_CONTROL_TOKEN`) |
| `GET` | `/api/v1/commands/{command_id}` | Pantau status eksekusi & ACK perintah |
| `GET`, `POST`, `DELETE` | `/api/v1/rfid-cards` | Kelola daftar UID kartu RFID yang diizinkan di Smart Gate |
| `POST`, `GET` | `/api/sensors`, `/api/sensors/latest`, `/api/sensors/history` | Endpoint prediksi & histori model Machine Learning Kandang (Kelompok 2) |

Dokumentasi teknis lengkap mengenai kontrak MQTT Envelope `1.0.0` dan migrasi PostgreSQL tersedia di [backend/README.md](./backend/README.md).

---

## Menjalankan Unit Test Backend

Dari folder `backend` (dengan `.venv` aktif):

```powershell
python -m unittest discover -s tests
```
