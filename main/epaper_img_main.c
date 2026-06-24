#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#define WIFI_AP_SSID            "epaper-img"
#define WIFI_AP_PASS            "12345678"
#define WIFI_AP_CHANNEL         1
#define WIFI_AP_MAX_CONN        4

#define EPD_SPI_HOST            SPI2_HOST
#define EPD_SPI_CLOCK_HZ        (1 * 1000 * 1000)

#define EPD_PIN_SCK             GPIO_NUM_18
#define EPD_PIN_MOSI            GPIO_NUM_23
#define EPD_PIN_RST             GPIO_NUM_16
#define EPD_PIN_DC              GPIO_NUM_17
#define EPD_PIN_CS              GPIO_NUM_5
#define EPD_PIN_BUSY            GPIO_NUM_4
#define EPD_BUSY_LEVEL          1

#define EPD_WIDTH               400
#define EPD_HEIGHT              300
#define EPD_BYTES_PER_ROW       (EPD_WIDTH / 8)
#define EPD_BUFFER_SIZE         (EPD_BYTES_PER_ROW * EPD_HEIGHT)
#define RGB_UPLOAD_SIZE         (EPD_WIDTH * EPD_HEIGHT * 3)

static const char *TAG = "epaper_img";
static spi_device_handle_t s_epd_spi;
static uint8_t s_black_buffer[EPD_BUFFER_SIZE];
static uint8_t s_red_buffer[EPD_BUFFER_SIZE];

static const char INDEX_HTML[] =
    "<!doctype html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>ESP32 E-Paper Image Upload</title>"
    "<style>"
    "body{font-family:system-ui,-apple-system,Segoe UI,sans-serif;margin:0;background:#f4f4f0;color:#171717}"
    "main{max-width:760px;margin:0 auto;padding:24px}"
    "h1{font-size:24px;margin:0 0 16px}"
    ".bar{display:flex;gap:12px;align-items:center;flex-wrap:wrap;margin:16px 0}"
    "button,input{font:inherit}"
    "button{padding:10px 14px;border:1px solid #111;background:#111;color:#fff;border-radius:6px}"
    "button:disabled{opacity:.45}"
    "canvas{width:100%;max-width:400px;image-rendering:pixelated;border:1px solid #999;background:#fff}"
    "#status{min-height:24px;margin-top:12px}"
    "</style></head><body><main>"
    "<h1>ESP32 E-Paper Image Upload</h1>"
    "<canvas id=\"canvas\" width=\"400\" height=\"300\"></canvas>"
    "<div class=\"bar\"><input id=\"file\" type=\"file\" accept=\"image/*\">"
    "<button id=\"upload\" disabled>Upload to e-paper</button></div>"
    "<div id=\"status\"></div>"
    "<script>"
    "const W=400,H=300,c=document.getElementById('canvas'),ctx=c.getContext('2d');"
    "const file=document.getElementById('file'),btn=document.getElementById('upload'),status=document.getElementById('status');"
    "function reset(){ctx.fillStyle='white';ctx.fillRect(0,0,W,H)}reset();"
    "function draw(img){reset();const s=Math.min(W/img.width,H/img.height);const w=Math.round(img.width*s),h=Math.round(img.height*s);"
    "ctx.drawImage(img,Math.floor((W-w)/2),Math.floor((H-h)/2),w,h);btn.disabled=false;}"
    "file.onchange=()=>{const f=file.files[0];if(!f)return;const img=new Image();img.onload=()=>{draw(img);URL.revokeObjectURL(img.src)};"
    "img.src=URL.createObjectURL(f);status.textContent='Ready';};"
    "btn.onclick=async()=>{btn.disabled=true;status.textContent='Uploading...';"
    "const rgba=ctx.getImageData(0,0,W,H).data;const rgb=new Uint8Array(W*H*3);"
    "for(let i=0,j=0;i<rgba.length;i+=4){const a=rgba[i+3]/255;rgb[j++]=Math.round(255*(1-a)+rgba[i]*a);"
    "rgb[j++]=Math.round(255*(1-a)+rgba[i+1]*a);rgb[j++]=Math.round(255*(1-a)+rgba[i+2]*a);}"
    "try{const r=await fetch('/upload',{method:'POST',headers:{'Content-Type':'application/octet-stream'},body:rgb});"
    "status.textContent=await r.text();}catch(e){status.textContent='Upload failed: '+e;}btn.disabled=false;};"
    "</script></main></body></html>";

static esp_err_t epd_spi_write(const uint8_t *data, size_t len)
{
    if (len == 0) {
        return ESP_OK;
    }

    spi_transaction_t transaction = {
        .length = len * 8,
        .tx_buffer = data,
    };

    return spi_device_transmit(s_epd_spi, &transaction);
}

