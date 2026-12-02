// sensores.cpp — ver sensores.h
#include "sensores.h"

#include <DallasTemperature.h>
#include <MAX30105.h>
#include <OneWire.h>
#include <driver/gpio.h>
#if CONFIG_IDF_TARGET_ESP32
#include <esp_adc/adc_cali_scheme.h>
#endif

#include <atomic>
#include <initializer_list>

#include "bateria.h"
#include "filtros.h"

namespace {

// En el core 3.x de ESP32, endTransmission(false) deja el bus tomado hasta el requestFrom:
// por eso siempre se hacen juntos, aunque falle.
bool leerBloque(TwoWire& bus, uint8_t dir, uint8_t reg, uint8_t* datos, uint8_t n) {
  bus.beginTransmission(dir);
  bus.write(reg);
  bus.endTransmission(false);
  if (bus.requestFrom(dir, n) != n) return false;
  for (uint8_t i = 0; i < n; i++) datos[i] = (uint8_t)bus.read();
  return true;
}

uint8_t leerRegistro(TwoWire& bus, uint8_t dir, uint8_t reg) {
  uint8_t v = 0;
  return leerBloque(bus, dir, reg, &v, 1) ? v : 0;
}

bool escribirRegistro(TwoWire& bus, uint8_t dir, uint8_t reg, uint8_t valor) {
  bus.beginTransmission(dir);
  bus.write(reg);
  bus.write(valor);
  return bus.endTransmission() == 0;
}

// ---------- MAX30102 ----------
MAX30105 max30102;
TwoWire* busPpg = nullptr;
const uint8_t kDirPpg = 0x57;
const uint8_t kFifoEscritura = 0x04, kFifoDesborde = 0x05, kFifoLectura = 0x06, kFifoDatos = 0x07;

// ---------- Acelerómetro: MPU6050 (el de la placa) o ADXL345 (protoboard anterior) ----------
TwoWire* busAcel = nullptr;
ModeloAcel modeloAcel = ModeloAcel::Ninguno;
uint8_t dirAcel = 0;
char diagnosticoAcel[64] = "";

// ADXL345
const uint8_t kDirAdxl = 0x53;
const uint8_t kDevId = 0x00, kBwRate = 0x2C, kPowerCtl = 0x2D, kDataFormat = 0x31, kDatos = 0x32, kFifoCtl = 0x38,
              kFifoStatus = 0x39;
const float kGPorBitAdxl = 0.0039f;  // 3,9 mg por bit en resolución completa

// MPU6050 (y sus variantes MPU6500/9250, que comparten estos registros)
const uint8_t kSmplrtDiv = 0x19, kConfig = 0x1A, kAccelConfig = 0x1C, kAccelConfig2 = 0x1D, kFifoEn = 0x23,
              kIntStatus = 0x3A, kUserCtrl = 0x6A, kPwrMgmt1 = 0x6B, kPwrMgmt2 = 0x6C, kFifoCount = 0x72,
              kFifoRw = 0x74, kWhoAmI = 0x75;
const float kGPorBitMpu = 1.0f / 2048.0f;  // ±16 g: 2048 cuentas por g (0,49 mg)
const int kMuestrasPorLecturaMpu = 21;     // 126 bytes: el búfer de Wire en el ESP32 es de 128

bool esMpu(uint8_t quienSoy) {
  // 0x68 MPU6050 original; 0x70 MPU6500, 0x71 MPU9250, 0x73 MPU9255, 0x74 MPU6515 (el de los GY-521 actuales)
  // y 0x98/0x72 en clones comunes
  return quienSoy == 0x68 || quienSoy == 0x70 || quienSoy == 0x71 || quienSoy == 0x72 || quienSoy == 0x73 ||
         quienSoy == 0x74 || quienSoy == 0x98;
}

bool iniciarMpu(TwoWire& bus, uint8_t dir) {
  const uint8_t quienSoy = leerRegistro(bus, dir, kWhoAmI);
  if (!esMpu(quienSoy)) return false;
  if (!escribirRegistro(bus, dir, kPwrMgmt1, 0x80)) return false;  // reinicio
  delay(100);
  const bool ok = escribirRegistro(bus, dir, kPwrMgmt1, 0x00)      // despierto, reloj interno de 8 MHz
                  && escribirRegistro(bus, dir, kPwrMgmt2, 0x07)   // giroscopios apagados: solo el acelerómetro
                  && escribirRegistro(bus, dir, kConfig, 0x03)     // pasa-bajos de 44 Hz, muestreo interno de 1 kHz
                  && escribirRegistro(bus, dir, kSmplrtDiv, 9)     // 1 kHz / (1 + 9) = 100 Hz
                  && escribirRegistro(bus, dir, kAccelConfig, 0x18)  // ±16 g (un golpe de caída supera los 2 g)
                  && (quienSoy == 0x68 || escribirRegistro(bus, dir, kAccelConfig2, 0x03))  // 6500/9250: 44 Hz
                  && escribirRegistro(bus, dir, kFifoEn, 0x08)      // al FIFO solo el acelerómetro (6 bytes)
                  && escribirRegistro(bus, dir, kUserCtrl, 0x04)    // vacía el FIFO
                  && escribirRegistro(bus, dir, kUserCtrl, 0x40);   // y lo enciende
  return ok;
}

bool iniciarAdxl(TwoWire& bus) {
  if (leerRegistro(bus, kDirAdxl, kDevId) != 0xE5) return false;
  return escribirRegistro(bus, kDirAdxl, kPowerCtl, 0x00)      // reposo para configurar
         && escribirRegistro(bus, kDirAdxl, kDataFormat, 0x0B)  // resolución completa, ±16 g
         && escribirRegistro(bus, kDirAdxl, kBwRate, 0x0A)      // 100 Hz
         && escribirRegistro(bus, kDirAdxl, kFifoCtl, 0x80)     // FIFO en modo stream
         && escribirRegistro(bus, kDirAdxl, kPowerCtl, 0x08);   // a medir
}

int leerAdxl(TwoWire& bus, float* ax, float* ay, float* az, int max) {
  int n = leerRegistro(bus, kDirAdxl, kFifoStatus) & 0x3F;
  if (n > max) n = max;
  for (int i = 0; i < n; i++) {
    uint8_t b[6];  // X, Y, Z en una sola lectura: así el FIFO avanza una muestra completa
    if (!leerBloque(bus, kDirAdxl, kDatos, b, 6)) return i;
    ax[i] = (int16_t)(b[1] << 8 | b[0]) * kGPorBitAdxl;
    ay[i] = (int16_t)(b[3] << 8 | b[2]) * kGPorBitAdxl;
    az[i] = (int16_t)(b[5] << 8 | b[4]) * kGPorBitAdxl;
  }
  return n;
}

// El FIFO del MPU6050 es de 1024 bytes, que no es múltiplo de 6: si se desborda, sobrescribe a mitad de
// una muestra y todo lo que sigue queda desalineado. Por eso, ante un desborde se vacía y se sigue.
int leerMpu(TwoWire& bus, uint8_t dir, float* ax, float* ay, float* az, int max) {
  if (leerRegistro(bus, dir, kIntStatus) & 0x10) {  // FIFO_OFLOW (se borra al leer)
    escribirRegistro(bus, dir, kUserCtrl, 0x44);
    return 0;
  }
  uint8_t c[2];
  if (!leerBloque(bus, dir, kFifoCount, c, 2)) return 0;
  int n = ((c[0] << 8) | c[1]) / 6;
  if (n > max) n = max;
  int leidas = 0;
  while (leidas < n) {
    const int k = n - leidas < kMuestrasPorLecturaMpu ? n - leidas : kMuestrasPorLecturaMpu;
    uint8_t b[6 * kMuestrasPorLecturaMpu];
    if (!leerBloque(bus, dir, kFifoRw, b, (uint8_t)(6 * k))) break;
    for (int i = 0; i < k; i++, leidas++) {
      const uint8_t* m = b + 6 * i;  // X, Y, Z en big-endian
      ax[leidas] = (int16_t)(m[0] << 8 | m[1]) * kGPorBitMpu;
      ay[leidas] = (int16_t)(m[2] << 8 | m[3]) * kGPorBitMpu;
      az[leidas] = (int16_t)(m[4] << 8 | m[5]) * kGPorBitMpu;
    }
  }
  return leidas;
}

// ---------- DS18B20 ----------
DallasTemperature* ds18b20 = nullptr;
DeviceAddress direccionTemp;
enum class FaseTemp : uint8_t { Buscar, Solicitar, Convertir };
FaseTemp faseTemp = FaseTemp::Buscar;
bool tempEsta = false, tempOk = false, tempPrimeraBusqueda = true;
float celsius = 0;
uint32_t tFaseTemp = 0, tUltimaTemp = 0;
uint8_t fallosTemp = 0;
uint32_t lecturasTemp = 0;
Historial<3> ultimasTemps;

// ---------- AD8232 ----------
const int kAnilloEcg = 1024;  // 4 s a 250 Hz
MuestraEcg anilloEcg[kAnilloEcg];
std::atomic<uint32_t> escritasEcg{0};
uint32_t leidasEcg = 0;
uint8_t pinEcgSalida, pinEcgLoMas, pinEcgLoMenos;
std::atomic<bool> moduloEcg{false};
// Batería (bateria.h): la lee esta misma tarea, una vez por segundo. Si la leyera el loop, la tarea del ECG
// podía interrumpirlo con el ADC1 tomado y su lectura fallaba (una muestra en 0: un pico falso en el trazo).
int8_t pinBateria = -1;
// Sin calibración de fábrica (eFuse), analogReadMilliVolts del core 3.x devuelve 0 siempre: se usa la
// lectura cruda con la recta por defecto (MedidorBateria::mvDesdeCrudo11db)
bool bateriaSinCalibracion = false;
const char* calibracionAdc = "sin leer";
std::atomic<int> mvBateria{-1};
std::atomic<uint32_t> lecturasBateria{0};

// En el ESP32 clásico, los GPIO 34 a 39 son solo entrada y no tienen resistencias internas: pedírselas
// no hace nada y ESP-IDF imprime un error en cada intento.
bool tienePull(uint8_t pin) { return GPIO_IS_VALID_OUTPUT_GPIO(pin); }

// ¿Hay un AD8232 manejando LO+ y LO-? Un módulo conectado fija su nivel (alto sin electrodos, bajo
// con electrodos) y no le afectan las resistencias internas del ESP32. Un pin al aire las sigue:
// si al cambiar de pull-down a pull-up cambia la lectura, no hay módulo (o falta un cable).
// Solo se prueban los pines con resistencias (en el DevKit, LO+; LO- está en GPIO35).
bool moduloResponde() {
  const bool mas = tienePull(pinEcgLoMas), menos = tienePull(pinEcgLoMenos);
  if (mas) pinMode(pinEcgLoMas, INPUT_PULLDOWN);
  if (menos) pinMode(pinEcgLoMenos, INPUT_PULLDOWN);
  delayMicroseconds(30);
  const int bajoMas = digitalRead(pinEcgLoMas), bajoMenos = digitalRead(pinEcgLoMenos);
  if (mas) pinMode(pinEcgLoMas, INPUT_PULLUP);
  if (menos) pinMode(pinEcgLoMenos, INPUT_PULLUP);
  delayMicroseconds(30);
  return (!mas || bajoMas == digitalRead(pinEcgLoMas)) && (!menos || bajoMenos == digitalRead(pinEcgLoMenos));
}

void tareaEcg(void*) {
  TickType_t ultimo = xTaskGetTickCount();
  uint8_t cuentaSuelto = 0, cuentaPuesto = 0;
  bool conectados = false;
  uint16_t ciclos = 249;
  bool anterior = false;
  for (;;) {
    vTaskDelayUntil(&ultimo, pdMS_TO_TICKS(4));  // 250 Hz exactos
    if (++ciclos == 250) {  // una vez por segundo; dos resultados iguales seguidos para cambiar
      ciclos = 0;
      const bool presente = moduloResponde();
      if (presente == anterior) moduloEcg = presente;
      anterior = presente;
      if (pinBateria >= 0) {  // ~8 × 20 µs: el ECG apenas se corre en este ciclo
        uint32_t suma = 0;
        if (bateriaSinCalibracion) {
          for (int k = 0; k < 8; k++) suma += analogRead(pinBateria);
          mvBateria = MedidorBateria::mvDesdeCrudo11db((int)(suma / 8));
        } else {
          for (int k = 0; k < 8; k++) suma += analogReadMilliVolts(pinBateria);
          mvBateria = (int)(suma / 8);
        }
        lecturasBateria++;
      }
    }
    const bool suelto = digitalRead(pinEcgLoMas) == HIGH || digitalRead(pinEcgLoMenos) == HIGH;
    if (suelto) {
      cuentaPuesto = 0;
      if (conectados && ++cuentaSuelto >= 13) conectados = false;  // 50 ms seguidos
    } else {
      cuentaSuelto = 0;
      if (!conectados && ++cuentaPuesto >= 63) conectados = true;  // 250 ms: el AD8232 se asienta
    }
    const uint32_t i = escritasEcg.load(std::memory_order_relaxed);
    anilloEcg[i % kAnilloEcg] = {(uint16_t)analogRead(pinEcgSalida), conectados};
    escritasEcg.store(i + 1, std::memory_order_release);
  }
}

}  // namespace

