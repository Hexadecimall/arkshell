//! Ergonomic, zero-dependency Rust SDK for building Ark Shell JSON-RPC 2.0 plugins.
//!
//! # Quick Start
//! ```no_run
//! use ark_plugin_sdk::{Hook, Plugin, Response};
//!
//! fn main() {
//!     Plugin::builder("my-plugin", "0.1.0")
//!         .description("Example Ark plugin in Rust")
//!         .command("hello", |ctx| {
//!             let who = ctx.args().first().map(String::as_str).unwrap_or("world");
//!             Response::text(format!("Hello from Rust, {who}!\n"))
//!         })
//!         .hook(Hook::Precmd, |_ctx| Response::ok())
//!         .run();
//! }
//! ```

pub mod json;
pub mod native;

use json::JsonValue;
use std::collections::HashMap;
use std::io::{self, BufRead, Write};

/// Shell lifecycle hooks supported by Ark.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Hook {
    Precmd,
    Preexec,
    Postexec,
    Chpwd,
    CommandNotFound,
    Exit,
    GhostProvider,
    Custom(String),
}

impl Hook {
    pub fn as_str(&self) -> &str {
        match self {
            Hook::Precmd => "precmd",
            Hook::Preexec => "preexec",
            Hook::Postexec => "postexec",
            Hook::Chpwd => "chpwd",
            Hook::CommandNotFound => "command_not_found",
            Hook::Exit => "exit",
            Hook::GhostProvider => "ghost_provider",
            Hook::Custom(s) => s.as_str(),
        }
    }
}

/// Emit live streaming output or status-bar updates while a command is running.
pub struct StreamWriter;

impl StreamWriter {
    pub fn stdout(&self, text: impl AsRef<str>) {
        let mut p = JsonValue::object();
        p.set("stdout", JsonValue::from(text.as_ref()));
        emit_notification("stream", p);
    }

    pub fn stderr(&self, text: impl AsRef<str>) {
        let mut p = JsonValue::object();
        p.set("stderr", JsonValue::from(text.as_ref()));
        emit_notification("stream", p);
    }

    pub fn update_chrome_pill(&self, id: impl AsRef<str>, text: impl AsRef<str>) {
        let mut p = JsonValue::object();
        p.set("id", JsonValue::from(id.as_ref()));
        p.set("text", JsonValue::from(text.as_ref()));
        emit_notification("chrome", p);
    }
}

fn emit_notification(method: &str, params: JsonValue) {
    let mut msg = JsonValue::object();
    msg.set("jsonrpc", JsonValue::from("2.0"));
    msg.set("method", JsonValue::from(method));
    msg.set("params", params);
    let mut out = io::stdout().lock();
    let _ = writeln!(out, "{}", msg.to_json_string());
    let _ = out.flush();
}

/// Context passed to `on_init` during the JSON-RPC handshake.
#[derive(Debug, Clone)]
pub struct InitCtx {
    pub ark_version: String,
    pub cwd: String,
    pub config_dir: String,
    pub data_dir: String,
    pub rows: u16,
    pub cols: u16,
    pub interactive: bool,
}

/// Context passed to command handlers.
pub struct CommandCtx {
    pub name: String,
    pub cwd: String,
    pub argv: Vec<String>,
    pub stdin: String,
    pub data_dir: String,
    pub rows: u16,
    pub cols: u16,
    pub last_status: i32,
    pub last_duration_ms: i64,
    pub stdin_is_tty: bool,
    pub stdout_is_tty: bool,
    pub stream: StreamWriter,
}

impl CommandCtx {
    pub fn args(&self) -> &[String] {
        &self.argv
    }
    pub fn cwd(&self) -> &str {
        &self.cwd
    }
    pub fn stdin(&self) -> &str {
        &self.stdin
    }
    pub fn data_dir(&self) -> &str {
        &self.data_dir
    }
    pub fn terminal_size(&self) -> (u16, u16) {
        (self.rows, self.cols)
    }
}

/// Context passed to hook handlers.
pub struct HookCtx {
    pub event: String,
    pub cwd: String,
    pub argv: Vec<String>,
    pub buffer: String,
    pub cursor: usize,
    pub stream: StreamWriter,
}

