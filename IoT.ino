#include <WiFiS3.h>
#include <WiFiUdp.h>
#include <Servo.h>
#include <time.h>

#include "wifi_secrets.h"

const uint8_t TRIG_PIN = 9;
const uint8_t ECHO_PIN = 10;
const uint8_t RED_LED_PIN = 4;
const uint8_t YELLOW_LED_PIN = 5;
const uint8_t GREEN_LED_PIN = 6;
const uint8_t SERVO_PIN = 7;

const unsigned long ECHO_TIMEOUT_US = 30000UL;
const float SOUND_SPEED_CM_PER_US = 0.0343f;
const float DETECT_DISTANCE_CM = 5.0f;
const float RELEASE_DISTANCE_CM = 6.0f;
const unsigned long STABLE_TIME_MS = 5000UL;
const unsigned long COOLDOWN_MS = 5000UL;
const unsigned long CLEAR_TIME_MS = 1000UL;
const unsigned long SAMPLE_INTERVAL_MS = 70UL;
const unsigned long PAYMENT_TIMEOUT_MS = 30000UL;
const unsigned long PAYMENT_POLL_INTERVAL_MS = 2000UL;
const unsigned long BARRIER_OPEN_MS = 3000UL;
const uint8_t BARRIER_CLOSED_ANGLE = 0;
const uint8_t BARRIER_OPEN_ANGLE = 90;

const char APP_HOST[] = "23.100.86.160";
const uint16_t APP_PORT = 8080;
const char APP_PATH[] = "/api/pasos";
const char WAKE_HOST[] = "func-iotweb-wake01.azurewebsites.net";
const char NTP_HOST[] = "pool.ntp.org";
const uint32_t NTP_UNIX_OFFSET = 2208988800UL;
const uint32_t NTP_SYNC_INTERVAL_MS = 6UL * 60UL * 60UL * 1000UL;

const char PLATE_LETTERS[] = "BCDFGHJKLMNPRSTVWXYZ";

WiFiUDP udp;
Servo barrierServo;
uint32_t utcAtSync = 0;
unsigned long millisAtSync = 0;
unsigned long lastNtpSyncMs = 0;
bool clockIsSynced = false;
bool webAppReachable = false;
unsigned long lastStatusMs = 0;

bool eventArmed = true;
bool candidateActive = false;
bool objectDetected = false;
bool jsonSentForObject = false;
unsigned long candidateStartedMs = 0;
unsigned long lastEventMs = 0;
bool clearTimerActive = false;
unsigned long clearStartedMs = 0;

bool connectWifi(unsigned long timeoutMs) {
  if (WiFi.status() == WL_CONNECTED) {
    return true;
  }

  Serial.print("Conectando a Wi-Fi");
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  const unsigned long startedMs = millis();

  while (WiFi.status() != WL_CONNECTED &&
         millis() - startedMs < timeoutMs) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("No se pudo conectar a Wi-Fi.");
    return false;
  }

  Serial.print("Wi-Fi conectado. IP: ");
  Serial.println(WiFi.localIP());
  return true;
}

bool synchronizeClock() {
  uint8_t packet[48] = {};
  packet[0] = 0b11100011;
  packet[1] = 0;
  packet[2] = 6;
  packet[3] = 0xEC;
  packet[12] = 49;
  packet[13] = 0x4E;
  packet[14] = 49;
  packet[15] = 52;

  udp.stop();
  if (!udp.begin(2390)) {
    Serial.println("No se pudo iniciar UDP para NTP.");
    return false;
  }
  if (!udp.beginPacket(NTP_HOST, 123)) {
    return false;
  }
  udp.write(packet, sizeof(packet));
  if (!udp.endPacket()) {
    return false;
  }

  const unsigned long startedMs = millis();
  while (millis() - startedMs < 3000UL) {
    const int packetSize = udp.parsePacket();
    if (packetSize >= static_cast<int>(sizeof(packet))) {
      udp.read(packet, sizeof(packet));
      const uint32_t secondsSince1900 =
          (static_cast<uint32_t>(packet[40]) << 24) |
          (static_cast<uint32_t>(packet[41]) << 16) |
          (static_cast<uint32_t>(packet[42]) << 8) |
          static_cast<uint32_t>(packet[43]);

      if (secondsSince1900 <= NTP_UNIX_OFFSET) {
        return false;
      }

      utcAtSync = secondsSince1900 - NTP_UNIX_OFFSET;
      millisAtSync = millis();
      lastNtpSyncMs = millisAtSync;
      clockIsSynced = true;
      Serial.println("Hora UTC sincronizada por NTP.");
      return true;
    }
    delay(10);
  }

  Serial.println("No se obtuvo respuesta NTP.");
  return false;
}