bool i2cPresente(TwoWire& bus, uint8_t direccion) {
  bus.beginTransmission(direccion);
  return bus.endTransmission() == 0;
}

bool i2cLineaEnAlto(uint8_t pin) {
  pinMode(pin, INPUT_PULLUP);
  delayMicroseconds(50);
  return digitalRead(pin) == HIGH;
}

void i2cLiberarBus(uint8_t sda, uint8_t scl) {
  pinMode(sda, INPUT_PULLUP);
  pinMode(scl, OUTPUT_OPEN_DRAIN);
  digitalWrite(scl, HIGH);
  for (int i = 0; i < 9 && digitalRead(sda) == LOW; i++) {  // hasta 9 pulsos: el esclavo suelta SDA
    digitalWrite(scl, LOW);
    delayMicroseconds(5);
    digitalWrite(scl, HIGH);
    delayMicroseconds(5);
  }
  pinMode(sda, OUTPUT_OPEN_DRAIN);  // condición de STOP: SDA sube con SCL en alto
  digitalWrite(sda, LOW);
  delayMicroseconds(5);
  digitalWrite(sda, HIGH);
  delayMicroseconds(5);
}

void i2cEscanear(TwoWire& bus, char* buf, size_t tam) {
  size_t n = 0;
  buf[0] = 0;
  for (uint8_t dir = 0x08; dir < 0x78; dir++) {
    if (!i2cPresente(bus, dir)) continue;
    const int k = snprintf(buf + n, tam - n, "%s0x%02X", n ? " " : "", dir);
    if (k < 0 || (size_t)k >= tam - n) break;
    n += (size_t)k;
  }
  if (n == 0) snprintf(buf, tam, "ninguno");
}