/// Context passed to Tab-completion handlers.
pub struct CompleteCtx {
    pub command: String,
    pub words: Vec<String>,
    pub word_index: usize,
    pub current_word: String,
    pub cwd: String,
}

/// Context passed to keybinding handlers.
pub struct KeybindCtx {
    pub action: String,
    pub key: String,
    pub buffer: String,
    pub cursor: usize,
    pub cwd: String,
}

/// A single Tab-completion candidate.
#[derive(Debug, Clone)]
pub struct Completion {
    pub text: String,
    pub desc: String,
}

impl Completion {
    pub fn new(text: impl Into<String>, desc: impl Into<String>) -> Self {
        Self {
            text: text.into(),
            desc: desc.into(),
        }
    }
}

/// Response returned from a completion handler.
#[derive(Debug, Default, Clone)]
pub struct CompleteResponse {
    pub items: Vec<Completion>,
    pub suppress_files: bool,
}

impl CompleteResponse {
    pub fn items(items: Vec<Completion>) -> Self {
        Self {
            items,
            suppress_files: false,
        }
    }

    pub fn suppress_files(mut self, yes: bool) -> Self {
        self.suppress_files = yes;
        self
    }

    fn into_json(self) -> JsonValue {
        let mut obj = JsonValue::object();
        let arr: Vec<JsonValue> = self
            .items
            .into_iter()
            .map(|c| {
                let mut o = JsonValue::object();
                o.set("text", JsonValue::from(c.text));
                if !c.desc.is_empty() {
                    o.set("desc", JsonValue::from(c.desc));
                }
                o
            })
            .collect();
        obj.set("items", JsonValue::array(arr));
        if self.suppress_files {
            obj.set("suppress_files", JsonValue::Bool(true));
        }
        obj
    }
}

/// Builder for a structured response returned by commands, hooks, and keybinds.
#[derive(Debug, Default, Clone)]
pub struct Response {
    stdout: String,
    stderr: String,
    status: i32,
    suggestion: Option<String>,
    table: Option<JsonValue>,
    set_env: Vec<(String, String)>,
    unset_env: Vec<String>,
    set_uvar: Vec<(String, String)>,
    unset_uvar: Vec<String>,
    set_alias: Vec<(String, String)>,
    unset_alias: Vec<String>,
    run_interactive: Vec<String>,
    chdir: Option<String>,
    chrome: Vec<(String, String)>,
    chrome_add: Vec<(String, String, String, String)>,
    chrome_remove: Vec<String>,
    highlight_rules: Vec<(String, String)>,
    eval: Option<String>,
    set_buffer: Option<String>,
    set_cursor: Option<usize>,
    insert_text: Option<String>,
    post_display: Option<String>,
    accept_line: bool,
    cancel_line: bool,
    clear_screen: bool,
    reset_prompt: bool,
}

impl Response {
    pub fn ok() -> Self {
        Self::default()
    }

    pub fn text(s: impl Into<String>) -> Self {
        Self {
            stdout: s.into(),
            ..Self::default()
        }
    }

    pub fn error(status: i32, msg: impl Into<String>) -> Self {
        Self {
            stderr: msg.into(),
            status,
            ..Self::default()
        }
    }

    /// Render a structured JSON array of records (or any JsonValue) as an Ark Nu-style table.
    pub fn table(value: JsonValue) -> Self {
        Self {
            table: Some(value),
            ..Self::default()
        }
    }

    /// Return a ghost-text autosuggestion (for `Hook::GhostProvider`).
    pub fn suggestion(text: impl Into<String>) -> Self {
        Self {
            suggestion: Some(text.into()),
            ..Self::default()
        }
    }

    pub fn stdout(mut self, s: impl Into<String>) -> Self {
        self.stdout.push_str(&s.into());
        self
    }

    pub fn stderr(mut self, s: impl Into<String>) -> Self {
        self.stderr.push_str(&s.into());
        self
    }

    pub fn status(mut self, code: i32) -> Self {
        self.status = code;
        self
    }

