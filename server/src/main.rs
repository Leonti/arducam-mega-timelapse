mod auth;
mod camera_key;
mod config;
mod partial;
mod viewer;

use std::collections::HashMap;
use std::env;
use std::io::IsTerminal;
use std::path::{Path as FsPath, PathBuf};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use anyhow::Context;
use axum::{
    Json, Router,
    body::Body,
    extract::{Path, Query, State},
    http::StatusCode,
    middleware,
    response::{IntoResponse, Response},
    routing::{get, post, put},
};
use chrono::{DateTime, Utc};
use futures_util::StreamExt;
use serde::{Deserialize, Serialize};
use tokio::{fs, io::AsyncWriteExt, net::TcpListener, sync::Semaphore};
use tracing::{error, info, warn};

use auth::Auth;
use config::{CameraConfig, Config};
use partial::{AddError, Added, PartialPhotos};

/// A 5MP JPEG is ~1-5MB; anything far beyond that is not a photo.
const MAX_UPLOAD_BYTES: u64 = 25 * 1024 * 1024;

/// If a camera stops sending mid-upload (e.g. it rebooted), its TCP connection can stay
/// half-open forever. Give up once no data has arrived for this long.
const BODY_IDLE_TIMEOUT: Duration = Duration::from_secs(30);

/// The cameras send at most 32 KB per piece.
const MAX_PIECE_BYTES: usize = 256 * 1024;

/// How long one piece may take. The camera gives up on it sooner.
const PIECE_TIMEOUT: Duration = Duration::from_secs(60);

const JPEG_START_OF_IMAGE: [u8; 2] = [0xFF, 0xD8];

struct AppState {
    config: Config,
    uploads_dir: PathBuf,
    /// Camera ID -> interval slot of its last successful upload.
    last_upload_slot: Mutex<HashMap<String, i64>>,
    /// Held while a finished photo is written to disk, so an async mutex.
    partial_photos: tokio::sync::Mutex<PartialPhotos>,
    /// Limits how many thumbnails the viewer makes at once.
    thumbnail_permits: Semaphore,
    auth: Auth,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct ConfigResponse {
    take_picture: bool,
    config: CameraConfig,
}

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    if env::args().nth(1).as_deref() == Some("gen-camera-key") {
        return gen_camera_key();
    }

    tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_default_env()
                .unwrap_or_else(|_| "info".into()),
        )
        .with_ansi(std::io::stdout().is_terminal())
        .init();

    let uploads_dir = PathBuf::from(env::var("UPLOADS_DIR").context("UPLOADS_DIR must be set")?);
    let config_file = env::var("CONFIG_FILE").unwrap_or_else(|_| "config.yaml".to_string());
    let listen_addr = env::var("LISTEN_ADDR").unwrap_or_else(|_| "0.0.0.0:9090".to_string());

    let config = Config::load(FsPath::new(&config_file))?;
    let auth = Auth::from_env()?;
    fs::create_dir_all(&uploads_dir)
        .await
        .with_context(|| format!("failed to create {}", uploads_dir.display()))?;

    let state = Arc::new(AppState {
        config,
        uploads_dir,
        last_upload_slot: Mutex::new(HashMap::new()),
        partial_photos: Default::default(),
        thumbnail_permits: Semaphore::new(
            std::thread::available_parallelism().map_or(2, |n| n.get()),
        ),
        auth,
    });

    // The browser-facing pages and images, for logged-in users only.
    let viewer = Router::new()
        .route("/", get(viewer::cameras_page))
        .route("/cameras/{camera_id}", get(viewer::days_page))
        .route("/cameras/{camera_id}/{year}/{month}/{day}", get(viewer::hours_page))
        .route(
            "/cameras/{camera_id}/{year}/{month}/{day}/{hour}",
            get(viewer::photos_page),
        )
        .route(
            "/photos/{camera_id}/{year}/{month}/{day}/{hour}/{file}",
            get(viewer::photo),
        )
        .route(
            "/thumbnails/{camera_id}/{year}/{month}/{day}/{hour}/{file}",
            get(viewer::thumbnail),
        )
        .route_layer(middleware::from_fn_with_state(
            state.clone(),
            auth::require_login,
        ));

    // Used by the cameras, which can't log in through a browser; each sends its own key.
    let cameras = Router::new()
        .route("/config/{camera_id}", get(get_config))
        .route("/upload/{camera_id}", put(upload).post(upload))
        .route("/upload/{camera_id}/{photo_id}", put(upload_piece))
        .route_layer(middleware::from_fn_with_state(
            state.clone(),
            camera_key::require_camera_key,
        ));

    let app = Router::new()
        .route("/auth/login", get(auth::login))
        .route("/auth/callback", get(auth::callback))
        .route("/auth/logout", post(auth::logout))
        .merge(cameras)
        .merge(viewer)
        .with_state(state.clone());

    let listener = TcpListener::bind(&listen_addr)
        .await
        .with_context(|| format!("failed to listen on {listen_addr}"))?;
    info!(
        "listening on {listen_addr}, config {config_file}, uploads to {}",
        state.uploads_dir.display()
    );

    axum::serve(listener, app)
        .with_graceful_shutdown(shutdown_signal())
        .await?;
    Ok(())
}