// ============================ MAX30102 ============================
bool ppgIniciar(TwoWire& bus, uint8_t corrienteLed, int rangoAdc) {
  busPpg = &bus;
  if (!max30102.begin(bus, 400000)) return false;
  // brillo, promedio de 4, modo rojo+IR, 400 muestras/s, pulso de 411 µs (18 bits), rango del ADC
  max30102.setup(corrienteLed, 4, 2, 400, 411, rangoAdc);
  return true;
}

int ppgLeer(uint32_t* ir, uint32_t* rojo, int max, uint8_t* perdidas) {
  TwoWire& bus = *busPpg;
  const uint8_t escritura = leerRegistro(bus, kDirPpg, kFifoEscritura);
  const uint8_t desborde = leerRegistro(bus, kDirPpg, kFifoDesborde);
  const uint8_t lectura = leerRegistro(bus, kDirPpg, kFifoLectura);
  int n = (escritura - lectura) & 0x1F;
  if (n == 0 && desborde > 0) n = 32;  // FIFO lleno: los punteros coinciden
  *perdidas = desborde;
  if (n > max) n = max;

  int leidas = 0;
  while (leidas < n) {
    uint8_t b[120];  // 20 muestras x 6 bytes: cabe en el búfer de Wire (128)
    const int bloque = (n - leidas) > 20 ? 20 : (n - leidas);
    if (!leerBloque(bus, kDirPpg, kFifoDatos, b, (uint8_t)(bloque * 6))) break;
    for (int i = 0; i < bloque; i++) {
      const uint8_t* m = b + i * 6;  // LED1 (rojo) y luego LED2 (IR), 3 bytes cada uno
      rojo[leidas] = (((uint32_t)m[0] << 16) | ((uint32_t)m[1] << 8) | m[2]) & 0x3FFFF;
      ir[leidas] = (((uint32_t)m[3] << 16) | ((uint32_t)m[4] << 8) | m[5]) & 0x3FFFF;
      leidas++;
    }
  }
  return leidas;
}

