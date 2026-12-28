# Arducam Mega timelapse

A Raspberry Pi Pico W or a Waveshare ESP32-S3-Zero with an Arducam Mega camera takes photos
on a schedule and uploads them over WiFi to a small server on the local network,
`192.168.1.154`.

- [server/](server/): Rust HTTP server that stores the photos and tells each camera when to
  take one and with which settings.
- [firmware/](firmware/): PlatformIO project for the Pico W and the ESP32-S3-Zero.

## The server

The server runs on the home server `leonti@192.168.1.154`
(`~/services/arducam-mega-timelapse`, next to `photo-viewer-service`). The cameras upload to its port 9090 on the LAN. Photos are
saved to `~/timelapse-photos` there (`UPLOADS_DIR` in `server/.env`) as
`<cameraId>/<year>/<month>/<day>/<hour>/<minute>.jpg` (UTC).

Open <https://timelapse.leonti.dev/> in a browser and log in through Authelia to browse the
photos by camera, day and hour. That address is nginx on the VPS, which reaches the server
over Tailscale:

```
browser ──https──> VPS nginx ──tailnet──> tailscale container ──> timelapse-server:9090
                                          (server/deploy/tailscale-serve.json)
```

See [server/README.md](server/README.md) for the API and environment variables.

### Deploying

