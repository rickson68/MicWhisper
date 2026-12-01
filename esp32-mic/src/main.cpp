/*
 * mic whisper  -  ESP32 DevKit V1 + MAX4466  ->  WebSocket        (v4, core ESP32 2.x)
 *
 * Ligação:  MAX4466 VCC -> 3V3 | GND -> GND | OUT -> GPIO34 (ADC1_CH6)
 *
 * Formato do PACKET (binário, 1 frame WebSocket por packet):
 *   - 20 ms de áudio = 320 amostras
 *   - PCM signed 16-bit little-endian, mono, 16 kHz, SEM header WAV
 *   - 640 bytes por packet
 *
 * Biblioteca: "WebSockets" by Markus Sattler (links2004)
 *
 * Dois modos de amostragem (escolha em USE_I2S_ADC):
 *   0 = TIMER de hardware a 16 kHz + adc1_get_raw()   (padrão; é o que gerou voz antes,
 *       mas agora com a leitura rápida do driver nativo em vez de analogRead)
 *   1 = ADC por DMA via I2S (I2S_MODE_ADC_BUILT_IN)
 *
 * O [STAT] do Serial mostra a taxa real de amostras e a faixa do ADC (min/max).
 *   - taxa_real deve ficar ~16000 Hz
 *   - adc deve oscilar em torno de ~2000 em silêncio e abrir mais quando você fala
 */

#define USE_I2S_ADC   0

#include <Arduino.h>
#include <WiFi.h>
#include <WebSocketsClient.h>
#include "driver/adc.h"
#if USE_I2S_ADC
#include "driver/i2s.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "secrets.h"


#define MIC_ADC_CHANNEL      ADC1_CHANNEL_6    // GPIO34
#define SAMPLE_RATE_HZ       16000
#define PACKET_MS            100
#define SAMPLES_PER_PACKET   (SAMPLE_RATE_HZ * PACKET_MS / 1000)   // 320
#define PACKET_BYTES         (SAMPLES_PER_PACKET * sizeof(int16_t)) // 640
#define PACKET_POOL          16                                    // 16 x 20 ms = 320 ms de folga

// Modo timer: 2 MHz / 125 ticks = 16 kHz exatos (62,5 us)
#define TIMER_BASE_HZ        2000000UL
#define TIMER_ALARM_TICKS    (TIMER_BASE_HZ / SAMPLE_RATE_HZ)

// Modo I2S: fator de decimação (1 = I2S já entrega 16 kHz; se a taxa_real vier ~32000, use 2)
#define ADC_DECIM            1
#define I2S_PORT             I2S_NUM_0
#define DMA_READ_SAMPLES     320

// ======================= ESTADO GLOBAL =======================
static int16_t packets[PACKET_POOL][SAMPLES_PER_PACKET];
static QueueHandle_t freeQ  = nullptr;   // índices de packets livres
static QueueHandle_t readyQ = nullptr;   // índices de packets prontos para enviar
static TaskHandle_t  samplerHandle = nullptr;

static WebSocketsClient ws;
static volatile bool wsConnected = false;

// Estatísticas de diagnóstico
static volatile uint32_t statSamples = 0;     // amostras geradas
static volatile uint32_t statOverruns = 0;    // amostras atrasadas (timer) / erros de leitura (I2S)
static volatile uint32_t statPoolDrops = 0;   // packets descartados por falta de buffer
static volatile uint32_t statNetDrops = 0;    // packets descartados sem conexão
static volatile uint32_t statSent = 0;        // packets enviados
static volatile int statRawMin = 4095, statRawMax = 0;   // faixa do ADC na janela de 5 s

