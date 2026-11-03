//! Photo viewer for the browser: cameras -> days -> hours -> photos.
//!
//! Pages are rendered on the server from the directory layout written by `upload`
//! (`<cameraId>/<year>/<month>/<day>/<hour>/<minute>.jpg`, all UTC). Grids show cached
//! thumbnails; clicking one opens the full photo in an overlay.

use std::io::{self, ErrorKind};
use std::path::{Path as FsPath, PathBuf};
use std::sync::Arc;

use axum::{
    Extension,
    extract::{Path, State},
    http::{StatusCode, header},
    response::{Html, IntoResponse, Response},
};
use image::codecs::jpeg::JpegEncoder;
use tokio::fs;
use tracing::warn;

use crate::auth::User;
use crate::{AppError, AppState, validate_camera_id};

/// Thumbnails are cached under UPLOADS_DIR. The leading dot keeps the directory from being
/// listed as a camera, since camera IDs can't contain dots.
const THUMBNAILS_DIR: &str = ".thumbnails";
const THUMBNAIL_MAX_SIZE: u32 = 480;
const THUMBNAIL_QUALITY: u8 = 80;
/// A photo is never changed once its upload finishes.
const IMAGE_CACHE_CONTROL: &str = "public, max-age=86400";

/// One stored photo. All fields are validated, so they are safe in paths, URLs and HTML.
#[derive(Debug, Clone, PartialEq)]
struct Photo {
    camera_id: String,
    year: String,
    month: String,
    day: String,
    hour: String,
    minute: String,
}

impl Photo {
    /// `dir_parts` is `[camera, year, month, day, hour]`.
    fn new(dir_parts: &[String], minute: String) -> Self {
        Self {
            camera_id: dir_parts[0].clone(),
            year: dir_parts[1].clone(),
            month: dir_parts[2].clone(),
            day: dir_parts[3].clone(),
            hour: dir_parts[4].clone(),
            minute,
        }
    }

    fn relative_path(&self) -> String {
        format!(
            "{}/{}/{}/{}/{}/{}.jpg",
            self.camera_id, self.year, self.month, self.day, self.hour, self.minute
        )
    }

    fn time_label(&self) -> String {
        format!(
            "{}-{}-{} {}:{} UTC",
            self.year, self.month, self.day, self.hour, self.minute
        )
    }
}

type PhotoPathParams = (String, String, String, String, String, String);

fn parse_photo_path(
    (camera_id, year, month, day, hour, file): PhotoPathParams,
) -> Result<Photo, AppError> {
    validate_camera_id(&camera_id)?;
    validate_date(&year, &month, &day)?;
    validate_number(&hour, 2)?;
    let minute = file.strip_suffix(".jpg").ok_or_else(not_found)?;
    validate_number(minute, 2)?;
    Ok(Photo::new(&[camera_id, year, month, day, hour], minute.to_string()))
}

fn validate_date(year: &str, month: &str, day: &str) -> Result<(), AppError> {
    validate_number(year, 4)?;
    validate_number(month, 2)?;
    validate_number(day, 2)
}

fn validate_number(value: &str, digits: usize) -> Result<(), AppError> {
    if is_number(value, digits) {
        Ok(())
    } else {
        Err(not_found())
    }
}

fn is_number(value: &str, digits: usize) -> bool {
    value.len() == digits && value.bytes().all(|b| b.is_ascii_digit())
}

fn not_found() -> AppError {
    AppError::new(StatusCode::NOT_FOUND, "not found")
}

fn missing_is_not_found(err: io::Error) -> AppError {
    if err.kind() == ErrorKind::NotFound {
        not_found()
    } else {
        err.into()
    }
}

/// Names in `dir` made of `digits` digits followed by `suffix`, latest first, with the suffix
/// removed. Lists directories when `suffix` is empty, otherwise files. Anything else, such as
/// an upload still in progress (`.jpg.part`), is ignored.
async fn numbered_entries(dir: &FsPath, digits: usize, suffix: &str) -> io::Result<Vec<String>> {
    let mut entries = fs::read_dir(dir).await?;
    let mut names = Vec::new();
    while let Some(entry) = entries.next_entry().await? {
        let Ok(name) = entry.file_name().into_string() else {
            continue;
        };
        let Some(number) = name.strip_suffix(suffix) else {
            continue;
        };
        if is_number(number, digits) && entry.file_type().await?.is_dir() == suffix.is_empty() {
            names.push(number.to_string());
        }
    }
    names.sort_unstable_by(|a, b| b.cmp(a));
    Ok(names)
}

