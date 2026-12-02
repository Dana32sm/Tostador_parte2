#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/spi_master.h"
#include "config_pines.h"
#include "shared_resources.h"
#include "i2c_bus.h"
#include "ds3231.h"
#include "termocuplas.h"
#include "sd_logger.h"
#include "serial_logger.h"
#include "oled_display.h"
#include "roast_control.h"
#include "web_server.h"
#include "mqtt_client.h"
#include <string.h>
#include "mqtt_client.h"
#include "nvs.h"




static const char *TAG = "MAIN";


/* Prioridades: lectura de sensores y guardado en SD son la prioridad
 * del sistema. RTC es intermedio (lo necesita el sensor). Serial y
 * OLED son las de menor prioridad: informativas, no críticas. */
#define PRIO_SENSOR  6
#define PRIO_SD      6
#define PRIO_RTC     5
#define PRIO_SERIAL  3
#define PRIO_OLED    2
#define PRIO_MQTT    3

/* Ajusta la IP a la de tu Raspberry Pi 3 */
#define MQTT_BROKER_URI  "mqtt://192.168.128.70:1883"
#define MQTT_TOPIC_BASE  "tostador"


static esp_err_t spi_bus_init(void)
{
    spi_bus_config_t bus_cfg = {
        .mosi_io_num     = PIN_NUM_MOSI,
        .miso_io_num     = PIN_NUM_MISO,
        .sclk_io_num     = PIN_NUM_CLK,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = 4000,
    };
    return spi_bus_initialize(SPI_HOST_ID, &bus_cfg, SPI_DMA_CH_AUTO);
}

static esp_mqtt_client_handle_t s_mqtt;
static TaskHandle_t s_mqtt_task;
static volatile bool s_mqtt_ok = false;
static volatile int  s_ack_id  = -1;
static uint32_t      s_off     = 0;   /* byte del CSV hasta donde la Pi ya confirmó */

static void mqtt_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        s_mqtt_ok = true;
        ESP_LOGI(TAG, "MQTT conectado al broker");
        break;
    case MQTT_EVENT_DISCONNECTED:
        s_mqtt_ok = false;
        ESP_LOGW(TAG, "MQTT desconectado: los datos siguen en la SD");
        break;
    case MQTT_EVENT_PUBLISHED:
        s_ack_id = ((esp_mqtt_event_handle_t)data)->msg_id;
        if (s_mqtt_task) xTaskNotifyGive(s_mqtt_task);
        break;
    default:
        break;
    }
}