bool formatUtcTimestamp(char* output, size_t outputSize) {
  if (!clockIsSynced) {
    return false;
  }

  const time_t epoch =
      static_cast<time_t>(utcAtSync + (millis() - millisAtSync) / 1000UL);
  struct tm timeParts;
  if (gmtime_r(&epoch, &timeParts) == nullptr) {
    return false;
  }

  return strftime(output, outputSize, "%Y-%m-%dT%H:%M:%SZ", &timeParts) > 0;
}

int readHttpStatus(WiFiClient& client) {
  const unsigned long startedMs = millis();
  while (!client.available() && client.connected() &&
         millis() - startedMs < 8000UL) {
    delay(10);
  }

  if (!client.available()) {
    return 0;
  }

  String statusLine = client.readStringUntil('\n');
  statusLine.trim();
  const int firstSpace = statusLine.indexOf(' ');
  if (firstSpace < 0 || statusLine.length() < firstSpace + 4) {
    return 0;
  }
  return statusLine.substring(firstSpace + 1, firstSpace + 4).toInt();
}

int readHttpResponse(WiFiClient& client, String* responseBody) {
  const int status = readHttpStatus(client);
  if (status == 0) {
    return 0;
  }

  int contentLength = -1;
  bool chunked = false;
  const unsigned long headerDeadline = millis() + 8000UL;
  while (millis() < headerDeadline) {
    while (!client.available() && client.connected() &&
           millis() < headerDeadline) {
      delay(5);
    }
    if (!client.available()) {
      return status;
    }

    String header = client.readStringUntil('\n');
    header.trim();
    if (header.length() == 0) {
      break;
    }

    String lowerHeader = header;
    lowerHeader.toLowerCase();
    if (lowerHeader.startsWith("content-length:")) {
      contentLength = lowerHeader.substring(15).toInt();
    } else if (lowerHeader.startsWith("transfer-encoding:") &&
               lowerHeader.indexOf("chunked") >= 0) {
      chunked = true;
    }
  }

  if (responseBody == nullptr) {
    return status;
  }
  if (chunked) {
    Serial.println("Respuesta HTTP chunked no compatible para esta consulta.");
    return status;
  }

  responseBody->remove(0);
  if (contentLength > 0) {
    responseBody->reserve(contentLength);
  }
  const unsigned long bodyDeadline = millis() + 8000UL;
  while (millis() < bodyDeadline &&
         (contentLength < 0 ||
          responseBody->length() < static_cast<unsigned int>(contentLength))) {
    while (client.available() &&
           (contentLength < 0 ||
            responseBody->length() < static_cast<unsigned int>(contentLength))) {
      responseBody->concat(static_cast<char>(client.read()));
    }
    if (!client.connected() && !client.available()) {
      break;
    }
    delay(5);
  }
  return status;
}

int httpRequest(const char* host, uint16_t port, const char* path,
                const char* method, const String& body,
                String* responseBody = nullptr) {
  WiFiClient client;
  client.setTimeout(5000);
  if (!client.connect(host, port)) {
    return 0;
  }

  client.print(method);
  client.print(' ');
  client.print(path);
  client.println(" HTTP/1.1");
  client.print("Host: ");
  client.print(host);
  if (port != 80) {
    client.print(':');
    client.print(port);
  }
  client.println();
  client.println("Connection: close");

  if (body.length() > 0) {
    client.println("Content-Type: application/json");
    client.print("Content-Length: ");
    client.println(body.length());
  }
  client.println();

  if (body.length() > 0) {
    client.print(body);
  }

  const int status = readHttpResponse(client, responseBody);
  client.stop();
  return status;
}

long jsonIntegerField(const String& json, const char* field) {
  String key = "\"";
  key += field;
  key += "\"";
  const int keyIndex = json.indexOf(key);
  if (keyIndex < 0) {
    return -1;
  }
  const int colonIndex = json.indexOf(':', keyIndex + key.length());
  if (colonIndex < 0) {
    return -1;
  }
  int valueStart = colonIndex + 1;
  while (valueStart < static_cast<int>(json.length()) &&
         (json[valueStart] == ' ' || json[valueStart] == '\t')) {
    ++valueStart;
  }
  int valueEnd = valueStart;
  while (valueEnd < static_cast<int>(json.length()) &&
         json[valueEnd] >= '0' && json[valueEnd] <= '9') {
    ++valueEnd;
  }
  if (valueEnd == valueStart) {
    return -1;
  }
  return json.substring(valueStart, valueEnd).toInt();
}

bool jsonBooleanFieldIsTrue(const String& json, const char* field) {
  String key = "\"";
  key += field;
  key += "\"";
  const int keyIndex = json.indexOf(key);
  if (keyIndex < 0) {
    return false;
  }
  const int colonIndex = json.indexOf(':', keyIndex + key.length());
  if (colonIndex < 0) {
    return false;
  }
  String value = json.substring(colonIndex + 1);
  value.trim();
  return value.startsWith("true");
}