    pub fn set_env(mut self, key: impl Into<String>, val: impl Into<String>) -> Self {
        self.set_env.push((key.into(), val.into()));
        self
    }

    pub fn unset_env(mut self, key: impl Into<String>) -> Self {
        self.unset_env.push(key.into());
        self
    }

    pub fn set_uvar(mut self, key: impl Into<String>, val: impl Into<String>) -> Self {
        self.set_uvar.push((key.into(), val.into()));
        self
    }

    pub fn unset_uvar(mut self, key: impl Into<String>) -> Self {
        self.unset_uvar.push(key.into());
        self
    }

    pub fn set_alias(mut self, name: impl Into<String>, expansion: impl Into<String>) -> Self {
        self.set_alias.push((name.into(), expansion.into()));
        self
    }

    pub fn unset_alias(mut self, name: impl Into<String>) -> Self {
        self.unset_alias.push(name.into());
        self
    }

    /// Hand over the full interactive terminal to an external program or TUI after returning.
    pub fn run_interactive<I, S>(mut self, argv: I) -> Self
    where
        I: IntoIterator<Item = S>,
        S: Into<String>,
    {
        self.run_interactive = argv.into_iter().map(Into::into).collect();
        self
    }

    pub fn chdir(mut self, dir: impl Into<String>) -> Self {
        self.chdir = Some(dir.into());
        self
    }

    pub fn chrome(mut self, pill_id: impl Into<String>, text: impl Into<String>) -> Self {
        self.chrome.push((pill_id.into(), text.into()));
        self
    }

    pub fn chrome_add(
        mut self,
        slot: impl Into<String>,
        id: impl Into<String>,
        text: impl Into<String>,
        color: impl Into<String>,
    ) -> Self {
        self.chrome_add
            .push((slot.into(), id.into(), text.into(), color.into()));
        self
    }

    pub fn chrome_remove(mut self, id: impl Into<String>) -> Self {
        self.chrome_remove.push(id.into());
        self
    }

    pub fn highlight_rule(mut self, pattern: impl Into<String>, color: impl Into<String>) -> Self {
        self.highlight_rules.push((pattern.into(), color.into()));
        self
    }

    pub fn eval(mut self, ark_code: impl Into<String>) -> Self {
        self.eval = Some(ark_code.into());
        self
    }

    pub fn set_buffer(mut self, text: impl Into<String>) -> Self {
        self.set_buffer = Some(text.into());
        self
    }

    pub fn set_cursor(mut self, pos: usize) -> Self {
        self.set_cursor = Some(pos);
        self
    }

    pub fn insert_text(mut self, text: impl Into<String>) -> Self {
        self.insert_text = Some(text.into());
        self
    }

    pub fn post_display(mut self, text: impl Into<String>) -> Self {
        self.post_display = Some(text.into());
        self
    }

    pub fn accept_line(mut self) -> Self {
        self.accept_line = true;
        self
    }

    pub fn cancel_line(mut self) -> Self {
        self.cancel_line = true;
        self
    }

    pub fn clear_screen(mut self) -> Self {
        self.clear_screen = true;
        self
    }

    pub fn reset_prompt(mut self) -> Self {
        self.reset_prompt = true;
        self
    }

