/* HTTP GET Example using plain POSIX sockets

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "protocol_examples_common.h"

#include "lwip/err.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include "lwip/netdb.h"
#include "lwip/dns.h"
#include "sdkconfig.h"
#include <stdio.h>
#include <stdbool.h>
#include "driver/i2c.h"
#include "driver/gpio.h"


/* Constants that aren't configurable in menuconfig */
#define WEB_SERVER "192.168.1.127"
// #define WEB_SERVER "piserver"
#define WEB_PORT "5000"
#define WEB_PATH "/weather"

#define LED_PIN 13

static const char *TAG = "example";

// static const char *REQUEST = "GET " WEB_PATH " HTTP/1.0\r\n"
//     "Host: "WEB_SERVER":"WEB_PORT"\r\n"
//     "User-Agent: esp-idf/1.0 esp32\r\n"
//     "\r\n";
// static const char *REQUEST = "POST " WEB_PATH " HTTP/1.0\r\n"
//     "Host: "WEB_SERVER":"WEB_PORT"\r\n"
//     "User-Agent: esp-idf/1.0 esp32\r\n"
//     "Content-Type: application/json\r\n"
//     "Content-Length: 14\r\n"
//     "\r\n"
//     "{\"number\":123}";
typedef struct {
    float temperature;
    float humidity;
} SHT41_Data;


static bool sht41_soft_reset(void);
static bool sht41_read_measurement(SHT41_Data *out);
static esp_err_t i2c_master_init(void);

const char* post_request(float temperature, float humidity)
{
    static char REQUEST[256];
    char body[64];
    const uint8_t device_id = 1;
    int body_len = snprintf(body, sizeof(body), "{\"temperature\":%.2f, \"humidity\":%.2f, \"device\": %d}", temperature, humidity, device_id); 
    snprintf(REQUEST, sizeof(REQUEST),
        "POST " WEB_PATH " HTTP/1.0\r\n"
        "Host: " WEB_SERVER ":" WEB_PORT "\r\n"
        "User-Agent: esp-idf/1.0 esp32\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "\r\n"
        "%s",
        body_len, body);
    return REQUEST;
}

