//! The key the cameras send as `Authorization: Bearer <key>` with `/config` and `/upload`.
//!
//! All cameras share one random key, kept in each camera's `data/key` file. `config.yaml`
//! holds only its SHA-256, as `cameraKey`. The key is random, so a plain hash is enough;
//! a slow password hash would add nothing.

use std::collections::HashMap;
use std::sync::Arc;

use anyhow::{Context, bail};
use axum::{
    extract::{Path, Request, State},
    http::{HeaderMap, StatusCode, header},
    middleware::Next,
    response::{IntoResponse, Response},
};
use sha2::{Digest, Sha256};
use subtle::ConstantTimeEq;

use crate::{AppError, AppState};

const HASH_PREFIX: &str = "sha256:";

pub type KeyHash = [u8; 32];

/// A new key and the `cameraKey` value for it.
pub fn generate() -> (String, String) {
    let key = to_hex(&rand::random::<[u8; 32]>());
    let hash = format!("{HASH_PREFIX}{}", to_hex(&hash(&key)));
    (key, hash)
}

/// Parses the `cameraKey` value: `sha256:` followed by 64 hex digits.
pub fn parse_hash(value: &str) -> anyhow::Result<KeyHash> {
    let hex = value
        .strip_prefix(HASH_PREFIX)
        .with_context(|| format!("must start with '{HASH_PREFIX}'"))?;
    // Checked up front: from_str_radix alone would also accept a sign, as in "+a".
    if hex.len() != 64 || !hex.bytes().all(|b| b.is_ascii_hexdigit()) {
        bail!("must have 64 hex digits after '{HASH_PREFIX}'");
    }
    let mut hash = [0; 32];
    for (byte, pair) in hash.iter_mut().zip(hex.as_bytes().chunks(2)) {
        let pair = std::str::from_utf8(pair).expect("ASCII");
        *byte = u8::from_str_radix(pair, 16).expect("hex digits");
    }
    Ok(hash)
}

fn hash(key: &str) -> KeyHash {
    Sha256::digest(key.as_bytes()).into()
}

fn to_hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

/// Lets a camera request through only with the shared camera key. The camera ID is only
/// used to say in the log which camera was turned away.
pub async fn require_camera_key(
    State(state): State<Arc<AppState>>,
    // By name, because the upload path for pieces also has a photo ID
    Path(path): Path<HashMap<String, String>>,
    headers: HeaderMap,
    request: Request,
    next: Next,
) -> Response {
    let camera_id = path.get("camera_id").map_or("", String::as_str);
    let expected = state.config.camera_key_hash();
    let key = headers
        .get(header::AUTHORIZATION)
        .and_then(|value| value.to_str().ok())
        .and_then(|value| value.strip_prefix("Bearer "));
    match key {
        Some(key) if bool::from(hash(key).ct_eq(expected)) => next.run(request).await,
        Some(_) => unauthorized(format!("wrong key from camera '{camera_id}'")),
        None => unauthorized(format!("no key from camera '{camera_id}'")),
    }
}

fn unauthorized(message: String) -> Response {
    AppError::new(StatusCode::UNAUTHORIZED, message).into_response()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn generated_key_matches_its_hash() {
        let (key, hash_value) = generate();
        assert_eq!(key.len(), 64);
        assert_eq!(parse_hash(&hash_value).unwrap(), hash(&key));
        assert_ne!(parse_hash(&hash_value).unwrap(), hash(&generate().0));
    }

    #[test]
    fn rejects_malformed_hashes() {
        let digits = "ab".repeat(32);
        assert!(parse_hash(&format!("sha256:{digits}")).is_ok());
        assert!(parse_hash(&digits).is_err());
        assert!(parse_hash(&format!("sha256:{}", &digits[2..])).is_err());
        assert!(parse_hash(&format!("sha256:{}zz", &digits[2..])).is_err());
        assert!(parse_hash(&format!("sha256:{}+a", &digits[2..])).is_err());
    }
}
