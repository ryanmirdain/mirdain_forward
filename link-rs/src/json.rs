//! QJsonValue-style reads of serde_json values: a missing key or a value of another type reads as
//! null, "", 0 or false, as Qt's toString(), toDouble() and toBool() do.

use serde_json::{Map, Value};

pub static NULL: Value = Value::Null;

pub trait J {
    /// The member `key` of an object, or null.
    fn at(&self, key: &str) -> &Value;
    /// The string, or "".
    fn text(&self) -> &str;
    /// The number, or 0.
    fn num(&self) -> f64;
    /// The number, or `default` when this isn't one.
    fn num_or(&self, default: f64) -> f64;
    /// The number as an int (Qt's toInt: 0 unless it's a whole number), or 0.
    fn int(&self) -> i64;
    /// The bool, or false.
    fn flag(&self) -> bool;
    /// The object's members, or none.
    fn members(&self) -> &Map<String, Value>;
    /// The array's items, or none.
    fn items(&self) -> &[Value];
    /// An object without members, or anything that isn't an object.
    fn is_empty_object(&self) -> bool;
}

static EMPTY: std::sync::LazyLock<Map<String, Value>> = std::sync::LazyLock::new(Map::new);

impl J for Value {
    fn at(&self, key: &str) -> &Value {
        self.get(key).unwrap_or(&NULL)
    }
    fn text(&self) -> &str {
        self.as_str().unwrap_or("")
    }
    fn num(&self) -> f64 {
        self.as_f64().unwrap_or(0.0)
    }
    fn num_or(&self, default: f64) -> f64 {
        self.as_f64().unwrap_or(default)
    }
    fn int(&self) -> i64 {
        match self.as_f64() {
            Some(n) if n.fract() == 0.0 => n as i64,
            _ => 0,
        }
    }
    fn flag(&self) -> bool {
        self.as_bool().unwrap_or(false)
    }
    fn members(&self) -> &Map<String, Value> {
        self.as_object().unwrap_or(&EMPTY)
    }
    fn items(&self) -> &[Value] {
        self.as_array().map(Vec::as_slice).unwrap_or(&[])
    }
    fn is_empty_object(&self) -> bool {
        self.as_object().is_none_or(Map::is_empty)
    }
}

/// A number as Qt writes it: whole numbers without a fraction (1, not 1.0).
pub fn num(value: f64) -> Value {
    if value.fract() == 0.0 && value.abs() < 9.0e15 {
        Value::from(value as i64)
    } else {
        serde_json::Number::from_f64(value).map(Value::Number).unwrap_or(Value::Null)
    }
}

/// A string, or null when it's empty.
pub fn text_or_null(text: &str) -> Value {
    if text.is_empty() { Value::Null } else { Value::from(text) }
}

/// Compact JSON, keys sorted, as QJsonDocument::Compact writes it.
pub fn compact(value: &Value) -> String {
    serde_json::to_string(value).expect("JSON serializes")
}

/// Parses JSON, or null when it isn't JSON (QJsonDocument::fromJson's empty document).
pub fn parse(bytes: &[u8]) -> Value {
    serde_json::from_slice(bytes).unwrap_or(Value::Null)
}

pub fn now_ms() -> i64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .expect("clock after 1970")
        .as_millis() as i64
}