bool waitForWebApp() {
  Serial.println("Despertando el servidor web...");
  httpRequest(WAKE_HOST, 80, "/api/wake", "GET", "");

  const unsigned long startedMs = millis();
  while (millis() - startedMs < 120000UL) {
    const int status = httpRequest(APP_HOST, APP_PORT, "/", "GET", "");
    if (status >= 200 && status < 400) {
      Serial.println("Servidor web disponible.");
      webAppReachable = true;
      return true;
    }
    Serial.println("Esperando que el servidor web responda...");
    delay(3000);
  }

  Serial.println("El servidor web no respondió a tiempo.");
  webAppReachable = false;
  return false;
}

String generateChileanPlate() {
  char plate[7];
  const long letterCount = sizeof(PLATE_LETTERS) - 1;
  for (uint8_t i = 0; i < 4; ++i) {
    plate[i] = PLATE_LETTERS[random(letterCount)];
  }
  plate[4] = static_cast<char>('0' + random(10));
  plate[5] = static_cast<char>('0' + random(10));
  plate[6] = '\0';
  return String(plate);
}

bool sendPassage(long& passageId) {
  passageId = -1;
  if (WiFi.status() != WL_CONNECTED && !connectWifi(20000UL)) {
    Serial.println("No se envió el JSON: Wi-Fi no disponible.");
    return false;
  }
  if (!clockIsSynced && !synchronizeClock()) {
    Serial.println("No se envió el JSON: hora UTC no disponible.");
    return false;
  }
  if (!waitForWebApp()) {
    Serial.println("No se envió el JSON: servidor web no disponible.");
    return false;
  }

  char timestamp[25];
  if (!formatUtcTimestamp(timestamp, sizeof(timestamp))) {
    Serial.println("No se pudo formar la fecha y hora UTC.");
    return false;
  }

  const String plate = generateChileanPlate();
  String json = "{\"patente\":\"";
  json += plate;
  json += "\",\"fecha\":\"";
  json += timestamp;
  json += "\"}";

  Serial.print("Enviando JSON: ");
  Serial.println(json);
  String responseBody;
  const int status =
      httpRequest(APP_HOST, APP_PORT, APP_PATH, "POST", json, &responseBody);
  Serial.print("Respuesta HTTP: ");
  Serial.println(status);

  if (status == 201) {
    webAppReachable = true;
    passageId = jsonIntegerField(responseBody, "id");
    Serial.println("Paso registrado correctamente.");
    if (passageId <= 0) {
      Serial.println("No se pudo leer el ID del paso de la respuesta.");
    }
    return true;
  }

  webAppReachable = false;
  Serial.println("El servidor no confirmó el registro.");
  return false;
}

bool passageIsPaid(long passageId) {
  char path[40];
  snprintf(path, sizeof(path), "/api/pasos/%ld", passageId);
  String responseBody;
  const int status =
      httpRequest(APP_HOST, APP_PORT, path, "GET", "", &responseBody);
  if (status != 200) {
    webAppReachable = false;
    Serial.print("No se pudo consultar el pago. HTTP ");
    Serial.println(status);
    return false;
  }

  webAppReachable = true;
  return jsonBooleanFieldIsTrue(responseBody, "pagado");
}

bool waitForPayment(long passageId) {
  Serial.print("Esperando pago del paso #");
  Serial.print(passageId);
  Serial.println(" (límite: 30 segundos).");

  const unsigned long startedMs = millis();
  while (millis() - startedMs < PAYMENT_TIMEOUT_MS) {
    if (WiFi.status() != WL_CONNECTED && !connectWifi(20000UL)) {
      delay(PAYMENT_POLL_INTERVAL_MS);
      continue;
    }
    if (passageIsPaid(passageId)) {
      Serial.println("Pago confirmado por el servidor.");
      return true;
    }
    delay(PAYMENT_POLL_INTERVAL_MS);
  }

  Serial.println("Tiempo de espera de pago agotado; barrera cerrada.");
  return false;
}

void openBarrierAfterPayment() {
  Serial.println("Abriendo barrera.");
  barrierServo.write(BARRIER_OPEN_ANGLE);
  delay(BARRIER_OPEN_MS);
  barrierServo.write(BARRIER_CLOSED_ANGLE);
  Serial.println("Barrera cerrada.");
}

