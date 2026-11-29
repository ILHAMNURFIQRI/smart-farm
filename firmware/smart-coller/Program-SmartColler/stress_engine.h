// ======================================================================================
// stress_engine.h - Mesin Kalkulasi Skor Stres Ternak Smart Collar
// Algoritma Welford untuk kalibrasi baseline adaptif dan deteksi anomali multi-sensor
// ======================================================================================
#pragma once
#include <stdint.h>
#include <math.h>

#ifndef BASELINE_WINDOWS
#define BASELINE_WINDOWS 1440
#endif

struct EngineBaseline { double muA, muG, muR, muT; float sdAct, sdR; };
#define W_ACT 0.40f
#define W_RESTL 0.25f
#define W_VOC 0.20f
#define W_TEMP 0.15f
#define TH_WASPADA 30.0f      // > 30  -> WASPADA
#define TH_TINGGI 60.0f       // > 60  -> INDIKASI STRES TINGGI
#define TEMP_ABNORMAL_C 1.0f  // deviasi suhu >= 1.0 C -> TINGGI

enum StressStatus : uint8_t { ST_NORMAL = 0, ST_WASPADA = 1, ST_TINGGI = 2, ST_BASELINE = 3 };

struct Window {            // fitur 1 window 60 detik
  float acc_g;             // rata-rata magnitudo percepatan dinamis (g)
  float gyro_dps;          // rata-rata magnitudo giroskop (deg/s)
  float restl;             // indeks kegelisahan 0-100
  float temp_c;            // suhu LM35 rata-rata (C)
  uint8_t voc;             // jumlah deteksi vokalisasi dalam window
  bool imu_ok;             // false -> pakai nilai valid terakhir
  bool temp_ok;
};

struct Result {
  float act, restl, voc, temp_dev, temp_score, score;
  StressStatus status;
  bool alarm;
};

class StressEngine {
 public:
  StressEngine() { reset(); }
  void reset() {
    n_ = 0; cnt_ = 0; ready_ = false;
    ma_ = Ma2_ = mg_ = Mg2_ = Mco_ = mr_ = Mr2_ = mt_ = 0;
    lastA_ = lastG_ = lastR_ = lastT_ = 0;
    for (int i = 0; i < 15; i++) bA_[i] = bG_[i] = bR_[i] = bV_[i] = 0;
    for (int i = 0; i < 10; i++) bT_[i] = 0;
  }
  bool baselineReady() const { return ready_; }
  bool exportBaseline(EngineBaseline &b) const {
    if (!ready_) return false;
    b.muA = muA_; b.muG = muG_; b.muR = muR_; b.muT = muT_; b.sdAct = sdAct_; b.sdR = sdR_;
    return true;
  }
  bool importBaseline(const EngineBaseline &b) {
    if (!(b.muA > 0) || !(b.muG > 0) || !(b.sdAct > 0) || !(b.sdR > 0) || !(b.muT > 5 && b.muT < 60) ||
        !isfinite(b.muA) || !isfinite(b.muG) || !isfinite(b.muR) || !isfinite(b.sdAct) || !isfinite(b.sdR)) return false;
    muA_ = b.muA; muG_ = b.muG; muR_ = b.muR; muT_ = b.muT; sdAct_ = b.sdAct; sdR_ = b.sdR;
    ready_ = true;
    return true;
  }
  uint32_t windows() const { return cnt_; }