static void http_get_task(void *pvParameters)
{
    const struct addrinfo hints = {
        .ai_family = AF_INET,
        .ai_socktype = SOCK_STREAM,
    };
    struct addrinfo *res;
    struct in_addr *addr;
    int s, r;
    char recv_buf[128]; // was 64

    ESP_ERROR_CHECK(i2c_master_init());
    ESP_LOGI(TAG, "I2C initialized successfully");

    /* Configure LED pin as output */
    gpio_reset_pin(LED_PIN);
    gpio_set_direction(LED_PIN, GPIO_MODE_OUTPUT);

    if (sht41_soft_reset()) {
        ESP_LOGI(TAG, "Sensor reset OK");
    } else {
        ESP_LOGE(TAG, "Sensor reset failed");
    }
   
    int retries = 5;
    
    while(1) {
        if (retries == 0) {
            ESP_LOGE(TAG, "Max retries reached, restarting...");
            esp_restart();
        }

        int err = getaddrinfo(WEB_SERVER, WEB_PORT, &hints, &res);

        if(err != 0 || res == NULL) {
            ESP_LOGE(TAG, "DNS lookup failed err=%d res=%p", err, res);
            vTaskDelay(1000 / portTICK_PERIOD_MS);
            continue;
        }

        /* Code to print the resolved IP.

           Note: inet_ntoa is non-reentrant, look at ipaddr_ntoa_r for "real" code */
        addr = &((struct sockaddr_in *)res->ai_addr)->sin_addr;
        ESP_LOGI(TAG, "DNS lookup succeeded. IP=%s", inet_ntoa(*addr));

        s = socket(res->ai_family, res->ai_socktype, 0);
        if(s < 0) {
            ESP_LOGE(TAG, "... Failed to allocate socket.");
            freeaddrinfo(res);
            vTaskDelay(1000 / portTICK_PERIOD_MS);
            continue;
        }
        ESP_LOGI(TAG, "... allocated socket");

        if(connect(s, res->ai_addr, res->ai_addrlen) != 0) {
            ESP_LOGE(TAG, "... socket connect failed errno=%d", errno);
            retries--;
            close(s);
            freeaddrinfo(res);
            vTaskDelay(4000 / portTICK_PERIOD_MS);
            continue;
        }

        ESP_LOGI(TAG, "... connected");
        freeaddrinfo(res);

        SHT41_Data sensor_data;
        if (!sht41_read_measurement(&sensor_data)) {
            sensor_data.temperature = 0.0f;
            sensor_data.humidity = 0.0f;
        }

        if (sensor_data.temperature > 0.0f && sensor_data.temperature > 73.0f) {
            printf("Temperature: %.2f C, Humidity: %.2f %%\n", sensor_data.temperature, sensor_data.humidity);
            gpio_set_level(LED_PIN, 1);
        } else {
            gpio_set_level(LED_PIN, 0);
            printf("Temperature reading out of range: %.2f C\n", sensor_data.temperature);
        }


        if (sensor_data.temperature > 0.0f) {
            const char *REQUEST = post_request(sensor_data.temperature, sensor_data.humidity);
            if (write(s, REQUEST, strlen(REQUEST)) < 0)
            {
                ESP_LOGE(TAG, "... socket send failed");
                close(s);
                vTaskDelay(4000 / portTICK_PERIOD_MS);
                continue;
            }
            ESP_LOGI(TAG, "... socket send success");
        }

        struct timeval receiving_timeout;
        receiving_timeout.tv_sec = 5;
        receiving_timeout.tv_usec = 0;
        if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &receiving_timeout,
                sizeof(receiving_timeout)) < 0) {
            ESP_LOGE(TAG, "... failed to set socket receiving timeout");
            close(s); 
            vTaskDelay(4000 / portTICK_PERIOD_MS);
            continue;
        }
        ESP_LOGI(TAG, "... set socket receiving timeout success");

        /* Read HTTP response */
        do {
            bzero(recv_buf, sizeof(recv_buf));
            r = read(s, recv_buf, sizeof(recv_buf)-1);
            for(int i = 0; i < r; i++) {
                putchar(recv_buf[i]);
            }
        } while(r > 0);

        ESP_LOGI(TAG, "... done reading from socket. Last read return=%d errno=%d.", r, errno);
        close(s);
        for(int countdown = 10; countdown >= 0; countdown--) {
            vTaskDelay(pdMS_TO_TICKS(1000)); // sleep for 60 seconds before next requests
        // vTaskDelay(pdMS_TO_TICKS(60000)); // sleep for 60 seconds before next requests
            // vTaskDelay(1000 / portTICK_PERIOD_MS);
        }
        ESP_LOGI(TAG, "Starting again!");
    }
}



// -------------------------------------------------------------------------------
//             Begin of I2C Related Functions
// -------------------------------------------------------------------------------
/* forward declaration to ensure crc8 is known before use */
static uint8_t crc8(const uint8_t *data, int len);



//#define I2C_MASTER_SCL_IO           CONFIG_I2C_MASTER_SCL      /*!< GPIO number used for I2C master clock */
#define I2C_MASTER_SCL_IO           2      /*!< GPIO number used for I2C master clock */
// #define I2C_MASTER_SDA_IO           CONFIG_I2C_MASTER_SDA      /*!< GPIO number used for I2C master data  */
#define I2C_MASTER_SDA_IO           1      /*!< GPIO number used for I2C master data  */
#define I2C_MASTER_NUM              0                          /*!< I2C master i2c port number, the number of i2c peripheral interfaces available will depend on the chip */
#define I2C_MASTER_FREQ_HZ          400000                     /*!< I2C master clock frequency */
#define I2C_MASTER_TX_BUF_DISABLE   0                          /*!< I2C master doesn't need buffer */
#define I2C_MASTER_RX_BUF_DISABLE   0                          /*!< I2C master doesn't need buffer */
#define I2C_MASTER_TIMEOUT_MS       1000

/* SHT41 sensor definitions */
#define SHT41_SENSOR_ADDR                   0x44    /*!< SHT41 I2C address (0x44 or 0x45) */
/* Single-shot measurement command (high repeatability, no clock stretching).
    If your SHT4x variant needs a different command, change this accordingly. */