static esp_err_t epd_write_command(uint8_t command)
{
    gpio_set_level(EPD_PIN_DC, 0);
    return epd_spi_write(&command, 1);
}

static esp_err_t epd_write_data(const uint8_t *data, size_t len)
{
    gpio_set_level(EPD_PIN_DC, 1);
    return epd_spi_write(data, len);
}

static esp_err_t epd_write_data_byte(uint8_t data)
{
    return epd_write_data(&data, 1);
}

static esp_err_t epd_wait_until_idle(void)
{
    const TickType_t timeout_ticks = pdMS_TO_TICKS(60000);
    const TickType_t start_ticks = xTaskGetTickCount();
    ESP_LOGI(TAG, "Waiting for BUSY idle, initial level=%d", gpio_get_level(EPD_PIN_BUSY));

    while (gpio_get_level(EPD_PIN_BUSY) == EPD_BUSY_LEVEL) {
        if ((xTaskGetTickCount() - start_ticks) > timeout_ticks) {
            ESP_LOGE(TAG, "Timed out waiting for BUSY idle, level=%d", gpio_get_level(EPD_PIN_BUSY));
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    ESP_LOGI(TAG, "BUSY idle after %" PRIu32 " ms",
             (uint32_t)pdTICKS_TO_MS(xTaskGetTickCount() - start_ticks));
    return ESP_OK;
}

static void epd_reset(void)
{
    gpio_set_level(EPD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(200));
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(200));
}

static esp_err_t epd_gpio_init(void)
{
    gpio_config_t output_config = {
        .pin_bit_mask = (1ULL << EPD_PIN_RST) | (1ULL << EPD_PIN_DC),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&output_config), TAG, "Failed to configure output pins");
    gpio_set_level(EPD_PIN_RST, 1);
    gpio_set_level(EPD_PIN_DC, 1);

    gpio_config_t input_config = {
        .pin_bit_mask = (1ULL << EPD_PIN_BUSY),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    return gpio_config(&input_config);
}

static esp_err_t epd_spi_init(void)
{
    spi_bus_config_t bus_config = {
        .mosi_io_num = EPD_PIN_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = EPD_PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = EPD_BUFFER_SIZE,
    };

    spi_device_interface_config_t device_config = {
        .clock_speed_hz = EPD_SPI_CLOCK_HZ,
        .mode = 0,
        .spics_io_num = EPD_PIN_CS,
        .queue_size = 1,
    };

    ESP_RETURN_ON_ERROR(spi_bus_initialize(EPD_SPI_HOST, &bus_config, SPI_DMA_CH_AUTO),
                        TAG, "Failed to initialize SPI bus");
    return spi_bus_add_device(EPD_SPI_HOST, &device_config, &s_epd_spi);
}

static esp_err_t epd_init(void)
{
    ESP_LOGI(TAG, "Resetting e-paper panel");
    epd_reset();

    ESP_RETURN_ON_ERROR(epd_write_command(0x12), TAG, "Failed to software reset panel");
    ESP_RETURN_ON_ERROR(epd_wait_until_idle(), TAG, "Panel did not become idle after reset");

    const uint8_t driver_output[] = { 0x2B, 0x01, 0x00 };
    ESP_RETURN_ON_ERROR(epd_write_command(0x01), TAG, "Failed to set driver output control");
    ESP_RETURN_ON_ERROR(epd_write_data(driver_output, sizeof(driver_output)), TAG,
                        "Failed to write driver output control");

    ESP_RETURN_ON_ERROR(epd_write_command(0x11), TAG, "Failed to set data entry mode");
    ESP_RETURN_ON_ERROR(epd_write_data_byte(0x03), TAG, "Failed to write data entry mode");

    const uint8_t x_range[] = { 0x00, 0x31 };
    ESP_RETURN_ON_ERROR(epd_write_command(0x44), TAG, "Failed to set RAM X range");
    ESP_RETURN_ON_ERROR(epd_write_data(x_range, sizeof(x_range)), TAG,
                        "Failed to write RAM X range");

    const uint8_t y_range[] = { 0x00, 0x00, 0x2B, 0x01 };
    ESP_RETURN_ON_ERROR(epd_write_command(0x45), TAG, "Failed to set RAM Y range");
    ESP_RETURN_ON_ERROR(epd_write_data(y_range, sizeof(y_range)), TAG,
                        "Failed to write RAM Y range");

    ESP_RETURN_ON_ERROR(epd_write_command(0x3C), TAG, "Failed to set border waveform");
    return epd_write_data_byte(0x80);
}

static void epd_clear_buffers(void)
{
    memset(s_black_buffer, 0xFF, sizeof(s_black_buffer));
    memset(s_red_buffer, 0x00, sizeof(s_red_buffer));
}

static void epd_draw_black_pixel(int x, int y)
{
    if (x < 0 || x >= EPD_WIDTH || y < 0 || y >= EPD_HEIGHT) {
        return;
    }

    const size_t index = (size_t)y * EPD_BYTES_PER_ROW + (size_t)x / 8;
    s_black_buffer[index] &= (uint8_t)~(0x80 >> (x % 8));
}

static void epd_draw_red_pixel(int x, int y)
{
    if (x < 0 || x >= EPD_WIDTH || y < 0 || y >= EPD_HEIGHT) {
        return;
    }

    const size_t index = (size_t)y * EPD_BYTES_PER_ROW + (size_t)x / 8;
    s_red_buffer[index] |= (uint8_t)(0x80 >> (x % 8));
}

static void image_rgb_to_epd_pixel(size_t pixel_index, uint8_t r, uint8_t g, uint8_t b)
{
    const int x = (int)(pixel_index % EPD_WIDTH);
    const int y = (int)(pixel_index / EPD_WIDTH);
    const uint16_t luminance = (uint16_t)((r * 299U + g * 587U + b * 114U) / 1000U);

    if (r > 120 && (uint16_t)r * 10U > (uint16_t)g * 14U &&
        (uint16_t)r * 10U > (uint16_t)b * 14U) {
        epd_draw_red_pixel(x, y);
    } else if (luminance < 150) {
        epd_draw_black_pixel(x, y);
    }
}

static esp_err_t epd_write_frame(void)
{
    const uint8_t y_counter[] = { 0x00, 0x00 };

    ESP_RETURN_ON_ERROR(epd_write_command(0x4E), TAG, "Failed to set black RAM X counter");
    ESP_RETURN_ON_ERROR(epd_write_data_byte(0x00), TAG, "Failed to write black RAM X counter");
    ESP_RETURN_ON_ERROR(epd_write_command(0x4F), TAG, "Failed to set black RAM Y counter");
    ESP_RETURN_ON_ERROR(epd_write_data(y_counter, sizeof(y_counter)), TAG,
                        "Failed to write black RAM Y counter");
    ESP_LOGI(TAG, "Writing black RAM");
    ESP_RETURN_ON_ERROR(epd_write_command(0x24), TAG, "Failed to select black RAM");
    ESP_RETURN_ON_ERROR(epd_write_data(s_black_buffer, sizeof(s_black_buffer)), TAG,
                        "Failed to write black RAM");

    ESP_RETURN_ON_ERROR(epd_write_command(0x4E), TAG, "Failed to set red RAM X counter");
    ESP_RETURN_ON_ERROR(epd_write_data_byte(0x00), TAG, "Failed to write red RAM X counter");
    ESP_RETURN_ON_ERROR(epd_write_command(0x4F), TAG, "Failed to set red RAM Y counter");
    ESP_RETURN_ON_ERROR(epd_write_data(y_counter, sizeof(y_counter)), TAG,
                        "Failed to write red RAM Y counter");
    ESP_LOGI(TAG, "Writing red RAM");
    ESP_RETURN_ON_ERROR(epd_write_command(0x26), TAG, "Failed to select red RAM");
    return epd_write_data(s_red_buffer, sizeof(s_red_buffer));
}

static esp_err_t epd_refresh(void)
{
    ESP_LOGI(TAG, "Refreshing panel");
    ESP_RETURN_ON_ERROR(epd_write_command(0x18), TAG, "Failed to select temperature sensor");
    ESP_RETURN_ON_ERROR(epd_write_data_byte(0x80), TAG, "Failed to select internal temperature sensor");
    ESP_RETURN_ON_ERROR(epd_write_command(0x22), TAG, "Failed to set display update control");
    ESP_RETURN_ON_ERROR(epd_write_data_byte(0xF7), TAG, "Failed to write display update control");
    ESP_RETURN_ON_ERROR(epd_write_command(0x20), TAG, "Failed to activate display refresh");
    vTaskDelay(pdMS_TO_TICKS(500));
    return epd_wait_until_idle();
}

static esp_err_t epd_sleep(void)
{
    ESP_RETURN_ON_ERROR(epd_write_command(0x10), TAG, "Failed to enter deep sleep");
    return epd_write_data_byte(0x01);
}

static esp_err_t epd_display_current_buffers(void)
{
    ESP_RETURN_ON_ERROR(epd_init(), TAG, "Failed to initialize e-paper");
    ESP_RETURN_ON_ERROR(epd_write_frame(), TAG, "Failed to write frame");
    ESP_RETURN_ON_ERROR(epd_refresh(), TAG, "Failed to refresh panel");
    return epd_sleep();
}

typedef struct {
    uint8_t pending[3];
    size_t pending_len;
    size_t pixel_count;
} upload_decoder_t;

static void upload_decoder_feed(upload_decoder_t *decoder, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        decoder->pending[decoder->pending_len++] = data[i];
        if (decoder->pending_len == 3) {
            if (decoder->pixel_count < (size_t)EPD_WIDTH * EPD_HEIGHT) {
                image_rgb_to_epd_pixel(decoder->pixel_count, decoder->pending[0],
                                       decoder->pending[1], decoder->pending[2]);
            }
            decoder->pixel_count++;
            decoder->pending_len = 0;
        }
    }
}

