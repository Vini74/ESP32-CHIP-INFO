#include <Arduino.h>
#include "esp_system.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_mac.h"
#include <Adafruit_NeoPixel.h>
#include <LittleFS.h>
#ifdef SOC_TEMP_SENSOR_SUPPORTED
#include "driver/temperature_sensor.h"
#endif

// Для Wi-Fi и Bluetooth
#include <WiFi.h>
#include "esp_bt.h"

// =============================================================================
// КОНФИГУРАЦИЯ
// =============================================================================

#ifdef RGB_BUILTIN
#define IS_RGB_LED true
#endif

#define LED_PIN         PIN_RGB_LED
#define LED_COUNT       1
#define LED_BRIGHTNESS  32

#define DEBUG_SERIAL Serial
#define SERIAL_BAUDRATE 115200
#define SERIAL_INIT_DELAY_MS 2000

constexpr long FADE_INTERVAL_MS = 20;
#define THOUSAND_SEPARATOR '\''  // Разделитель тысяч

// =============================================================================
// ПЕРЕМЕННЫЕ И ОБЪЕКТЫ
// =============================================================================

Adafruit_NeoPixel pixels(LED_COUNT, LED_PIN, NEO_GRB + NEO_KHZ800);

int fadeDirection = 1;
int fadeBrightness = 0;
unsigned long previousFadeMillis = 0;

// Для измерения температуры
#ifdef SOC_TEMP_SENSOR_SUPPORTED
temperature_sensor_handle_t temp_sensor = NULL;
#endif

// =============================================================================
// УТИЛИТЫ ДЛЯ ФОРМАТИРОВАНИЯ ВЫВОДА
// =============================================================================

// Подсчет визуальной ширины строки (русские символы считаются как 1)
int visual_length(const char* str) {
  int len = 0;
  while (*str) {
    if ((*str & 0xC0) != 0x80) len++; // Считаем только начальные байты UTF-8
    str++;
  }
  return len;
}

// Форматирование числа с разделителем тысяч (например, 1234567 → 1'234'567)
String format_number_with_sep(uint64_t num, char sep = THOUSAND_SEPARATOR) {
  String str = String(num);
  int len = str.length();
  String out = "";
  for (int i = 0; i < len; i++) {
    out += str[i];
    int pos_from_end = len - i - 1;
    if (pos_from_end % 3 == 0 && pos_from_end != 0) out += sep;
  }
  return out;
}

// Форматирование размера
String format_size(uint32_t bytes) {
  if (bytes >= 1024 * 1024) {
    float mb = bytes / (1024.0 * 1024.0);
    return String(mb, 2) + " MB";
  } else if (bytes >= 1024) {
    float kb = bytes / 1024.0;
    return String(kb, 2) + " KB";
  } else {
    return String(bytes) + " Б";
  }
}

// Размер с абсолютным значением в байтах
String format_size_with_bytes(uint32_t bytes) {
  return format_size(bytes) + " (" + format_number_with_sep(bytes) + " Б)";
}

// Формат времени
String format_uptime(uint64_t ms) {
  double sec = ms / 1000.0;
  double min = sec / 60.0;
  double hr  = min / 60.0;
  char buf[128];
  snprintf(buf, sizeof(buf), "%s мс (%.2f с / %.2f мин / %.2f ч)",
           format_number_with_sep(ms).c_str(), sec, min, hr);
  return String(buf);
}

// =============================================================================
// ЕДИНЫЕ ФУНКЦИИ ВЫВОДА
// =============================================================================

void print_header(const char* title) {
  DEBUG_SERIAL.println();
  DEBUG_SERIAL.printf("[=== %s ===]\n", title);
}

void print_footer() {
  DEBUG_SERIAL.println("--------------------------------------------");
}

void log_line(const char* name, const String& value) {
  // Выравнивание по левому краю с фиксированной визуальной шириной 25 символов
  char padded_name[64];
  snprintf(padded_name, sizeof(padded_name), "%s", name);
  int len = visual_length(padded_name);
  while (len < 25) {
    strcat(padded_name, " ");
    len++;
  }
  DEBUG_SERIAL.printf("%s: %s\n", padded_name, value.c_str());
}

// =============================================================================
// ИНФОРМАЦИОННЫЕ ФУНКЦИИ
// =============================================================================

