#include <PeajeAPI.h>

void setup() {
  Serial.begin(115200);
  peajeIniciar("TU_WIFI", "TU_CLAVE");
}

void loop() {
  // Reemplaza esto por la patente que lea tu cámara. Aquí se escribe en el monitor serie.
  if (!Serial.available()) return;
  String patente = Serial.readStringUntil('\n');
  patente.trim();

  if (peajeCobrar(patente)) Serial.println("Pagado: levantar la barrera");
  else Serial.println("No se pagó");
}
