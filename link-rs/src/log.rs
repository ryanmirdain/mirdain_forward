//! Link's log lines: to stderr, as Qt's default message handler writes qInfo, qWarning and
//! qCritical, or into the live console's board while it runs (console.rs).

use std::sync::OnceLock;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Level {
    Info,
    Warning,
    Critical,
}

static CONSOLE: OnceLock<std::sync::Arc<crate::console::Console>> = OnceLock::new();

/// Sends every later line to the console instead of stderr.
pub fn use_console(console: std::sync::Arc<crate::console::Console>) {
    let _ = CONSOLE.set(console);
}

pub fn emit(level: Level, text: String) {
    match CONSOLE.get() {
        Some(console) => console.log(level, &text),
        None => eprintln!("{text}"),
    }
}

/// Renders the console one last time, so a line logged right before exiting shows.
pub fn flush() {
    if let Some(console) = CONSOLE.get() {
        console.render();
    }
}

#[macro_export]
macro_rules! info {
    ($($arg:tt)*) => { $crate::log::emit($crate::log::Level::Info, format!($($arg)*)) };
}

#[macro_export]
macro_rules! warn {
    ($($arg:tt)*) => { $crate::log::emit($crate::log::Level::Warning, format!($($arg)*)) };
}

#[macro_export]
macro_rules! critical {
    ($($arg:tt)*) => { $crate::log::emit($crate::log::Level::Critical, format!($($arg)*)) };
}