void printStatusPeriodically() {
  const unsigned long now = millis();
  if (now - lastStatusMs < 5000UL) {
    return;
  }
  lastStatusMs = now;

  Serial.print("Estado | Wi-Fi: ");
  Serial.print(WiFi.status() == WL_CONNECTED ? "conectado" : "desconectado");
  Serial.print(" | Hora UTC: ");
  Serial.print(clockIsSynced ? "sincronizada" : "no sincronizada");
  Serial.print(" | App web: ");
  Serial.println(webAppReachable ? "disponible" : "sin confirmar");
}

void updateIndicatorLeds() {
  const bool redOn = !objectDetected;
  const bool yellowOn = objectDetected && !jsonSentForObject;
  const bool greenOn = objectDetected && jsonSentForObject;

  digitalWrite(RED_LED_PIN, redOn ? HIGH : LOW);
  digitalWrite(YELLOW_LED_PIN, yellowOn ? HIGH : LOW);
  digitalWrite(GREEN_LED_PIN, greenOn ? HIGH : LOW);
}

void processDistance(bool valid, float distanceCm) {
  const unsigned long now = millis();

  if (!valid) {
    objectDetected = false;
  } else if (distanceCm <= DETECT_DISTANCE_CM) {
    objectDetected = true;
  } else if (distanceCm > RELEASE_DISTANCE_CM) {
    objectDetected = false;
  }
  if (!objectDetected) {
    jsonSentForObject = false;
  }

  if (!eventArmed) {
    const bool clearOfTarget = !valid || distanceCm > RELEASE_DISTANCE_CM;
    if (clearOfTarget) {
      if (!clearTimerActive) {
        clearTimerActive = true;
        clearStartedMs = now;
      }
    } else {
      clearTimerActive = false;
    }

    const bool cooldownElapsed = now - lastEventMs >= COOLDOWN_MS;
    const bool clearElapsed =
        clearTimerActive && now - clearStartedMs >= CLEAR_TIME_MS;
    if (cooldownElapsed && clearElapsed) {
      eventArmed = true;
      candidateActive = false;
      clearTimerActive = false;
      Serial.println("Sensor rearmado.");
    }
    return;
  }

  if (!valid) {
    candidateActive = false;
    return;
  }

  if (!candidateActive) {
    if (distanceCm <= DETECT_DISTANCE_CM) {
      candidateActive = true;
      candidateStartedMs = now;
      Serial.println("Objeto detectado; iniciando temporizador de 5 s.");
    }
    return;
  }

  if (distanceCm > RELEASE_DISTANCE_CM) {
    candidateActive = false;
    Serial.println("Objeto fuera del margen; temporizador cancelado.");
    return;
  }

  if (now - candidateStartedMs >= STABLE_TIME_MS) {
    eventArmed = false;
    candidateActive = false;
    clearTimerActive = false;
    long passageId = -1;
    jsonSentForObject = sendPassage(passageId);
    if (jsonSentForObject && passageId > 0 &&
        waitForPayment(passageId)) {
      openBarrierAfterPayment();
    } else if (jsonSentForObject) {
      Serial.println("No se abrió la barrera: pago no confirmado.");
    }
    lastEventMs = millis();
    Serial.println("Bloqueo anti-duplicados activo.");
  }
}

void setup() {
  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  pinMode(RED_LED_PIN, OUTPUT);
  pinMode(YELLOW_LED_PIN, OUTPUT);
  pinMode(GREEN_LED_PIN, OUTPUT);
  barrierServo.attach(SERVO_PIN);
  barrierServo.write(BARRIER_CLOSED_ANGLE);
  digitalWrite(TRIG_PIN, LOW);
  updateIndicatorLeds();

  Serial.begin(115200);
  while (!Serial && millis() < 5000UL) {
  }

  Serial.println("HC-SR04 + Wi-Fi + registro IoTweb");
  Serial.println("TRIG=D9, ECHO=D10; JSON por HTTP POST.");
  randomSeed(analogRead(A0) ^ micros());

  while (!connectWifi(20000UL)) {
    delay(3000);
  }
  while (!synchronizeClock()) {
    delay(3000);
  }
  webAppReachable = waitForWebApp();
}

void loop() {
  printStatusPeriodically();

  if (WiFi.status() != WL_CONNECTED) {
    connectWifi(20000UL);
  }
  if (WiFi.status() == WL_CONNECTED &&
      millis() - lastNtpSyncMs >= NTP_SYNC_INTERVAL_MS) {
    synchronizeClock();
  }

  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);

  const unsigned long durationUs =
      pulseIn(ECHO_PIN, HIGH, ECHO_TIMEOUT_US);
  const bool valid = durationUs > 0;
  const float distanceCm =
      valid ? durationUs * SOUND_SPEED_CM_PER_US / 2.0f : 0.0f;

  processDistance(valid, distanceCm);
  updateIndicatorLeds();
  delay(SAMPLE_INTERVAL_MS);
}
