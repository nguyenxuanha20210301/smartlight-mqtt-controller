#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "mqtt_client.h"
#include "cJSON.h"
#include "esp_timer.h"

#include "sdkconfig.h"

static const char *TAG = "CTRL";

// config tu menuconfig
#define WIFI_SSID CONFIG_WIFI_SSID
#define WIFI_PASS CONFIG_WIFI_PASS
#define MQTT_URI CONFIG_MQTT_URI
#define DEVICE_ID CONFIG_DEVICE_ID

// wifi
static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
    {
        esp_wifi_connect();
    }
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
    {
        esp_wifi_connect(); // auto reconnect
        ESP_LOGW(TAG, "WiFi disconnected, retry...");
    }
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
    {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init(void)
{
    s_wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_config = {0};
    strcpy((char *)wifi_config.sta.ssid, WIFI_SSID);
    strcpy((char *)wifi_config.sta.password, WIFI_PASS);
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "WiFi init done. SSID=%s", WIFI_SSID);
}

// mqtt
static esp_mqtt_client_handle_t g_client = NULL;
static bool g_on = false;
static int g_level = 0;

static void publish_state(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "on", g_on);
    cJSON_AddNumberToObject(root, "level", g_level);
    cJSON_AddNumberToObject(root, "ts", (double)(esp_timer_get_time() / 1000)); // ms
    char *json = cJSON_PrintUnformatted(root);

    char topic[128];
    snprintf(topic, sizeof(topic), "iot/%s/state", DEVICE_ID);
    int msg_id = esp_mqtt_client_publish(g_client, topic, json, 0, 1, 1); // qos1, retain=1

    ESP_LOGI(TAG, "PUB state mid=%d [%s] %s", msg_id, topic, json);
    cJSON_free(json);
    cJSON_Delete(root);
}

static void apply_cmd_from_json(const char *json, int len)
{
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root)
    {
        ESP_LOGW(TAG, "Bad JSON cmd");
        return;
    }

    const cJSON *type = cJSON_GetObjectItem(root, "type");
    const cJSON *on = cJSON_GetObjectItem(root, "on");
    const cJSON *level = cJSON_GetObjectItem(root, "level");

    if (type && cJSON_IsString(type) && strcmp(type->valuestring, "dimmer") == 0 && cJSON_IsNumber(level))
    {
        g_level = level->valueint;
        if (g_level < 0)
            g_level = 0;
        if (g_level > 100)
            g_level = 100;
        g_on = (g_level > 0);
        // todo: set pwm here
    }
    else if ((!type || (type && strcmp(type->valuestring, "switch") == 0)) && cJSON_IsBool(on))
    {
        g_on = cJSON_IsTrue(on);
        g_level = g_on ? (g_level > 0 ? g_level : 100) : 0;
        // todo: set relay here
    }
    else
    {
        ESP_LOGW(TAG, "CMD not recognized");
    }

    cJSON_Delete(root);
    publish_state();
}

static void subscribe_cmd(esp_mqtt_client_handle_t client)
{
    char topic[128];
    snprintf(topic, sizeof(topic), "iot/%s/cmd", DEVICE_ID);
    int msg_id = esp_mqtt_client_subscribe(client, topic, 1);
    ESP_LOGI(TAG, "SUB %s mid=%d", topic, msg_id);
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = event_data;
    switch (event_id)
    {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT connected");
        subscribe_cmd(event->client);
        publish_state(); // bao trang thai hien tai
        break;
    case MQTT_EVENT_DATA:
        ESP_LOGI(TAG, "MQTT data topic=%.*s data=%.*s",
                 event->topic_len, event->topic, event->data_len, event->data);
        // chi xu ly neu la topic cmd
        {
            char expect[64];
            snprintf(expect, sizeof(expect), "iot/%s/cmd", DEVICE_ID);
            if (strncmp(event->topic, expect, event->topic_len) == 0 && strlen(expect) == (size_t)event->topic_len)
            {
                apply_cmd_from_json(event->data, event->data_len);
            }
        }
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "MQTT disconnected");
        break;
    default:
        break;
    }
}

static void mqtt_start(void)
{
    ESP_LOGI(TAG, "MQTT_URI='%s'", MQTT_URI); // log de chac chan khong rong
    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = MQTT_URI,
        .session.protocol_ver = MQTT_PROTOCOL_V_3_1_1};
    g_client = esp_mqtt_client_init(&cfg);
    if (!g_client)
    {
        ESP_LOGE(TAG, "mqtt init failed, URI='%s'", MQTT_URI);
        return;
    }
    esp_mqtt_client_register_event(g_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(g_client);
}

void app_main(void)
{
    // nvs (bat buoc cho wifi va mqtt)
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_LOGI(TAG, "DeviceID=%s, MQTT=%s", DEVICE_ID, MQTT_URI);

    wifi_init();
    xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);

    mqtt_start();
    // vong lap nhan roi
    while (1)
        vTaskDelay(pdMS_TO_TICKS(1000));
}