/// `timelapse-server gen-camera-key`: prints a new camera key and the config.yaml line for
/// it. Replacing the key means updating every camera's data/key file.
fn gen_camera_key() -> anyhow::Result<()> {
    let (key, hash) = camera_key::generate();
    println!("Every camera's firmware/data/key file:\n{key}\n");
    println!("config.yaml:\ncameraKey: '{hash}'");
    Ok(())
}

/// Photos are due once per `interval_minutes`, aligned to UTC wall-clock minutes.
fn interval_slot(time: DateTime<Utc>, config: &CameraConfig) -> i64 {
    time.timestamp().div_euclid(60 * i64::from(config.interval_minutes))
}

async fn get_config(
    State(state): State<Arc<AppState>>,
    Path(camera_id): Path<String>,
) -> Result<Json<ConfigResponse>, AppError> {
    validate_camera_id(&camera_id)?;

    let config = state.config.for_camera(&camera_id);
    let now = Utc::now();
    let current_slot = interval_slot(now, config);
    let take_picture = !config.is_low_light(now.time())
        && state.last_upload_slot.lock().unwrap().get(&camera_id) != Some(&current_slot);

    Ok(Json(ConfigResponse {
        take_picture,
        config: config.clone(),
    }))
}

async fn upload(
    State(state): State<Arc<AppState>>,
    Path(camera_id): Path<String>,
    body: Body,
) -> Result<(StatusCode, String), AppError> {
    validate_camera_id(&camera_id)?;

    let started = Instant::now();
    let now = Utc::now();
    let relative_path = photo_path(&camera_id, now);
    let path = state.uploads_dir.join(&relative_path);
    let partial_path = path.with_extension("jpg.part");

    fs::create_dir_all(path.parent().expect("upload path has a parent")).await?;

    // Write to a temporary file first so a dropped connection never leaves a truncated .jpg.
    let size = match write_body(&partial_path, body).await {
        Ok(size) => size,
        Err(err) => {
            let _ = fs::remove_file(&partial_path).await;
            return Err(err);
        }
    };
    fs::rename(&partial_path, &path).await?;

    record_upload(&state, &camera_id, now);

    let elapsed = started.elapsed();
    info!(
        "saved {relative_path} ({size} bytes in {:.1}s, {:.0} KB/s)",
        elapsed.as_secs_f64(),
        size as f64 / 1024.0 / elapsed.as_secs_f64()
    );
    Ok((StatusCode::CREATED, relative_path))
}

