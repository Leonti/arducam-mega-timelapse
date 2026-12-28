# Timelapse server

Receives photos from the cameras over plain HTTP and tells each camera when to take one.

## Endpoints

Both need the camera key, shared by all cameras, in an `Authorization: Bearer <key>`
header, and answer `401` without it. The key is checked against its SHA-256, `cameraKey` in
[config.yaml](config.yaml). To replace the key:

```sh
docker compose run --rm timelapse-server timelapse-server gen-camera-key
```

then update `cameraKey` and every camera's `data/key` file.

- `GET /config/<cameraId>`: returns `{"takePicture": bool, "config": {...}}`.
  `takePicture` is true when the camera hasn't uploaded a photo yet in the current
  `intervalMinutes` slot (slots are aligned to UTC wall-clock minutes) and the current time
  isn't in one of its `lowLightPeriods`.
- `PUT /upload/<cameraId>` (or `POST`): raw JPEG body. Saved to
  `$UPLOADS_DIR/<cameraId>/<year>/<month>/<day>/<hour>/<minute>.jpg` using the UTC time
  the upload started. Returns `201` with the relative path.
- `PUT /upload/<cameraId>/<photoId>?offset=<bytes>&size=<bytes>`: one piece of a photo, up to
  256 KB, so that a camera with weak WiFi doesn't have to start over. `photoId` is anything
  that's different for each photo, `offset` is where the piece starts and `size` is the size of
  the whole photo. Pieces are sent in order, and a piece that got no answer can be sent again.
  - `200` with the number of bytes received so far: send the rest from there.
  - `201` with the relative path: that was the last piece, and the photo is saved as above.
  - `409` with the number of bytes received so far: the piece doesn't follow on from them.

  Unfinished photos are kept in memory, one per camera, so restarting the server loses them.

Camera IDs may only contain letters, digits, `-` and `_`.

## Photo viewer

Open `https://timelapse.leonti.dev/` (`PUBLIC_URL`) in a browser. It lists the cameras with their latest photo;
from there you can drill down to a camera's days, a day's hours and an hour's photos, each
shown with its latest photo. Clicking a photo opens it full screen (close with ×, Esc or a
click outside the photo). Dates and times are UTC, matching the folder layout.

The viewer requires logging in through Authelia (`https://auth.leonti.dev`), and only
members of its `timelapse` group get in: add users to that group in LLDAP to give them
access. Logins always go through `PUBLIC_URL`, so opening the viewer at another address
(e.g. `http://localhost:9090`) takes you to `PUBLIC_URL` to log in, and you stay there. A login lasts 12 hours,
and restarting the server logs everyone out, though while Authelia's own session lasts,
logging back in is just a redirect.

- `GET /auth/login`, `GET /auth/callback`, `POST /auth/logout`: the login flow.
- `GET /`, `/cameras/<cameraId>`, `/cameras/<cameraId>/<year>/<month>/<day>`,
  `/cameras/<cameraId>/<year>/<month>/<day>/<hour>`: the pages.
- `GET /photos/<path>.jpg`: a stored photo, e.g. `/photos/indoor-plants/2026/10/31/08/35.jpg`.
- `GET /thumbnails/<path>.jpg`: a 480px copy, made on first request and cached in
  `$UPLOADS_DIR/.thumbnails/`. It's safe to delete that folder; thumbnails are recreated.

## Configuration

- `UPLOADS_DIR` (required): where photos are stored.
- `CONFIG_FILE` (default `config.yaml`): camera settings, see [config.yaml](config.yaml).
  Loaded at startup, so restart the server after editing it.
- `LISTEN_ADDR` (default `0.0.0.0:9090`).
- `RUST_LOG` (default `info`).
- `OIDC_ISSUER_URL` (required): the Authelia URL, `https://auth.leonti.dev`.
- `OIDC_CLIENT_ID` (required): the client ID registered in Authelia, `timelapse`.
- `OIDC_CLIENT_SECRET_FILE` (required): a file holding the client's secret. Compose reads
  it from `secrets/oidc_client_secret` (gitignored); Authelia's config has its hash.
- `PUBLIC_URL` (required, compose default `https://timelapse.leonti.dev`): the address the
  viewer is opened at. `<PUBLIC_URL>/auth/callback` must be one of the client's `redirect_uris` in
  Authelia's config. Cookies are only marked `Secure` when it starts with `https://`.

## Public address

`https://timelapse.leonti.dev` is the VPS's nginx, which reaches the home server over the
tailnet, like `auth.leonti.dev` does:

- The `tailscale` service in [docker-compose.yml](docker-compose.yml) joins the tailnet as
  `TS_HOSTNAME` (set it and `TS_AUTHKEY` in `.env`, gitignored) and forwards its port 9090
  to the server ([deploy/tailscale-serve.json](deploy/tailscale-serve.json)).
- The VPS site is in selfhosting-iac (see "VPS nginx" in the
  [top-level README](../README.md#vps-nginx)). It doesn't pass on `/config/` and `/upload/`:
  the cameras use port 9090 on the LAN.

## Running

It runs on the home server, deployed from selfhosting-iac. For that, and for running it
locally, see "Deploying" in the [top-level README](../README.md#deploying).

Photos go to `./uploads` by default. `UPLOADS_DIR` in the environment or in `.env` stores
them elsewhere on the host: `.env` sets it to the home server's `~/timelapse-photos`.

Each camera reads the server address from the `/camera` file on its filesystem: line 1 is the
camera ID, line 2 the server IP, and line 3 the port (optional, defaults to 9090).