fn join_all(base: &FsPath, parts: &[String]) -> PathBuf {
    parts.iter().fold(base.to_path_buf(), |dir, part| dir.join(part))
}

/// The latest photo in the directory `parts` (a camera ID followed by none or more of year,
/// month, day and hour), or None if it holds no photos.
async fn latest_photo(uploads_dir: &FsPath, parts: Vec<String>) -> io::Result<Option<Photo>> {
    let dir = join_all(uploads_dir, &parts);
    if parts.len() == 5 {
        let minutes = numbered_entries(&dir, 2, ".jpg").await?;
        return Ok(minutes.into_iter().next().map(|minute| Photo::new(&parts, minute)));
    }

    let digits = if parts.len() == 1 { 4 } else { 2 };
    // Usually the first subdirectory has a photo; later ones only matter if it's empty.
    for name in numbered_entries(&dir, digits, "").await? {
        let mut child = parts.clone();
        child.push(name);
        if let Some(photo) = Box::pin(latest_photo(uploads_dir, child)).await? {
            return Ok(Some(photo));
        }
    }
    Ok(None)
}

/// A tile in a page's grid.
struct Card {
    title: String,
    link: Option<String>,
    subtitle: Option<String>,
    photo: Option<Photo>,
}

/// `GET /`: every camera with its latest photo.
pub async fn cameras_page(
    State(state): State<Arc<AppState>>,
    Extension(user): Extension<User>,
) -> Result<Html<String>, AppError> {
    let mut camera_ids = Vec::new();
    let mut entries = fs::read_dir(&state.uploads_dir).await?;
    while let Some(entry) = entries.next_entry().await? {
        if let Ok(name) = entry.file_name().into_string()
            && validate_camera_id(&name).is_ok()
            && entry.file_type().await?.is_dir()
        {
            camera_ids.push(name);
        }
    }
    camera_ids.sort_unstable();

    let mut cards = Vec::new();
    for camera_id in camera_ids {
        let photo = latest_photo(&state.uploads_dir, vec![camera_id.clone()]).await?;
        cards.push(Card {
            link: Some(format!("/cameras/{camera_id}")),
            subtitle: photo.as_ref().map(|p| format!("Latest: {}", p.time_label())),
            title: camera_id,
            photo,
        });
    }

    Ok(render_page(
        &user,
        "Cameras",
        &[],
        &cards,
        "No camera has uploaded a photo yet.",
    ))
}

/// `GET /cameras/{camera_id}`: every day with photos, latest first.
pub async fn days_page(
    State(state): State<Arc<AppState>>,
    Extension(user): Extension<User>,
    Path(camera_id): Path<String>,
) -> Result<Html<String>, AppError> {
    validate_camera_id(&camera_id)?;
    let camera_dir = state.uploads_dir.join(&camera_id);

    let mut cards = Vec::new();
    for year in numbered_entries(&camera_dir, 4, "")
        .await
        .map_err(missing_is_not_found)?
    {
        for month in numbered_entries(&camera_dir.join(&year), 2, "").await? {
            for day in numbered_entries(&camera_dir.join(&year).join(&month), 2, "").await? {
                let parts = vec![camera_id.clone(), year.clone(), month.clone(), day.clone()];
                let Some(photo) = latest_photo(&state.uploads_dir, parts).await? else {
                    continue;
                };
                cards.push(Card {
                    title: format!("{year}-{month}-{day}"),
                    link: Some(format!("/cameras/{camera_id}/{year}/{month}/{day}")),
                    subtitle: Some(format!("Latest: {}:{} UTC", photo.hour, photo.minute)),
                    photo: Some(photo),
                });
            }
        }
    }

    Ok(render_page(
        &user,
        &camera_id,
        &[("Cameras".into(), "/".into())],
        &cards,
        "No photos from this camera yet.",
    ))
}