static uint32_t cursor_cargar(void)
{
    nvs_handle_t h; uint32_t v = 0;
    if (nvs_open("tostador", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u32(h, "mqtt_off", &v);
        nvs_close(h);
    }
    return v;
}

static void cursor_guardar(uint32_t v)
{
    nvs_handle_t h;
    if (nvs_open("tostador", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u32(h, "mqtt_off", v);
        nvs_commit(h);
        nvs_close(h);
    }
}

/* Publica una línea del CSV (QoS 1) y espera el PUBACK. true = confirmada
 * (o línea que se debe saltar, como el encabezado). */
static bool mqtt_enviar_linea(const char *linea)
{
    if (strncmp(linea, "id,", 3) == 0) return true;          /* encabezado */
    const char *coma = strchr(linea, ',');
    if (!coma || coma == linea) return true;                 /* línea rara */
    char tipo = *(coma - 1);                                 /* 'C' o 'T' */
    if (tipo != 'C' && tipo != 'T') return true;             /* formato viejo */

    const char *topic = (tipo == 'T') ? MQTT_TOPIC_BASE "/tambor"
                                      : MQTT_TOPIC_BASE "/cafe";
    s_ack_id = -1;
    int id = esp_mqtt_client_publish(s_mqtt, topic, linea, 0, 1, 0);
    if (id < 0) return false;

    TickType_t fin = xTaskGetTickCount() + pdMS_TO_TICKS(2000);
    while (s_ack_id != id) {
        TickType_t ahora = xTaskGetTickCount();
        if ((int32_t)(fin - ahora) <= 0) return false;       /* sin confirmación */
        ulTaskNotifyTake(pdTRUE, fin - ahora);
    }
    return true;
}

static void vTaskMqtt(void *pv)
{
    char linea[160];
    uint64_t last_ts[2] = {0, 0};   /* solo para el modo sin SD */
    int pend = 0;                   /* confirmadas desde el último guardado del cursor */

    s_off = cursor_cargar();

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (!s_mqtt_ok) continue;

        if (sd_logger_disponible()) {
            /* La SD es la cola: se envía todo lo que la Pi aún no confirmó */
            uint32_t sig = s_off;
            int r = 0;
            while (s_mqtt_ok && (r = sd_logger_leer_linea(&sig, linea, sizeof(linea))) == 1) {
                if (!mqtt_enviar_linea(linea)) {             /* sin ACK: reintenta luego */
                    vTaskDelay(pdMS_TO_TICKS(3000));
                    break;
                }
                s_off = sig;
                if (++pend >= 20) { cursor_guardar(s_off); pend = 0; }
            }
            if (r == 0 && pend > 0) { cursor_guardar(s_off); pend = 0; }   /* al día */
        } else {
            /* Sin SD: modo en vivo, sin respaldo */
            for (int id = 0; id < 2; id++) {
                datalog_entry_t d;
                if (!shared_get_ultimo((sensor_id_t)id, &d)) continue;
                if (d.timestamp_ms == last_ts[id]) continue;
                last_ts[id] = d.timestamp_ms;
                datalog_format_csv(linea, sizeof(linea), &d);
                mqtt_enviar_linea(linea);
            }
        }
    }
}

static void mqtt_start(void)
{
    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = MQTT_BROKER_URI,
        .session.keepalive  = 15,     /* detecta la caída de la red en ~15 s */
    };
    s_mqtt = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(s_mqtt, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_mqtt);
    xTaskCreate(vTaskMqtt, "mqtt_task", 6144, NULL, PRIO_MQTT, &s_mqtt_task);
}


void app_main(void)
{
    if (!shared_resources_init()) {
        ESP_LOGE(TAG, "No se pudieron crear mutex/colas");
        return;
    }


    /* --- Bus I2C: DS3231 + OLED --- */
    ESP_ERROR_CHECK(i2c_bus_init());
    ESP_ERROR_CHECK(ds3231_init());
    ESP_ERROR_CHECK(oled_display_init());


    /* --- Bus SPI: MAX6675 (con mux CD4052) + microSD --- */
    ESP_ERROR_CHECK(spi_bus_init());
    ESP_ERROR_CHECK(termocuplas_init());
    ESP_ERROR_CHECK(roast_control_init());


    if (sd_logger_init() != ESP_OK) {
        ESP_LOGW(TAG, "Continuando sin SD: los datos solo saldrán por serial/OLED");
    }


    /* --- Tareas --- */
    xTaskCreate(vTaskSensorTermocuplas,"sensor_task", 4096, NULL, PRIO_SENSOR, NULL);
    xTaskCreate(vTaskSdWriter,"sd_task",     6144, NULL, PRIO_SD,     NULL);
    xTaskCreate(vTaskRtc, "rtc_task",    3072, NULL, PRIO_RTC,    NULL);
    xTaskCreate(vTaskSerialSender,"serial_task", 3072, NULL, PRIO_SERIAL, NULL);
    xTaskCreate(vTaskOled,    "oled_task",   4096, NULL, PRIO_OLED,   NULL);
    xTaskCreate(vTaskRoast,  "roast_task", 3072, NULL, 4, NULL);

     if (web_server_init() != ESP_OK) {
        ESP_LOGW(TAG, "WiFi/web no disponible: el sistema sigue funcionando sin pagina");
    } else {
        mqtt_start();
    }
}
