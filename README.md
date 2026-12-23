# Six-channel bench meter

Reads four voltages and two currents and streams them over Wi-Fi to a live dashboard. If a channel looks wrong, it says why and never shows a guess.

> **Bench unit.** It is not calibrated and it is not rated for mains panels. Treat every reading as an estimate.

![Dashboard with four live voltage channels, and two current channels marked "Check bias"](docs/dashboard.png)

In this picture both current inputs sit near 0 V, not the expected 1.65 V. The dashboard refuses to show a current and names the fault. The four voltage channels keep going.

## How it works

1. An ESP32-S3 reads six inputs of an MCP3208 converter, aiming for 2,000 samples a second on each.
2. Every 200 ms or so it works out the average, the RMS value and the lowest and highest sample for each channel.
3. Each channel goes out in its own UDP message, so one bad channel can't block the others.
4. A small Python server checks every message and shows it in the browser.

Each channel is checked for range, bias, timing and age.

## What has been tested

- With the inputs isolated, 32 measurement windows on all six channels, without one timing error
- Unit tests for the converter addresses and the RMS maths
- Not tested yet: accuracy against a reference meter

## Wiring

| MCP3208 pin | Connects to |
|---|---|
| 1 to 4 (CH0 to CH3) | Voltage inputs R, Y, B, G |
| 5, 6 (CH4, CH5) | Current inputs R, Y. 60 A / 1 V clamps |
| 10 (CS) | GPIO10 |
| 11 (DIN) | GPIO11 |
| 12 (DOUT) | GPIO13 |
| 13 (CLK) | GPIO12 |
| 15, 16 (VREF, VDD) | 3.3 V |
| 9, 14 (DGND, AGND) | GND |

Every input is biased to about 1.65 V.

## Run it

**Firmware.** Open `firmware/bench_meter` in the Arduino IDE, choose your ESP32-S3 board, turn on USB CDC On Boot, and upload.

**Dashboard.**

```bash
cd dashboard
python3 -m venv .venv
.venv/bin/pip install -r requirements.txt
.venv/bin/python server.py
```

Open http://localhost:8767. Connect the board by USB once and enter your Wi-Fi details in the form. They are saved on the board and are not in this code. If you have more than one meter, set `METER_DEVICE_ID` to the one you want.

**Tests.**

```bash
cd tests
clang++ -std=c++17 six_channel_sampling_test.cpp -o six && ./six
clang++ -std=c++17 four_voltage_sampling_test.cpp -o four && ./four
```

[See it in my portfolio](https://mathe-mohan-chandra.vercel.app/#meter)
