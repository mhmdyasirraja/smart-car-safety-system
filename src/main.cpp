#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include "secrets.h"

namespace Pin
{
    constexpr uint8_t MQ7 = 34; // input-only, ADC1
    constexpr uint8_t LED_HIJAU = 27;
    constexpr uint8_t LED_KUNING = 26;
    constexpr uint8_t LED_MERAH = 25;
} // namespace Pin

namespace Config
{
    constexpr uint32_t INTERVAL_BACA_MS = 5000; // FA01
    constexpr uint32_t WARMUP_MS = 60000;       // sementara; MQ-7 idealnya lebih lama
    constexpr uint32_t KEDIP_MS = 500;
    constexpr uint8_t JUMLAH_SAMPEL = 16;

    // Divider: 100Ω (atas) + 220Ω (bawah). Ubah kalau resistor berbeda.
    constexpr float RASIO_DIVIDER = (100.0f + 220.0f) / 220.0f;
    // Threshold dalam mV di sisi sensor (sebelum divider). SEMENTARA, belum ppm.
    constexpr float BATAS_WASPADA_MV = 1000.0f;
    constexpr float BATAS_BAHAYA_MV = 2000.0f;
    constexpr float HISTERESIS_MV = 100.0f;
    constexpr float BATAS_ERROR_MV = 50.0f; // nyangkut ~0 V => sensor/kabel bermasalah
} // namespace Config

namespace Net
{
    constexpr uint32_t WIFI_RETRY_MS = 10000;
    constexpr uint16_t HTTP_TIMEOUT_MS = 3000;
} // namespace Net

enum class Status
{
    PEMANASAN,
    AMAN,
    WASPADA,
    BAHAYA,
    SENSOR_ERROR
};

const char *namaStatus(Status s)
{
    switch (s)
    {
    case Status::PEMANASAN:
        return "PEMANASAN";
    case Status::AMAN:
        return "AMAN [Udara Bersih]";
    case Status::WASPADA:
        return "WASPADA [Gas CO Terdeteksi!]";
    case Status::BAHAYA:
        return "BAHAYA [Kadar CO Tinggi!]";
    case Status::SENSOR_ERROR:
        return "SENSOR ERROR";
    }
    return "?";
}

struct Sampel
{
    float mv;     // skala sensor (setelah divider)
    uint16_t adc; // rata-rata ADC mentah, 0-4095
};

// Rata-rata beberapa sampel untuk meredam noise ADC, lalu kembalikan ke skala sensor.
Sampel bacaSensor()
{
    uint32_t totalMv = 0;
    uint32_t totalAdc = 0;
    for (uint8_t i = 0; i < Config::JUMLAH_SAMPEL; i++)
    {
        totalMv += analogReadMilliVolts(Pin::MQ7);
        totalAdc += analogRead(Pin::MQ7);
        delayMicroseconds(200);
    }
    Sampel s;
    s.mv = (static_cast<float>(totalMv) / Config::JUMLAH_SAMPEL) * Config::RASIO_DIVIDER;
    s.adc = static_cast<uint16_t>(totalAdc / Config::JUMLAH_SAMPEL);
    return s;
}

// SEMENTARA: pemetaan per segmen agar ppm di web sejajar dengan ambang mV di alat.
// BUKAN kalibrasi. Ganti setelah ada pengukuran terhadap alat referensi.
float perkirakanPpm(float mv)
{
    float ppm;
    if (mv <= Config::BATAS_WASPADA_MV)
        ppm = mv * 18.0f / Config::BATAS_WASPADA_MV;
    else if (mv <= Config::BATAS_BAHAYA_MV)
        ppm = 18.0f + (mv - Config::BATAS_WASPADA_MV) * 17.0f / (Config::BATAS_BAHAYA_MV - Config::BATAS_WASPADA_MV);
    else
        ppm = 35.0f + (mv - Config::BATAS_BAHAYA_MV) * 0.02f;
    return constrain(ppm, 0.0f, 5000.0f);
}

// Histeresis: naik status langsung, turun status harus lewat margin.
Status tentukanStatus(float mv, Status sebelumnya)
{
    if (mv < Config::BATAS_ERROR_MV)
        return Status::SENSOR_ERROR;

    const bool sedangBahaya = (sebelumnya == Status::BAHAYA);
    const bool sedangWaspada = (sebelumnya == Status::WASPADA) || sedangBahaya;

    const float batasBahaya = Config::BATAS_BAHAYA_MV - (sedangBahaya ? Config::HISTERESIS_MV : 0);
    const float batasWaspada = Config::BATAS_WASPADA_MV - (sedangWaspada ? Config::HISTERESIS_MV : 0);

    if (mv >= batasBahaya)
        return Status::BAHAYA;
    if (mv >= batasWaspada)
        return Status::WASPADA;
    return Status::AMAN;
}

void setLed(bool hijau, bool kuning, bool merah)
{
    digitalWrite(Pin::LED_HIJAU, hijau);
    digitalWrite(Pin::LED_KUNING, kuning);
    digitalWrite(Pin::LED_MERAH, merah);
}