/// `GET /cameras/{camera_id}/{year}/{month}/{day}`: every hour of the day with photos.
pub async fn hours_page(
    State(state): State<Arc<AppState>>,
    Extension(user): Extension<User>,
    Path((camera_id, year, month, day)): Path<(String, String, String, String)>,
) -> Result<Html<String>, AppError> {
    validate_camera_id(&camera_id)?;
    validate_date(&year, &month, &day)?;
    let day_parts = vec![camera_id.clone(), year.clone(), month.clone(), day.clone()];

    let mut cards = Vec::new();
    for hour in numbered_entries(&join_all(&state.uploads_dir, &day_parts), 2, "")
        .await
        .map_err(missing_is_not_found)?
    {
        let mut parts = day_parts.clone();
        parts.push(hour.clone());
        let Some(photo) = latest_photo(&state.uploads_dir, parts).await? else {
            continue;
        };
        cards.push(Card {
            title: format!("{hour}:00 UTC"),
            link: Some(format!("/cameras/{camera_id}/{year}/{month}/{day}/{hour}")),
            subtitle: Some(format!("Latest: {hour}:{}", photo.minute)),
            photo: Some(photo),
        });
    }

    Ok(render_page(
        &user,
        &format!("{camera_id} · {year}-{month}-{day}"),
        &[
            ("Cameras".into(), "/".into()),
            (camera_id.clone(), format!("/cameras/{camera_id}")),
        ],
        &cards,
        "No photos on this day.",
    ))
}

/// `GET /cameras/{camera_id}/{year}/{month}/{day}/{hour}`: every photo of the hour.
pub async fn photos_page(
    State(state): State<Arc<AppState>>,
    Extension(user): Extension<User>,
    Path((camera_id, year, month, day, hour)): Path<(String, String, String, String, String)>,
) -> Result<Html<String>, AppError> {
    validate_camera_id(&camera_id)?;
    validate_date(&year, &month, &day)?;
    validate_number(&hour, 2)?;
    let parts = vec![
        camera_id.clone(),
        year.clone(),
        month.clone(),
        day.clone(),
        hour.clone(),
    ];

    let cards: Vec<Card> = numbered_entries(&join_all(&state.uploads_dir, &parts), 2, ".jpg")
        .await
        .map_err(missing_is_not_found)?
        .into_iter()
        .map(|minute| Card {
            title: format!("{hour}:{minute} UTC"),
            link: None,
            subtitle: None,
            photo: Some(Photo::new(&parts, minute)),
        })
        .collect();

    Ok(render_page(
        &user,
        &format!("{camera_id} · {year}-{month}-{day} {hour}:00 UTC"),
        &[
            ("Cameras".into(), "/".into()),
            (camera_id.clone(), format!("/cameras/{camera_id}")),
            (
                format!("{year}-{month}-{day}"),
                format!("/cameras/{camera_id}/{year}/{month}/{day}"),
            ),
        ],
        &cards,
        "No photos in this hour.",
    ))
}

/// `GET /photos/{camera_id}/{year}/{month}/{day}/{hour}/{minute}.jpg`: the full photo.
pub async fn photo(
    State(state): State<Arc<AppState>>,
    Path(params): Path<PhotoPathParams>,
) -> Result<Response, AppError> {
    let photo = parse_photo_path(params)?;
    let bytes = fs::read(state.uploads_dir.join(photo.relative_path()))
        .await
        .map_err(missing_is_not_found)?;
    Ok(jpeg_response(bytes))
}

/// `GET /thumbnails/{camera_id}/{year}/{month}/{day}/{hour}/{minute}.jpg`: a small copy of
/// the photo, made on first request and cached.
pub async fn thumbnail(
    State(state): State<Arc<AppState>>,
    Path(params): Path<PhotoPathParams>,
) -> Result<Response, AppError> {
    let photo = parse_photo_path(params)?;
    let source = state.uploads_dir.join(photo.relative_path());
    let cached = state
        .uploads_dir
        .join(THUMBNAILS_DIR)
        .join(photo.relative_path());

    match fs::read(&cached).await {
        Ok(bytes) => return Ok(jpeg_response(bytes)),
        Err(err) if err.kind() == ErrorKind::NotFound => {}
        Err(err) => return Err(err.into()),
    }

    // Decoding a 5MP JPEG takes ~15MB and a noticeable amount of CPU, and a page can request
    // dozens of thumbnails at once.
    let _permit = state
        .thumbnail_permits
        .acquire()
        .await
        .expect("semaphore is never closed");
    let bytes = tokio::task::spawn_blocking(move || make_thumbnail(&source, &cached))
        .await
        .expect("thumbnail task panicked")?;
    Ok(jpeg_response(bytes))
}