static esp_err_t index_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t upload_post_handler(httpd_req_t *req)
{
    if (req->content_len != RGB_UPLOAD_SIZE) {
        ESP_LOGW(TAG, "Unexpected upload size: %u", (unsigned)req->content_len);
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "Expected exactly 400x300 RGB888 bytes");
    }

    epd_clear_buffers();
    upload_decoder_t decoder = { 0 };
    uint8_t rx_buffer[1024];
    int remaining = (int)req->content_len;

    while (remaining > 0) {
        const int to_read = remaining < (int)sizeof(rx_buffer) ? remaining : (int)sizeof(rx_buffer);
        int received = httpd_req_recv(req, (char *)rx_buffer, to_read);
        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (received <= 0) {
            ESP_LOGE(TAG, "Upload receive failed: %d", received);
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_sendstr(req, "Upload receive failed");
        }

        upload_decoder_feed(&decoder, rx_buffer, (size_t)received);
        remaining -= received;
    }

    if (decoder.pending_len != 0 || decoder.pixel_count != (size_t)EPD_WIDTH * EPD_HEIGHT) {
        ESP_LOGE(TAG, "Decoded bad pixel count: %u pending=%u",
                 (unsigned)decoder.pixel_count, (unsigned)decoder.pending_len);
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "Bad RGB stream");
    }

    esp_err_t err = epd_display_current_buffers();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Panel update failed: %s", esp_err_to_name(err));
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "Panel update failed");
    }

    return httpd_resp_sendstr(req, "Image displayed");
}

