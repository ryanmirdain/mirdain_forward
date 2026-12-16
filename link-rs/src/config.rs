//! Forward's settings file (AppConfig.cpp): printers.json, which Link only reads, and Link's own
//! link.json beside it, in Qt's AppDataLocation for the application "Mirdain Forward".

use crate::json::J;
use serde_json::{Map, Value};
use std::path::PathBuf;

pub struct Config {
    path: PathBuf,
    data: Map<String, Value>,
}

/// QStandardPaths::AppDataLocation with the application name "Mirdain Forward" and no
/// organization name.
pub fn app_data_dir() -> PathBuf {
    let home = || PathBuf::from(std::env::var_os("HOME").expect("HOME is set"));
    let base = if cfg!(target_os = "macos") {
        home().join("Library/Application Support")
    } else if cfg!(windows) {
        PathBuf::from(std::env::var_os("APPDATA").expect("APPDATA is set"))
    } else {
        match std::env::var_os("XDG_DATA_HOME").map(PathBuf::from) {
            Some(path) if path.is_absolute() => path,
            _ => home().join(".local/share"),
        }
    };
    base.join("Mirdain Forward")
}

impl Config {
    pub fn open(file_name: &str) -> Self {
        let path = app_data_dir().join(file_name);
        let mut data = Map::new();
        if path.exists() {
            let bytes = std::fs::read(&path).unwrap_or_else(|error| panic!("{}: {error}", path.display()));
            data = match serde_json::from_slice(&bytes) {
                Ok(Value::Object(object)) => object,
                _ => panic!("Invalid app settings: {}", path.display()),
            };
            for name in ["printers", "preferences", "account"] {
                if data.get(name).is_some_and(|value| !value.is_object()) {
                    panic!("Invalid settings section: {name}");
                }
            }
        }
        Self { path, data }
    }

    pub fn section(&self, name: &str) -> Value {
        Value::Object(self.data.get(name).map(|value| value.members().clone()).unwrap_or_default())
    }

    pub fn set_section(&mut self, name: &str, value: Value) {
        let mut updated = self.data.clone();
        updated.insert(name.to_string(), value);
        std::fs::create_dir_all(self.path.parent().expect("settings file has a folder"))
            .unwrap_or_else(|error| panic!("Cannot create settings directory: {}: {error}", self.path.display()));
        // Indented as QJsonDocument writes it, and replaced in one step as QSaveFile does.
        let mut bytes = Vec::new();
        let formatter = serde_json::ser::PrettyFormatter::with_indent(b"    ");
        let mut serializer = serde_json::Serializer::with_formatter(&mut bytes, formatter);
        serde::Serialize::serialize(&updated, &mut serializer).expect("JSON serializes");
        bytes.push(b'\n');
        let temporary = self.path.with_extension("json.tmp");
        std::fs::write(&temporary, &bytes)
            .and_then(|_| std::fs::rename(&temporary, &self.path))
            .unwrap_or_else(|error| panic!("Cannot save app settings: {error}"));
        self.data = updated;
    }
}