fn make_thumbnail(source: &FsPath, cached: &FsPath) -> Result<Vec<u8>, AppError> {
    let image = image::open(source).map_err(|err| match err {
        image::ImageError::IoError(err) => missing_is_not_found(err),
        err => {
            warn!("can't make a thumbnail of {}: {err}", source.display());
            AppError::new(StatusCode::INTERNAL_SERVER_ERROR, "unreadable photo")
        }
    })?;

    let mut bytes = Vec::new();
    image
        .thumbnail(THUMBNAIL_MAX_SIZE, THUMBNAIL_MAX_SIZE)
        .write_with_encoder(JpegEncoder::new_with_quality(&mut bytes, THUMBNAIL_QUALITY))
        .map_err(|err| {
            warn!("can't encode a thumbnail of {}: {err}", source.display());
            AppError::new(StatusCode::INTERNAL_SERVER_ERROR, "failed to make thumbnail")
        })?;

    // The thumbnail is still served if caching it fails.
    if let Err(err) = write_atomically(cached, &bytes) {
        warn!("can't cache thumbnail {}: {err}", cached.display());
    }
    Ok(bytes)
}

fn write_atomically(path: &FsPath, bytes: &[u8]) -> io::Result<()> {
    std::fs::create_dir_all(path.parent().expect("thumbnail path has a parent"))?;
    let partial_path = path.with_extension("jpg.part");
    std::fs::write(&partial_path, bytes)?;
    std::fs::rename(&partial_path, path)
}

fn jpeg_response(bytes: Vec<u8>) -> Response {
    (
        [
            (header::CONTENT_TYPE, "image/jpeg"),
            (header::CACHE_CONTROL, IMAGE_CACHE_CONTROL),
        ],
        bytes,
    )
        .into_response()
}

