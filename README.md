# Arducam Mega timelapse

A Raspberry Pi Pico W with an Arducam Mega camera takes photos on a schedule and uploads them
over WiFi to a small server on the local network.

- [server/](server/): Rust HTTP server that stores the photos and tells each camera when to
  take one and with which settings.
- [firmware/](firmware/): PlatformIO project for the Pico W.

## Starting the server

Requires Docker with the Compose plugin.

```sh
cd server
mkdir -p uploads   # must exist and be writable by UID 1000 before the first start
docker compose up --build
```

The server listens on port 9090 and saves photos to `server/uploads/` as
`<cameraId>/<year>/<month>/<day>/<hour>/<minute>.jpg` (UTC).

- To store photos somewhere else, set `UPLOADS_DIR` in the environment or in `server/.env`,
  for example `UPLOADS_DIR=/mnt/storage/timelapse`.
- To use a different host port, change the left side of `ports:` in
  [docker-compose.yml](server/docker-compose.yml), e.g. `"9191:9090"`.

Check it's running:

```sh
curl http://localhost:9090/config/test-camera
docker compose logs -f
```

Open <https://timelapse.leonti.dev/> in a browser and log in through Authelia to browse the photos by
camera, day and hour.

See [server/README.md](server/README.md) for the API and environment variables.

## Configuring a camera

### 1. Camera settings on the server

Edit [server/config.yaml](server/config.yaml). Every camera uses the `default` settings unless
it has an entry under `cameras`, which only needs to list the settings that differ:

```yaml
cameras:
  indoor-plants:
    intervalMinutes: 5   # one photo every 5 minutes instead of every minute
    brightness: 1
```

All cameras send the same key with every request. `config.yaml` holds only its hash, as
`cameraKey`; the key itself goes in each camera's `firmware/data/key` file (step 2), so a
new camera just needs a copy of the existing one. To replace the key, run this in
`server/`, then update `cameraKey` and every camera's key file:

```sh
docker compose run --rm timelapse-server timelapse-server gen-camera-key
```

Restart the server to apply changes: `docker compose restart`.

### 2. Files on the Pico

The firmware reads its settings from files in [firmware/data/](firmware/data/), which are
uploaded to the Pico's flash filesystem.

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
- The server IP must be an IP address, not a hostname.
- The port line is optional and defaults to 9090.

`firmware/data/key`: the camera key from step 1, on one line. Without the right key the
server rejects the camera, which logs "Server rejected the camera key" over MQTT.

Example:

```
indoor-plants
192.168.1.50
9090
```

### 3. Flash the Pico

Wiring between the Pico and the Arducam Mega (SPI0):

| Arducam | Pico GPIO |
|---|---|
| CS | 17 |
| MISO | 16 |
| MOSI | 19 |
| SCK | 18 |

Set `upload_port` and `monitor_port` in [platformio.ini](firmware/platformio.ini) to the Pico's
serial port, then:

```sh
cd firmware
pio run -t uploadfs   # uploads the files from data/
pio run -t upload     # uploads the firmware
pio device monitor    # optional: watch the serial log
```

Re-run `uploadfs` whenever you change a file in `data/`.

The camera checks with the server every 30 seconds and takes a photo when one is due. Debug
messages are also published over MQTT to `camera-<cameraId>/debug` on the broker at
`192.168.1.100:1883` (hardcoded in [main_camera.cpp](firmware/src/main_camera.cpp)).

## Power usage

- 30mA standby
- 300mA when working
