//! Link's live terminal display, when it runs on its own in a terminal (LinkConsole.cpp): the code
//! to approve while it links the computer, then a board of its printers, the prints they run, and
//! its latest log lines. It redraws one block in place at the bottom of the terminal; everything
//! Link logs shows in that block instead of scrolling. Without a terminal, or with --plain or
//! NO_COLOR, Link logs plain lines and this isn't used.

use crate::json::J;
use crate::log::Level;
use crate::printer_link::*;
use chrono::{DateTime, Local};
use serde_json::Value;
use std::collections::BTreeMap;
use std::io::{IsTerminal, Write};
use std::sync::{Arc, Mutex};
use std::time::Duration;
use tokio::sync::Notify;

// Redraws this often while something animates (a spinner), else once a second for countdowns.
const ANIMATE: Duration = Duration::from_millis(120);
const IDLE: Duration = Duration::from_millis(1000);
// Finished prints stay on the board this long.
const FINISHED_TASK_SECS: i64 = 60;
const LOG_LINES: usize = 6;
// A scrolling segment waits this many frames at each end of its text.
const SCROLL_PAUSE_FRAMES: i64 = 16;
// Narrower than this, a segment that doesn't fit is cut instead: too little shows to read it scroll.
const MINIMUM_SCROLL_WIDTH: usize = 12;
const SPINNER: [&str; 10] = ["⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"];

// Styles, as SGR parameters.
const PLAIN: &str = "";
const BOLD: &str = "1";
const DIM: &str = "2";
const ACCENT: &str = "1;96";
const GREEN: &str = "92";
const YELLOW: &str = "93";
const RED: &str = "91";
const CYAN: &str = "96";

#[derive(Clone)]
struct Span {
    text: String,
    style: &'static str,
    // Made a terminal hyperlink (OSC 8) where the terminal supports it.
    link: String,
    // Too long for the line, it scrolls through its text instead of being cut.
    scroll: bool,
}

fn span(text: impl Into<String>, style: &'static str) -> Span {
    Span { text: text.into(), style, link: String::new(), scroll: false }
}

fn scrolling(text: impl Into<String>, style: &'static str) -> Span {
    Span { scroll: true, ..span(text, style) }
}

type Line = Vec<Span>;

fn chars(text: &str) -> usize {
    text.chars().count()
}

fn left(text: &str, count: usize) -> String {
    text.chars().take(count).collect()
}

/// The line with its styles, cut to width visible characters. A scrolling span that doesn't fit
/// shows a window onto its text instead, a character further each frame, pausing at both ends;
/// scrolled is set when one does.
fn draw(line: &Line, width: usize, frame: i64, scrolled: &mut bool) -> String {
    let mut out = String::new();
    let mut remaining = width;
    for span in line {
        if remaining == 0 {
            break;
        }
        let mut text = span.text.clone();
        let size = chars(&text);
        if size > remaining && span.scroll && remaining >= MINIMUM_SCROLL_WIDTH {
            let overflow = (size - remaining) as i64;
            let at = frame % (overflow + 2 * SCROLL_PAUSE_FRAMES);
            let start = (at - SCROLL_PAUSE_FRAMES).clamp(0, overflow) as usize;
            text = text.chars().skip(start).take(remaining).collect();
            *scrolled = true;
        } else if size > remaining {
            text = left(&text, remaining.saturating_sub(1)) + "…";
        }
        remaining = remaining.saturating_sub(chars(&text));
        if !span.link.is_empty() {
            out += &format!("\x1b]8;;{}\x1b\\", span.link);
        }
        if span.style.is_empty() {
            out += &text;
        } else {
            out += &format!("\x1b[{}m{text}\x1b[0m", span.style);
        }
        if !span.link.is_empty() {
            out += "\x1b]8;;\x1b\\";
        }
    }
    out
}

fn pad(text: &str, width: usize) -> String {
    let size = chars(text);
    if size >= width { left(text, width) } else { format!("{text}{}", " ".repeat(width - size)) }
}

fn countdown(secs: i64) -> String {
    let secs = secs.max(0);
    format!("{}:{:02}", secs / 60, secs % 60)
}

fn bar(progress: f64, width: usize) -> String {
    let filled = ((progress * width as f64 + 0.5) as usize).min(width);
    "━".repeat(filled) + &"─".repeat(width - filled)
}