    pub fn into_json(self) -> JsonValue {
        let mut o = JsonValue::object();
        o.set("status", JsonValue::from(self.status));
        if !self.stdout.is_empty() {
            o.set("stdout", JsonValue::from(self.stdout));
        }
        if !self.stderr.is_empty() {
            o.set("stderr", JsonValue::from(self.stderr));
        }
        if let Some(s) = self.suggestion {
            o.set("suggestion", JsonValue::from(s));
        }
        if let Some(t) = self.table {
            o.set("table", t);
        }
        if !self.set_env.is_empty() {
            let mut m = JsonValue::object();
            for (k, v) in self.set_env {
                m.set(k, JsonValue::from(v));
            }
            o.set("set_env", m);
        }
        if !self.unset_env.is_empty() {
            o.set(
                "unset_env",
                JsonValue::array(self.unset_env.into_iter().map(JsonValue::from).collect()),
            );
        }
        if !self.set_uvar.is_empty() {
            let mut m = JsonValue::object();
            for (k, v) in self.set_uvar {
                m.set(k, JsonValue::from(v));
            }
            o.set("set_uvar", m);
        }
        if !self.unset_uvar.is_empty() {
            o.set(
                "unset_uvar",
                JsonValue::array(self.unset_uvar.into_iter().map(JsonValue::from).collect()),
            );
        }
        if !self.set_alias.is_empty() {
            let mut m = JsonValue::object();
            for (k, v) in self.set_alias {
                m.set(k, JsonValue::from(v));
            }
            o.set("set_alias", m);
        }
        if !self.unset_alias.is_empty() {
            o.set(
                "unset_alias",
                JsonValue::array(self.unset_alias.into_iter().map(JsonValue::from).collect()),
            );
        }
        if !self.run_interactive.is_empty() {
            o.set(
                "run_interactive",
                JsonValue::array(self.run_interactive.into_iter().map(JsonValue::from).collect()),
            );
        }
        if let Some(d) = self.chdir {
            o.set("chdir", JsonValue::from(d));
        }
        if !self.chrome.is_empty() {
            let mut m = JsonValue::object();
            for (k, v) in self.chrome {
                m.set(k, JsonValue::from(v));
            }
            o.set("chrome", m);
        }
        if !self.chrome_add.is_empty() {
            let arr = self
                .chrome_add
                .into_iter()
                .map(|(slot, id, text, color)| {
                    let mut p = JsonValue::object();
                    p.set("slot", JsonValue::from(slot));
                    p.set("id", JsonValue::from(id));
                    p.set("text", JsonValue::from(text));
                    p.set("color", JsonValue::from(color));
                    p
                })
                .collect();
            o.set("chrome_add", JsonValue::array(arr));
        }
        if !self.chrome_remove.is_empty() {
            o.set(
                "chrome_remove",
                JsonValue::array(self.chrome_remove.into_iter().map(JsonValue::from).collect()),
            );
        }
        if !self.highlight_rules.is_empty() {
            let arr = self
                .highlight_rules
                .into_iter()
                .map(|(pat, col)| {
                    let mut r = JsonValue::object();
                    r.set("pattern", JsonValue::from(pat));
                    r.set("color", JsonValue::from(col));
                    r
                })
                .collect();
            o.set("highlight_rules", JsonValue::array(arr));
        }
        if let Some(code) = self.eval {
            o.set("eval", JsonValue::from(code));
        }
        if let Some(b) = self.set_buffer {
            o.set("set_buffer", JsonValue::from(b));
        }
        if let Some(c) = self.set_cursor {
            o.set("set_cursor", JsonValue::from(c));
        }
        if let Some(t) = self.insert_text {
            o.set("insert_text", JsonValue::from(t));
        }
        if let Some(p) = self.post_display {
            o.set("post_display", JsonValue::from(p));
        }
        if self.accept_line {
            o.set("accept_line", JsonValue::Bool(true));
        }
        if self.cancel_line {
            o.set("cancel_line", JsonValue::Bool(true));
        }
        if self.clear_screen {
            o.set("clear_screen", JsonValue::Bool(true));
        }
        if self.reset_prompt {
            o.set("reset_prompt", JsonValue::Bool(true));
        }
        o
    }
}

struct CmdEntry {
    name: String,
    timeout_ms: Option<u32>,
    handler: Box<dyn FnMut(&CommandCtx) -> Response>,
}

struct PillDecl {
    slot: String,
    id: String,
    text: String,
    color: String,
}

struct KeybindEntry {
    key: String,
    action: String,
    handler: Box<dyn FnMut(&KeybindCtx) -> Response>,
}

/// Main Ark plugin builder and runtime event loop.
pub struct Plugin {
    name: String,
    version: String,
    description: String,
    timeout_ms: u32,
    commands: Vec<CmdEntry>,
    hooks: HashMap<String, Box<dyn FnMut(&HookCtx) -> Response>>,
    hook_order: Vec<String>,
    completers: HashMap<String, Box<dyn FnMut(&CompleteCtx) -> CompleteResponse>>,
    completer_order: Vec<String>,
    keybinds: Vec<KeybindEntry>,
    highlight_rules: Vec<(String, String)>,
    chrome_pills: Vec<PillDecl>,
    on_init: Option<Box<dyn FnMut(&InitCtx)>>,
}