// ======================= PROCESSAMENTO DA AMOSTRA =======================
// Recebe uma amostra bruta de 12 bits (0..4095), remove DC e monta o packet.
static void pushSample(int raw) {
  static int32_t dc = 2048 << 8;     // estimativa de DC em ponto fixo (8 bits fracionários)
  static int cur = -1;               // packet em preenchimento (-1 = descartando)
  static uint32_t n = SAMPLES_PER_PACKET;  // força aquisição de packet na 1a amostra

  if (raw < statRawMin) statRawMin = raw;
  if (raw > statRawMax) statRawMax = raw;

  // Passa-alta lento: remove o bias de ~VCC/2 do MAX4466
  dc += ((raw << 8) - dc) >> 10;
  int32_t x = ((raw << 8) - dc) >> 4;        // ~ 16 bits com sinal
  if (x > 32767) x = 32767;
  if (x < -32768) x = -32768;

  if (n >= SAMPLES_PER_PACKET) {             // início de packet novo
    n = 0;
    int id;
    if (xQueueReceive(freeQ, &id, 0) == pdTRUE) cur = id;
    else { cur = -1; statPoolDrops++; }      // sem buffer: descarta este packet inteiro
  }

  if (cur >= 0) packets[cur][n] = (int16_t)x;
  n++;
  statSamples++;

  if (n >= SAMPLES_PER_PACKET && cur >= 0) { // packet completo (exatos 20 ms)
    xQueueSend(readyQ, &cur, 0);
    cur = -1;
  }
}

#if !USE_I2S_ADC
// ======================= MODO 0: TIMER + adc1_get_raw =======================
static hw_timer_t *sampleTimer = nullptr;

void IRAM_ATTR onSampleTimer() {
  BaseType_t hpw = pdFALSE;
  vTaskNotifyGiveFromISR(samplerHandle, &hpw);   // contador: não perde ticks
  if (hpw) portYIELD_FROM_ISR();
}

static void taskSampler(void *pv) {
  for (;;) {
    // pdFALSE = consome 1 tick por vez; se vier >1, estamos atrasados
    uint32_t pending = ulTaskNotifyTake(pdFALSE, portMAX_DELAY);
    if (pending > 1) statOverruns += (pending - 1);
    pushSample(adc1_get_raw(MIC_ADC_CHANNEL));   // leitura nativa, bem mais rápida que analogRead
  }
}

static void samplingStart() {
  adc1_config_width(ADC_WIDTH_BIT_12);
  adc1_config_channel_atten(MIC_ADC_CHANNEL, ADC_ATTEN_DB_11);   // 0..~3,3 V
  xTaskCreatePinnedToCore(taskSampler, "sampler", 4096, nullptr, configMAX_PRIORITIES - 1, &samplerHandle, 1);

  sampleTimer = timerBegin(0, 80000000UL / TIMER_BASE_HZ, true);   // prescaler 40 -> 2 MHz
  timerAttachInterrupt(sampleTimer, &onSampleTimer, true);
  timerAlarmWrite(sampleTimer, TIMER_ALARM_TICKS, true);
  timerAlarmEnable(sampleTimer);
}

#else
// ======================= MODO 1: ADC via I2S (DMA) =======================
static void taskSampler(void *pv) {
  static uint16_t buf[DMA_READ_SAMPLES];
  int acc = 0, cnt = 0;

  for (;;) {
    size_t bytesRead = 0;
    esp_err_t r = i2s_read(I2S_PORT, buf, sizeof(buf), &bytesRead, portMAX_DELAY);
    if (r != ESP_OK) { statOverruns++; continue; }

    size_t n = bytesRead / sizeof(uint16_t);
    for (size_t i = 0; i < n; i++) {
      int v = buf[i] & 0x0FFF;               // 12 bits úteis (bits altos trazem o canal)
      acc += v;
      if (++cnt < ADC_DECIM) continue;
      pushSample(acc / ADC_DECIM);
      acc = 0; cnt = 0;
    }
  }
}

static void samplingStart() {
  adc1_config_width(ADC_WIDTH_BIT_12);
  adc1_config_channel_atten(MIC_ADC_CHANNEL, ADC_ATTEN_DB_11);

  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX | I2S_MODE_ADC_BUILT_IN);
  cfg.sample_rate = SAMPLE_RATE_HZ * ADC_DECIM;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;
  cfg.communication_format = (i2s_comm_format_t)I2S_COMM_FORMAT_I2S_LSB;  // formato que não desloca os bits do ADC
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 8;
  cfg.dma_buf_len = DMA_READ_SAMPLES;
  cfg.use_apll = false;
  cfg.tx_desc_auto_clear = false;
  cfg.fixed_mclk = 0;

  ESP_ERROR_CHECK(i2s_driver_install(I2S_PORT, &cfg, 0, nullptr));
  ESP_ERROR_CHECK(i2s_set_adc_mode(ADC_UNIT_1, MIC_ADC_CHANNEL));
  ESP_ERROR_CHECK(i2s_adc_enable(I2S_PORT));

  xTaskCreatePinnedToCore(taskSampler, "sampler", 4096, nullptr, configMAX_PRIORITIES - 1, &samplerHandle, 1);
}
#endif