The home server and the VPS are deployed from
[selfhosting-iac](https://github.com/Leonti/selfhosting-iac). To deploy a change, push it
here, then put the commit's SHA in selfhosting-iac's `t420/services.yaml` and push that.
Within a minute the home server checks the commit out in `~/services/arducam-mega-timelapse`
and restarts the `arducam-mega-timelapse` systemd user unit, which runs
`docker compose up --build -d --force-recreate` in `server/`, so `timelapse.leonti.dev` runs
the new version once it finishes. The image is built on the server (see selfhosting-iac's
[t420/README.md](https://github.com/Leonti/selfhosting-iac/blob/main/t420/README.md)).

- **What's in the checkout:** what git tracks at that commit. Local edits on the server are
  discarded at the next deploy.
- **Server-only state:** the gitignored `server/.env` and `server/secrets/`, put in place by
  hand, the photos, and the tailnet node's identity (volume `server_tailscale-state`). A
  deploy doesn't touch them.

Check it on the server:

```sh
ssh leonti@192.168.1.154
systemctl --user status arducam-mega-timelapse   # journalctl --user -u arducam-mega-timelapse for its output
cd services/arducam-mega-timelapse/server
docker compose logs -f
curl http://localhost:9090/config/test-camera   # 401 without the camera key
```

Don't run the full compose stack anywhere else. A second `tailscale` container with the
same state would fight the server for the `timelapse` name. To try the server locally, start
just the server with local photos:

```sh
cd server
mkdir -p uploads   # must exist and be writable by UID 1000 before the first start
UPLOADS_DIR=./uploads docker compose up --build timelapse-server
```

To move the server to another machine, copy the photos and the `server_tailscale-state`
volume with the containers stopped on both sides. The volume copy is
`docker run --rm -v server_tailscale-state:/src:ro alpine tar -C /src -cf - .`, piped into
the same with `tar -C /dst -xpf -` on the other side. The compose project name is pinned to
`server` (`name:` in [server/docker-compose.yml](server/docker-compose.yml)), so the volume
names don't depend on the folder name. Then point the cameras at the new IP.

### VPS nginx

The `timelapse.leonti.dev` site is selfhosting-iac's
`vps/nginx/sites-available/timelapse/`, which the VPS installs, with its certificate, within a
minute of a push (see selfhosting-iac's
[vps/README.md](https://github.com/Leonti/selfhosting-iac/blob/main/vps/README.md)). It returns
404 for `/config/` and `/upload/`, since only the cameras use those, over the LAN.

nginx proxies to `timelapse.tail9994d6.ts.net` (the `set $timelapse` line). Moving the
server to another home machine doesn't change that, as long as the tailscale state moves
with it. If `TS_HOSTNAME` changes, update that line.

certbot renews the certificate on its own and reloads nginx afterwards.

## Configuring a camera

### 1. Camera settings on the server

Edit [server/config.yaml](server/config.yaml). Every camera uses the `default` settings unless
it has an entry under `cameras`, which only needs to list the settings that differ:

```yaml
cameras:
  indoor-plants:
    intervalMinutes: 1   # one photo every minute instead of every 5 minutes
    brightness: 1
    lowLightPeriods:     # no photos in these daily periods (UTC), [] for none
      - { from: '10:00', to: '19:00' }
```

A camera's `lowLightPeriods` replace the default ones rather than adding to them.

All cameras send the same key with every request. `config.yaml` holds only its hash, as
`cameraKey`; the key itself goes in each camera's `firmware/data/key` file (step 2), so a
new camera just needs a copy of the existing one. To replace the key, run this in
`server/`, then update `cameraKey` and every camera's key file:

```sh
docker compose run --rm timelapse-server timelapse-server gen-camera-key
```

Restart the server to apply changes: `docker compose restart`.

### 2. Files on the board

The firmware reads its settings from files in [firmware/data/](firmware/data/), which are
uploaded to the board's flash filesystem.

`firmware/data/wifi`:

```
<WiFi SSID>
<WiFi password>
```

`firmware/data/camera`:

```
<camera ID>
<server IP address>
<server port>
```

- The camera ID becomes the folder name for its photos and is looked up in `config.yaml`.
  Use only letters, digits, `-` and `_`, up to 19 characters.
- For a board with two cameras, put both IDs on the first line, separated by a comma:
  `front,back`. The first is the camera on the first CS pin (see the wiring below). Each
  camera has its own photos and its own settings in `config.yaml`.
- The server IP must be an IP address, not a hostname.
- The port line is optional and defaults to 9090.

`firmware/data/key`: the camera key from step 1, on one line. Without the right key the
server rejects the camera, which logs "Server rejected the camera key" over MQTT.

Example:

```
indoor-plants
192.168.1.154
9090
```

### 3. Flash the board

Each board has its own PlatformIO environment in [platformio.ini](firmware/platformio.ini):

| Board | Environment |
|---|---|
| Raspberry Pi Pico W | `pico` (the default) |
| Waveshare ESP32-S3-Zero | `esp32-s3-zero` |

Wiring between the board and the Arducam Mega (pins are set in
[board.h](firmware/src/board.h)):

| Arducam | Pico GPIO (SPI0) | ESP32-S3-Zero GPIO |
|---|---|---|
| CS | 17 | 1 |
| MISO | 16 | 3 |
| MOSI | 19 | 2 |
| SCK | 18 | 4 |
| CS of a second camera | 20 | 5 |

A second camera shares MISO, MOSI and SCK with the first, and only its CS pin is separate.
The cameras take turns: one is woken, takes its photo and uploads it before the other one
starts, so they never both draw current for a photo at once.

A camera can be unplugged and plugged back in while the board runs:

- **Missing camera:** the board looks for it every 5 seconds, and it takes no photos until it's
  found. The other camera carries on. The "Booted" MQTT message lists each camera's sensor id,
  or "not connected".
- **Messages:** "Camera connected", "Camera not connected", or "Camera disconnected, photo
  abandoned" if it goes missing during a photo. The server still has that photo as due, so
  the camera takes it once it's back.
- **During the capture:** unplugging a camera in the second or so it spends capturing makes
  the camera library wait forever. The watchdog then restarts the board, which carries on
  without that camera.
- **During the upload:** the rest of that photo uploads as garbage.

For the Pico, set `upload_port` and `monitor_port` in `platformio.ini` to its serial port. The
ESP32-S3-Zero's port is found automatically. Then upload, passing the board's environment
with `-e`, or pick it in VS Code's PlatformIO environment switcher:

```sh
cd firmware
pio run -e esp32-s3-zero -t uploadfs   # uploads the files from data/
pio run -e esp32-s3-zero -t upload     # uploads the firmware
pio device monitor -e esp32-s3-zero    # optional: watch the serial log
```

Without `-e`, these commands use the Pico. Re-run `uploadfs` whenever you change a file in
`data/`. If the ESP32-S3-Zero won't go into upload mode, hold its BOOT button while plugging
it in, then upload again.

The board's LED is on while it's connected to MQTT. On the ESP32-S3-Zero, that's the RGB LED
in dim blue.

The camera checks with the server every 30 seconds and takes a photo when one is due. Debug
messages are also published over MQTT to `camera-<cameraId>/debug` on the broker at
`192.168.1.100:1883` (hardcoded in [main_camera.cpp](firmware/src/main_camera.cpp)). A
board with two cameras uses the first camera's ID there, and each message about a photo
starts with the ID of the camera it's about.

### Updating over WiFi

Once a board has been flashed over USB with this firmware, later uploads can go over WiFi,
with the board's `-ota` environment and its address:

```sh
cd firmware
pio run -e esp32-s3-zero-ota -t upload --upload-port camera-indoor-plants.local
pio run -e pico-ota -t uploadfs --upload-port 192.168.1.57   # the files from data/
```

- **Address:** each board answers to `camera-<cameraId>.local`, with the first camera's ID
  on a board with two. If that doesn't resolve, use its IP address, which it sends in its
  "Booted" MQTT message.
- **Password:** the camera key. The board only accepts uploads that log in with its `/key`,
  and the upload reads the key from `data/key`. A board without a key file accepts no OTA
  uploads.
- **Firewall:** the board downloads the image by connecting back to this computer on a
  random port, so a firewall here must allow incoming connections from it.
- `uploadfs` replaces all of the board's files with `data/`, so `data/` must hold that
  camera's files.
- The board stops taking photos during the upload, then reboots into the new firmware. Its
  MQTT log says "OTA update finished, rebooting", or "OTA update failed" with the reason.
- The Pico saves the new firmware to its filesystem and copies it into place on reboot, so
  the firmware has to fit in the 1MB filesystem.

## Weak WiFi

What the firmware does when the connection is bad:

- **Uploads in pieces:** a photo is sent 32 KB at a time, and a piece that doesn't get through is
  sent again, so a dropout doesn't cost the whole photo. Pieces shrink to as little as 4 KB
  while the connection is bad. The photo is only abandoned after 10 minutes without progress,
  or if the server restarts, and then a new one is taken on a later poll.
- **Smaller packets:** a weak signal loses far more big packets than small ones, so a failed piece
  is sent again in smaller packets. A photo without failures goes back to bigger, faster ones.
- **Access point:** the ESP32-S3 joins the strongest access point with the configured name. On
  the Pico W, the radio's own firmware picks.
- **Reconnecting:** WiFi is restarted after 2 minutes without a connection. It's also restarted
  when it looks connected but neither the timelapse server nor the MQTT broker has been
  reached for 3 minutes. After 30 minutes of that, connected or not, the board reboots.
- **Failing uploads:** WiFi is restarted each time 6 attempts in a row to send a piece have
  failed, and the upload then carries on. After 30 the board reboots.
- **New firmware (ESP32-S3):** after an OTA update, the board goes back to the previous firmware
  if it restarts before the new one has run for 10 minutes and reached the server. Unplugging
  it during that time does the same.

Every 5 minutes the board logs its signal strength, failed server requests, WiFi restarts and
uptime over MQTT, all counted since it booted. The signal is also in the "Booted" message and
in the messages about finished and failed uploads. As a rough guide, -65dBm or higher is good,
and below -75dBm expect trouble.

## Power usage

The board is busy for a few seconds per photo and waits the rest of the time, so the
firmware keeps the waiting cheap:

- `loop()` sleeps 50ms after each pass, so the CPU idles instead of running at 100%. It
  doesn't sleep while uploading a photo.
- The camera is in its low power mode except while taking a photo. With two cameras, only
  one takes a photo at a time.
- WiFi power saving is on except while uploading a photo: the radio sleeps between the access
  point's beacons and stays connected. The Pico's WiFi library turns it off, so the firmware
  turns it back on. On the ESP32-S3 the radio only wakes up about once a second, so finding the
  board on the network, e.g. for an OTA update, can take a few tries.
- The ESP32-S3 runs at 80MHz between photos (`board_build.f_cpu` in
  [platformio.ini](firmware/platformio.ini)), the lowest clock WiFi works at. From when the
  server asks for a photo until it's uploaded, it runs at 240MHz: reading the photo from the
  camera is CPU bound, since the camera library makes a separate SPI call for every byte.

- The ESP32-S3 also goes into light sleep whenever it has nothing to do between photos, except
  in the first 30 seconds after booting and while a computer is connected over USB. USB doesn't
  work in light sleep: to flash a board that's asleep, unplug it and plug it back in. The
  prebuilt Arduino framework can't do this, so the build compiles it from source
  ([esp32_framework.py](firmware/esp32_framework.py)).

The board logs its CPU temperature over MQTT every minute. On an ESP32-S3 with a camera, the
radio and light sleep changes brought it down from 70-73°C between photos to 55-62°C.

Measured on the Pico W with an older firmware that did none of this:

- 30mA standby
- 300mA when working
