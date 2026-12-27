use std::collections::HashMap;
use std::path::Path;

use anyhow::{Context, Result, bail};
use chrono::NaiveTime;
use serde::{Deserialize, Deserializer, Serialize, de};
use serde_json::{Map, Value};

use crate::camera_key::{self, KeyHash};

/// Settings for one camera. Field names match the JSON keys the firmware reads.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase", deny_unknown_fields)]
pub struct CameraConfig {
    pub interval_minutes: u32,
    /// When not to take photos. Only the server uses it, so it isn't sent to the camera.
    #[serde(skip_serializing)]
    pub low_light_periods: Vec<LowLightPeriod>,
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

impl CameraConfig {
    /// Whether it's too dark for photos at `time` (UTC).
    pub fn is_low_light(&self, time: NaiveTime) -> bool {
        self.low_light_periods
            .iter()
            .any(|period| period.contains(time))
    }
}

/// A daily period in UTC, from `from` up to but not including `to`. It runs past midnight
/// when `to` is earlier than `from`.
#[derive(Debug, Clone, PartialEq, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct LowLightPeriod {
    #[serde(deserialize_with = "deserialize_time")]
    from: NaiveTime,
    #[serde(deserialize_with = "deserialize_time")]
    to: NaiveTime,
}

impl LowLightPeriod {
    fn contains(&self, time: NaiveTime) -> bool {
        if self.from < self.to {
            self.from <= time && time < self.to
        } else {
            self.from <= time || time < self.to
        }
    }
}

fn deserialize_time<'de, D: Deserializer<'de>>(deserializer: D) -> Result<NaiveTime, D::Error> {
    let text = String::deserialize(deserializer)?;
    NaiveTime::parse_from_str(&text, "%H:%M")
        .map_err(|err| de::Error::custom(format!("invalid time '{text}', expected HH:MM: {err}")))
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
    if config.low_light_periods.iter().any(|p| p.from == p.to) {
        bail!("a period in lowLightPeriods must not start and end at the same time");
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
  lowLightPeriods:
    - { from: '09:00', to: '20:00' }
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

    fn is_low_light(yaml: &str, camera_id: &str, time: &str) -> bool {
        let time = NaiveTime::parse_from_str(time, "%H:%M:%S").unwrap();
        let config = Config::parse(yaml).unwrap();
        config.for_camera(camera_id).is_low_light(time)
    }

    #[test]
    fn low_light_period_includes_start_but_not_end() {
        assert!(!is_low_light(YAML, "garden", "08:59:59"));
        assert!(is_low_light(YAML, "garden", "09:00:00"));
        assert!(is_low_light(YAML, "garden", "19:59:59"));
        assert!(!is_low_light(YAML, "garden", "20:00:00"));
    }

    #[test]
    fn low_light_period_can_cross_midnight() {
        let yaml = YAML.replace("from: '09:00', to: '20:00'", "from: '22:00', to: '05:30'");
        assert!(!is_low_light(&yaml, "garden", "21:59:59"));
        assert!(is_low_light(&yaml, "garden", "22:00:00"));
        assert!(is_low_light(&yaml, "garden", "00:00:00"));
        assert!(is_low_light(&yaml, "garden", "05:29:59"));
        assert!(!is_low_light(&yaml, "garden", "05:30:00"));
    }

    #[test]
    fn camera_low_light_periods_replace_default() {
        // Without an override the camera inherits the default's periods
        assert!(is_low_light(YAML, "indoor-plants", "12:00:00"));

        let none = YAML.replace("brightness: 3", "lowLightPeriods: []");
        assert!(!is_low_light(&none, "indoor-plants", "12:00:00"));
        assert!(is_low_light(&none, "garden", "12:00:00"));

        let two = YAML.replace(
            "brightness: 3",
            "lowLightPeriods: [{ from: '01:00', to: '02:00' }, { from: '03:00', to: '04:00' }]",
        );
        assert!(is_low_light(&two, "indoor-plants", "01:30:00"));
        assert!(!is_low_light(&two, "indoor-plants", "02:30:00"));
        assert!(is_low_light(&two, "indoor-plants", "03:30:00"));
        assert!(!is_low_light(&two, "indoor-plants", "12:00:00"));
    }

    #[test]
    fn rejects_invalid_low_light_periods() {
        for period in ["from: '25:00', to: '20:00'", "from: '09:00', to: '09:00'", "from: '09:00'"] {
            let yaml = YAML.replace("from: '09:00', to: '20:00'", period);
            assert!(Config::parse(&yaml).is_err(), "{period}");
        }
    }

    #[test]
    fn low_light_periods_are_not_sent_to_cameras() {
        let config = Config::parse(YAML).unwrap();
        let json = serde_json::to_value(config.for_camera("garden")).unwrap();
        assert!(json.get("lowLightPeriods").is_none());
        assert_eq!(json["intervalMinutes"], 1);
    }

    #[test]
    fn rejects_zero_interval() {
        let yaml = YAML.replace("intervalMinutes: 5", "intervalMinutes: 0");
        assert!(Config::parse(&yaml).is_err());
    }
}