// Dipanggil tiap loop (non-blocking) supaya kedipan tetap jalan di antara pembacaan.
void perbaruiLed(Status s)
{
    static uint32_t terakhirGanti = 0;
    static bool fase = false;

    if (millis() - terakhirGanti >= Config::KEDIP_MS)
    {
        terakhirGanti = millis();
        fase = !fase;
    }

    switch (s)
    {
    case Status::PEMANASAN:
        setLed(fase, false, false);
        break; // hijau berkedip
    case Status::AMAN:
        setLed(true, false, false);
        break;
    case Status::WASPADA:
        setLed(false, true, false);
        break;
    case Status::BAHAYA:
        setLed(false, false, true);
        break;
    case Status::SENSOR_ERROR:
        setLed(fase, fase, fase);
        break; // semua berkedip
    }
}

Status statusSekarang = Status::PEMANASAN;
uint32_t terakhirBaca = 0;

void mulaiWifi()
{
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    Serial.printf("WiFi: menghubungkan ke %s\n", WIFI_SSID);
}

// Non-blocking: dipanggil tiap loop, jadi LED dan sensor tetap jalan walau WiFi putus.
void perbaruiWifi()
{
    static uint32_t terakhirCoba = 0;
    static bool sebelumnyaTerhubung = false;

    const bool terhubung = (WiFi.status() == WL_CONNECTED);

    if (terhubung && !sebelumnyaTerhubung)
    {
        Serial.printf("WiFi: terhubung | IP ESP32 = %s | RSSI = %d dBm\n",
                      WiFi.localIP().toString().c_str(), WiFi.RSSI());
    }
    else if (!terhubung && sebelumnyaTerhubung)
    {
        Serial.println("WiFi: terputus");
    }
    sebelumnyaTerhubung = terhubung;

    if (!terhubung && millis() - terakhirCoba >= Net::WIFI_RETRY_MS)
    {
        terakhirCoba = millis();
        Serial.println("WiFi: mencoba konek ulang...");
        WiFi.reconnect();
    }
}

const char *namaLevel(Status s)
{
    switch (s)
    {
    case Status::WASPADA:
        return "waspada";
    case Status::BAHAYA:
        return "bahaya";
    default:
        return "aman";
    }
}

// SEMENTARA blocking (maks. ~6 dtk bila server tidak menjawab). Langkah berikutnya: task terpisah.
void kirimPembacaan(Status s, const Sampel &sampel)
{
    if (WiFi.status() != WL_CONNECTED)
        return;

    char body[192];
    if (s == Status::SENSOR_ERROR)
    {
        snprintf(body, sizeof(body),
                 "{\"kode_perangkat\":\"%s\",\"sensor_status\":\"error\"}", DEVICE_CODE);
    }
    else
    {
        snprintf(body, sizeof(body),
                 "{\"kode_perangkat\":\"%s\",\"sensor_status\":\"ok\",\"nilai_adc\":%u,"
                 "\"kadar_co_ppm\":%.2f,\"status_level\":\"%s\"}",
                 DEVICE_CODE, sampel.adc, perkirakanPpm(sampel.mv), namaLevel(s));
    }

    HTTPClient http;
    http.setConnectTimeout(Net::HTTP_TIMEOUT_MS);
    http.setTimeout(Net::HTTP_TIMEOUT_MS);
    http.begin(String(SERVER_BASE_URL) + "/api/v1/readings");
    http.addHeader("Authorization", String("Bearer ") + DEVICE_TOKEN);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Accept", "application/json");

    const int kode = http.POST(String(body));
    if (kode > 0)
        Serial.printf("KIRIM: HTTP %d | %s\n", kode, http.getString().c_str());
    else
        Serial.printf("KIRIM gagal: %s\n", HTTPClient::errorToString(kode).c_str());

    http.end();
}

void setup()
{
    Serial.begin(115200);
    delay(1000);

    pinMode(Pin::LED_HIJAU, OUTPUT);
    pinMode(Pin::LED_KUNING, OUTPUT);
    pinMode(Pin::LED_MERAH, OUTPUT);
    analogSetPinAttenuation(Pin::MQ7, ADC_11db); // range ~0–3.1 V

    // Tes LED sekali saat boot: gampang cek wiring
    setLed(true, true, true);
    delay(800);
    setLed(false, false, false);
    mulaiWifi();

    Serial.println("\n=== MONITORING MQ-7 - ESP32 ===");
}

void loop()
{
    const uint32_t now = millis();

    if (now < Config::WARMUP_MS)
    {
        statusSekarang = Status::PEMANASAN;
    }
    else if (now - terakhirBaca >= Config::INTERVAL_BACA_MS || terakhirBaca == 0)
    {
        terakhirBaca = now;

        const Sampel sampel = bacaSensor();
        statusSekarang = tentukanStatus(sampel.mv, statusSekarang);

        Serial.printf("Sensor: %.0f mV (ADC %u) | STATUS: %s\n",
                      sampel.mv, sampel.adc, namaStatus(statusSekarang));

        kirimPembacaan(statusSekarang, sampel);
    }

    perbaruiWifi();
    perbaruiLed(statusSekarang);
}