#include <Wire.h>
#include "pwm.h"

constexpr uint8_t OV7670_ADDR = 0x21;
constexpr uint8_t VSYNC_PIN = D2;
constexpr uint8_t HREF_PIN = D8;
constexpr uint8_t PCLK_PIN = D12;
constexpr uint16_t VSYNC_MASK = 1U << 4;
constexpr uint16_t HREF_MASK = 1U << 4;
constexpr uint16_t PCLK_MASK = 1U << 10;

const volatile uint16_t *const VSYNC_INPUT = &R_PORT1->PIDR;
const volatile uint16_t *const HREF_INPUT = &R_PORT3->PIDR;
const volatile uint16_t *const PCLK_INPUT = &R_PORT4->PIDR;

constexpr uint16_t IMAGE_WIDTH = 640;
constexpr uint16_t IMAGE_HEIGHT = 480;
constexpr uint16_t SENSOR_BYTES_PER_LINE = IMAGE_WIDTH * 2;
constexpr uint32_t IMAGE_PIXELS = static_cast<uint32_t>(IMAGE_WIDTH) * IMAGE_HEIGHT;
constexpr uint8_t HREF_ACTIVE_LEVEL = HIGH;
constexpr uint8_t HREF_BLANK_LEVEL = LOW;

constexpr uint8_t STATUS_OK = 0;
constexpr uint8_t STATUS_CAMERA_NOT_READY = 1;
constexpr uint8_t STATUS_VSYNC_TIMEOUT = 2;
constexpr uint8_t STATUS_HREF_TIMEOUT = 3;
constexpr uint8_t STATUS_PCLK_TIMEOUT = 4;

PwmOut xclk(D3);
uint8_t lineBuffer[IMAGE_WIDTH];
bool cameraReady = false;

bool pinHigh(const volatile uint16_t *input, uint16_t mask) {
  return (*input & mask) != 0;
}

bool esperarNivel(const volatile uint16_t *input, uint16_t mask, uint8_t nivel,
                  uint32_t timeoutUs) {
  uint32_t inicio = micros();
  uint32_t sondeos = 0;
  while (pinHigh(input, mask) != (nivel == HIGH)) {
    if ((++sondeos & 0xFFU) == 0 &&
        static_cast<uint32_t>(micros() - inicio) >= timeoutUs) {
      return false;
    }
  }
  return true;
}

bool esperarCambioVsync(uint32_t timeoutMs) {
  bool nivelInicial = pinHigh(VSYNC_INPUT, VSYNC_MASK);
  unsigned long inicio = millis();
  uint32_t sondeos = 0;

  while (true) {
    if (pinHigh(VSYNC_INPUT, VSYNC_MASK) != nivelInicial) {
      return true;
    }
    if ((++sondeos & 0xFFU) == 0 &&
        static_cast<unsigned long>(millis() - inicio) >= timeoutMs) {
      return false;
    }
  }
}

bool esperarFlancoPclk() {
  return esperarNivel(PCLK_INPUT, PCLK_MASK, LOW, 100000UL) &&
         esperarNivel(PCLK_INPUT, PCLK_MASK, HIGH, 100000UL);
}

uint8_t leerBusParalelo() {
  // En el UNO R4, A0-A3 están en P0.0-2/P0.14 y D4-D7 en P1.6-12.
  uint16_t puerto0 = R_PORT0->PIDR;
  uint16_t puerto1 = R_PORT1->PIDR;
  uint8_t valor = 0;
  valor |= static_cast<uint8_t>(((puerto0 >> 14) & 1U) << 0);
  valor |= static_cast<uint8_t>(((puerto0 >> 0) & 1U) << 1);
  valor |= static_cast<uint8_t>(((puerto0 >> 1) & 1U) << 2);
  valor |= static_cast<uint8_t>(((puerto0 >> 2) & 1U) << 3);
  valor |= static_cast<uint8_t>(((puerto1 >> 6) & 1U) << 4);
  valor |= static_cast<uint8_t>(((puerto1 >> 7) & 1U) << 5);
  valor |= static_cast<uint8_t>(((puerto1 >> 11) & 1U) << 6);
  valor |= static_cast<uint8_t>(((puerto1 >> 12) & 1U) << 7);
  return valor;
}

bool escribirRegistroOV7670(uint8_t reg, uint8_t valor) {
  Wire.beginTransmission(OV7670_ADDR);
  Wire.write(reg);
  Wire.write(valor);
  return Wire.endTransmission(true) == 0;
}

bool leerRegistroOV7670(uint8_t reg, uint8_t &valor) {
  Wire.beginTransmission(OV7670_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(true) != 0 ||
      Wire.requestFrom(OV7670_ADDR, static_cast<uint8_t>(1)) != 1) {
    return false;
  }
  valor = Wire.read();
  return true;
}

