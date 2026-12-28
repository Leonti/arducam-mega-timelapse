//! Photos that are being uploaded in pieces, so that a camera with weak WiFi only has to send
//! the piece that failed again. They're kept in memory until they're complete.

use std::collections::HashMap;
use std::time::Instant;

use chrono::{DateTime, Utc};

/// The upload a camera is working on, or its last one.
struct PartialPhoto {
    photo_id: String,
    size: usize,
    started: DateTime<Utc>,
    started_instant: Instant,
    pieces: u32,
    state: State,
}

enum State {
    Receiving(Vec<u8>),
    /// Where it was saved, for a camera that asks again because the answer got lost.
    Saved(String),
}

/// A photo that's complete, but not saved yet.
pub struct CompletePhoto {
    pub started: DateTime<Utc>,
    pub started_instant: Instant,
    pub pieces: u32,
    pub data: Vec<u8>,
}

pub enum Added {
    /// How much of the photo there is now, from the start.
    Received(usize),
    /// `saved` or `failed` has to be called next.
    Complete(CompletePhoto),
    AlreadySaved(String),
}

#[derive(Debug, PartialEq)]
pub enum AddError {
    /// The piece doesn't follow on from what there is, which is this much. The camera can only
    /// send its last piece again, so after e.g. a server restart it has to start a new photo.
    Gap(usize),
    /// The piece goes past the end of the photo, or the photo's size has changed.
    WrongSize,
}

/// One photo per camera: a new photo replaces an unfinished one.
#[derive(Default)]
pub struct PartialPhotos(HashMap<String, PartialPhoto>);

impl PartialPhotos {
    /// Adds a piece that starts at `offset`. Whatever was received before is skipped, so the
    /// same piece can be sent again.
    pub fn add(
        &mut self,
        camera_id: &str,
        photo_id: &str,
        size: usize,
        offset: usize,
        piece: &[u8],
        now: DateTime<Utc>,
    ) -> Result<Added, AddError> {
        let is_same_photo = self.0.get(camera_id).is_some_and(|p| p.photo_id == photo_id);
        if !is_same_photo {
            if offset != 0 {
                return Err(AddError::Gap(0));
            }
            self.0.insert(
                camera_id.to_string(),
                PartialPhoto {
                    photo_id: photo_id.to_string(),
                    size,
                    started: now,
                    started_instant: Instant::now(),
                    pieces: 0,
                    state: State::Receiving(Vec::new()),
                },
            );
        }
        let photo = self.0.get_mut(camera_id).expect("just added if missing");

        let end = offset.checked_add(piece.len()).ok_or(AddError::WrongSize)?;
        if size != photo.size || end > size {
            return Err(AddError::WrongSize);
        }
        let data = match &mut photo.state {
            State::Saved(path) => return Ok(Added::AlreadySaved(path.clone())),
            State::Receiving(data) => data,
        };
        if offset > data.len() {
            return Err(AddError::Gap(data.len()));
        }
        if end > data.len() {
            let already_received = data.len() - offset;
            data.extend_from_slice(&piece[already_received..]);
        }
        photo.pieces += 1;

        if data.len() < size {
            return Ok(Added::Received(data.len()));
        }
        Ok(Added::Complete(CompletePhoto {
            started: photo.started,
            started_instant: photo.started_instant,
            pieces: photo.pieces,
            data: std::mem::take(data),
        }))
    }

    pub fn saved(&mut self, camera_id: &str, path: String) {
        if let Some(photo) = self.0.get_mut(camera_id) {
            photo.state = State::Saved(path);
        }
    }

    pub fn failed(&mut self, camera_id: &str) {
        self.0.remove(camera_id);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn add(
        photos: &mut PartialPhotos,
        photo_id: &str,
        offset: usize,
        piece: &[u8],
    ) -> Result<Added, AddError> {
        photos.add("cam", photo_id, 10, offset, piece, Utc::now())
    }

    fn received(result: Result<Added, AddError>) -> usize {
        match result {
            Ok(Added::Received(size)) => size,
            Ok(_) => panic!("already complete"),
            Err(err) => panic!("{err:?}"),
        }
    }

    fn complete(result: Result<Added, AddError>) -> CompletePhoto {
        match result {
            Ok(Added::Complete(photo)) => photo,
            _ => panic!("not complete"),
        }
    }

    #[test]
    fn puts_pieces_together() {
        let mut photos = PartialPhotos::default();
        assert_eq!(received(add(&mut photos, "a", 0, b"0123")), 4);
        assert_eq!(received(add(&mut photos, "a", 4, b"45")), 6);
        let photo = complete(add(&mut photos, "a", 6, b"6789"));
        assert_eq!(photo.data, b"0123456789");
        assert_eq!(photo.pieces, 3);
    }

    #[test]
    fn accepts_a_piece_again() {
        let mut photos = PartialPhotos::default();
        received(add(&mut photos, "a", 0, b"0123"));
        assert_eq!(received(add(&mut photos, "a", 0, b"0123")), 4);
        // Shorter and longer than before, as the camera changes the size of the pieces
        assert_eq!(received(add(&mut photos, "a", 0, b"01")), 4);
        assert_eq!(received(add(&mut photos, "a", 2, b"234567")), 8);
        assert_eq!(complete(add(&mut photos, "a", 8, b"89")).data, b"0123456789");
    }

    #[test]
    fn answers_the_last_piece_again_once_saved() {
        let mut photos = PartialPhotos::default();
        complete(add(&mut photos, "a", 0, b"0123456789"));
        photos.saved("cam", "path.jpg".to_string());
        assert!(matches!(
            add(&mut photos, "a", 6, b"6789"),
            Ok(Added::AlreadySaved(path)) if path == "path.jpg"
        ));
    }

    #[test]
    fn rejects_gaps() {
        let mut photos = PartialPhotos::default();
        // As after a server restart
        assert_eq!(add(&mut photos, "a", 4, b"45").err(), Some(AddError::Gap(0)));
        received(add(&mut photos, "a", 0, b"0123"));
        assert_eq!(add(&mut photos, "a", 5, b"5").err(), Some(AddError::Gap(4)));
    }

    #[test]
    fn a_new_photo_replaces_an_unfinished_one() {
        let mut photos = PartialPhotos::default();
        received(add(&mut photos, "a", 0, b"0123"));
        assert_eq!(received(add(&mut photos, "b", 0, b"ab")), 2);
        assert_eq!(add(&mut photos, "a", 4, b"45").err(), Some(AddError::Gap(0)));
        assert_eq!(complete(add(&mut photos, "b", 2, b"cdefghij")).data, b"abcdefghij");
    }

    #[test]
    fn rejects_wrong_sizes() {
        let mut photos = PartialPhotos::default();
        received(add(&mut photos, "a", 0, b"0123"));
        assert_eq!(add(&mut photos, "a", 4, b"4567890").err(), Some(AddError::WrongSize));
        let other_size = photos.add("cam", "a", 11, 4, b"45", Utc::now());
        assert_eq!(other_size.err(), Some(AddError::WrongSize));
        assert_eq!(add(&mut photos, "a", usize::MAX, b"45").err(), Some(AddError::WrongSize));
    }

    #[test]
    fn keeps_cameras_apart() {
        let mut photos = PartialPhotos::default();
        received(add(&mut photos, "a", 0, b"0123"));
        assert!(photos.add("other", "a", 10, 4, b"45", Utc::now()).is_err());
        assert_eq!(received(add(&mut photos, "a", 4, b"45")), 6);
    }
}