/// Where a photo is saved, relative to the uploads directory.
fn photo_path(camera_id: &str, started: DateTime<Utc>) -> String {
    format!("{camera_id}/{}", started.format("%Y/%m/%d/%H/%M.jpg"))
}

/// The photo counts for the slot its upload started in, even if it finished later.
fn record_upload(state: &AppState, camera_id: &str, started: DateTime<Utc>) {
    let slot = interval_slot(started, state.config.for_camera(camera_id));
    state
        .last_upload_slot
        .lock()
        .unwrap()
        .insert(camera_id.to_string(), slot);
}

#[derive(Deserialize)]
struct PieceQuery {
    /// Where in the photo the piece starts.
    offset: usize,
    /// The size of the whole photo.
    size: usize,
}

/// Receives a photo in pieces. Answers 200 with how much of the photo has arrived, or 201 with
/// its path once it's complete. The camera sends a piece again if it gets no answer.
async fn upload_piece(
    State(state): State<Arc<AppState>>,
    Path((camera_id, photo_id)): Path<(String, String)>,
    Query(PieceQuery { offset, size }): Query<PieceQuery>,
    body: Body,
) -> Result<(StatusCode, String), AppError> {
    validate_camera_id(&camera_id)?;
    if photo_id.len() > 64 {
        return Err(AppError::new(StatusCode::BAD_REQUEST, "invalid photo id"));
    }
    if size as u64 > MAX_UPLOAD_BYTES {
        return Err(AppError::new(
            StatusCode::PAYLOAD_TOO_LARGE,
            format!("upload exceeds {MAX_UPLOAD_BYTES} bytes"),
        ));
    }

    let now = Utc::now();
    let read = axum::body::to_bytes(body, MAX_PIECE_BYTES);
    let piece = match tokio::time::timeout(PIECE_TIMEOUT, read).await {
        Ok(Ok(piece)) => piece,
        Ok(Err(err)) => {
            return Err(AppError::new(
                StatusCode::BAD_REQUEST,
                format!("{camera_id}: failed to read the piece at {offset}: {err}"),
            ));
        }
        Err(_) => {
            return Err(AppError::new(
                StatusCode::REQUEST_TIMEOUT,
                format!("{camera_id}: the piece at {offset} took over {PIECE_TIMEOUT:?}"),
            ));
        }
    };
    if piece.is_empty() {
        return Err(AppError::new(StatusCode::BAD_REQUEST, "empty body"));
    }
    if offset == 0 && !piece.starts_with(&JPEG_START_OF_IMAGE) {
        return Err(AppError::new(StatusCode::BAD_REQUEST, "not a JPEG"));
    }

    let mut photos = state.partial_photos.lock().await;
    let photo = match photos.add(&camera_id, &photo_id, size, offset, &piece, now) {
        Ok(Added::Received(received)) => return Ok((StatusCode::OK, received.to_string())),
        Ok(Added::AlreadySaved(path)) => return Ok((StatusCode::CREATED, path)),
        Ok(Added::Complete(photo)) => photo,
        Err(AddError::Gap(received)) => {
            return Err(AppError::new(StatusCode::CONFLICT, received.to_string()));
        }
        Err(AddError::WrongSize) => {
            return Err(AppError::new(StatusCode::BAD_REQUEST, "wrong size"));
        }
    };

    let relative_path = photo_path(&camera_id, photo.started);
    if let Err(err) = write_photo(&state.uploads_dir.join(&relative_path), &photo.data).await {
        photos.failed(&camera_id);
        return Err(err.into());
    }
    photos.saved(&camera_id, relative_path.clone());
    drop(photos);
    record_upload(&state, &camera_id, photo.started);

    let elapsed = photo.started_instant.elapsed().as_secs_f64();
    info!(
        "saved {relative_path} ({size} bytes in {elapsed:.1}s, {:.0} KB/s, {} pieces)",
        size as f64 / 1024.0 / elapsed,
        photo.pieces
    );
    Ok((StatusCode::CREATED, relative_path))
}