fn render_page(
    user: &User,
    title: &str,
    breadcrumbs: &[(String, String)],
    cards: &[Card],
    empty_message: &str,
) -> Html<String> {
    let mut nav = String::new();
    for (label, link) in breadcrumbs {
        nav.push_str(&format!(
            r#"<a href="{}">{}</a> <span>›</span> "#,
            escape(link),
            escape(label)
        ));
    }

    let mut grid = String::new();
    for card in cards {
        grid.push_str(&render_card(card));
    }
    if cards.is_empty() {
        grid = format!(r#"<p class="empty">{}</p>"#, escape(empty_message));
    }

    Html(format!(
        r#"<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{title} · Timelapse</title>
<style>{STYLE}</style>
</head>
<body>
<header>
  <form class="account" method="post" action="/auth/logout">{user} <button type="submit">Log out</button></form>
  <nav>{nav}<h1>{title}</h1></nav>
</header>
<main class="grid">{grid}</main>
<div id="viewer" hidden>
  <img alt="">
  <button type="button" aria-label="Close">×</button>
</div>
<script>{SCRIPT}</script>
</body>
</html>
"#,
        title = escape(title),
        user = escape(&user.name),
    ))
}

/// A page with just a message and a link, for when there's nothing to show.
pub fn render_message(title: &str, message: &str, link: &str, link_label: &str) -> Html<String> {
    Html(format!(
        r#"<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{title} · Timelapse</title>
<style>{STYLE}</style>
</head>
<body>
<header><h1>{title}</h1></header>
<main class="message"><p>{message}</p><p><a href="{link}">{link_label}</a></p></main>
</body>
</html>
"#,
        title = escape(title),
        message = escape(message),
        link = escape(link),
        link_label = escape(link_label),
    ))
}

fn render_card(card: &Card) -> String {
    let image = match &card.photo {
        Some(photo) => {
            let path = escape(&photo.relative_path());
            format!(
                r#"<img src="/thumbnails/{path}" data-full="/photos/{path}" alt="{}" loading="lazy">"#,
                escape(&photo.time_label())
            )
        }
        None => r#"<div class="placeholder">No photos yet</div>"#.to_string(),
    };
    let title = match &card.link {
        Some(link) => format!(r#"<a href="{}">{}</a>"#, escape(link), escape(&card.title)),
        None => escape(&card.title),
    };
    let subtitle = card
        .subtitle
        .as_ref()
        .map(|s| format!("<small>{}</small>", escape(s)))
        .unwrap_or_default();
    format!(r#"<figure>{image}<figcaption>{title}{subtitle}</figcaption></figure>"#)
}

fn escape(text: &str) -> String {
    text.replace('&', "&amp;")
        .replace('<', "&lt;")
        .replace('>', "&gt;")
        .replace('"', "&quot;")
        .replace('\'', "&#39;")
}

const STYLE: &str = r#"
* { box-sizing: border-box; }
body { margin: 0; font: 15px/1.4 system-ui, sans-serif; background: #111; color: #ddd; }
a { color: #8cf; text-decoration: none; }
a:hover { text-decoration: underline; }
header { padding: 16px 20px 0; }
.account { float: right; color: #888; }
.account button { margin-left: 6px; padding: 4px 10px; border: 1px solid #444; border-radius: 4px; background: #1c1c1c; color: #ddd; font: inherit; cursor: pointer; }
.account button:hover { background: #2a2a2a; }
.message { padding: 8px 20px; }
nav { color: #888; }
h1 { margin: 4px 0 0; font-size: 22px; font-weight: 600; color: #fff; }
.grid { display: grid; grid-template-columns: repeat(auto-fill, minmax(240px, 1fr)); gap: 16px; padding: 16px 20px 32px; }
figure { margin: 0; background: #1c1c1c; border-radius: 6px; overflow: hidden; }
figure img, .placeholder { display: block; width: 100%; aspect-ratio: 4 / 3; object-fit: cover; background: #000; }
figure img { cursor: zoom-in; }
.placeholder { display: flex; align-items: center; justify-content: center; color: #666; }
figcaption { padding: 8px 10px; display: flex; flex-direction: column; font-weight: 600; }
figcaption small { font-weight: 400; color: #888; }
.empty { color: #888; }
#viewer { position: fixed; inset: 0; background: #000; display: flex; align-items: center; justify-content: center; }
#viewer[hidden] { display: none; }
#viewer img { max-width: 100vw; max-height: 100vh; object-fit: contain; }
#viewer button { position: absolute; top: 12px; right: 16px; width: 44px; height: 44px; border: 0; border-radius: 50%; background: rgba(0, 0, 0, 0.6); color: #fff; font-size: 30px; line-height: 44px; cursor: pointer; }
#viewer button:hover { background: rgba(255, 255, 255, 0.2); }
"#;

const SCRIPT: &str = r#"
const viewer = document.getElementById('viewer');
const fullImage = viewer.querySelector('img');
function closeViewer() {
  viewer.hidden = true;
  fullImage.removeAttribute('src');
  document.body.style.overflow = '';
}
document.addEventListener('click', event => {
  const thumbnail = event.target.closest('img[data-full]');
  if (!thumbnail) return;
  fullImage.src = thumbnail.dataset.full;
  fullImage.alt = thumbnail.alt;
  viewer.hidden = false;
  document.body.style.overflow = 'hidden';
});
viewer.querySelector('button').addEventListener('click', closeViewer);
viewer.addEventListener('click', event => { if (event.target === viewer) closeViewer(); });
document.addEventListener('keydown', event => { if (event.key === 'Escape' && !viewer.hidden) closeViewer(); });
"#;

#[cfg(test)]
mod tests {
    use super::*;

    fn temp_uploads_dir(name: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!("timelapse-viewer-{name}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        dir
    }

    fn touch(dir: &FsPath, relative_path: &str) {
        let path = dir.join(relative_path);
        std::fs::create_dir_all(path.parent().unwrap()).unwrap();
        std::fs::write(path, b"").unwrap();
    }

    #[tokio::test]
    async fn latest_photo_skips_hours_without_finished_uploads() {
        let dir = temp_uploads_dir("latest");
        touch(&dir, "cam/2026/10/31/07/58.jpg");
        touch(&dir, "cam/2026/10/31/07/59.jpg");
        touch(&dir, "cam/2026/10/31/08/00.jpg.part");
        touch(&dir, "cam/2026/10/30/23/59.jpg");

        let photo = latest_photo(&dir, vec!["cam".into()]).await.unwrap().unwrap();
        assert_eq!(photo.relative_path(), "cam/2026/10/31/07/59.jpg");

        let day = vec!["cam".into(), "2026".into(), "10".into(), "30".into()];
        let photo = latest_photo(&dir, day).await.unwrap().unwrap();
        assert_eq!(photo.relative_path(), "cam/2026/10/30/23/59.jpg");

        std::fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn photo_path_rejects_traversal() {
        let params = |file: &str| {
            (
                "cam".to_string(),
                "2026".to_string(),
                "10".to_string(),
                "31".to_string(),
                "08".to_string(),
                file.to_string(),
            )
        };
        assert!(parse_photo_path(params("05.jpg")).is_ok());
        assert!(parse_photo_path(params("..%2F05.jpg")).is_err());
        assert!(parse_photo_path(params("5.jpg")).is_err());
        assert!(parse_photo_path(params("05.png")).is_err());
    }

    #[test]
    fn escapes_html() {
        assert_eq!(escape(r#"<a href="x">'&'</a>"#), "&lt;a href=&quot;x&quot;&gt;&#39;&amp;&#39;&lt;/a&gt;");
    }
}
