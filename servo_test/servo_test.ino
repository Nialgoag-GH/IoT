#include <Servo.h>

const uint8_t SERVO_PIN = 7;
const uint8_t CLOSED_ANGLE = 0;
const uint8_t OPEN_ANGLE = 90;
const unsigned long OPEN_TIME_MS = 3000UL;

Servo testServo;

void runServoTest() {
  Serial.println("Servo: posicion cerrada (0 grados).");
  testServo.write(CLOSED_ANGLE);
  delay(1000);

  Serial.println("Servo: posicion abierta (90 grados).");
  testServo.write(OPEN_ANGLE);
  delay(OPEN_TIME_MS);

  Serial.println("Servo: regreso a cerrado (0 grados).");
  testServo.write(CLOSED_ANGLE);
  delay(1000);
  Serial.println("Prueba terminada.");
}

void setup() {
  Serial.begin(115200);
  testServo.attach(SERVO_PIN);
  testServo.write(CLOSED_ANGLE);

  Serial.println("Prueba manual SG90 en D7.");
  Serial.println("Envia 't' por el Monitor Serial para moverlo.");
}

void loop() {
  while (Serial.available() > 0) {
    const char command = Serial.read();
    if (command == 't' || command == 'T') {
      runServoTest();
    }
  }
}