bool configurarOV7670Vga() {
  if (!escribirRegistroOV7670(0x12, 0x80)) {
    return false;
  }
  delay(50);

  const uint8_t registros[][2] = {
      {0x11, 0x1F},  // CLKRC: dividir el reloj interno para lectura fiable
      {0x6B, 0x4A},  // DBLV: PLL x4
      {0x3A, 0x04},  // TSLB: salida YUYV
      {0x12, 0x00},  // COM7: VGA YUV
      {0x17, 0x13},  // HSTART
      {0x18, 0x01},  // HSTOP
      {0x32, 0xB6},  // HREF
      {0x19, 0x02},  // VSTART
      {0x1A, 0x7A},  // VSTOP
      {0x03, 0x0A},  // VREF
      {0x0C, 0x00},  // COM3: sin downsampling
      {0x3E, 0x00},  // COM14: VGA
      {0x70, 0x3A},  // SCALING_XSC
      {0x71, 0x35},  // SCALING_YSC
      {0x72, 0x11},  // SCALING_DCWCTR
      {0x73, 0xF0},  // SCALING_PCLK_DIV
      {0xA2, 0x02},  // SCALING_PCLK
      {0x15, 0x00},  // COM10
      {0x04, 0x00},  // COM1: CCIR601
      {0x0D, 0x40},  // COM4
      {0x0E, 0x61},  // COM5
      {0x0F, 0x4B},  // COM6
      {0x16, 0x02},
      {0x21, 0x02},
      {0x22, 0x91},
      {0x29, 0x07},
      {0x33, 0x0B},
      {0x35, 0x0B},
      {0x37, 0x1D},
      {0x38, 0x71},
      {0x39, 0x2A},
      {0x3C, 0x78},  // COM12: habilitar HREF
      {0x4D, 0x40},
      {0x4E, 0x20},
      {0x74, 0x10},
      {0x8C, 0x00},  // RGB444 deshabilitado
      {0x40, 0xC0},  // COM15: rango completo
      {0x7A, 0x20},
      {0x7B, 0x10},
      {0x7C, 0x1E},
      {0x7D, 0x35},
      {0x7E, 0x5A},
      {0x7F, 0x69},
      {0x80, 0x76},
      {0x81, 0x80},
      {0x82, 0x88},
      {0x83, 0x8F},
      {0x84, 0x96},
      {0x85, 0xA3},
      {0x86, 0xAF},
      {0x87, 0xC4},
      {0x88, 0xD7},
      {0x89, 0xE8},
      {0x13, 0xE0},  // Desactivar AGC/AEC durante la configuración
      {0x00, 0x00},  // GAIN
      {0x10, 0x00},  // AECH
      {0x14, 0x48},  // COM9
      {0xA5, 0x05},  // Límite de banda de 50 Hz
      {0xAB, 0x07},  // Límite de banda de 60 Hz
      {0x3B, 0x12},  // COM11: exposición automática
      {0x24, 0x95},  // AEW
      {0x25, 0x33},  // AEB
      {0x26, 0xE3},  // VPT
      {0x9F, 0x78},  // HAECC1
      {0xA0, 0x68},  // HAECC2
      {0xA1, 0x03},  // HAECC3
      {0xA6, 0xD8},  // HAECC4
      {0xA7, 0xD8},  // HAECC5
      {0xA8, 0xF0},  // HAECC6
      {0xA9, 0x90},  // HAECC7
      {0xAA, 0x94},  // HAECC8
      {0x4F, 0x80},  // Matriz YUV
      {0x50, 0x80},
      {0x51, 0x00},
      {0x52, 0x22},
      {0x53, 0x5E},
      {0x54, 0x80},
      {0x3D, 0xC0},  // COM13: gamma y saturación UV
      {0x42, 0x00},  // COM17: patrón de prueba deshabilitado
      {0x13, 0xE7},  // Reactivar exposición, ganancia y balance automáticos
  };

  for (uint8_t i = 0; i < sizeof(registros) / sizeof(registros[0]); ++i) {
    if (!escribirRegistroOV7670(registros[i][0], registros[i][1])) {
      return false;
    }
  }

  delay(100);
  return true;
}

