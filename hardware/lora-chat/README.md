# LoRa Chat for Heltec WiFi LoRa 32 V3 (ESP-IDF)

Offline group chat with no internet, no server and no app. Each board runs its own
Wi-Fi hotspot and serves a chat page. When someone sends a message, the board broadcasts
it over LoRa, and every other board in range shows it on its own page.

Two boards can also talk in **real Morse code**: plain radio beeps instead of LoRa packets.
See [Morse mode](#morse-mode).

```
 Phone ──Wi-Fi──► Board A ════ LoRa 866 MHz ════► Board B ──Wi-Fi──► Phone
(browser)        (AP + web page)       ║          (AP + web page)   (browser)
                                       ╚════════► Board C ──Wi-Fi──► Phone
```

---

## 1. Hardware: which board this is for

This firmware is for the **Heltec WiFi LoRa 32 V3**. On the back of the board the module
is marked **HTIT-WB32LAF**, and it is the 863–928 MHz version.

| Part | Details |
|---|---|
| MCU | ESP32-S3FN8: 8 MB flash, no PSRAM, Wi-Fi 2.4 GHz |
| LoRa radio | Semtech **SX1262**. 32 MHz TCXO powered from DIO3 (1.8 V); antenna switch driven by DIO2 |
| Display | 0.96" SSD1306 OLED, 128×64, I²C address 0x3C |
| USB | CP2102 USB-to-UART bridge (used for flashing and serial logs) |

Pin map ([main/board.h](main/board.h)):

| Function | GPIO |
|---|---|
| SX1262 NSS / SCK / MOSI / MISO | 8 / 9 / 10 / 11 |
| SX1262 RESET / BUSY / DIO1 (IRQ) | 12 / 13 / 14 |
| OLED SDA / SCL / RESET | 17 / 18 / 21 |
| Vext (powers the OLED, active LOW) | 36 |
| White LED | 35 |
| PRG button | 0 |

**Other Heltec "LoRa 32" boards are not compatible:**

- **V1 / V2** use a classic ESP32 with an SX1276/SX1278 radio. That is a different chip,
  a different radio and different pins, so the flash tool will refuse with a "wrong chip" error.
- **V4** uses the same SX1262 pins but adds an external RF front-end (GC1109 or KCT8103L).
  Its control pins differ between hardware sub-revisions, and this firmware does not drive
  them. If the firmware sees anything other than 8 MB of flash (the V4 has 16 MB), it prints a warning.
- If the SX1262 does not answer at start-up, the log shows `SX1262 not detected` and the
  OLED shows `ERROR`. Wi-Fi and the web page keep working, and the firmware retries the
  radio every 5 s.

> ⚠️ **Always attach the LoRa antenna before powering the board.** Transmitting without an
> antenna can damage the SX1262. The LoRa antenna goes on the u.FL/IPEX connector; the
> Wi-Fi antenna is on the PCB.

---

## 2. How it works

### Tasks

| Task | Where | What it does |
|---|---|---|
| **radio** ([chat.c](main/chat.c), [morse.c](main/morse.c)) | core 1, priority 6 | The *only* code that touches the SX1262: receive, transmit, listen-before-talk, ACKs, retries, HELLO beacons, duplicate filter, changes of the LoRa settings. In Morse mode: reads the signal strength every millisecond and sends beeps |
| **morse** ([morse.c](main/morse.c)) | core 0, priority 2 | Turns recorded beeps into text (Morse mode only) |
| **httpd** ([web.c](main/web.c)) | ESP-IDF HTTP server | Serves the page, `/api/poll`, `/api/send`, `/api/lora`, `/api/mode` and `/api/morse`. Never touches the radio; it only queues messages and requests, and reads the message store |
| **dns** ([dns_server.c](main/dns_server.c)) | own task | Captive portal: every DNS name resolves to 192.168.4.1, so phones open the chat page on their own |
| **main** ([main.c](main/main.c)) | app_main loop | OLED pages, PRG button (press: next page, hold: action of the page) |
| Wi-Fi / lwIP | core 0 | ESP-IDF |

**Why Wi-Fi and LoRa don't block each other.** The radio task sleeps until one of three
things wakes it: the DIO1 interrupt (packet received or sent), a new message in its
queue, or a timer. HTTP handlers only put a message on a queue (if the queue is full they
answer `503` straight away) and read a mutex-protected in-RAM message store. A LoRa
transmission can take from ~1.2 s (default settings) up to ~17 s (SF12 / 62.5 kHz), but only the radio task waits for it, so the web
server keeps answering phones the whole time.

### Message flow

1. **Send.** The phone POSTs the message to `/api/send`. The board validates it and queues
   it, and the bubble shows *Queued*.
2. **Transmit.** The radio task checks the channel with CAD (listen-before-talk), backs off
   for a random time if it's busy, then transmits. The bubble shows *Sent · waiting for ACK*.
3. **Receive.** Every board that hears the message validates it, stores it and shows it on
   its page (phones poll every 1.5 s). After a random delay it replies with a short
   **ACK**; the random delay stops ACKs from different boards colliding.
4. **Confirm.** The sender counts the ACKs, and the bubble changes to **✓✓ Received by N devices**.
5. **Retry.** If a board that was heard recently hasn't ACKed by the end of the ACK window,
   the sender retransmits, up to 2 retries by default. "Recently" means within the last
   3.5 minutes with default settings. Boards that already have the message recognise the
   duplicate, don't show it again, and just re-ACK.
6. If nobody ACKs at all after every try, the bubble shows *Sent · no ACK received*.

**Neighbour discovery.** Each board sends a tiny HELLO beacon 2–6 s after boot and then
every 60 s (±10 %). On slow LoRa settings the interval is stretched (up to about 5 minutes
at SF12 / 62.5 kHz) so that beacons never use more than 1 % of the airtime. This fills the "devices nearby" list, and it decides which boards the
sender waits for when it counts ACKs. When a board hears a HELLO from a board it doesn't
know yet, it answers within 1–4 s with a HELLO marked as a *reply*. That way a board
switched on later still sees the others within seconds instead of waiting up to a minute.
Replies are never answered themselves, so this cannot snowball.

**Identity.** Each board takes a 32-bit **node ID** from its Wi-Fi MAC address. The last 4
hex digits are its **short ID**. The short ID appears in the hotspot name (e.g.
`LoRaChat-1A2B`) and next to every message the board sends (`Alice · #1A2B`). Each message
also carries a message ID that starts at a random value and counts up, which makes
duplicates easy to spot.

**Timestamps.** The boards have no real-time clock. Each message is stamped with the
board's uptime, and the browser converts that to the phone's own clock. The time shown is
when *this* board sent or received the message.

### Packet format

All packets are little-endian, at most 232 bytes (the SX1262 limit is 255).

| Offset | Size | Field |
|---|---|---|
| 0 | 2 | Magic `'L' 'C'` (0x4C 0x43) |
| 2 | 1 | High nibble = version (1), low nibble = type: 1 = MSG, 2 = ACK, 3 = HELLO, 4 = CFG |
| 3 | 1 | Flags: bit 0 = retransmission, bit 1 = reply HELLO |
| 4 | 4 | Sender node ID |
| 8 | 4 | Message ID |
| 12 | … | Body (depends on type, see below) |
| end − 2 | 2 | CRC-16/CCITT-FALSE over all preceding bytes |

Body for each type:

- **MSG**: `name_len` (1 byte), `text_len` (1 byte), then the name (0–16 bytes UTF-8) and the text (1–200 bytes UTF-8).
- **ACK**: the node ID of the original sender (4 bytes). The message ID field holds the ID being acknowledged.
- **HELLO**: no body.
- **CFG** (change of the LoRa settings): stage (1 byte: 1 = PREPARE, 2 = PROBE, 3 = COMMIT,
  4 = CANCEL), spreading factor (1 byte), bandwidth in units of 100 Hz (2 bytes), time until
  the switch in units of 10 ms (2 bytes, PREPARE only).

**What a receiver checks.** A packet that fails any of these checks is rejected: it is
counted in the Status panel and logged on the serial port, but never shown on the page.

1. The LoRa hardware CRC.
2. The magic bytes, the version, and a known packet type.
3. The exact length for that packet type (no truncated packets, no extra trailing bytes).
4. The CRC-16.
5. Sender ID is not 0, and is not this board's own ID.
6. Name ≤ 16 bytes, text 1–200 bytes, valid UTF-8 (no overlong encodings or surrogates),
   no NUL bytes. Control characters become spaces, and text that is empty after trimming
   is rejected.
7. Duplicates: the last 64 (sender, message ID) pairs are remembered, and a repeat is only re-ACKed.

### Changing the LoRa settings on several boards

Boards only hear each other when SF and bandwidth are identical, so a group has to move
together or not at all. The board on which the new settings were picked leads the change:

1. **PREPARE**, sent on the *old* settings: "switch to X in T seconds". Every board heard
   recently has to acknowledge (3 tries). If one does not, the change is cancelled and
   nothing happens.
2. At the agreed moment all boards switch. **PROBE**, sent on the *new* settings: every board
   has to acknowledge again. This proves that the new link is good enough for all of them.
3. **COMMIT**: all boards save the new settings to flash.

If step 2 fails (for example because faster settings do not reach the farthest board), the
leader sends **CANCEL** and everyone returns to the old settings. A board that misses the
CANCEL returns by itself after a timeout. Nothing is saved before step 3, so a power cut in
between also leads back to the old settings. Chat messages written during a change wait and
go out afterwards. If two boards start a change at the same time, the higher node ID wins.

### Morse mode

The radio sends an unmodulated carrier that is switched on and off, and the other board
listens to how strong the signal is on that frequency. No LoRa is involved.

- **The speed is fixed** at 15 words per minute (dot 80 ms, dash 240 ms) and cannot be
  changed. Both boards know the timing exactly, which makes weak beeps readable.
- **Every message is sent twice.** The receiver adds both copies together before it decides
  what they say. A letter without a clear winner is shown as `?`.
- **Noise.** The receiver measures the noise all the time, averages over whole dots, and only
  listens to a slice of 4.8, 9.7 or 19.5 kHz. The narrower the slice, the less noise.
- **Tuning.** Two radios never agree exactly on what 866 MHz is; they can be a few kHz apart.
  With the 4.8 kHz slice the other board may fall outside. *Send a long beep* on one board and
  *Find the long beep* on the other measures the difference and corrects for it.
- **Channels.** Five channels, 100 kHz apart, around the configured frequency (channel 3).
  *Check noise* shows how noisy each one is. Both boards must use the same one.
- There are **no receipts and no names** in Morse mode, one message is at most 60 characters
  (about 40 s) per copy, and a board cannot listen while it is sending. It waits with sending
  while it hears beeps.
- A board in LoRa mode and a board in Morse mode do not hear each other.

What it has been tested with so far: the decoder and the mode logic run against a simulated
radio with noise. There the text is still right when the beeps are as weak as the noise.
Real range has to be measured outdoors.

### Locations

A message that contains coordinates, such as `LOC 27.7172 85.3240` or `27.7172, 85.3240`
(at least 3 decimals), is remembered as the sender's location and shown on the OLED and at the
top of the page. In Morse mode this only happens if both copies agree on every single digit.

### Source files

| File | Purpose |
|---|---|
| [main/main.c](main/main.c) | Start-up, board identity, Wi-Fi AP, OLED screen, PRG button |
| [main/board.h](main/board.h) | V3 pin map |
| [main/sx1262.c](main/sx1262.c) | Minimal SX1262 driver (SPI, TCXO, calibration, CAD, datasheet errata fixes) |
| [main/packet.c](main/packet.c) | Packet encode/decode, CRC, UTF-8 validation |
| [main/chat.c](main/chat.c) | Radio task: TX/RX, ACK/retry, duplicate filter, peers, change of the LoRa settings |
| [main/lora_params.c](main/lora_params.c) | Valid SF / bandwidth combinations, airtime, sensitivity and range estimate |
| [main/morse.c](main/morse.c) | Morse mode: sending, listening, tuning, noise check |
| [main/morse_rx.c](main/morse_rx.c) | Finds messages in the signal strength and decodes them (no hardware access) |
| [main/morse_code.c](main/morse_code.c) | Morse table, text to beeps, typed dots and dashes to text |
| [main/led.c](main/led.c) | White LED: follows the radio, blinks received messages in Morse |
| [main/location.c](main/location.c) | Finds coordinates in a message |
| [main/settings.c](main/settings.c) | Saves mode, LoRa and Morse settings in flash (NVS) |
| [main/msg_store.c](main/msg_store.c) | Last 60 messages in RAM, with change counter for incremental polling |
| [main/web.c](main/web.c) | HTTP server and JSON API |
| [main/dns_server.c](main/dns_server.c) | Captive-portal DNS |
| [main/oled.c](main/oled.c) | SSD1306 driver |
| [main/www/index.html](main/www/index.html) | The chat page (one ~38 KB file, no external resources, embedded in the firmware) |
| [main/Kconfig.projbuild](main/Kconfig.projbuild) | Options shown in menuconfig |

The project uses only ESP-IDF components; there are no third-party libraries.

---

## 3. Install ESP-IDF

You need **ESP-IDF v5.3 or newer**. The project builds with zero warnings on **v5.5.7** and
has been flashed and run on a real V3 board with that version.

1. In VS Code, make sure the **ESP-IDF** extension (by Espressif) is installed.
2. Press `Ctrl+Shift+P` and run **ESP-IDF: Open ESP-IDF Installation Manager**.
3. Install **ESP-IDF v5.5.x**, using the recommended or "easy" options. This downloads
   about 1–2 GB of tools.
4. Check the installation with `Ctrl+Shift+P` → **ESP-IDF: Doctor Command**.

**USB driver.** The board's USB chip is a CP2102. Windows usually installs the driver by
itself. If no COM port appears when you plug the board in, install the **Silicon Labs
CP210x VCP driver**. Use a USB cable that carries data, not a charge-only cable.

---

## 4. Build and flash

**Build once and flash the same firmware to every board.** Each board works out its own
ID from its MAC address, so no per-board configuration is needed.

### Option A: VS Code buttons

1. **File → Open Folder…** and open this `lora-chat` folder (the one that contains `CMakeLists.txt`).
2. `Ctrl+Shift+P` → **ESP-IDF: Set Espressif Device Target** → **esp32s3**. If the
   extension asks for an OpenOCD configuration, any choice works; it isn't used for flashing.
3. `Ctrl+Shift+P` → **ESP-IDF: Select Flash Method** → **UART**.
4. Plug in a board. Then `Ctrl+Shift+P` → **ESP-IDF: Select Port to Use** → pick its COM port.
5. Optional: `Ctrl+Shift+P` → **ESP-IDF: SDK Configuration Editor (Menuconfig)** →
   **LoRa Chat Configuration** (see [section 5](#5-configuration-menuconfig)).
6. `Ctrl+Shift+P` → **ESP-IDF: Build, Flash and Start a Monitor on Your Device**. The
   🔥 icon in the status bar does the same thing.
7. For the next board, plug it in, select its COM port (step 4), and run **ESP-IDF: Flash
   Your Project**. It won't rebuild if nothing changed.

### Option B: command line

`idf.py` only works in a terminal where ESP-IDF has been activated. A plain PowerShell
window gives *"The term 'idf.py' is not recognized"*. Use one of these:

- In VS Code: `Ctrl+Shift+P` → **ESP-IDF: Open ESP-IDF Terminal**.
- The **ESP-IDF PowerShell** shortcut the installer put on your desktop.
- In any PowerShell window, activate it first:
  ```powershell
  Set-ExecutionPolicy -Scope Process Bypass -Force
  . C:\Espressif\tools\Microsoft.v6.1.1.PowerShell_profile.ps1
  ```

Then run:

```bash
idf.py set-target esp32s3        # first time only
idf.py menuconfig                # optional: change settings
idf.py build
idf.py -p COM7 flash monitor     # board 1 (use your COM port)
idf.py -p COM8 flash monitor     # board 2, in a second terminal
```

To leave the monitor, press `Ctrl+]`. To watch several boards at once, open one ESP-IDF
Terminal per board and run `idf.py -p COMx monitor` in each.

**If flashing fails with "Failed to connect":** hold the **PRG** button, tap **RST**,
release **PRG**, and flash again.

---

## 5. Configuration (menuconfig)

These options are under **LoRa Chat Configuration** in menuconfig.

| Option | Default | Notes |
|---|---|---|
| Frequency (kHz) | 866000 | **Must be legal where you are.** Common choices: EU 868.100 / 869.525, India 865.0–867.0, US/AU 915.000 |
| TX power (dBm) | 14 | −9 … 22. Keep it within your local limit (EU 865–868 MHz: 25 mW ERP ≈ 14 dBm) |
| Default spreading factor | 9 | 7 = fast, short range … 12 = slow, longest range. Can be changed on the web page |
| Default bandwidth | 125 kHz | 62.5 / 125 / 250 / 500 kHz. Can be changed on the web page |
| Coding rate | 4/5 | 4/5 … 4/8 |
| Follow settings changes made on other boards | on | Off: SF and bandwidth of this board only change on its own page |
| Range estimate: antenna gain, height, fade margin | 2 dBi, 150 cm, 12 dB | Only used for the ranges shown on the web page |
| Sync word | 0x12 | Private LoRa network. Use a different value to separate groups |
| Max retries | 2 | Retransmissions if a known device hasn't ACKed |
| HELLO interval (s) | 60 | 0 turns beacons off. Stretched automatically on slow LoRa settings. A device counts as "nearby" for 3 × interval + 30 s |
| AP SSID prefix | `LoRaChat-` | The short ID is appended, e.g. `LoRaChat-1A2B` |
| AP password | `lorachat` | 8–63 characters. Leave empty for an open network. **Change this** |
| AP channel | 6 | Wi-Fi channel 1–13 |
| Max phones | 4 | Phones per board, 1–10 |
| Captive portal | on | Phones open the chat page automatically after joining |
| OLED | on | Status screen |

> **Frequency, spreading factor, bandwidth and sync word must be identical on every board.**
> Boards with different values cannot hear each other. New boards flashed with the same build
> match. After that, **settings applied on the web page win over the menuconfig defaults**:
> they are stored on the board and survive restarts *and* re-flashing. To return to the
> defaults, pick them on the web page, or erase the board with `idf.py -p COMx erase-flash`
> before flashing.

With the defaults (SF9, 125 kHz), a short message takes about 0.3 s on air, a full
200-byte message about 1.2 s, and an ACK about 0.2 s. The firmware prints the exact
figures at boot.

### Spreading factor and bandwidth on the web page

Tap the button in the page header that shows the active setting (e.g. **Fast**). There are three
ready-made choices, and **Advanced** lists all 24 combinations with their estimated range:

| | Setting | Estimated range | Short message |
|---|---|---|---|
| **Fast** | SF9 / 125 kHz | 3.7 km | 0.5 s |
| **Normal** | SF11 / 125 kHz | 4.9 km | 1.9 s |
| **Far** | SF12 / 62.5 kHz | 6.7 km | 6.8 s |

Pick one and tap the button at the bottom:

- **Also switch the boards nearby** (ticked by default) moves all boards heard recently
  together, or none of them (see [section 2](#changing-the-lora-settings-on-several-boards)).
  At SF9 / 125 kHz this takes about 15 s; from the slowest settings up to 2 minutes.
- Unticked, only this board changes. It then no longer hears the others until they are set
  to the same values on their own pages.
- **Now** shows what the radio is really running. "Last transmission: … measured,
  … expected" compares the time the radio needed with the calculated airtime. The two only
  agree (within a few ms) if the SF and bandwidth were actually applied.

A board that was switched off or out of range during a change keeps its old settings. Join
its Wi-Fi and set the same values there.

Estimated line-of-sight range / airtime of a short (50-byte) message / airtime of the longest
(200-byte) message, with the default 14 dBm, CR 4/5 and range-estimate options:

| | 62.5 kHz | 125 kHz | 250 kHz | 500 kHz |
|---|---|---|---|---|
| SF7 | 3.3 km / 0.28 s / 0.7 s | 2.8 km / 0.14 s / 0.4 s | 2.3 km / 0.07 s / 0.2 s | 1.7 km / 0.04 s / 0.1 s |
| SF8 | 3.8 km / 0.51 s / 1.3 s | 3.2 km / 0.25 s / 0.7 s | 2.7 km / 0.13 s / 0.3 s | 2.0 km / 0.06 s / 0.2 s |
| SF9 | 4.4 km / 0.93 s / 2.4 s | **3.7 km / 0.46 s / 1.2 s** | 3.1 km / 0.23 s / 0.6 s | 2.3 km / 0.12 s / 0.3 s |
| SF10 | 5.0 km / 2.02 s / 5.3 s | 4.2 km / 0.85 s / 2.2 s | 3.6 km / 0.42 s / 1.1 s | 2.7 km / 0.21 s / 0.5 s |
| SF11 | 5.8 km / 3.71 s / 9.4 s | 4.9 km / 1.85 s / 4.7 s | 4.1 km / 0.81 s / 2.0 s | 3.1 km / 0.40 s / 1.0 s |
| SF12 | 6.7 km / 6.77 s / 17.3 s | 5.6 km / 3.38 s / 8.6 s | 4.7 km / 1.69 s / 4.3 s | 3.6 km / 0.76 s / 1.8 s |

**These are theoretical estimates, not guaranteed ranges.** They are calculated as follows
([main/lora_params.c](main/lora_params.c)):

- *Allowed path loss* = TX power + 2 × antenna gain − receiver sensitivity − fade margin.
- *Receiver sensitivity* = −174 dBm + 10·log₁₀(bandwidth) + noise figure + required SNR
  (−7.5 dB at SF7 … −20 dB at SF12). This matches the SX1261/2 datasheet to within 0.6 dB.
- *Range* follows from the two-ray ground-reflection model: near the ground, path loss grows
  with the 4th power of distance and depends on antenna height. (A free-space formula would
  give a meaningless 165 km for SF9 / 125 kHz.) The radio horizon is the upper limit, about
  10 km for antennas 1.5 m above the ground.
- The 12 dB *fade margin* was chosen so that SF9 / 125 kHz comes out at 3.7 km, in line with
  the 3–4 km measured in the field. If you measure something else, adjust the margin in
  menuconfig; the other combinations then scale along.
- *Coding rate* only affects airtime and data rate here. Semtech specifies no sensitivity gain
  for higher coding rates.

Antenna height matters more than SF: doubling the height of both antennas doubles the
estimated range, while one SF step adds about 15 %.

---

## 6. Using it

1. Power the board (USB or a LiPo battery), with the antenna attached.
2. The OLED has two pages. **Press PRG** to go to the other one:
   ```
   1A2B LoRa    Peers 2     Wi-Fi: 1 phone
   Sam: WHERE ARE YOU       LoRaChat-1A2B          ← Wi-Fi name
                            Pass: lorachat         ← Wi-Fi password
   Sam: OK                  http://192.168.4.1     ← chat page
   Sam's location:
   27.7172, 85.3240         866.000 SF9 BW125
   3 min ago                TX3    RX5
   Signal -71dBm            Hold: switch to Morse
   ```
   The first page shows the last two messages received (newest first) and the last location
   somebody sent. The word at the top is LoRa, MORSE, SEND, SYNC or ERROR.

   **Hold PRG for 2 seconds:** on the first page this sends a test message, on the Wi-Fi page it
   switches the board between LoRa and Morse.

   The white LED blinks the beginning of a received message in Morse. In Morse mode it follows
   the beeps as they come in.
3. On the phone, join that Wi-Fi network with that password. Most phones then pop up a
   "Sign in to network" page, which *is* the chat. You can also open a browser and type
   **`http://192.168.4.1`**. Type the `http://` yourself, because `https://` will not work.
4. Enter your name once (the phone remembers it) and chat.

**What you see on the page:**

- **Header:** a green dot means the radio is OK, followed by how many boards are nearby.
  Tap **Status** to see packet counters, signal strength, and the list of nearby boards
  with their RSSI.
- **Settings button** in the header (*Fast*, *Morse · Ch 3*, …): switch between LoRa and Morse,
  and change the settings of either (see [section 5](#spreading-factor-and-bandwidth-on-the-web-page)).
- **Your board's messages** appear on the right as *this device*, together with their
  delivery state: *Queued → Sending… → Sent · waiting for ACK → ✓✓ Received by N devices*,
  or *Sent · no ACK received*.
- **Messages from other boards** appear on the left as `Name · #1A2B`, with RSSI and SNR.
- Several phones can share one board. They all see the same conversation, and any of them
  can send.

---

## 7. Testing with several boards

Use at least 2 boards, or 3 to test the full ACK and retry behaviour. Before starting,
attach the antennas, flash the same build to every board, and open a serial monitor for
each board if you can.

| # | Test | How | Expected result |
|---|---|---|---|
| 1 | Boot | Power a board with its monitor open | Log shows `SX1262 detected`, `configured: 866.000 MHz, SF9 …`, `radio ready - listening`, `Wi-Fi AP "LoRaChat-…"`, `web server running`. OLED shows **LoRa** (not ERROR) |
| 2 | Discovery | Power a second board | Within ~10 s, on **both** boards: log `new peer …`, OLED `Peers 1`, page header "1 device nearby". The older board's log shows `TX HELLO … [reply]` |
| 3 | A → B | Phone 1 on A's Wi-Fi, phone 2 on B's Wi-Fi; send from phone 1 | Message appears on phone 2 within ~2 s as `Name · #<A's ID>`. On phone 1 it turns **✓✓ Received by 1 device** |
| 4 | B → A | Reply from phone 2 | Same as test 3, in the other direction |
| 5 | Three boards | Add board C, wait for `Peers 2`, send from any board | Shows on both other boards. Sender shows **✓✓ Received by 2 devices** |
| 6 | No phone | Hold **PRG** for 2 seconds on a board (first OLED page) | `Test #1 from LoRaChat-… (PRG button)` appears on every board |
| 7 | Retry and duplicates | Unplug board C, then within 3 minutes send from A | A's log shows `1 known device(s) have not ACKed … retransmitting`. B shows the message **once**, and its log shows `is a duplicate … re-ACK only`. A ends with ✓✓ Received by 1 device. About 3.5 min after C goes quiet, A stops waiting for C |
| 8 | Nobody listening | One board alone (others off for > 3.5 min); send a message | After 3 tries (~8 s): *Sent · no ACK received* |
| 9 | Input validation | Try an empty message or more than 200 bytes | Page refuses with a red message, nothing is transmitted. See the `curl` checks below |
| 10 | Range | Take board B (on a power bank) and a phone outdoors; hold PRG on A, or send, every so often | Watch RSSI/SNR on B's received bubbles. At SF9, delivery fails once SNR drops below about −12 dB. Raise the SF or lower the bandwidth on the web page for more range |
| 11 | Reboot | Press **RST** on a board while its page is open | The phone rejoins the Wi-Fi by itself after a few seconds. The page notices the reboot and reloads the board's history, which is now empty. The other boards carry on normally |
| 12 | Several phones | Connect 2 phones to the same board | Both see every message; both can send |
| 13 | Change the LoRa settings | 3 boards on. On A's page tap the settings button, open *Advanced*, pick SF10 · 125 kHz, leave the box ticked, apply | A: "2 of 2 confirmed", then "Changed to SF10 · 125 kHz on this board and 2 boards nearby. Saved." All three OLEDs show `SF10 BW125` on the Wi-Fi page. Chat works. After the next message or beacon, *Last transmission* measured ≈ expected |
| 14 | Settings survive a restart | Press **RST** on every board | Log: `saved LoRa settings: SF10, BW 125.0 kHz`. The boards find each other again |
| 15 | One board missing | Switch C off, within 3 minutes change the settings on A | A: "Nothing changed: 1 of 2 boards nearby did not confirm (#…)". A and B keep chatting on the old settings |
| 16 | Settings mismatch | Change only A (box unticked) | A and B no longer hear each other. Set B to the same values on its own page: they find each other within seconds |
| 17 | Range per setting | Repeat test 10 with different settings | Compare with the estimates. Adjust the fade margin in menuconfig if all of them are off in the same direction |
| 18 | Morse, same room | Boards 1 m or more apart. Switch both to Morse: PRG to the Wi-Fi page, hold 2 s. Then send `HELP` from A's page, or hold PRG on A's first page (`TEST 1`) | B's LED follows the beeps, its page shows the letters while they come in, then the message with *heard twice, both the same* |
| 19 | Morse, tuning | On A tap *Send a long beep*, on B *Find the long beep*. Then the other way round | "Found it. The other board is +0.75 kHz away" (up to a few kHz). After that 4.8 kHz works too |
| 20 | Morse, range | Like test 10, once with LoRa **Far** and once with Morse at 4.8 kHz, from the same places | Compare where each one stops working |

**API checks from a laptop.** Connect the laptop to a board's Wi-Fi first.

```bash
curl "http://192.168.4.1/api/poll?since=0"                        # JSON: status, peers, messages
curl -d "name=Laptop&text=Hello from curl" http://192.168.4.1/api/send   # 200 -> broadcast
curl -d "name=Laptop&text=" http://192.168.4.1/api/send                  # 400 (empty)
curl -d "name=Laptop&text=%FF%FE" http://192.168.4.1/api/send            # 400 (invalid UTF-8)
curl http://192.168.4.1/api/lora                                         # all combinations with estimated range
curl -d "sf=10&bw=125000&sync=1" http://192.168.4.1/api/lora             # switch all boards nearby; progress: "cfg" in /api/poll
curl -d "sf=13&bw=125000&sync=1" http://192.168.4.1/api/lora             # 400 (unsupported)
curl -d "morse=1" http://192.168.4.1/api/mode                            # Morse mode (0 = LoRa); status: "mode" and "mo" in /api/poll
curl -d "text=... --- ..." http://192.168.4.1/api/send                   # in Morse mode: sends SOS as beeps
curl -d "do=tune" http://192.168.4.1/api/morse                           # also: tone, scan, stop, untune, channel&v=0..4, width&v=0..2
```

### Example serial log

This is board A sending one message to two other boards. IDs and timings will differ on
your boards.

```
I (440) chat: no saved LoRa settings, using the defaults: SF9, BW 125.0 kHz
I (452) sx1262: SX1262 detected (status=0x..)
I (470) sx1262: configured: 866.000 MHz, SF9, BW 125.0 kHz, CR 4/5, 14 dBm, sync 0x12, preamble 16, LDRO 0
I (471) chat: airtime: ACK 218 ms, max MSG 1181 ms; ACK window 2326 ms, HELLO every 60 s
I (472) chat: radio ready - listening
I (690) main: Wi-Fi AP "LoRaChat-1A2B" (WPA2) on channel 6, address 192.168.4.1
I (701) web: web server running at http://192.168.4.1/
I (720) main: ready: join Wi-Fi "LoRaChat-1A2B" and open http://192.168.4.1/
I (4466) chat: RX HELLO from 5F003C4D (RSSI -62 dBm, SNR 9.00 dB)
I (4466) chat: new peer 5F003C4D (RSSI -62 dBm)
I (21400) main: phone got IP 192.168.4.2 - open http://192.168.4.1/
I (35606) web: phone -> LoRa: "Alice" says "Hello from A" (12 bytes, seq 1)
I (35606) chat: queued MSG id=D2851CBB (seq 1): "Hello from A"
I (35890) chat: TX MSG   id=D2851CBB 33 B, airtime 280 ms (took 281 ms)
I (36745) chat: RX ACK   id=D2851CBB from 5F003C4D (RSSI -62 dBm) -> 1 device(s) confirmed
I (37210) chat: RX ACK   id=D2851CBB from 5F005E6F (RSSI -79 dBm) -> 2 device(s) confirmed
I (37210) chat: id=D2851CBB confirmed by all 2 known device(s)
```

Warnings you may see, and what they mean:

| Log line | Meaning |
|---|---|
| `have not ACKed after try N - retransmitting` | A board heard recently missed the message or its ACK; the message is being resent |
| `is a duplicate (retransmission) - re-ACK only` | A resend arrived that this board already has, so it is not shown twice |
| `RX dropped … B packet: <reason>` | A malformed or foreign packet was rejected, with the reason |
| `RX CRC error (corrupted packet)` | Radio-level corruption, usually caused by a weak signal or a collision |
| `channel busy (CAD), backing off` | Another board was transmitting; this one waits and tries again |
| `SX1262 init failed` / `trying to re-initialise the radio` | Radio not responding. Check the board version. The firmware retries every 5 s |

---

## 8. Troubleshooting

| Problem | Fix |
|---|---|
| Page won't load | Type `http://192.168.4.1` including `http://`. Turn off **mobile data**, because some phones send traffic there when the Wi-Fi has no internet. On Android, choose **"Stay connected"** when asked about no internet |
| Captive-portal popup closes when switching apps | That's normal on iOS. For longer use, open Safari or Chrome and go to `http://192.168.4.1` |
| Boards don't see each other (`Peers 0`) | Check that frequency, SF, bandwidth and sync word are identical on all boards (SF and bandwidth in use are on the OLED and in the page header), that antennas are attached, and that the boards are not right next to each other (keep at least 1 m apart, since a very strong signal can saturate the receiver) |
| "Nothing changed: … did not confirm" | A board heard in the last minutes is off, out of range, or runs firmware without this feature. Switch it on or wait until it is no longer listed for switching, then try again, or untick the box and set each board on its own page |
| New menuconfig SF / bandwidth has no effect | Settings applied on the web page win. Change them there, or run `idf.py -p COMx erase-flash` first |
| Morse: nothing is heard | Both boards must show `MORSE` and the same channel. Start with 9.7 kHz or 19.5 kHz, then tune |
| Morse: many `?` | The signal is too weak or somebody else is on the channel. Use *Check noise*, another channel, 4.8 kHz after tuning, or raise the antennas |
| OLED shows `ERROR` / `SX1262 not detected` | Wrong board version (see [section 1](#1-hardware-which-board-this-is-for)) |
| OLED blank | Check that the OLED option is enabled in menuconfig. The firmware switches on the OLED's power itself (Vext, GPIO36) |
| `Send queue is full` | More than 6 messages are waiting to go out; wait a moment |
| No COM port | Install the CP210x driver and try a different cable or USB port |
| Flash fails | Hold PRG, tap RST, release PRG, then flash again |

---

## 9. Limitations

- **Broadcast only.** Every board in range gets every message. There are no private messages.
- **No relaying.** Boards don't forward messages, so each board must be within direct range of the sender.
- **History lives in RAM.** Each board keeps its last 60 messages, and they are lost on
  reboot. A phone that joins later sees whatever its board still has.
- **No encryption.** Anyone with a LoRa receiver on the same settings can read and send
  messages, and can also ask the boards to change SF and bandwidth. A board only keeps such a
  change if the sender can be heard on the new settings; it can be disabled in menuconfig.
  The Wi-Fi password only protects the hotspot.
- **Duty cycle is not enforced.** In the EU, the 865–868 MHz band allows 1 % airtime
  (36 s per hour). Normal chatting stays far below that on the default settings, but on slow ones it does not:
  at SF12 / 62.5 kHz two 200-byte messages use up the whole hour.
- **ACK tracking is limited.** Delivery confirmation tracks up to 12 nearby boards, and a
  message bubble lists up to 6 ACK senders.
- **Morse mode** has no receipts, no sender names and no protection: anybody can send beeps.
- **V3 only.** V4 and V1/V2 are not supported (see section 1).