#define SHT41_MEASURE_CMD                   0xFD
/* Soft reset command used by AVR code */
#define SHT41_SOFT_RESET_CMD                0x94

/**
 * @brief Read a sequence of bytes from a MPU9250 sensor registers
 */
/**
 * @brief Read measurement (T+RH) from SHT41 sensor.
 *
 * The SHT4x family returns 6 bytes: T(2) + CRC(1) + RH(2) + CRC(1).
 */
static bool sht41_soft_reset(void)
{
    uint8_t cmd = SHT41_SOFT_RESET_CMD;
    esp_err_t ret = i2c_master_write_to_device(I2C_MASTER_NUM, SHT41_SENSOR_ADDR, &cmd, 1, I2C_MASTER_TIMEOUT_MS / portTICK_PERIOD_MS);
    if (ret != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(1));
    return true;
}

static bool sht41_read_measurement(SHT41_Data *out)
{
    uint8_t data[6];
    uint8_t cmd = SHT41_MEASURE_CMD;
    esp_err_t ret = i2c_master_write_to_device(I2C_MASTER_NUM, SHT41_SENSOR_ADDR, &cmd, 1, I2C_MASTER_TIMEOUT_MS / portTICK_PERIOD_MS);
    if (ret != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(10));
    ret = i2c_master_read_from_device(I2C_MASTER_NUM, SHT41_SENSOR_ADDR, data, sizeof(data), I2C_MASTER_TIMEOUT_MS / portTICK_PERIOD_MS);
    if (ret != ESP_OK) return false;

    uint8_t temp_data[2];
    temp_data[0] = data[0];
    temp_data[1] = data[1];
    if (crc8(temp_data, 2) != data[2]) return false;

    temp_data[0] = data[3];
    temp_data[1] = data[4];
    if (crc8(temp_data, 2) != data[5]) return false;

    uint16_t temp_raw = (data[0] << 8) | data[1];
    uint16_t hum_raw = (data[3] << 8) | data[4];
    float humidity = -6.0f + 125.0f * ((float)hum_raw / 65535.0f);
#if CELCIUS
    float temperature = -45.0f + 175.0f * ((float)temp_raw / 65535.0f);
#else
    float temperature = -49.0f + 315.0f * ((float)temp_raw / 65535.0f);
#endif
    if (humidity < 0.0f) humidity = 0.0f;
    if (humidity > 100.0f) humidity = 100.0f;

    out->humidity = humidity;
    out->temperature = temperature;
    return true;
}

/**
 * @brief Write a byte to a MPU9250 sensor register
 */
static uint8_t crc8(const uint8_t *data, int len)
{
    uint8_t crc = 0xFF;
    for (int i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            if (crc & 0x80) {
                crc = (crc << 1) ^ 0x31;
            } else {
                crc <<= 1;
            }
        }
    }
    return crc;
}

/**
 * @brief i2c master initialization
 */
static esp_err_t i2c_master_init(void)
{
    int i2c_master_port = I2C_MASTER_NUM;

    i2c_config_t conf = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = I2C_MASTER_SDA_IO,
        .scl_io_num = I2C_MASTER_SCL_IO,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = I2C_MASTER_FREQ_HZ,
    };

    i2c_param_config(i2c_master_port, &conf);

    return i2c_driver_install(i2c_master_port, conf.mode, I2C_MASTER_RX_BUF_DISABLE, I2C_MASTER_TX_BUF_DISABLE, 0);
}


// -------------------------------------------------------------------------------
//            End of I2C Related Functions
// -------------------------------------------------------------------------------









void app_main(void)
{
    ESP_ERROR_CHECK( nvs_flash_init() );
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* This helper function configures Wi-Fi or Ethernet, as selected in menuconfig.
     * Read "Establishing Wi-Fi or Ethernet Connection" section in
     * examples/protocols/README.md for more information about this function.
     */
    ESP_ERROR_CHECK(example_connect());
    xTaskCreate(&http_get_task, "http_get_task", 4096, NULL, 5, NULL);
}