impl Plugin {
    pub fn builder(name: impl Into<String>, version: impl Into<String>) -> Self {
        Self {
            name: name.into(),
            version: version.into(),
            description: String::new(),
            timeout_ms: 5000,
            commands: Vec::new(),
            hooks: HashMap::new(),
            hook_order: Vec::new(),
            completers: HashMap::new(),
            completer_order: Vec::new(),
            keybinds: Vec::new(),
            highlight_rules: Vec::new(),
            chrome_pills: Vec::new(),
            on_init: None,
        }
    }

    pub fn on_init<F>(mut self, handler: F) -> Self
    where
        F: FnMut(&InitCtx) + 'static,
    {
        self.on_init = Some(Box::new(handler));
        self
    }

    pub fn description(mut self, desc: impl Into<String>) -> Self {
        self.description = desc.into();
        self
    }

    pub fn timeout_ms(mut self, ms: u32) -> Self {
        self.timeout_ms = ms;
        self
    }

    pub fn command<F>(mut self, name: impl Into<String>, handler: F) -> Self
    where
        F: FnMut(&CommandCtx) -> Response + 'static,
    {
        self.commands.push(CmdEntry {
            name: name.into(),
            timeout_ms: None,
            handler: Box::new(handler),
        });
        self
    }

    pub fn command_with_timeout<F>(mut self, name: impl Into<String>, timeout_ms: u32, handler: F) -> Self
    where
        F: FnMut(&CommandCtx) -> Response + 'static,
    {
        self.commands.push(CmdEntry {
            name: name.into(),
            timeout_ms: Some(timeout_ms),
            handler: Box::new(handler),
        });
        self
    }

    pub fn hook<F>(mut self, hook: Hook, handler: F) -> Self
    where
        F: FnMut(&HookCtx) -> Response + 'static,
    {
        let ev = hook.as_str().to_string();
        if !self.hooks.contains_key(&ev) {
            self.hook_order.push(ev.clone());
        }
        self.hooks.insert(ev, Box::new(handler));
        self
    }

    pub fn completer<F>(mut self, command: impl Into<String>, handler: F) -> Self
    where
        F: FnMut(&CompleteCtx) -> CompleteResponse + 'static,
    {
        let cmd = command.into();
        if !self.completers.contains_key(&cmd) {
            self.completer_order.push(cmd.clone());
        }
        self.completers.insert(cmd, Box::new(handler));
        self
    }

    pub fn keybind<F>(
        mut self,
        key: impl Into<String>,
        action: impl Into<String>,
        handler: F,
    ) -> Self
    where
        F: FnMut(&KeybindCtx) -> Response + 'static,
    {
        self.keybinds.push(KeybindEntry {
            key: key.into(),
            action: action.into(),
            handler: Box::new(handler),
        });
        self
    }

    pub fn highlight_rule(mut self, pattern: impl Into<String>, color: impl Into<String>) -> Self {
        self.highlight_rules.push((pattern.into(), color.into()));
        self
    }

    pub fn chrome_pill(
        mut self,
        slot: impl Into<String>,
        id: impl Into<String>,
        text: impl Into<String>,
        color: impl Into<String>,
    ) -> Self {
        self.chrome_pills.push(PillDecl {
            slot: slot.into(),
            id: id.into(),
            text: text.into(),
            color: color.into(),
        });
        self
    }