// ============================ Acelerómetro ============================
bool acelIniciar(TwoWire& bus) {
  busAcel = &bus;
  diagnosticoAcel[0] = '\0';
  for (uint8_t dir : {(uint8_t)0x68, (uint8_t)0x69}) {  // AD0 a GND (lo normal en el GY-521) o a 3V3
    if (!i2cPresente(bus, dir)) continue;
    if (iniciarMpu(bus, dir)) {
      modeloAcel = ModeloAcel::Mpu6050;
      dirAcel = dir;
      return true;
    }
    // Responde en el bus pero no se pudo usar: el WHO_AM_I dice qué chip es (o si falló la configuración)
    const uint8_t quienSoy = leerRegistro(bus, dir, kWhoAmI);
    snprintf(diagnosticoAcel, sizeof diagnosticoAcel, "0x%02X responde, WHO_AM_I=0x%02X (%s)", dir, quienSoy,
             esMpu(quienSoy) ? "fallo al configurarlo" : "chip no reconocido");
  }
  if (iniciarAdxl(bus)) {
    modeloAcel = ModeloAcel::Adxl345;
    dirAcel = kDirAdxl;
    return true;
  }
  modeloAcel = ModeloAcel::Ninguno;
  return false;
}

int acelLeer(float* ax, float* ay, float* az, int max) {
  switch (modeloAcel) {
    case ModeloAcel::Mpu6050:
      return leerMpu(*busAcel, dirAcel, ax, ay, az, max);
    case ModeloAcel::Adxl345:
      return leerAdxl(*busAcel, ax, ay, az, max);
    default:
      return 0;
  }
}