  Result update(const Window &w) {
    float a = w.imu_ok ? w.acc_g : lastA_;
    float g = w.imu_ok ? w.gyro_dps : lastG_;
    float r = w.imu_ok ? w.restl : lastR_;
    float t = w.temp_ok ? w.temp_c : lastT_;
    if (cnt_ == 0 && !w.imu_ok) { a = 0; g = 0; r = 0; }
    lastA_ = a; lastG_ = g; lastR_ = r; lastT_ = t;
    int i15 = cnt_ % 15, i10 = cnt_ % 10;
    bA_[i15] = a; bG_[i15] = g; bR_[i15] = r; bV_[i15] = w.voc; bT_[i10] = t;
    cnt_++;

    Result res = {0, 0, 0, 0, 0, 0, ST_BASELINE, false};
    if (!ready_) {
      n_++;
      double dx = a - ma_;  ma_ += dx / n_;
      double dy = g - mg_;  mg_ += dy / n_;
      Ma2_ += dx * (a - ma_); Mg2_ += dy * (g - mg_); Mco_ += dx * (g - mg_);
      double dr = r - mr_;  mr_ += dr / n_;  Mr2_ += dr * (r - mr_);
      mt_ += (t - mt_) / n_;
      if (n_ >= BASELINE_WINDOWS) finalizeBaseline();
      return res;
    }
    int n15 = cnt_ < 15 ? cnt_ : 15, n10 = cnt_ < 10 ? cnt_ : 10;
    float sAct = 0, sR = 0, sV = 0, sT = 0;
    for (int k = 0; k < n15; k++) {
      sAct += 0.5f * (float)(bA_[k] / muA_) + 0.5f * (float)(bG_[k] / muG_);
      sR += bR_[k]; sV += bV_[k];
    }
    for (int k = 0; k < n10; k++) sT += bT_[k];
    sAct /= n15; sR /= n15;
    res.act = clip01((sAct - 1.0f) / sdAct_ / 6.0f) * 100.0f;
    res.restl = clip01((sR - (float)muR_) / sdR_ / 6.0f) * 100.0f;
    res.voc = clip01(sV / 6.0f) * 100.0f;
    res.temp_dev = sT / n10 - (float)muT_;
    res.temp_score = clip01(res.temp_dev / 1.0f) * 100.0f;
    res.score = W_ACT * res.act + W_RESTL * res.restl + W_VOC * res.voc + W_TEMP * res.temp_score;
    if (res.temp_dev >= TEMP_ABNORMAL_C) res.status = ST_TINGGI;
    else if (res.score > TH_TINGGI)       res.status = ST_TINGGI;
    else if (res.score > TH_WASPADA)      res.status = ST_WASPADA;
    else                                  res.status = ST_NORMAL;
    res.alarm = (res.status == ST_TINGGI);
    return res;
  }

 private:
  static float clip01(float v) { return v < 0 ? 0 : (v > 1.0f ? 1.0f : v); }
  void finalizeBaseline() {
    muA_ = ma_; muG_ = mg_; muR_ = mr_; muT_ = mt_;
    double varA = (n_ > 1) ? Ma2_ / (n_ - 1) : 0.0;
    double varG = (n_ > 1) ? Mg2_ / (n_ - 1) : 0.0;
    double cov  = (n_ > 1) ? Mco_ / (n_ - 1) : 0.0;
    double varR = (n_ > 1) ? Mr2_ / (n_ - 1) : 0.0;
    if (varA < 0) varA = 0; if (varG < 0) varG = 0; if (varR < 0) varR = 0;
    double varAct = 0.25 * varA / (muA_ * muA_) + 0.25 * varG / (muG_ * muG_) + 0.5 * cov / (muA_ * muG_);
    if (varAct <= 1e-6) varAct = 0.01;
    if (varR <= 1e-4) varR = 0.04;
    sdAct_ = (float)sqrt(varAct);
    sdR_   = (float)sqrt(varR);
    ready_ = true;
  }

  uint32_t n_, cnt_;
  bool ready_;
  double ma_, Ma2_, mg_, Mg2_, Mco_, mr_, Mr2_, mt_;
  double muA_, muG_, muR_, muT_;
  float sdAct_, sdR_;
  float lastA_, lastG_, lastR_, lastT_;
  float bA_[15], bG_[15], bR_[15], bT_[10];
  uint8_t bV_[15];
};