    /// Process a single JSON-RPC 2.0 request line and return the response JSON value.
    pub fn handle_request(&mut self, req: &JsonValue) -> JsonValue {
        let id = req.get("id").cloned().unwrap_or(JsonValue::Null);
        let method = req.get("method").and_then(|v| v.as_str()).unwrap_or("");
        let params = req.get("params");

        let result = match method {
            "init" => {
                if let Some(cb) = self.on_init.as_mut() {
                    let ic = InitCtx {
                        ark_version: params
                            .and_then(|p| p.get("ark_version"))
                            .and_then(|v| v.as_str())
                            .unwrap_or("")
                            .to_string(),
                        cwd: params
                            .and_then(|p| p.get("cwd"))
                            .and_then(|v| v.as_str())
                            .unwrap_or("")
                            .to_string(),
                        config_dir: params
                            .and_then(|p| p.get("config_dir"))
                            .and_then(|v| v.as_str())
                            .unwrap_or("")
                            .to_string(),
                        data_dir: params
                            .and_then(|p| p.get("data_dir"))
                            .and_then(|v| v.as_str())
                            .unwrap_or("")
                            .to_string(),
                        rows: params
                            .and_then(|p| p.get("rows"))
                            .and_then(|v| v.as_i64())
                            .unwrap_or(24)
                            .clamp(1, 65535) as u16,
                        cols: params
                            .and_then(|p| p.get("cols"))
                            .and_then(|v| v.as_i64())
                            .unwrap_or(80)
                            .clamp(1, 65535) as u16,
                        interactive: params
                            .and_then(|p| p.get("interactive"))
                            .and_then(|v| match v {
                                JsonValue::Bool(b) => Some(*b),
                                _ => None,
                            })
                            .unwrap_or(false),
                    };
                    cb(&ic);
                }
                self.build_init_result()
            }
            "exec" => self.dispatch_exec(params),
            "hook" => self.dispatch_hook(params),
            "complete" => self.dispatch_complete(params),
            "keybind" => self.dispatch_keybind(params),
            other => {
                let mut err = JsonValue::object();
                err.set("code", JsonValue::from(-32601));
                err.set("message", JsonValue::from(format!("unknown method: {other}")));
                let mut resp = JsonValue::object();
                resp.set("jsonrpc", JsonValue::from("2.0"));
                resp.set("id", id);
                resp.set("error", err);
                return resp;
            }
        };

        let mut resp = JsonValue::object();
        resp.set("jsonrpc", JsonValue::from("2.0"));
        resp.set("id", id);
        resp.set("result", result);
        resp
    }

    /// Run the JSON-RPC 2.0 stdin/stdout loop until Ark closes stdin.
    pub fn run(mut self) {
        let stdin = io::stdin();
        let mut line = String::new();
        let mut reader = stdin.lock();
        loop {
            line.clear();
            match reader.read_line(&mut line) {
                Ok(0) | Err(_) => break,
                Ok(_) => {
                    let trimmed = line.trim();
                    if trimmed.is_empty() {
                        continue;
                    }
                    if let Ok(req) = json::parse(trimmed) {
                        let resp = self.handle_request(&req);
                        let mut out = io::stdout().lock();
                        if writeln!(out, "{}", resp.to_json_string()).is_err() {
                            break;
                        }
                        let _ = out.flush();
                    }
                }
            }
        }
    }

    fn build_init_result(&self) -> JsonValue {
        let mut res = JsonValue::object();
        res.set("name", JsonValue::from(self.name.as_str()));
        res.set("version", JsonValue::from(self.version.as_str()));
        if !self.description.is_empty() {
            res.set("description", JsonValue::from(self.description.as_str()));
        }
        res.set("timeout_ms", JsonValue::from(self.timeout_ms as i64));

        let cmds: Vec<JsonValue> = self
            .commands
            .iter()
            .map(|c| {
                if let Some(tm) = c.timeout_ms {
                    let mut o = JsonValue::object();
                    o.set("name", JsonValue::from(c.name.as_str()));
                    o.set("timeout_ms", JsonValue::from(tm as i64));
                    o
                } else {
                    JsonValue::from(c.name.as_str())
                }
            })
            .collect();
        res.set("commands", JsonValue::array(cmds));

        res.set(
            "hooks",
            JsonValue::array(
                self.hook_order
                    .iter()
                    .map(|h| JsonValue::from(h.as_str()))
                    .collect(),
            ),
        );

        res.set(
            "completions",
            JsonValue::array(
                self.completer_order
                    .iter()
                    .map(|c| JsonValue::from(c.as_str()))
                    .collect(),
            ),
        );

        let kbs: Vec<JsonValue> = self
            .keybinds
            .iter()
            .map(|kb| {
                let mut o = JsonValue::object();
                o.set("key", JsonValue::from(kb.key.as_str()));
                o.set("action", JsonValue::from(kb.action.as_str()));
                o
            })
            .collect();
        res.set("keybinds", JsonValue::array(kbs));

        let hls: Vec<JsonValue> = self
            .highlight_rules
            .iter()
            .map(|(p, c)| {
                let mut o = JsonValue::object();
                o.set("pattern", JsonValue::from(p.as_str()));
                o.set("color", JsonValue::from(c.as_str()));
                o
            })
            .collect();
        res.set("highlight_rules", JsonValue::array(hls));

        let pills: Vec<JsonValue> = self
            .chrome_pills
            .iter()
            .map(|p| {
                let mut o = JsonValue::object();
                o.set("slot", JsonValue::from(p.slot.as_str()));
                o.set("id", JsonValue::from(p.id.as_str()));
                o.set("text", JsonValue::from(p.text.as_str()));
                o.set("color", JsonValue::from(p.color.as_str()));
                o
            })
            .collect();
        res.set("chrome_pills", JsonValue::array(pills));
        res
    }

