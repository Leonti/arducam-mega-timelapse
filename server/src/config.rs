use std::collections::HashMap;
use std::path::Path;

use anyhow::{Context, Result, bail};
use serde::{Deserialize, Serialize};
use serde_json::{Map, Value};

use crate::camera_key::{self, KeyHash};

/// Settings for one camera. Field names match the JSON keys the firmware reads.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase", deny_unknown_fields)]
pub struct CameraConfig {
    pub interval_minutes: u32,
    pub exposure_settle_seconds: u32,
    pub auto_exposure: u8,
    pub auto_focus: u8,
    #[serde(rename = "autoISOSensitive")]
    pub auto_iso_sensitive: u8,
    pub auto_white_balance: u8,
    pub auto_white_balance_mode: u8,
    pub absolute_exposure: u32,
    pub brightness: u8,
    pub contrast: u8,
    #[serde(rename = "EV")]
    pub ev: u8,
    #[serde(rename = "ISOSensitivity")]
    pub iso_sensitivity: u8,
    pub saturation: u8,
    pub sharpness: u8,
}

/// Layout of the YAML file: a full `default` config, plus partial per-camera overrides.
#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct ConfigFile {
    default: Map<String, Value>,
    #[serde(default)]
    cameras: HashMap<String, Map<String, Value>>,
    /// `sha256:<hex>` of the key all cameras send, see camera_key.rs.
    #[serde(rename = "cameraKey")]
    camera_key: String,
}

#[derive(Debug)]
pub struct Config {
    default: CameraConfig,
    cameras: HashMap<String, CameraConfig>,
    camera_key: KeyHash,
}

impl Config {
    pub fn load(path: &Path) -> Result<Self> {
        let text = std::fs::read_to_string(path)
            .with_context(|| format!("failed to read config file {}", path.display()))?;
        Self::parse(&text).with_context(|| format!("invalid config file {}", path.display()))
    }

    pub fn parse(yaml: &str) -> Result<Self> {
        let file: ConfigFile = serde_yaml::from_str(yaml)?;

        let default = to_camera_config(file.default.clone()).context("invalid 'default' config")?;

        let cameras = file
            .cameras
            .into_iter()
            .map(|(camera_id, overrides)| {
                let mut merged = file.default.clone();
                merged.extend(overrides);
                let config = to_camera_config(merged)
                    .with_context(|| format!("invalid config for camera '{camera_id}'"))?;
                Ok((camera_id, config))
            })
            .collect::<Result<_>>()?;

        let camera_key = camera_key::parse_hash(&file.camera_key).context("invalid 'cameraKey'")?;

        Ok(Self {
            default,
            cameras,
            camera_key,
        })
    }

    pub fn for_camera(&self, camera_id: &str) -> &CameraConfig {
        self.cameras.get(camera_id).unwrap_or(&self.default)
    }

    pub fn camera_key_hash(&self) -> &KeyHash {
        &self.camera_key
    }
}

/// Keeps a misconfigured camera from sitting powered up for most of its interval
const MAX_EXPOSURE_SETTLE_SECONDS: u32 = 30;

fn to_camera_config(values: Map<String, Value>) -> Result<CameraConfig> {
    let config: CameraConfig = serde_json::from_value(Value::Object(values))?;
    if config.interval_minutes == 0 {
        bail!("intervalMinutes must be at least 1");
    }
    if config.exposure_settle_seconds > MAX_EXPOSURE_SETTLE_SECONDS {
        bail!("exposureSettleSeconds must be at most {MAX_EXPOSURE_SETTLE_SECONDS}");
    }
    if config.auto_focus > 2 {
        bail!("autoFocus must be 0 (off), 1 (single) or 2 (continuous)");
    }
    Ok(config)
}

#[cfg(test)]
mod tests {
    use super::*;

    const YAML: &str = r#"
default:
  intervalMinutes: 1
  exposureSettleSeconds: 5
  autoExposure: 1
  autoFocus: 0
  autoISOSensitive: 1
  autoWhiteBalance: 1
  autoWhiteBalanceMode: 0
  absoluteExposure: 0
  brightness: 0
  contrast: 0
  EV: 0
  ISOSensitivity: 0
  saturation: 0
  sharpness: 0
cameras:
  indoor-plants:
    intervalMinutes: 5
    brightness: 3
cameraKey: 'sha256:abababababababababababababababababababababababababababababababab'
"#;

    #[test]
    fn camera_overrides_are_merged_over_default() {
        let config = Config::parse(YAML).unwrap();
        let camera = config.for_camera("indoor-plants");
        assert_eq!(camera.interval_minutes, 5);
        assert_eq!(camera.brightness, 3);
        assert_eq!(camera.auto_exposure, 1);
    }

    #[test]
    fn unknown_camera_gets_default() {
        let config = Config::parse(YAML).unwrap();
        assert_eq!(config.for_camera("garden"), &config.default);
    }

    #[test]
    fn rejects_unknown_override_key() {
        let yaml = YAML.replace("brightness: 3", "brigthness: 3");
        assert!(Config::parse(&yaml).is_err());
    }

    #[test]
    fn reads_camera_key() {
        let config = Config::parse(YAML).unwrap();
        assert_eq!(config.camera_key_hash(), &[0xab; 32]);

        let invalid = YAML.replace("'sha256:abab", "'abab");
        assert!(Config::parse(&invalid).is_err());
        let missing = YAML.replace("cameraKey:", "# cameraKey:");
        assert!(Config::parse(&missing).is_err());
    }

    #[test]
    fn rejects_zero_interval() {
        let yaml = YAML.replace("intervalMinutes: 5", "intervalMinutes: 0");
        assert!(Config::parse(&yaml).is_err());
    }
}