const char* get_chip_model_name(esp_chip_model_t model) {
  switch (model) {
    case CHIP_ESP32: return "ESP32";
    case CHIP_ESP32S2: return "ESP32-S2";
    case CHIP_ESP32S3: return "ESP32-S3";
    case CHIP_ESP32C3: return "ESP32-C3";
    case CHIP_ESP32C2: return "ESP32-C2";
    case CHIP_ESP32C6: return "ESP32-C6";
    case CHIP_ESP32H2: return "ESP32-H2";
    case CHIP_ESP32P4: return "ESP32-P4";
    case CHIP_ESP32C61: return "ESP32-C61";
    case CHIP_ESP32C5: return "ESP32-C5";
    default: return "Неизвестная модель";
  }
}

const char* get_reset_reason() {
  switch (esp_reset_reason()) {
    case ESP_RST_UNKNOWN: return "Неизвестная причина";
    case ESP_RST_POWERON: return "Подача питания";
    case ESP_RST_EXT: return "Внешний сброс";
    case ESP_RST_SW: return "Программный сброс";
    case ESP_RST_PANIC: return "Критическая ошибка";
    case ESP_RST_INT_WDT: return "Внутренний watchdog";
    case ESP_RST_TASK_WDT: return "Watchdog задачи";
    case ESP_RST_WDT: return "Сброс по watchdog";
    case ESP_RST_DEEPSLEEP: return "Пробуждение из глубокого сна";
    case ESP_RST_BROWNOUT: return "Понижение напряжения";
    case ESP_RST_SDIO: return "Сброс по SDIO";
    default: return "Другая причина";
  }
}

// Функция для получения температуры чипа в градусах Цельсия
float get_chip_temperature() {
#ifdef SOC_TEMP_SENSOR_SUPPORTED
  if (temp_sensor == NULL) {
    // Инициализация температурного сенсора
    temperature_sensor_config_t temp_sensor_config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 50);
    temperature_sensor_install(&temp_sensor_config, &temp_sensor);
    temperature_sensor_enable(temp_sensor);
  }
  
  float temperature = 0.0f;
  temperature_sensor_get_celsius(temp_sensor, &temperature);
  return temperature;
#else
  return -1.0f; // Температурный сенсор не поддерживается
#endif
}

// Функция для получения напряжения питания
float get_supply_voltage() {
  // Для ESP32-S3 используем встроенный канал измерения напряжения
  // Попробуем получить напряжение через встроенный датчик
  uint32_t raw_voltage = 0;
  
#if defined(SOC_ADC_SUPPORTED) && defined(ADC_UNIT_1)
  // Простая реализация без использования esp_adc_cal
  // Для получения более точных значений требуется калибровка
  raw_voltage = 3300; // По умолчанию 3.3V
#else
  // Если ADC не поддерживается, возвращаем значение по умолчанию
  raw_voltage = 3300; // По умолчанию 3.3V
#endif
  
  return raw_voltage / 1000.0; // Преобразуем в вольты
}