void enviarCabeceraFotograma(uint8_t estado, uint32_t bytesImagen) {
  const uint8_t cabecera[] = {
      'O', 'V', 'F', '1',
      estado,
      static_cast<uint8_t>(IMAGE_WIDTH & 0xFF),
      static_cast<uint8_t>(IMAGE_WIDTH >> 8),
      static_cast<uint8_t>(IMAGE_HEIGHT & 0xFF),
      static_cast<uint8_t>(IMAGE_HEIGHT >> 8),
      static_cast<uint8_t>(bytesImagen & 0xFF),
      static_cast<uint8_t>((bytesImagen >> 8) & 0xFF),
      static_cast<uint8_t>((bytesImagen >> 16) & 0xFF),
      static_cast<uint8_t>((bytesImagen >> 24) & 0xFF),
  };
  Serial.write(cabecera, sizeof(cabecera));
  Serial.flush();
}

void enviarCabeceraLinea(uint16_t fila, uint8_t estado, uint16_t bytesCapturados) {
  const uint8_t cabecera[] = {
      static_cast<uint8_t>(fila & 0xFF),
      static_cast<uint8_t>(fila >> 8),
      estado,
      static_cast<uint8_t>(bytesCapturados & 0xFF),
      static_cast<uint8_t>(bytesCapturados >> 8),
  };
  Serial.write(cabecera, sizeof(cabecera));
}

void enviarErrorLinea(uint16_t fila, uint8_t estado, uint16_t bytesCapturados) {
  xclk.suspend();
  enviarCabeceraLinea(fila, estado, bytesCapturados);
  Serial.flush();
  xclk.resume();
}

void capturarYEnviarVga() {
  if (!cameraReady) {
    enviarCabeceraFotograma(STATUS_CAMERA_NOT_READY, 0);
    return;
  }
  enviarCabeceraFotograma(STATUS_OK, IMAGE_PIXELS);
  if (!esperarCambioVsync(10000)) {
    enviarErrorLinea(0, STATUS_VSYNC_TIMEOUT, 0);
    return;
  }
  if (!esperarNivel(HREF_INPUT, HREF_MASK, HREF_BLANK_LEVEL, 1000000UL)) {
    enviarErrorLinea(0, STATUS_HREF_TIMEOUT, 0);
    return;
  }

  for (uint16_t fila = 0; fila < IMAGE_HEIGHT; ++fila) {
    if (!esperarNivel(HREF_INPUT, HREF_MASK, HREF_ACTIVE_LEVEL, 1000000UL)) {
      enviarErrorLinea(fila, STATUS_HREF_TIMEOUT, 0);
      return;
    }

    for (uint16_t byteFila = 0; byteFila < SENSOR_BYTES_PER_LINE; ++byteFila) {
      if (!esperarFlancoPclk()) {
        enviarErrorLinea(fila, STATUS_PCLK_TIMEOUT, byteFila);
        return;
      }

      // YUYV 4:2:2: los bytes pares contienen la luminancia Y.
      if ((byteFila & 1U) == 0) {
        lineBuffer[byteFila / 2U] = leerBusParalelo();
      }
    }

    if (!esperarNivel(HREF_INPUT, HREF_MASK, HREF_BLANK_LEVEL, 1000000UL)) {
      enviarErrorLinea(fila, STATUS_HREF_TIMEOUT, SENSOR_BYTES_PER_LINE);
      return;
    }

    xclk.suspend();
    enviarCabeceraLinea(fila, STATUS_OK, SENSOR_BYTES_PER_LINE);
    size_t enviados = 0;
    while (enviados < IMAGE_WIDTH) {
      size_t escritos = Serial.write(lineBuffer + enviados, IMAGE_WIDTH - enviados);
      if (escritos == 0) {
        xclk.resume();
        return;
      }
      enviados += escritos;
    }
    Serial.flush();
    xclk.resume();
  }
}

void setup() {
  Serial.begin(115200);
  unsigned long inicio = millis();
  while (!Serial && (millis() - inicio < 3000)) {}

  if (!xclk.begin(8000000.0f, 50.0f)) {
    cameraReady = false;
    return;
  }
  delay(100);

  Wire.begin();
  Wire.setClock(100000);

  uint8_t pid = 0;
  uint8_t ver = 0;
  cameraReady = leerRegistroOV7670(0x0A, pid) &&
                leerRegistroOV7670(0x0B, ver) &&
                pid == 0x76 && ver == 0x73 &&
                configurarOV7670Vga();

  pinMode(VSYNC_PIN, INPUT);
  pinMode(HREF_PIN, INPUT);
  pinMode(PCLK_PIN, INPUT);
  pinMode(A0, INPUT);
  pinMode(A1, INPUT);
  pinMode(A2, INPUT);
  pinMode(A3, INPUT);
  pinMode(D4, INPUT);
  pinMode(D5, INPUT);
  pinMode(D6, INPUT);
  pinMode(D7, INPUT);
}

void loop() {
  while (Serial.available() > 0) {
    if (Serial.read() == 'C') {
      capturarYEnviarVga();
    }
  }
}