async fn write_photo(path: &FsPath, data: &[u8]) -> std::io::Result<()> {
    fs::create_dir_all(path.parent().expect("upload path has a parent")).await?;
    let partial_path = path.with_extension("jpg.part");
    if let Err(err) = fs::write(&partial_path, data).await {
        let _ = fs::remove_file(&partial_path).await;
        return Err(err);
    }
    fs::rename(&partial_path, path).await
}

async fn write_body(path: &FsPath, body: Body) -> Result<u64, AppError> {
    let mut file = fs::File::create(path).await?;
    let mut stream = body.into_data_stream();
    let mut size: u64 = 0;
    let mut header: Vec<u8> = Vec::with_capacity(JPEG_START_OF_IMAGE.len());

    loop {
        let chunk = match tokio::time::timeout(BODY_IDLE_TIMEOUT, stream.next()).await {
            Ok(Some(chunk)) => chunk.map_err(|err| {
                AppError::new(StatusCode::BAD_REQUEST, format!("failed to read body: {err}"))
            })?,
            Ok(None) => break,
            Err(_) => {
                return Err(AppError::new(
                    StatusCode::REQUEST_TIMEOUT,
                    format!("no data received for {BODY_IDLE_TIMEOUT:?} after {size} bytes"),
                ));
            }
        };

        if header.len() < JPEG_START_OF_IMAGE.len() {
            let missing = JPEG_START_OF_IMAGE.len() - header.len();
            header.extend(chunk.iter().take(missing));
            if header.len() == JPEG_START_OF_IMAGE.len() && header != JPEG_START_OF_IMAGE {
                return Err(AppError::new(
                    StatusCode::BAD_REQUEST,
                    "not a JPEG (missing start-of-image marker)",
                ));
            }
        }

        size += chunk.len() as u64;
        if size > MAX_UPLOAD_BYTES {
            return Err(AppError::new(
                StatusCode::PAYLOAD_TOO_LARGE,
                format!("upload exceeds {MAX_UPLOAD_BYTES} bytes"),
            ));
        }
        file.write_all(&chunk).await?;
    }

    if size == 0 {
        return Err(AppError::new(StatusCode::BAD_REQUEST, "empty body"));
    }
    if header != JPEG_START_OF_IMAGE {
        return Err(AppError::new(StatusCode::BAD_REQUEST, "not a JPEG"));
    }
    file.flush().await?;
    Ok(size)
}

/// Camera IDs become directory names, so only allow characters that are safe in a path.
fn validate_camera_id(camera_id: &str) -> Result<(), AppError> {
    let valid = !camera_id.is_empty()
        && camera_id.len() <= 64
        && camera_id
            .chars()
            .all(|c| c.is_ascii_alphanumeric() || c == '-' || c == '_');
    if valid {
        Ok(())
    } else {
        Err(AppError::new(StatusCode::BAD_REQUEST, "invalid camera id"))
    }
}

async fn shutdown_signal() {
    let ctrl_c = tokio::signal::ctrl_c();
    let mut terminate = tokio::signal::unix::signal(tokio::signal::unix::SignalKind::terminate())
        .expect("failed to install SIGTERM handler");
    tokio::select! {
        _ = ctrl_c => {},
        _ = terminate.recv() => {},
    }
    info!("shutting down");
}

struct AppError {
    status: StatusCode,
    message: String,
}

impl AppError {
    fn new(status: StatusCode, message: impl Into<String>) -> Self {
        Self {
            status,
            message: message.into(),
        }
    }
}

impl From<std::io::Error> for AppError {
    fn from(err: std::io::Error) -> Self {
        error!("I/O error: {err}");
        Self::new(StatusCode::INTERNAL_SERVER_ERROR, "internal error")
    }
}

impl IntoResponse for AppError {
    fn into_response(self) -> Response {
        if self.status.is_client_error() {
            warn!("{}: {}", self.status, self.message);
        }
        (self.status, self.message).into_response()
    }
}