ModeloAcel acelModelo() { return modeloAcel; }

const char* acelDiagnostico() { return diagnosticoAcel; }

const char* acelNombre() {
  switch (modeloAcel) {
    case ModeloAcel::Mpu6050:
      return "MPU6050";
    case ModeloAcel::Adxl345:
      return "ADXL345";
    default:
      return "acelerometro";
  }
}

// ============================ DS18B20 ============================
void tempIniciar(uint8_t pin) {
  static OneWire bus(pin);
  static DallasTemperature sensor(&bus);
  ds18b20 = &sensor;
  ds18b20->setWaitForConversion(false);
}

void tempActualizar(uint32_t ahora) {
  if (ds18b20 == nullptr) return;
  switch (faseTemp) {
    case FaseTemp::Buscar:  // sin sonda: se busca cada 3 s (se puede conectar en caliente)
      if (!tempPrimeraBusqueda && ahora - tFaseTemp < 3000) return;
      tempPrimeraBusqueda = false;
      tFaseTemp = ahora;
      ds18b20->begin();
      if (ds18b20->getAddress(direccionTemp, 0)) {
        ds18b20->setResolution(direccionTemp, 12);
        ds18b20->setWaitForConversion(false);
        tempEsta = true;
        fallosTemp = 0;
        faseTemp = FaseTemp::Solicitar;
      }
      break;

    case FaseTemp::Solicitar:
      if (ahora - tFaseTemp < 1000) return;
      ds18b20->requestTemperaturesByAddress(direccionTemp);
      tFaseTemp = ahora;
      faseTemp = FaseTemp::Convertir;
      break;

    case FaseTemp::Convertir: {
      if (ahora - tFaseTemp < 760) return;  // 12 bits: 750 ms de conversión
      const float t = ds18b20->getTempC(direccionTemp);
      tFaseTemp = ahora;
      faseTemp = FaseTemp::Solicitar;
      if (t == DEVICE_DISCONNECTED_C || t < -55 || t > 125) {
        if (++fallosTemp >= 3) {  // se desconectó
          tempEsta = tempOk = false;
          ultimasTemps.limpiar();
          faseTemp = FaseTemp::Buscar;
        }
        return;
      }
      if (t == 85.0f) return;  // valor de encendido del DS18B20: no hubo conversión
      fallosTemp = 0;
      ultimasTemps.agregar(t);
      celsius = ultimasTemps.medianaUltimos(3);
      lecturasTemp++;
      tempOk = true;
      tUltimaTemp = ahora;
      break;
    }
  }
  if (tempOk && ahora - tUltimaTemp > 10000) tempOk = false;
}