fn terminal_size() -> (usize, usize) {
    match terminal_size::terminal_size() {
        Some((terminal_size::Width(width), terminal_size::Height(height))) if width > 0 => (width as usize, height as usize),
        _ => (80, 24),
    }
}

struct Log {
    at: DateTime<Local>,
    level: Level,
    text: String,
}

struct Task {
    printer: String,
    name: String,
    stage: String,
    message: String,
    progress: f64,
    at: DateTime<Local>,
}

struct State {
    api_host: String,
    computer: String,
    organization: i64,
    code: Value,
    code_expires: DateTime<Local>,
    printers: Value,
    list_error: String,
    // By task ID; finished ones linger a while.
    tasks: BTreeMap<String, Task>,
    logs: Vec<Log>,
    frame: i64,
    // Lines the last render drew, to move back over.
    drawn: usize,
    interval: Duration,
}

pub struct Console {
    state: Mutex<State>,
    pending: Notify,
}

impl Console {
    /// Whether stdout is a terminal that can show it, which also turns on its escape codes on Windows.
    pub fn available() -> bool {
        if std::env::var_os("NO_COLOR").is_some() || !std::io::stdout().is_terminal() {
            return false;
        }
        #[cfg(windows)]
        {
            use windows_sys::Win32::Globalization::CP_UTF8;
            use windows_sys::Win32::System::Console::*;
            unsafe {
                let out = GetStdHandle(STD_OUTPUT_HANDLE);
                let mut mode = 0;
                if GetConsoleMode(out, &mut mode) == 0 || SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) == 0 {
                    return false;
                }
                SetConsoleOutputCP(CP_UTF8);
            }
            true
        }
        #[cfg(not(windows))]
        {
            std::env::var("TERM").map_or(true, |term| term != "dumb")
        }
    }

    /// Starts the display; it redraws on its own until Link exits.
    pub fn start(api_url: &str) -> Arc<Self> {
        let url = reqwest::Url::parse(api_url).ok();
        let host = url.as_ref().and_then(|u| u.host_str()).unwrap_or("").to_string();
        let api_host = match url.as_ref().and_then(|u| u.port()) {
            Some(port) => format!("{host}:{port}"),
            None => host,
        };
        let console = Arc::new(Self {
            state: Mutex::new(State {
                api_host,
                computer: String::new(),
                organization: 0,
                code: Value::Null,
                code_expires: Local::now(),
                printers: Value::Array(vec![]),
                list_error: String::new(),
                tasks: BTreeMap::new(),
                logs: Vec::new(),
                frame: 0,
                drawn: 0,
                interval: ANIMATE,
            }),
            pending: Notify::new(),
        });
        write("\n");
        console.render();
        let ticker = console.clone();
        tokio::spawn(async move {
            loop {
                let interval = ticker.state.lock().unwrap().interval;
                tokio::time::sleep(interval).await;
                {
                    let mut state = ticker.state.lock().unwrap();
                    state.frame += 1;
                    // Finished prints leave the board after a while.
                    let cutoff = Local::now() - chrono::Duration::seconds(FINISHED_TASK_SECS);
                    state.tasks.retain(|_, task| {
                        let finished = [TASK_COMPLETE, TASK_FAILED, TASK_CANCELLED].contains(&task.stage.as_str());
                        !(finished && task.at < cutoff)
                    });
                }
                ticker.render();
            }
        });
        let scheduled = console.clone();
        tokio::spawn(async move {
            loop {
                scheduled.pending.notified().await;
                tokio::time::sleep(Duration::from_millis(30)).await;
                scheduled.render();
            }
        });
        console
    }

    fn schedule(&self) {
        self.pending.notify_one();
    }

    pub fn log(&self, level: Level, text: &str) {
        {
            let mut state = self.state.lock().unwrap();
            state.logs.push(Log { at: Local::now(), level, text: text.split_whitespace().collect::<Vec<_>>().join(" ") });
            while state.logs.len() > LOG_LINES {
                state.logs.remove(0);
            }
        }
        // Link may exit right after a critical message, before a scheduled render.
        if level == Level::Critical { self.render() } else { self.schedule() }
    }

    /// The sign-in's /device-codes answer: the code to approve.
    pub fn show_code(&self, code: &Value) {
        let mut state = self.state.lock().unwrap();
        state.code = code.clone();
        state.code_expires = Local::now() + chrono::Duration::seconds(code.at("expires_in").int());
        drop(state);
        self.schedule();
    }

    pub fn linked(&self, computer: &str, organization: i64) {
        let mut state = self.state.lock().unwrap();
        state.computer = computer.to_string();
        state.organization = organization;
        state.code = Value::Null;
        drop(state);
        self.schedule();
    }

    /// The status socket's printers list and listing error, as the service reports them.
    pub fn set_printers(&self, printers: &Value, error: &str) {
        let mut state = self.state.lock().unwrap();
        state.printers = printers.clone();
        state.list_error = error.to_string();
        drop(state);
        self.schedule();
    }

    /// The status socket's task line.
    pub fn task(&self, event: &Value) {
        let mut state = self.state.lock().unwrap();
        state.tasks.insert(
            event.at("id").text().to_string(),
            Task {
                printer: event.at("printer").text().to_string(),
                name: event.at("name").text().to_string(),
                stage: event.at("stage").text().to_string(),
                message: event.at("message").text().to_string(),
                progress: event.at("progress").num_or(-1.0),
                at: Local::now(),
            },
        );
        drop(state);
        self.schedule();
    }

    pub fn render(&self) {
        let mut state = self.state.lock().unwrap();
        let (width, height) = terminal_size();
        let mut animating = false;
        let mut next = lines(&state, width.saturating_sub(1), &mut animating);
        // The tick slows down while nothing animates.
        state.interval = if animating { ANIMATE } else { IDLE };
        // Taller than the terminal, the block couldn't be redrawn in place.
        next.truncate(height.saturating_sub(1).max(1));
        let mut out = String::new();
        if state.drawn > 0 {
            out += &format!("\r\x1b[{}A", state.drawn);
        }
        out += "\x1b[J";
        for line in &next {
            out += line;
            out += "\n";
        }
        state.drawn = next.len();
        write(&out);
    }
}