// ======================= WEBSOCKET =======================
static void onWsEvent(WStype_t type, uint8_t *payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED:
      wsConnected = true;
      Serial.println("[WS] conectado");
      break;
    case WStype_DISCONNECTED:
      wsConnected = false;
      Serial.println("[WS] desconectado");
      break;
    default:
      break;
  }
}

// ======================= TASK DE REDE =======================
static void taskNetwork(void *pv) {
  uint32_t lastLog = millis();
  uint32_t lastSent = 0, lastSamples = 0;

  for (;;) {
    ws.loop();

    int id;
    // Timeout curto para continuar chamando ws.loop() (ping/pong, reconexão)
    if (xQueueReceive(readyQ, &id, pdMS_TO_TICKS(2)) == pdTRUE) {
      if (wsConnected) {
        if (ws.sendBIN((uint8_t *)packets[id], PACKET_BYTES)) statSent++;
        else statNetDrops++;
      } else {
        statNetDrops++;
      }
      xQueueSend(freeQ, &id, 0);                   // devolve o buffer ao pool
    }

    uint32_t now = millis();
    if (now - lastLog >= 5000) {
      float dt = (now - lastLog) / 1000.0f;
      uint32_t sent = statSent, samples = statSamples;
      Serial.printf("[STAT] taxa_real=%.0f Hz (alvo %d) | %.1f pkt/s (alvo %d) | adc min/max=%d/%d | atrasos=%lu | drop_pool=%lu | drop_rede=%lu | rssi=%d\n",
                    (samples - lastSamples) / dt, SAMPLE_RATE_HZ,
                    (sent - lastSent) / dt, 1000 / PACKET_MS,
                    statRawMin, statRawMax,
                    (unsigned long)statOverruns, (unsigned long)statPoolDrops,
                    (unsigned long)statNetDrops, WiFi.RSSI());
      statRawMin = 4095; statRawMax = 0;
      lastSent = sent;
      lastSamples = samples;
      lastLog = now;
    }
  }
}

// ======================= SETUP =======================
static void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);                // desliga power-save: reduz latência/jitter
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf("[WiFi] conectando a %s", WIFI_SSID);
  while (WiFi.status() != WL_CONNECTED) {
    delay(300);
    Serial.print(".");
  }
  Serial.printf("\n[WiFi] OK, IP %s\n", WiFi.localIP().toString().c_str());
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.printf("\n[mic whisper] iniciando (modo %s)\n", USE_I2S_ADC ? "I2S/DMA" : "timer + adc1_get_raw");

  // Filas e pool
  freeQ  = xQueueCreate(PACKET_POOL, sizeof(int));
  readyQ = xQueueCreate(PACKET_POOL, sizeof(int));
  for (int i = 0; i < PACKET_POOL; i++) xQueueSend(freeQ, &i, 0);

  // WiFi + WebSocket
  connectWiFi();
#if WS_USE_SSL
  ws.beginSSL(WS_HOST, WS_PORT, WS_PATH);
#else
  ws.begin(WS_HOST, WS_PORT, WS_PATH);
#endif
  ws.onEvent(onWsEvent);
  ws.setReconnectInterval(2000);
  ws.enableHeartbeat(15000, 3000, 2);

  // Rede no core 0 (junto do WiFi); amostragem no core 1
  xTaskCreatePinnedToCore(taskNetwork, "network", 8192, nullptr, 5, nullptr, 0);
  samplingStart();
}

void loop() {
  vTaskDelete(nullptr);   // tudo roda nas tasks
}