bool tempPresente() { return tempEsta; }
bool tempValida() { return tempOk; }
float tempCelsius() { return celsius; }
uint32_t tempLecturas() { return lecturasTemp; }

// ============================ AD8232 ============================
void ecgIniciar(uint8_t pinSalida, uint8_t pinLoMas, uint8_t pinLoMenos) {
  pinEcgSalida = pinSalida;
  pinEcgLoMas = pinLoMas;
  pinEcgLoMenos = pinLoMenos;
  // Pull-up: si se suelta el cable de LO+/LO-, se ve como "electrodos desconectados" y no como ruido.
  // Un pin sin resistencias internas (GPIO35 en el DevKit) necesita una de 10 kΩ externa a 3V3.
  pinMode(pinLoMas, tienePull(pinLoMas) ? INPUT_PULLUP : INPUT);
  pinMode(pinLoMenos, tienePull(pinLoMenos) ? INPUT_PULLUP : INPUT);
  pinMode(pinSalida, INPUT);
  analogReadResolution(12);
  analogRead(pinSalida);  // configura el canal (el core 3.x no acepta la atenuación de un pin sin configurar)
  analogSetPinAttenuation(pinSalida, ADC_11db);  // 0–3,1 V: la salida del AD8232 reposa en ~1,65 V
  // Núcleo 1 con más prioridad que el loop: interrumpe unos µs cada 4 ms, aun mientras se dibuja
  xTaskCreatePinnedToCore(tareaEcg, "ecg", 3072, nullptr, 5, nullptr, 1);
}

bool ecgModuloPresente() { return moduloEcg; }

void bateriaIniciar(int8_t pin) {
  if (pin < 0) return;
  pinMode(pin, INPUT);
  analogRead(pin);  // configura el canal antes de fijarle la atenuación
  analogSetPinAttenuation(pin, ADC_11db);  // hasta ~3,1 V: la batería llena da 2,1 V en el pin
#if CONFIG_IDF_TARGET_ESP32
  adc_cali_line_fitting_efuse_val_t cal;
  if (adc_cali_scheme_line_fitting_check_efuse(&cal) != ESP_OK) cal = ADC_CALI_LINE_FITTING_EFUSE_VAL_DEFAULT_VREF;
  bateriaSinCalibracion = cal == ADC_CALI_LINE_FITTING_EFUSE_VAL_DEFAULT_VREF;
  calibracionAdc = cal == ADC_CALI_LINE_FITTING_EFUSE_VAL_EFUSE_TP     ? "de fabrica (dos puntos)"
                   : cal == ADC_CALI_LINE_FITTING_EFUSE_VAL_EFUSE_VREF ? "de fabrica (Vref)"
                                                                       : "sin calibracion de fabrica: Vref 1100 mV por defecto";
#else
  calibracionAdc = "de fabrica";
#endif
  pinBateria = pin;
}

const char* bateriaCalibracionAdc() { return calibracionAdc; }

int bateriaMvPin() { return mvBateria; }

uint32_t bateriaLecturas() { return lecturasBateria; }

int ecgLeer(MuestraEcg* destino, int max) {
  const uint32_t escritas = escritasEcg.load(std::memory_order_acquire);
  if (escritas - leidasEcg > (uint32_t)(kAnilloEcg - 16)) leidasEcg = escritas - (kAnilloEcg - 16);  // atrasado
  int n = 0;
  while (leidasEcg != escritas && n < max) destino[n++] = anilloEcg[leidasEcg++ % kAnilloEcg];
  return n;
}