fn write(text: &str) {
    let mut stdout = std::io::stdout().lock();
    let _ = stdout.write_all(text.as_bytes());
    let _ = stdout.flush();
}

/// The block's lines, cut to width; animating says whether a spinner shows.
fn lines(state: &State, width: usize, animating: &mut bool) -> Vec<String> {
    let now = Local::now();
    let spin = SPINNER[(state.frame as usize) % SPINNER.len()];
    let mut out: Vec<Line> = Vec::new();

    let mut header = vec![span("  ◆ ", ACCENT), span("Mirdain Forward Link", BOLD)];
    let mut context = Vec::new();
    if !state.computer.is_empty() {
        context.push(state.computer.clone());
    }
    if state.organization > 0 {
        context.push(format!("organization {}", state.organization));
    }
    context.push(state.api_host.clone());
    header.push(span(format!("   {}", context.join(" · ")), DIM));
    out.push(header);
    out.push(vec![]);

    if !state.code.is_empty_object() {
        // Linking: the code to approve, boxed, and where to approve it.
        let user_code = state.code.at("user_code").text();
        let complete = state.code.at("verification_uri_complete").text();
        let rule = "─".repeat(chars(user_code) + 6);
        out.push(vec![span("  Link this computer to a Mirdain organization", BOLD)]);
        out.push(vec![]);
        out.push(vec![span(format!("    ╭{rule}╮"), CYAN)]);
        out.push(vec![span("    │   ", CYAN), span(user_code, ACCENT), span("   │", CYAN)]);
        out.push(vec![span(format!("    ╰{rule}╯"), CYAN)]);
        out.push(vec![]);
        out.push(vec![span("  Open  ", DIM), Span { link: complete.to_string(), ..span(complete, "4;96") }]);
        out.push(vec![
            span("  or enter the code in Settings › Linked computers › Link a computer at ", DIM),
            span(state.code.at("verification_uri").text(), DIM),
        ]);
        out.push(vec![]);
        out.push(vec![
            span(format!("  {spin} "), CYAN),
            span("Waiting for approval", PLAIN),
            span(format!(" · code expires in {}", countdown((state.code_expires - now).num_seconds())), DIM),
        ]);
        *animating = true;
    } else if state.organization > 0 {
        // Running: each printer and its state.
        let printers = state.printers.items();
        let connected = printers.iter().filter(|p| p.at("state").text() == CONNECTED).count();
        let name_width = printers.iter().map(|p| chars(p.at("name").text())).fold(8, usize::max).min(28);
        out.push(vec![
            span("  PRINTERS", BOLD),
            span(
                if printers.is_empty() { String::new() } else { format!("  {connected} of {} connected", printers.len()) },
                DIM,
            ),
        ]);
        if !state.list_error.is_empty() {
            out.push(vec![span("  ! ", RED), scrolling(format!("Couldn’t list the printers: {}", state.list_error), RED)]);
        }
        if printers.is_empty() && state.list_error.is_empty() {
            out.push(vec![span(format!("  {spin} "), CYAN), span("Looking for the organization’s printers", DIM)]);
        }
        for printer in printers {
            let printer_state = printer.at("state").text();
            let name = pad(printer.at("name").text(), name_width);
            let (mut mark, mut label) = (span("●", GREEN), span("Connected", GREEN));
            let mut after: Line = vec![];
            if printer_state == STANDBY {
                mark = span("◐", CYAN);
                label = span("Standby", CYAN);
                after.push(span("  another Forward leads it", DIM));
            } else if printer_state == CHECKING || printer_state == CONNECTING {
                mark = span(spin, YELLOW);
                label = span(if printer_state == CHECKING { "Reaching the printer" } else { "Connecting to Mirdain" }, YELLOW);
                *animating = true;
            } else if printer_state == NOT_CONNECTED {
                mark = span("○", RED);
                label = span("Not connected", RED);
                if printer.get("retry_at").is_some() {
                    let retry_at = printer.at("retry_at").num() as i64;
                    after.push(span(format!("  retry in {}", countdown((retry_at - now.timestamp_millis()) / 1000)), DIM));
                }
            }
            let mut line = vec![span("  ", PLAIN), mark, span(format!("  {name}  "), BOLD), label];
            line.extend(after);
            out.push(line);
            let detail = printer.at("detail").text();
            if !detail.is_empty() {
                out.push(vec![span(format!("     {}", " ".repeat(name_width + 2)), PLAIN), scrolling(detail, DIM)]);
            }
        }

        if !state.tasks.is_empty() {
            out.push(vec![]);
            out.push(vec![span("  PRINTS", BOLD)]);
            for (id, task) in &state.tasks {
                let title = pad(&if task.name.is_empty() { format!("Task {}", left(id, 8)) } else { task.name.clone() }, 24);
                let mut line = vec![span(format!("  {}", pad(&task.printer, name_width + 3)), PLAIN), span(format!("{title}  "), BOLD)];
                match task.stage.as_str() {
                    TASK_COMPLETE => line.push(span("✓ Complete", GREEN)),
                    TASK_FAILED => line.push(span("✗ Failed", RED)),
                    TASK_CANCELLED => line.push(span("✗ Cancelled", YELLOW)),
                    TASK_PRINTING => line.push(span("▶ Printing", CYAN)),
                    stage => {
                        let step = match stage {
                            TASK_RECEIVED => "Received",
                            TASK_DOWNLOADING => "Downloading",
                            _ => "Sending",
                        };
                        if task.progress >= 0.0 {
                            line.push(span(bar(task.progress, 16), CYAN));
                            line.push(span(format!(" {:>3}%  ", (task.progress * 100.0) as i64), PLAIN));
                        } else {
                            line.push(span(format!("{spin} "), CYAN));
                        }
                        line.push(span(step, DIM));
                        *animating = true;
                    }
                }
                if !task.message.is_empty() {
                    line.push(span("  ", PLAIN));
                    line.push(scrolling(task.message.clone(), DIM));
                }
                out.push(line);
            }
        }
    } else {
        out.push(vec![span(format!("  {spin} "), CYAN), span("Starting", DIM)]);
        *animating = true;
    }

    if !state.logs.is_empty() {
        out.push(vec![]);
        out.push(vec![span("  LOG", BOLD)]);
        for entry in &state.logs {
            let style = match entry.level {
                Level::Warning => YELLOW,
                Level::Critical => RED,
                Level::Info => DIM,
            };
            out.push(vec![span(format!("  {}  ", entry.at.format("%H:%M:%S")), DIM), scrolling(entry.text.clone(), style)]);
        }
    }
    out.push(vec![]);
    out.push(vec![span("  Ctrl+C to stop", DIM)]);

    let mut scrolled = false;
    let drawn = out.iter().map(|line| draw(line, width, state.frame, &mut scrolled)).collect();
    // Scrolling text moves each frame.
    if scrolled {
        *animating = true;
    }
    drawn
}