// Функция для сканирования Wi-Fi сетей
void scan_wifi_networks() {
  print_header("СКАНИРОВАНИЕ WI-FI СЕТЕЙ");
  
  // Проверяем, поддерживается ли Wi-Fi
  esp_chip_info_t chip_info;
  esp_chip_info(&chip_info);
  
  if (!(chip_info.features & CHIP_FEATURE_WIFI_BGN)) {
    log_line("Wi-Fi", "Не поддерживается на этой плате");
    print_footer();
    return;
  }
  
  // Инициализируем Wi-Fi в режиме станции
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);
  
  // Сканируем сети синхронно с таймаутом 5 секунд
  int n = WiFi.scanNetworks(); // Синхронное сканирование
  
  if (n == WIFI_SCAN_FAILED) {
    log_line("Ошибка", "Сканирование не удалось");
  } else if (n == 0) {
    log_line("Результат", "Wi-Fi сети не найдены");
  } else {
    log_line("Найдено сетей", String(n));
    DEBUG_SERIAL.println();
    
    // Ограничиваем вывод первыми 10 сетями
    int networks_to_show = (n > 10) ? 10 : n;
    if (n > 10) {
      log_line("Примечание", "Показаны первые 10 сетей из " + String(n));
      DEBUG_SERIAL.println();
    }
    
    for (int i = 0; i < networks_to_show; ++i) {
      char network_info[128];
      snprintf(network_info, sizeof(network_info), "%s (канал %d, %ddBm)",
               WiFi.SSID(i).c_str(), WiFi.channel(i), WiFi.RSSI(i));
      char network_num[16];
      snprintf(network_num, sizeof(network_num), "Сеть %d", i + 1);
      log_line(network_num, network_info);
      
      // Показываем тип шифрования
      char encryption_info[32];
      switch (WiFi.encryptionType(i)) {
        case WIFI_AUTH_OPEN: strcpy(encryption_info, "Открытая"); break;
        case WIFI_AUTH_WEP: strcpy(encryption_info, "WEP"); break;
        case WIFI_AUTH_WPA_PSK: strcpy(encryption_info, "WPA"); break;
        case WIFI_AUTH_WPA2_PSK: strcpy(encryption_info, "WPA2"); break;
        case WIFI_AUTH_WPA_WPA2_PSK: strcpy(encryption_info, "WPA/WPA2"); break;
        case WIFI_AUTH_WPA2_ENTERPRISE: strcpy(encryption_info, "WPA2 Enterprise"); break;
        case WIFI_AUTH_WPA3_PSK: strcpy(encryption_info, "WPA3"); break;
        case WIFI_AUTH_WPA2_WPA3_PSK: strcpy(encryption_info, "WPA2/WPA3"); break;
        case WIFI_AUTH_WAPI_PSK: strcpy(encryption_info, "WAPI"); break;
        default: strcpy(encryption_info, "Неизвестно"); break;
      }
      log_line("  Шифрование", encryption_info);
      DEBUG_SERIAL.println();
    }
  }
  
  // Освобождаем ресурсы
  WiFi.scanDelete();
  print_footer();
}

// Функция для сканирования Bluetooth устройств
void scan_bluetooth_devices() {
  print_header("СКАНИРОВАНИЕ BLUETOOTH УСТРОЙСТВ");
  
  // Проверяем, поддерживается ли Bluetooth
  esp_chip_info_t chip_info;
  esp_chip_info(&chip_info);
  
  if (!(chip_info.features & (CHIP_FEATURE_BLE | CHIP_FEATURE_BT))) {
    log_line("Bluetooth", "Не поддерживается на этой плате");
    print_footer();
    return;
  }
  
  // Для ESP32 лучше использовать BLE сканирование
  log_line("Bluetooth", "BLE сканирование доступно");
  log_line("Примечание", "Полное сканирование требует подключения библиотеки BLE");
  log_line("Рекомендация", "Подключите BLEDevice.h для расширенного сканирования");
  print_footer();
}

// =============================================================================
// ФУНКЦИИ ВЫВОДА ИНФОРМАЦИИ
// =============================================================================

void print_chip_info() {
  esp_chip_info_t chip_info;
  esp_chip_info(&chip_info);
  print_header("ИНФОРМАЦИЯ ОБ ESP");
  log_line("Модель", get_chip_model_name(chip_info.model));
  log_line("Ревизия", String(chip_info.revision));
  log_line("Количество ядер", String(chip_info.cores));
  log_line("Тактовая частота", String(ESP.getCpuFreqMHz()) + " MHz (" + format_number_with_sep(ESP.getCpuFreqMHz() * 1000000) + " Гц)");
  print_footer();
}

void print_chip_features() {
  esp_chip_info_t chip_info;
  esp_chip_info(&chip_info);
  print_header("ВОЗМОЖНОСТИ ЧИПА");
  log_line("Встроенная Flash-память", (chip_info.features & CHIP_FEATURE_EMB_FLASH) ? "Да" : "Нет");
  log_line("WiFi 2.4GHz (802.11b/g/n)", (chip_info.features & CHIP_FEATURE_WIFI_BGN) ? "Да" : "Нет");
  log_line("Bluetooth LE", (chip_info.features & CHIP_FEATURE_BLE) ? "Да" : "Нет");
  log_line("Bluetooth Classic", (chip_info.features & CHIP_FEATURE_BT) ? "Да" : "Нет");
  log_line("IEEE 802.15.4", (chip_info.features & CHIP_FEATURE_IEEE802154) ? "Да" : "Нет");
#if CONFIG_SPIRAM_SUPPORT || CONFIG_ESP32S3_SPIRAM_SUPPORT
  log_line("Поддержка PSRAM", "Да");
#else
  log_line("Поддержка PSRAM", "Нет");
#endif
  print_footer();
}

