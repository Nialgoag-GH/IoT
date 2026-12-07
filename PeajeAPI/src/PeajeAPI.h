#pragma once
#include <WiFi.h>
#include <HTTPClient.h>

#define PEAJE_SV        "http://23.100.86.160:8080"
#define PEAJE_DESPIERTA "http://func-iotweb-wake01.azurewebsites.net/api/wake"
#define PEAJE_KEY       "SET_DEVICE_KEY_LOCALLY"

inline String _peajeGet(String url) {
  HTTPClient h;
  h.begin(url);
  String r = h.GET() == 200 ? h.getString() : "";
  h.end();
  return r;
}

// Conecta al WiFi. Si la red se cae después, el ESP32 reconecta solo.
inline void peajeIniciar(const char* ssid, const char* clave) {
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid, clave);
  while (WiFi.status() != WL_CONNECTED) delay(500);
}

// Registra el paso de un auto y espera el pago. Devuelve true si se pagó antes del tiempo límite.
inline bool peajeCobrar(String patente, uint32_t esperaMs = 180000) {
  patente.replace(" ", "");
  patente.replace("-", "");
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED) delay(500);

  // El servidor se apaga solo sin visitas: se le avisa y se reintenta hasta que responda (30 a 60 s en frío).
  _peajeGet(PEAJE_DESPIERTA);
  String id = "";
  while (id == "" && millis() - t0 < esperaMs) {
    id = _peajeGet(PEAJE_SV "/hw/paso?k=" PEAJE_KEY "&patente=" + patente);
    if (id == "") delay(3000);
  }
  while (id != "" && millis() - t0 < esperaMs) {
    if (_peajeGet(PEAJE_SV "/hw/pagado/" + id + "?k=" PEAJE_KEY) == "1") return true;
    delay(2000);
  }
  return false;
}
