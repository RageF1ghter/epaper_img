# epaper_img

ESP-IDF project for `HINK-E042A48-A1` 4.2 inch 400x300 black/white/red e-paper.

The ESP32 starts a Wi-Fi SoftAP and serves a small web page. Open the page,
select an image, and upload it. The browser rescales the image to 400x300 RGB888;
the ESP32 receives that stream, converts pixels to the e-paper black/red pixel
maps, and refreshes the panel.

## Wiring

| E-paper adapter | ESP32 |
| --- | --- |
| GND | GND |
| VCC | 3V3 |
| SCL | GPIO18 |
| SDI | GPIO23 |
| RES | GPIO16 |
| D/C | GPIO17 |
| CS | GPIO5 |
| BUSY | GPIO4 |

Adapter settings:

- `BS -> GND` for 4-wire SPI
- `RESE = A` for the tested setup
- Power from 3.3 V

## Use

Build and flash from this directory:

```bash
idf.py set-target esp32
idf.py build flash monitor
```

Connect to the Wi-Fi network:

```text
SSID: epaper-img
Password: 12345678
URL: http://192.168.4.1/
```

Upload an image from the page. The panel will refresh after the upload finishes.