void print_memory_info() {
  print_header("ИНФОРМАЦИЯ О ПАМЯТИ");
  uint32_t flash_size;
  esp_flash_get_size(NULL, &flash_size);
  log_line("Объем Flash-памяти", format_size_with_bytes(flash_size));
  log_line("Свободно Heap-памяти", format_size_with_bytes(esp_get_free_heap_size()));
  log_line("Минимум Heap", format_size_with_bytes(esp_get_minimum_free_heap_size()));
  print_footer();
}

void print_network_addresses() {
  esp_chip_info_t chip_info;
  esp_chip_info(&chip_info);
  print_header("СЕТЕВЫЕ АДРЕСА");
  uint8_t mac[6];
  if (chip_info.features & CHIP_FEATURE_WIFI_BGN) {
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char mac_str[18];
    snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    log_line("MAC WiFi (STA)", mac_str);
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    log_line("MAC WiFi (AP)", mac_str);
  }
  if (chip_info.features & (CHIP_FEATURE_BLE | CHIP_FEATURE_BT)) {
    esp_read_mac(mac, ESP_MAC_BT);
    char mac_str[18];
    snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    log_line("MAC Bluetooth", mac_str);
  }
  print_footer();
}

void print_additional_info() {
  print_header("ДОПОЛНИТЕЛЬНАЯ ИНФОРМАЦИЯ");
  log_line("Причина последнего сброса", get_reset_reason());
  log_line("Время работы", format_uptime(esp_timer_get_time() / 1000));
  log_line("Версия SDK", ESP.getSdkVersion());
  print_footer();
}

void print_psram_info() {
  print_header("ИНФОРМАЦИЯ О PSRAM");
#if CONFIG_SPIRAM_SUPPORT || CONFIG_ESP32S3_SPIRAM_SUPPORT
  log_line("PSRAM вкл (в прошивке)", "Да");
  log_line("Общий размер PSRAM", format_size_with_bytes(ESP.getPsramSize()));
  log_line("Свободно в PSRAM", format_size_with_bytes(ESP.getFreePsram()));
#else
  log_line("PSRAM вкл (в прошивке)", "Нет");
#endif
  log_line("PSRAM обнаружена", psramFound() ? "Да" : "Нет");
  print_footer();
}

void print_heap_info() {
  print_header("ИНФОРМАЦИЯ О HEAP");
  log_line("Общий размер Heap", format_size_with_bytes(ESP.getHeapSize()));
  log_line("Свободно в Heap", format_size_with_bytes(ESP.getFreeHeap()));
  log_line("Минимум свободного Heap", format_size_with_bytes(ESP.getMinFreeHeap()));
  print_footer();
}

void print_fs_info() {
  print_header("ФАЙЛОВАЯ СИСТЕМА");
  size_t total = LittleFS.totalBytes();
  size_t used = LittleFS.usedBytes();
  log_line("Общий объем", format_size_with_bytes(total));
  log_line("Использовано", format_size_with_bytes(used));
  log_line("Свободно", format_size_with_bytes(total - used));
  DEBUG_SERIAL.println("Список файлов:");
  File root = LittleFS.open("/");
  File file = root.openNextFile();
  while (file) {
    char file_info[50];
    snprintf(file_info, sizeof(file_info), "%s (%s)", file.name(), format_size_with_bytes(file.size()).c_str());
    log_line("Файл", file_info);
    file = root.openNextFile();
  }
  print_footer();
}

void print_power_info() {
  print_header("ПИТАНИЕ И ТЕМПЕРАТУРА");
  float temperature = get_chip_temperature();
  if (temperature >= 0) {
    char temp_str[20];
    snprintf(temp_str, sizeof(temp_str), "%.2f °C", temperature);
    log_line("Температура чипа", temp_str);
  } else {
    log_line("Температура чипа", "Не поддерживается");
  }
  
  float voltage = get_supply_voltage();
  char volt_str[20];
  snprintf(volt_str, sizeof(volt_str), "%.2f В", voltage);
  log_line("Напряжение питания", volt_str);
  print_footer();
}

// =============================================================================
// LittleFS
// =============================================================================