    fn dispatch_exec(&mut self, params: Option<&JsonValue>) -> JsonValue {
        let name = params
            .and_then(|p| p.get("name"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let cwd = params
            .and_then(|p| p.get("cwd"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let argv = extract_string_list(params.and_then(|p| p.get("argv")));
        let stdin = params
            .and_then(|p| p.get("stdin"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let data_dir = params
            .and_then(|p| p.get("data_dir"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let rows = params
            .and_then(|p| p.get("rows"))
            .and_then(|v| v.as_i64())
            .unwrap_or(24)
            .clamp(1, 65535) as u16;
        let cols = params
            .and_then(|p| p.get("cols"))
            .and_then(|v| v.as_i64())
            .unwrap_or(80)
            .clamp(1, 65535) as u16;
        let last_status = params
            .and_then(|p| p.get("last_status"))
            .and_then(|v| v.as_i64())
            .unwrap_or(0) as i32;
        let last_duration_ms = params
            .and_then(|p| p.get("last_duration_ms"))
            .and_then(|v| v.as_i64())
            .unwrap_or(0);
        let stdin_is_tty = params
            .and_then(|p| p.get("stdin_is_tty"))
            .and_then(|v| match v {
                JsonValue::Bool(b) => Some(*b),
                _ => None,
            })
            .unwrap_or(true);
        let stdout_is_tty = params
            .and_then(|p| p.get("stdout_is_tty"))
            .and_then(|v| match v {
                JsonValue::Bool(b) => Some(*b),
                _ => None,
            })
            .unwrap_or(true);
        let ctx = CommandCtx {
            name: name.clone(),
            cwd,
            argv,
            stdin,
            data_dir,
            rows,
            cols,
            last_status,
            last_duration_ms,
            stdin_is_tty,
            stdout_is_tty,
            stream: StreamWriter,
        };
        for c in &mut self.commands {
            if c.name == name {
                return (c.handler)(&ctx).into_json();
            }
        }
        Response::error(127, format!("unknown command: {name}\n")).into_json()
    }

    fn dispatch_hook(&mut self, params: Option<&JsonValue>) -> JsonValue {
        let event = params
            .and_then(|p| p.get("name"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let cwd = params
            .and_then(|p| p.get("cwd"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let argv = extract_string_list(params.and_then(|p| p.get("argv")));
        let buffer = params
            .and_then(|p| p.get("buffer"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let cursor = params
            .and_then(|p| p.get("cursor"))
            .and_then(|v| v.as_i64())
            .unwrap_or(0)
            .max(0) as usize;
        let ctx = HookCtx {
            event: event.clone(),
            cwd,
            argv,
            buffer,
            cursor,
            stream: StreamWriter,
        };
        if let Some(h) = self.hooks.get_mut(&event) {
            return h(&ctx).into_json();
        }
        Response::ok().into_json()
    }

    fn dispatch_complete(&mut self, params: Option<&JsonValue>) -> JsonValue {
        let command = params
            .and_then(|p| p.get("command"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let words = extract_string_list(params.and_then(|p| p.get("words")));
        let word_index = params
            .and_then(|p| p.get("word_index"))
            .and_then(|v| v.as_i64())
            .unwrap_or(0)
            .max(0) as usize;
        let current_word = params
            .and_then(|p| p.get("current_word"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let cwd = params
            .and_then(|p| p.get("cwd"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let ctx = CompleteCtx {
            command: command.clone(),
            words,
            word_index,
            current_word,
            cwd,
        };
        if let Some(h) = self.completers.get_mut(&command) {
            return h(&ctx).into_json();
        }
        if let Some(h) = self.completers.get_mut("*") {
            return h(&ctx).into_json();
        }
        CompleteResponse::default().into_json()
    }

    fn dispatch_keybind(&mut self, params: Option<&JsonValue>) -> JsonValue {
        let action = params
            .and_then(|p| p.get("action").or_else(|| p.get("name")))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let key = params
            .and_then(|p| p.get("key"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let buffer = params
            .and_then(|p| p.get("buffer"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let cursor = params
            .and_then(|p| p.get("cursor"))
            .and_then(|v| v.as_i64())
            .unwrap_or(0)
            .max(0) as usize;
        let cwd = params
            .and_then(|p| p.get("cwd"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let ctx = KeybindCtx {
            action: action.clone(),
            key,
            buffer,
            cursor,
            cwd,
        };
        for kb in &mut self.keybinds {
            if kb.action == action {
                return (kb.handler)(&ctx).into_json();
            }
        }
        Response::ok().into_json()
    }
}

fn extract_string_list(val: Option<&JsonValue>) -> Vec<String> {
    val.and_then(|v| v.as_array())
        .map(|arr| {
            arr.iter()
                .filter_map(|x| x.as_str().map(String::from))
                .collect()
        })
        .unwrap_or_default()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn init_and_dispatch() {
        let mut p = Plugin::builder("test-plug", "1.2.3")
            .description("unit test plugin")
            .command("greet", |ctx| {
                let who = ctx.args().first().map(String::as_str).unwrap_or("ark");
                Response::text(format!("hi {who}\n")).set_env("GREETED", who)
            })
            .completer("greet", |_| {
                CompleteResponse::items(vec![Completion::new("world", "everyone")]).suppress_files(true)
            })
            .keybind("ctrl-g", "insert_hi", |_| Response::ok().insert_text("hi "))
            .highlight_rule("^GREET$", "green")
            .chrome_pill("bottom-left", "tp", "ready", "cyan");

        let init_req = json::parse(r#"{"jsonrpc":"2.0","id":1,"method":"init","params":{}}"#).unwrap();
        let init_resp = p.handle_request(&init_req);
        let res = init_resp.get("result").unwrap();
        assert_eq!(res.get("name").and_then(|v| v.as_str()), Some("test-plug"));
        assert_eq!(res.get("version").and_then(|v| v.as_str()), Some("1.2.3"));

        let exec_req = json::parse(r#"{"jsonrpc":"2.0","id":2,"method":"exec","params":{"name":"greet","argv":["rust"],"cwd":"/"}}"#).unwrap();
        let exec_resp = p.handle_request(&exec_req);
        let eres = exec_resp.get("result").unwrap();
        assert_eq!(eres.get("stdout").and_then(|v| v.as_str()), Some("hi rust\n"));
        assert_eq!(
            eres.get("set_env").and_then(|e| e.get("GREETED")).and_then(|v| v.as_str()),
            Some("rust")
        );

        let comp_req = json::parse(r#"{"jsonrpc":"2.0","id":3,"method":"complete","params":{"command":"greet","words":["greet","w"],"word_index":1,"current_word":"w","cwd":"/"}}"#).unwrap();
        let comp_resp = p.handle_request(&comp_req);
        let cres = comp_resp.get("result").unwrap();
        assert_eq!(cres.get("suppress_files").and_then(|v| v.as_bool()), Some(true));
        assert_eq!(cres.get("items").and_then(|v| v.as_array()).unwrap().len(), 1);
    }
}