static esp_err_t start_web_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.recv_wait_timeout = 15;
    config.send_wait_timeout = 15;

    httpd_handle_t server = NULL;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &config), TAG, "Failed to start HTTP server");

    const httpd_uri_t index_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = index_get_handler,
    };
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &index_uri), TAG,
                        "Failed to register index handler");

    const httpd_uri_t upload_uri = {
        .uri = "/upload",
        .method = HTTP_POST,
        .handler = upload_post_handler,
    };
    return httpd_register_uri_handler(server, &upload_uri);
}

static esp_err_t wifi_init_softap(void)
{
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Failed to initialize netif");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "Failed to create event loop");
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "Failed to initialize Wi-Fi");

    wifi_config_t wifi_config = {
        .ap = {
            .ssid = WIFI_AP_SSID,
            .ssid_len = strlen(WIFI_AP_SSID),
            .channel = WIFI_AP_CHANNEL,
            .password = WIFI_AP_PASS,
            .max_connection = WIFI_AP_MAX_CONN,
            .authmode = WIFI_AUTH_WPA2_PSK,
            .pmf_cfg = {
                .required = false,
            },
        },
    };

    if (strlen(WIFI_AP_PASS) == 0) {
        wifi_config.ap.authmode = WIFI_AUTH_OPEN;
    }

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), TAG, "Failed to set Wi-Fi mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &wifi_config), TAG,
                        "Failed to set Wi-Fi config");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "Failed to start Wi-Fi");

    ESP_LOGI(TAG, "Wi-Fi AP started: SSID=%s password=%s URL=http://192.168.4.1/",
             WIFI_AP_SSID, WIFI_AP_PASS);
    return ESP_OK;
}

static esp_err_t nvs_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "Failed to erase NVS");
        err = nvs_flash_init();
    }
    return err;
}

void app_main(void)
{
    ESP_LOGI(TAG, "Starting e-paper image uploader");
    ESP_ERROR_CHECK(nvs_init());
    ESP_ERROR_CHECK(epd_gpio_init());
    ESP_ERROR_CHECK(epd_spi_init());
    ESP_ERROR_CHECK(wifi_init_softap());
    ESP_ERROR_CHECK(start_web_server());

    ESP_LOGI(TAG, "Connect to Wi-Fi '%s' and open http://192.168.4.1/", WIFI_AP_SSID);
}