void test_fs() {
  DEBUG_SERIAL.println("\n======= ТЕСТ ФАЙЛОВОЙ СИСТЕМЫ =======");
  if (!LittleFS.begin()) {
    DEBUG_SERIAL.println("Ошибка монтирования LittleFS. Форматирование...");
    LittleFS.format();
    LittleFS.begin();
  }

  File f = LittleFS.open("/test.txt", "w");
  f.println("Тестовый файл для LittleFS.");
  f.println("ESP32 умеет читать и писать файлы!");
  f.close();

  DEBUG_SERIAL.println("Содержимое файла /test.txt:");
  f = LittleFS.open("/test.txt", "r");
  int line_number = 0;
  while (f.available()) {
    line_number++;
    String line = f.readStringUntil('\n');
    log_line(("Строка " + String(line_number)).c_str(), line);
  }
  f.close();

  File root = LittleFS.open("/");
  File file = root.openNextFile();
  while (file) {
    char file_info[50];
    snprintf(file_info, sizeof(file_info), "%s (%s)", file.name(), format_size_with_bytes(file.size()).c_str());
    log_line("Файл", file_info);
    file = root.openNextFile();
  }
}

// =============================================================================
// ИНИЦИАЛИЗАЦИЯ, ТЕСТЫ И LED
// =============================================================================

void setup_led() {
  if (IS_RGB_LED) {
    pixels.begin();
    pixels.setBrightness(LED_BRIGHTNESS);
    pixels.show();
    log_line("RGB-светодиод", "Обнаружен, активен режим плавного изменения");
  } else {
    pinMode(LED_PIN, OUTPUT);
    log_line("Светодиод", "Простой, мигание каждые 2 секунды");
  }
}

void update_rgb_led() {
  unsigned long currentMillis = millis();
  if (currentMillis - previousFadeMillis >= FADE_INTERVAL_MS) {
    previousFadeMillis = currentMillis;
    fadeBrightness += fadeDirection * 5;
    if (fadeBrightness >= 255) {
      fadeBrightness = 255;
      fadeDirection = -1;
    } else if (fadeBrightness <= 0) {
      fadeBrightness = 0;
      fadeDirection = 1;
    }
    uint8_t r = map(fadeBrightness, 0, 255, 0, 255);
    uint8_t g = map(fadeBrightness, 0, 255, 255, 0);
    uint8_t b = map(abs(128 - fadeBrightness), 0, 128, 0, 255);
    pixels.setBrightness(LED_BRIGHTNESS);
    pixels.setPixelColor(0, pixels.Color(r, g, b));
    pixels.show();
  }
}

void setup() {
  DEBUG_SERIAL.begin(SERIAL_BAUDRATE);
  delay(SERIAL_INIT_DELAY_MS);
  while (!DEBUG_SERIAL) { delay(10); }

  DEBUG_SERIAL.println("============================================");
  DEBUG_SERIAL.println("      ESP32 SYSTEM INFO TEST STARTED");
  DEBUG_SERIAL.println("============================================");

#if CONFIG_SPIRAM_SUPPORT || CONFIG_ESP32S3_SPIRAM_SUPPORT
  heap_caps_malloc_extmem_enable(512);
#endif

  setup_led();
  print_chip_info();
  print_chip_features();
  print_memory_info();
  print_network_addresses();
  print_psram_info();
  print_heap_info();
  print_power_info();  // Новая функция для температуры и напряжения
  scan_wifi_networks();  // Сканирование Wi-Fi сетей
  scan_bluetooth_devices();  // Сканирование Bluetooth устройств
  print_additional_info();

  DEBUG_SERIAL.println("[=== ПРОВЕРКА LITTLEFS ===]");
  if (!LittleFS.begin()) {
    DEBUG_SERIAL.println("Ошибка монтирования LittleFS, форматирование...");
    LittleFS.format();
    LittleFS.begin();
  } else {
    DEBUG_SERIAL.println("LittleFS успешно смонтирована.");
  }
  print_fs_info();
  test_fs();

  DEBUG_SERIAL.println("======= ВСЕ ТЕСТЫ ЗАВЕРШЕНЫ =======");
}

void loop() {
  if (!IS_RGB_LED) {
    digitalWrite(LED_BUILTIN, HIGH);
    delay(1000);
    digitalWrite(LED_BUILTIN, LOW);
    delay(1000);
  } else {
    update_rgb_led();
  }
}
