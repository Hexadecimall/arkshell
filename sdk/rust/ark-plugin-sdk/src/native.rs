//! Native in-process Rust `cdylib` plugin SDK for Ark Shell (C ABI v1.2).
//!
//! Compile your crate with `crate-type = ["cdylib"]` and use [`crate::export_native_plugin!`]
//! to build a nanosecond-latency `.dylib` / `.so` / `.dll` plugin that loads directly
//! into Ark with full access to shell state, `eval_capture`, piped stdin, interactive
//! TUI handoff, universal variables, history, Tab completions, keybinds, highlight rules,
//! and status-bar pills.

use std::ffi::{c_char, c_int, c_long, c_void, CStr, CString};
use std::sync::atomic::{AtomicPtr, Ordering};

static GLOBAL_HOST: AtomicPtr<ArkHostApi> = AtomicPtr::new(std::ptr::null_mut());

/// Write UTF-8 text to Ark's stdout stream from callbacks without a `Context`
/// (such as `banner_renderer`), so Ark's scrollback tee captures the output too.
pub fn write_stdout_global(text: impl AsRef<str>) {
    let s = text.as_ref();
    let host = GLOBAL_HOST.load(Ordering::Relaxed);
    if !host.is_null() {
        if let Some(f) = unsafe { (*host).write_stdout } {
            f(std::ptr::null_mut(), s.as_ptr() as *const c_char, s.len());
            return;
        }
    }
    print!("{s}");
}
use std::ptr;

pub const ARK_PLUGIN_ABI_VERSION: u32 = 1;

#[repr(C)]
pub struct ArkContext {
    _private: [u8; 0],
}

#[repr(C)]
pub struct ArkCompletionList {
    _private: [u8; 0],
}

pub type ArkCommandFn = extern "C" fn(
    ctx: *mut ArkContext,
    argc: c_int,
    argv: *const *const c_char,
    userdata: *mut c_void,
) -> c_int;

pub type ArkHookFn = extern "C" fn(
    ctx: *mut ArkContext,
    event: *const c_char,
    argc: c_int,
    argv: *const *const c_char,
    userdata: *mut c_void,
) -> c_int;

pub type ArkCompleteFn = extern "C" fn(
    ctx: *mut ArkContext,
    cmd: *const c_char,
    word_count: c_int,
    words: *const *const c_char,
    word_index: c_int,
    current_word: *const c_char,
    list: *mut ArkCompletionList,
    suppress_files: *mut c_int,
    userdata: *mut c_void,
);

pub type ArkKeybindFn =
    extern "C" fn(ctx: *mut ArkContext, key: *const c_char, userdata: *mut c_void) -> c_int;

pub type ArkHistoryItemFn =
    extern "C" fn(line: *const c_char, cwd: *const c_char, userdata: *mut c_void);

#[repr(C)]
pub struct ArkBarContext {
    pub cols: c_int,
    pub rows: c_int,
    pub cwd: *const c_char,
    pub git_branch: *const c_char,
    pub running_jobs: c_int,
    pub stopped_jobs: c_int,
    pub cpu_percent: f64,
    pub mem_used_gb: f64,
    pub mem_total_gb: f64,
    pub gpu_percent: f64,
    pub session_seconds: f64,
    pub is_ssh: c_int,
}

pub type ArkBarRenderFn = extern "C" fn(
    bar: *const ArkBarContext,
    out_buf: *mut c_char,
    max_len: usize,
    userdata: *mut c_void,
) -> usize;

pub type ArkBannerRenderFn =
    extern "C" fn(cols: c_int, rows: c_int, userdata: *mut c_void) -> c_int;

#[repr(C)]
pub struct ArkScrollBarContext {
    pub cols: c_int,
    pub rows: c_int,
    pub pending_below: c_int,
    pub total_rows: c_int,
    pub scrolled_rows: c_int,
    pub has_selection: c_int,
}

pub type ArkScrollBarRenderFn = extern "C" fn(
    sb: *const ArkScrollBarContext,
    out_buf: *mut c_char,
    max_len: usize,
    userdata: *mut c_void,
) -> usize;

#[derive(Debug, Clone)]
pub struct ScrollBarContext {
    pub cols: usize,
    pub rows: usize,
    pub pending_below: usize,
    pub total_rows: usize,
    pub scrolled_rows: usize,
    pub has_selection: bool,
}

#[repr(C)]
pub struct ArkFailedPromptContext {
    pub exit_code: c_int,
    pub cols: c_int,
    pub duration_ms: c_long,
    pub command: *const c_char,
    pub offer_name: *const c_char,
    pub cwd: *const c_char,
    pub clock: *const c_char,
}

pub type ArkFailedPromptRenderFn = extern "C" fn(
    fp: *const ArkFailedPromptContext,
    out_buf: *mut c_char,
    max_len: usize,
    userdata: *mut c_void,
) -> usize;

#[derive(Debug, Clone)]
pub struct FailedPromptContext {
    pub exit_code: i32,
    pub cols: usize,
    pub duration_ms: i64,
    pub command: String,
    pub offer_name: String,
    pub cwd: String,
    pub clock: String,
}

#[repr(C)]
pub struct ArkCompletionMenuItem {
    pub text: *const c_char,
    pub desc: *const c_char,
    pub is_dir: c_int,
    pub is_exec: c_int,
}

#[repr(C)]
pub struct ArkCompletionMenuContext {
    pub cols: c_int,
    pub rows: c_int,
    pub max_lines: c_int,
    pub item_count: c_int,
    pub items: *const ArkCompletionMenuItem,
    pub selected: c_int,
    pub scroll_offset: c_int,
    pub filter: *const c_char,
    pub word: *const c_char,
    pub is_command: c_int,
    pub has_descs: c_int,
    pub grid_cols: c_int,
}

pub type ArkCompletionMenuRenderFn = extern "C" fn(
    menu: *const ArkCompletionMenuContext,
    out_buf: *mut c_char,
    max_len: usize,
    out_line_count: *mut c_int,
    userdata: *mut c_void,
) -> usize;

#[derive(Debug, Clone)]
pub struct CompletionMenuItem {
    pub text: String,
    pub desc: String,
    pub is_dir: bool,
    pub is_exec: bool,
}

#[derive(Debug, Clone)]
pub struct CompletionMenuContext {
    pub cols: usize,
    pub rows: usize,
    pub max_lines: usize,
    pub items: Vec<CompletionMenuItem>,
    pub selected: usize,
    pub scroll_offset: usize,
    pub filter: String,
    pub word: String,
    pub is_command: bool,
    pub has_descs: bool,
    pub grid_cols: usize,
}

#[derive(Debug, Clone)]
pub struct BarContext {
    pub cols: usize,
    pub rows: usize,
    pub cwd: String,
    pub git_branch: String,
    pub running_jobs: i32,
    pub stopped_jobs: i32,
    pub cpu_percent: f64,
    pub mem_used_gb: f64,
    pub mem_total_gb: f64,
    pub gpu_percent: f64,
    pub session_seconds: f64,
    pub is_ssh: bool,
}

#[repr(C)]
pub struct ArkPluginInfo {
    pub abi_version: u32,
    pub name: *const c_char,
    pub version: *const c_char,
    pub description: *const c_char,
}

#[repr(C)]
pub struct ArkHostApi {
    pub abi_version: u32,
    pub struct_size: u32,
    pub ark_version: *const c_char,

    pub register_command: Option<
        extern "C" fn(*const c_char, *const c_char, ArkCommandFn, *mut c_void) -> c_int,
    >,
    pub register_hook:
        Option<extern "C" fn(*const c_char, ArkHookFn, *mut c_void) -> c_int>,
    pub register_completer:
        Option<extern "C" fn(*const c_char, ArkCompleteFn, *mut c_void) -> c_int>,
    pub register_keybind:
        Option<extern "C" fn(*const c_char, ArkKeybindFn, *mut c_void) -> c_int>,
    pub add_highlight_rule: Option<extern "C" fn(*const c_char, *const c_char)>,
    pub add_chrome_pill:
        Option<extern "C" fn(*const c_char, *const c_char, *const c_char, *const c_char)>,
    pub set_chrome_pill: Option<extern "C" fn(*const c_char, *const c_char) -> c_int>,
    pub remove_chrome_pill: Option<extern "C" fn(*const c_char) -> c_int>,

    pub add_completion:
        Option<extern "C" fn(*mut ArkCompletionList, *const c_char, *const c_char)>,

    pub write_stdout: Option<extern "C" fn(*mut ArkContext, *const c_char, usize)>,
    pub write_stderr: Option<extern "C" fn(*mut ArkContext, *const c_char, usize)>,
    pub print_json_table: Option<extern "C" fn(*mut ArkContext, *const c_char) -> c_int>,
    pub get_cwd: Option<extern "C" fn(*mut ArkContext) -> *const c_char>,
    pub chdir: Option<extern "C" fn(*mut ArkContext, *const c_char) -> c_int>,
    pub get_env: Option<extern "C" fn(*mut ArkContext, *const c_char) -> *const c_char>,
    pub set_env:
        Option<extern "C" fn(*mut ArkContext, *const c_char, *const c_char) -> c_int>,
    pub unset_env: Option<extern "C" fn(*mut ArkContext, *const c_char) -> c_int>,
    pub eval_ark: Option<extern "C" fn(*mut ArkContext, *const c_char) -> c_int>,

    pub editor_get_buffer: Option<extern "C" fn(*mut ArkContext) -> *const c_char>,
    pub editor_get_cursor: Option<extern "C" fn(*mut ArkContext) -> usize>,
    pub editor_set_buffer: Option<extern "C" fn(*mut ArkContext, *const c_char, usize)>,
    pub editor_insert_text: Option<extern "C" fn(*mut ArkContext, *const c_char)>,
    pub editor_set_post_display: Option<extern "C" fn(*mut ArkContext, *const c_char)>,
    pub editor_request_redraw: Option<extern "C" fn(*mut ArkContext)>,
    pub editor_request_accept_line: Option<extern "C" fn(*mut ArkContext)>,
    pub editor_request_clear_screen: Option<extern "C" fn(*mut ArkContext)>,
    pub editor_request_reset_prompt: Option<extern "C" fn(*mut ArkContext)>,

    // ABI v1.2+ extended capabilities
    pub eval_capture: Option<
        extern "C" fn(*mut ArkContext, *const c_char, *mut *mut c_char, *mut usize) -> c_int,
    >,
    pub free_string: Option<extern "C" fn(*mut c_char)>,
    pub read_stdin: Option<extern "C" fn(*mut ArkContext, *mut c_char, usize) -> c_long>,
    pub stdin_is_tty: Option<extern "C" fn(*mut ArkContext) -> c_int>,
    pub stdout_is_tty: Option<extern "C" fn(*mut ArkContext) -> c_int>,
    pub run_program: Option<
        extern "C" fn(*mut ArkContext, c_int, *const *const c_char, c_int) -> c_int,
    >,
    pub get_terminal_size:
        Option<extern "C" fn(*mut ArkContext, *mut c_int, *mut c_int) -> c_int>,
    pub get_last_status: Option<extern "C" fn(*mut ArkContext) -> c_int>,
    pub get_last_duration_ms: Option<extern "C" fn(*mut ArkContext) -> c_long>,
    pub get_config_dir: Option<extern "C" fn(*mut ArkContext) -> *const c_char>,
    pub get_plugin_data_dir:
        Option<extern "C" fn(*mut ArkContext, *const c_char) -> *const c_char>,
    pub get_uvar: Option<extern "C" fn(*mut ArkContext, *const c_char) -> *const c_char>,
    pub set_uvar:
        Option<extern "C" fn(*mut ArkContext, *const c_char, *const c_char) -> c_int>,
    pub unset_uvar: Option<extern "C" fn(*mut ArkContext, *const c_char) -> c_int>,
    pub set_alias:
        Option<extern "C" fn(*mut ArkContext, *const c_char, *const c_char) -> c_int>,
    pub unset_alias: Option<extern "C" fn(*mut ArkContext, *const c_char) -> c_int>,
    pub for_each_history: Option<
        extern "C" fn(*mut ArkContext, usize, ArkHistoryItemFn, *mut c_void) -> c_int,
    >,

    // ABI v1.3+ full chrome & startup banner takeover
    pub set_top_bar_renderer: Option<extern "C" fn(Option<ArkBarRenderFn>, *mut c_void) -> c_int>,
    pub set_bottom_bar_renderer:
        Option<extern "C" fn(Option<ArkBarRenderFn>, *mut c_void) -> c_int>,
    pub set_banner_renderer:
        Option<extern "C" fn(Option<ArkBannerRenderFn>, *mut c_void) -> c_int>,
    pub repaint_chrome: Option<extern "C" fn()>,

    // ABI v1.4+ custom scroll-mode status bar
    pub set_scroll_bar_renderer:
        Option<extern "C" fn(Option<ArkScrollBarRenderFn>, *mut c_void) -> c_int>,

    // ABI v1.5+ transient failed-prompt & custom interactive completion menu
    pub set_failed_prompt_renderer:
        Option<extern "C" fn(Option<ArkFailedPromptRenderFn>, *mut c_void) -> c_int>,
    pub set_completion_menu_renderer:
        Option<extern "C" fn(Option<ArkCompletionMenuRenderFn>, *mut c_void) -> c_int>,
}

const V12_MIN_SIZE: usize = std::mem::size_of::<ArkHostApi>() - 7 * std::mem::size_of::<usize>();
const V13_MIN_SIZE: usize = std::mem::size_of::<ArkHostApi>() - 3 * std::mem::size_of::<usize>();
const V14_MIN_SIZE: usize = std::mem::size_of::<ArkHostApi>() - 2 * std::mem::size_of::<usize>();

fn host_has(host: *const ArkHostApi, field_end: usize) -> bool {
    if host.is_null() {
        return false;
    }
    unsafe { ((*host).struct_size as usize) >= field_end }
}

fn host_has_v12(host: *const ArkHostApi) -> bool {
    host_has(host, V12_MIN_SIZE)
}

fn host_has_v13(host: *const ArkHostApi) -> bool {
    host_has(host, V13_MIN_SIZE)
}

fn host_has_v14(host: *const ArkHostApi) -> bool {
    host_has(host, V14_MIN_SIZE)
}

fn host_has_v15(host: *const ArkHostApi) -> bool {
    host_has(host, std::mem::size_of::<ArkHostApi>())
}

unsafe fn cstr_to_string(p: *const c_char) -> String {
    if p.is_null() {
        String::new()
    } else {
        CStr::from_ptr(p).to_string_lossy().into_owned()
    }
}

fn to_cstring(s: &str) -> CString {
    CString::new(s).unwrap_or_else(|_| {
        let clean: Vec<u8> = s.bytes().filter(|&b| b != 0).collect();
        CString::new(clean).unwrap()
    })
}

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

#[derive(Debug, Default, Clone)]
pub struct CompleteResult {
    pub items: Vec<Completion>,
    pub suppress_files: bool,
}

impl CompleteResult {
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
}

#[derive(Debug, Clone)]
pub struct HistoryEntry {
    pub line: String,
    pub cwd: String,
}

/// Safe handle to the active Ark shell context inside a native plugin callback.
pub struct Context {
    host: *const ArkHostApi,
    raw: *mut ArkContext,
}

impl Context {
    pub fn ark_version(&self) -> String {
        if self.host.is_null() {
            return String::new();
        }
        unsafe { cstr_to_string((*self.host).ark_version) }
    }

    pub fn write_stdout(&self, s: impl AsRef<str>) {
        let b = s.as_ref().as_bytes();
        if let Some(f) = unsafe { (*self.host).write_stdout } {
            f(self.raw, b.as_ptr() as *const c_char, b.len());
        }
    }

    pub fn write_stderr(&self, s: impl AsRef<str>) {
        let b = s.as_ref().as_bytes();
        if let Some(f) = unsafe { (*self.host).write_stderr } {
            f(self.raw, b.as_ptr() as *const c_char, b.len());
        }
    }

    pub fn print_json_table(&self, json_utf8: &str) -> bool {
        let c = to_cstring(json_utf8);
        if let Some(f) = unsafe { (*self.host).print_json_table } {
            f(self.raw, c.as_ptr()) == 0
        } else {
            false
        }
    }

    pub fn cwd(&self) -> String {
        if let Some(f) = unsafe { (*self.host).get_cwd } {
            unsafe { cstr_to_string(f(self.raw)) }
        } else {
            String::new()
        }
    }

    pub fn chdir(&self, path: &str) -> bool {
        let c = to_cstring(path);
        unsafe { (*self.host).chdir }.map_or(false, |f| f(self.raw, c.as_ptr()) == 0)
    }

    pub fn env(&self, name: &str) -> Option<String> {
        let c = to_cstring(name);
        let p = unsafe { (*self.host).get_env }?(self.raw, c.as_ptr());
        if p.is_null() {
            None
        } else {
            Some(unsafe { cstr_to_string(p) })
        }
    }

    pub fn set_env(&self, name: &str, value: &str) -> bool {
        let k = to_cstring(name);
        let v = to_cstring(value);
        unsafe { (*self.host).set_env }
            .map_or(false, |f| f(self.raw, k.as_ptr(), v.as_ptr()) == 0)
    }

    pub fn unset_env(&self, name: &str) -> bool {
        let k = to_cstring(name);
        unsafe { (*self.host).unset_env }.map_or(false, |f| f(self.raw, k.as_ptr()) == 0)
    }

    pub fn eval(&self, ark_code: &str) -> i32 {
        let c = to_cstring(ark_code);
        unsafe { (*self.host).eval_ark }.map_or(-1, |f| f(self.raw, c.as_ptr()))
    }

    pub fn eval_capture(&self, ark_code: &str) -> (i32, String) {
        if !host_has_v12(self.host) {
            return (-1, String::new());
        }
        let Some(f) = (unsafe { (*self.host).eval_capture }) else {
            return (-1, String::new());
        };
        let c = to_cstring(ark_code);
        let mut out_ptr: *mut c_char = ptr::null_mut();
        let mut out_len: usize = 0;
        let rc = f(self.raw, c.as_ptr(), &mut out_ptr, &mut out_len);
        let text = if !out_ptr.is_null() {
            let slice = unsafe { std::slice::from_raw_parts(out_ptr as *const u8, out_len) };
            let s = String::from_utf8_lossy(slice).into_owned();
            if let Some(free_fn) = unsafe { (*self.host).free_string } {
                free_fn(out_ptr);
            }
            s
        } else {
            String::new()
        };
        (rc, text)
    }

    pub fn read_stdin(&self, max_bytes: usize) -> String {
        if !host_has_v12(self.host) {
            return String::new();
        }
        let Some(f) = (unsafe { (*self.host).read_stdin }) else {
            return String::new();
        };
        let mut out = Vec::new();
        let mut buf = [0u8; 8192];
        while out.len() < max_bytes {
            let want = buf.len().min(max_bytes - out.len());
            let n = f(self.raw, buf.as_mut_ptr() as *mut c_char, want);
            if n <= 0 {
                break;
            }
            out.extend_from_slice(&buf[..n as usize]);
        }
        String::from_utf8_lossy(&out).into_owned()
    }

    pub fn stdin_is_tty(&self) -> bool {
        if !host_has_v12(self.host) {
            return true;
        }
        unsafe { (*self.host).stdin_is_tty }.map_or(true, |f| f(self.raw) != 0)
    }

    pub fn stdout_is_tty(&self) -> bool {
        if !host_has_v12(self.host) {
            return true;
        }
        unsafe { (*self.host).stdout_is_tty }.map_or(true, |f| f(self.raw) != 0)
    }

    pub fn run_program(&self, argv: &[&str], interactive: bool) -> i32 {
        if !host_has_v12(self.host) || argv.is_empty() {
            return -1;
        }
        let Some(f) = (unsafe { (*self.host).run_program }) else {
            return -1;
        };
        let cstrs: Vec<CString> = argv.iter().map(|s| to_cstring(s)).collect();
        let ptrs: Vec<*const c_char> = cstrs.iter().map(|c| c.as_ptr()).collect();
        f(
            self.raw,
            ptrs.len() as c_int,
            ptrs.as_ptr(),
            if interactive { 1 } else { 0 },
        )
    }

    pub fn run_interactive(&self, argv: &[&str]) -> i32 {
        self.run_program(argv, true)
    }

    pub fn terminal_size(&self) -> (u16, u16) {
        let mut r: c_int = 24;
        let mut c: c_int = 80;
        if host_has_v12(self.host) {
            if let Some(f) = unsafe { (*self.host).get_terminal_size } {
                f(self.raw, &mut r, &mut c);
            }
        }
        (r.max(1) as u16, c.max(1) as u16)
    }

    pub fn last_status(&self) -> i32 {
        if !host_has_v12(self.host) {
            return 0;
        }
        unsafe { (*self.host).get_last_status }.map_or(0, |f| f(self.raw))
    }

    pub fn last_duration_ms(&self) -> i64 {
        if !host_has_v12(self.host) {
            return 0;
        }
        unsafe { (*self.host).get_last_duration_ms }.map_or(0, |f| f(self.raw) as i64)
    }

    pub fn config_dir(&self) -> String {
        if !host_has_v12(self.host) {
            return String::new();
        }
        unsafe { (*self.host).get_config_dir }
            .map_or_else(String::new, |f| unsafe { cstr_to_string(f(self.raw)) })
    }

    pub fn plugin_data_dir(&self, plugin_name: &str) -> String {
        if !host_has_v12(self.host) {
            return String::new();
        }
        let c = to_cstring(plugin_name);
        unsafe { (*self.host).get_plugin_data_dir }.map_or_else(String::new, |f| unsafe {
            cstr_to_string(f(self.raw, c.as_ptr()))
        })
    }

    pub fn uvar(&self, name: &str) -> Option<String> {
        if !host_has_v12(self.host) {
            return None;
        }
        let c = to_cstring(name);
        let p = unsafe { (*self.host).get_uvar }?(self.raw, c.as_ptr());
        if p.is_null() {
            None
        } else {
            Some(unsafe { cstr_to_string(p) })
        }
    }

    pub fn set_uvar(&self, name: &str, value: &str) -> bool {
        if !host_has_v12(self.host) {
            return false;
        }
        let k = to_cstring(name);
        let v = to_cstring(value);
        unsafe { (*self.host).set_uvar }
            .map_or(false, |f| f(self.raw, k.as_ptr(), v.as_ptr()) == 0)
    }

    pub fn unset_uvar(&self, name: &str) -> bool {
        if !host_has_v12(self.host) {
            return false;
        }
        let k = to_cstring(name);
        unsafe { (*self.host).unset_uvar }.map_or(false, |f| f(self.raw, k.as_ptr()) == 0)
    }

    pub fn set_alias(&self, name: &str, value: &str) -> bool {
        if !host_has_v12(self.host) {
            return false;
        }
        let k = to_cstring(name);
        let v = to_cstring(value);
        unsafe { (*self.host).set_alias }
            .map_or(false, |f| f(self.raw, k.as_ptr(), v.as_ptr()) == 0)
    }

    pub fn unset_alias(&self, name: &str) -> bool {
        if !host_has_v12(self.host) {
            return false;
        }
        let k = to_cstring(name);
        unsafe { (*self.host).unset_alias }.map_or(false, |f| f(self.raw, k.as_ptr()) == 0)
    }

    pub fn history(&self, max_entries: usize) -> Vec<HistoryEntry> {
        let mut out: Vec<HistoryEntry> = Vec::new();
        if !host_has_v12(self.host) {
            return out;
        }
        let Some(f) = (unsafe { (*self.host).for_each_history }) else {
            return out;
        };
        extern "C" fn collect(line: *const c_char, cwd: *const c_char, ud: *mut c_void) {
            unsafe {
                let vec = &mut *(ud as *mut Vec<HistoryEntry>);
                vec.push(HistoryEntry {
                    line: cstr_to_string(line),
                    cwd: cstr_to_string(cwd),
                });
            }
        }
        f(
            self.raw,
            max_entries,
            collect,
            &mut out as *mut Vec<HistoryEntry> as *mut c_void,
        );
        out
    }

    pub fn add_chrome_pill(&self, slot: &str, id: &str, text: &str, color: &str) {
        if let Some(f) = unsafe { (*self.host).add_chrome_pill } {
            let s = to_cstring(slot);
            let i = to_cstring(id);
            let t = to_cstring(text);
            let c = to_cstring(color);
            f(s.as_ptr(), i.as_ptr(), t.as_ptr(), c.as_ptr());
        }
    }

    pub fn set_chrome_pill(&self, id: &str, text: &str) -> bool {
        let i = to_cstring(id);
        let t = to_cstring(text);
        unsafe { (*self.host).set_chrome_pill }
            .map_or(false, |f| f(i.as_ptr(), t.as_ptr()) == 0)
    }

    pub fn remove_chrome_pill(&self, id: &str) -> bool {
        let i = to_cstring(id);
        unsafe { (*self.host).remove_chrome_pill }.map_or(false, |f| f(i.as_ptr()) == 0)
    }

    pub fn editor_buffer(&self) -> String {
        unsafe { (*self.host).editor_get_buffer }
            .map_or_else(String::new, |f| unsafe { cstr_to_string(f(self.raw)) })
    }

    pub fn editor_cursor(&self) -> usize {
        unsafe { (*self.host).editor_get_cursor }.map_or(0, |f| f(self.raw))
    }

    pub fn editor_set_buffer(&self, text: &str, cursor: usize) {
        if let Some(f) = unsafe { (*self.host).editor_set_buffer } {
            let t = to_cstring(text);
            f(self.raw, t.as_ptr(), cursor);
        }
    }

    pub fn editor_insert_text(&self, text: &str) {
        if let Some(f) = unsafe { (*self.host).editor_insert_text } {
            let t = to_cstring(text);
            f(self.raw, t.as_ptr());
        }
    }

    pub fn editor_set_post_display(&self, text: &str) {
        if let Some(f) = unsafe { (*self.host).editor_set_post_display } {
            let t = to_cstring(text);
            f(self.raw, t.as_ptr());
        }
    }

    pub fn editor_redraw(&self) {
        if let Some(f) = unsafe { (*self.host).editor_request_redraw } {
            f(self.raw);
        }
    }
    pub fn editor_accept_line(&self) {
        if let Some(f) = unsafe { (*self.host).editor_request_accept_line } {
            f(self.raw);
        }
    }
    pub fn editor_clear_screen(&self) {
        if let Some(f) = unsafe { (*self.host).editor_request_clear_screen } {
            f(self.raw);
        }
    }
    pub fn editor_reset_prompt(&self) {
        if let Some(f) = unsafe { (*self.host).editor_request_reset_prompt } {
            f(self.raw);
        }
    }
    pub fn repaint_chrome(&self) {
        if host_has_v13(self.host) {
            if let Some(f) = unsafe { (*self.host).repaint_chrome } {
                f();
            }
        }
    }
}

struct CmdBox {
    host: *const ArkHostApi,
    f: Box<dyn FnMut(&Context, &[String]) -> i32>,
}

struct HookBox {
    host: *const ArkHostApi,
    f: Box<dyn FnMut(&Context, &str, &[String]) -> i32>,
}

struct CompBox {
    host: *const ArkHostApi,
    f: Box<dyn FnMut(&Context, &str, &[String], usize, &str) -> CompleteResult>,
}

struct KeyBox {
    host: *const ArkHostApi,
    f: Box<dyn FnMut(&Context, &str) -> i32>,
}

struct BarBox {
    f: Box<dyn FnMut(&BarContext) -> String>,
}

struct BannerBox {
    f: Box<dyn FnMut(usize, usize) -> bool>,
}

struct ScrollBarBox {
    f: Box<dyn FnMut(&ScrollBarContext) -> String>,
}

struct FailedPromptBox {
    f: Box<dyn FnMut(&FailedPromptContext) -> String>,
}

struct CompletionMenuBox {
    f: Box<dyn FnMut(&CompletionMenuContext) -> String>,
}

/// Builder for a native in-process Rust `cdylib` plugin.
pub struct Plugin {
    host: *const ArkHostApi,
    _name: CString,
    _version: CString,
    _desc: CString,
    cmd_boxes: Vec<Box<CmdBox>>,
    hook_boxes: Vec<Box<HookBox>>,
    comp_boxes: Vec<Box<CompBox>>,
    key_boxes: Vec<Box<KeyBox>>,
    bar_boxes: Vec<Box<BarBox>>,
    banner_boxes: Vec<Box<BannerBox>>,
    scroll_bar_boxes: Vec<Box<ScrollBarBox>>,
    failed_prompt_boxes: Vec<Box<FailedPromptBox>>,
    completion_menu_boxes: Vec<Box<CompletionMenuBox>>,
}

impl Plugin {
    #[doc(hidden)]
    pub unsafe fn new_raw(
        host: *const ArkHostApi,
        name: &str,
        version: &str,
        desc: &str,
    ) -> Self {
        GLOBAL_HOST.store(host as *mut ArkHostApi, Ordering::Relaxed);
        Self {
            host,
            _name: to_cstring(name),
            _version: to_cstring(version),
            _desc: to_cstring(desc),
            cmd_boxes: Vec::new(),
            hook_boxes: Vec::new(),
            comp_boxes: Vec::new(),
            key_boxes: Vec::new(),
            bar_boxes: Vec::new(),
            banner_boxes: Vec::new(),
            scroll_bar_boxes: Vec::new(),
            failed_prompt_boxes: Vec::new(),
            completion_menu_boxes: Vec::new(),
        }
    }

    #[doc(hidden)]
    pub fn fill_info(&self, info: &mut ArkPluginInfo) {
        info.abi_version = ARK_PLUGIN_ABI_VERSION;
        info.name = self._name.as_ptr();
        info.version = self._version.as_ptr();
        info.description = self._desc.as_ptr();
    }

    pub fn command<F>(&mut self, name: &str, desc: &str, f: F) -> &mut Self
    where
        F: FnMut(&Context, &[String]) -> i32 + 'static,
    {
        extern "C" fn tramp(
            raw: *mut ArkContext,
            argc: c_int,
            argv: *const *const c_char,
            ud: *mut c_void,
        ) -> c_int {
            let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| unsafe {
                let b = &mut *(ud as *mut CmdBox);
                let ctx = Context {
                    host: b.host,
                    raw,
                };
                let mut args = Vec::with_capacity(argc.max(0) as usize);
                for i in 0..argc.max(0) as usize {
                    args.push(cstr_to_string(*argv.add(i)));
                }
                (b.f)(&ctx, &args)
            }));
            res.unwrap_or(1)
        }
        let mut bx = Box::new(CmdBox {
            host: self.host,
            f: Box::new(f),
        });
        let ud = &mut *bx as *mut CmdBox as *mut c_void;
        self.cmd_boxes.push(bx);
        if let Some(reg) = unsafe { (*self.host).register_command } {
            let n = to_cstring(name);
            let d = to_cstring(desc);
            reg(n.as_ptr(), d.as_ptr(), tramp, ud);
        }
        self
    }

    pub fn hook<F>(&mut self, event: &str, f: F) -> &mut Self
    where
        F: FnMut(&Context, &str, &[String]) -> i32 + 'static,
    {
        extern "C" fn tramp(
            raw: *mut ArkContext,
            ev: *const c_char,
            argc: c_int,
            argv: *const *const c_char,
            ud: *mut c_void,
        ) -> c_int {
            let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| unsafe {
                let b = &mut *(ud as *mut HookBox);
                let ctx = Context {
                    host: b.host,
                    raw,
                };
                let ev_s = cstr_to_string(ev);
                let mut args = Vec::with_capacity(argc.max(0) as usize);
                for i in 0..argc.max(0) as usize {
                    args.push(cstr_to_string(*argv.add(i)));
                }
                (b.f)(&ctx, &ev_s, &args)
            }));
            res.unwrap_or(0)
        }
        let mut bx = Box::new(HookBox {
            host: self.host,
            f: Box::new(f),
        });
        let ud = &mut *bx as *mut HookBox as *mut c_void;
        self.hook_boxes.push(bx);
        if let Some(reg) = unsafe { (*self.host).register_hook } {
            let e = to_cstring(event);
            reg(e.as_ptr(), tramp, ud);
        }
        self
    }

    pub fn completer<F>(&mut self, command: &str, f: F) -> &mut Self
    where
        F: FnMut(&Context, &str, &[String], usize, &str) -> CompleteResult + 'static,
    {
        extern "C" fn tramp(
            raw: *mut ArkContext,
            cmd: *const c_char,
            wc: c_int,
            words: *const *const c_char,
            widx: c_int,
            cur: *const c_char,
            list: *mut ArkCompletionList,
            sup: *mut c_int,
            ud: *mut c_void,
        ) {
            let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| unsafe {
                let b = &mut *(ud as *mut CompBox);
                let ctx = Context {
                    host: b.host,
                    raw,
                };
                let cmd_s = cstr_to_string(cmd);
                let cur_s = cstr_to_string(cur);
                let mut wvec = Vec::with_capacity(wc.max(0) as usize);
                for i in 0..wc.max(0) as usize {
                    wvec.push(cstr_to_string(*words.add(i)));
                }
                let res = (b.f)(&ctx, &cmd_s, &wvec, widx.max(0) as usize, &cur_s);
                if !sup.is_null() && res.suppress_files {
                    *sup = 1;
                }
                if let Some(add) = (*b.host).add_completion {
                    for it in res.items {
                        let t = to_cstring(&it.text);
                        let d = to_cstring(&it.desc);
                        add(list, t.as_ptr(), d.as_ptr());
                    }
                }
            }));
        }
        let mut bx = Box::new(CompBox {
            host: self.host,
            f: Box::new(f),
        });
        let ud = &mut *bx as *mut CompBox as *mut c_void;
        self.comp_boxes.push(bx);
        if let Some(reg) = unsafe { (*self.host).register_completer } {
            let c = to_cstring(command);
            reg(c.as_ptr(), tramp, ud);
        }
        self
    }

    pub fn keybind<F>(&mut self, key_spec: &str, f: F) -> &mut Self
    where
        F: FnMut(&Context, &str) -> i32 + 'static,
    {
        extern "C" fn tramp(
            raw: *mut ArkContext,
            key: *const c_char,
            ud: *mut c_void,
        ) -> c_int {
            let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| unsafe {
                let b = &mut *(ud as *mut KeyBox);
                let ctx = Context {
                    host: b.host,
                    raw,
                };
                let k = cstr_to_string(key);
                (b.f)(&ctx, &k)
            }));
            res.unwrap_or(1)
        }
        let mut bx = Box::new(KeyBox {
            host: self.host,
            f: Box::new(f),
        });
        let ud = &mut *bx as *mut KeyBox as *mut c_void;
        self.key_boxes.push(bx);
        if let Some(reg) = unsafe { (*self.host).register_keybind } {
            let k = to_cstring(key_spec);
            reg(k.as_ptr(), tramp, ud);
        }
        self
    }

    pub fn highlight_rule(&mut self, pattern: &str, color_spec: &str) -> &mut Self {
        if let Some(add) = unsafe { (*self.host).add_highlight_rule } {
            let p = to_cstring(pattern);
            let c = to_cstring(color_spec);
            add(p.as_ptr(), c.as_ptr());
        }
        self
    }

    pub fn chrome_pill(&mut self, slot: &str, id: &str, text: &str, color_spec: &str) -> &mut Self {
        if let Some(add) = unsafe { (*self.host).add_chrome_pill } {
            let s = to_cstring(slot);
            let i = to_cstring(id);
            let t = to_cstring(text);
            let c = to_cstring(color_spec);
            add(s.as_ptr(), i.as_ptr(), t.as_ptr(), c.as_ptr());
        }
        self
    }

    pub fn top_bar_renderer<F>(&mut self, f: F) -> &mut Self
    where
        F: FnMut(&BarContext) -> String + 'static,
    {
        self.register_bar_renderer(true, f)
    }

    pub fn bottom_bar_renderer<F>(&mut self, f: F) -> &mut Self
    where
        F: FnMut(&BarContext) -> String + 'static,
    {
        self.register_bar_renderer(false, f)
    }

    fn register_bar_renderer<F>(&mut self, is_top: bool, f: F) -> &mut Self
    where
        F: FnMut(&BarContext) -> String + 'static,
    {
        extern "C" fn tramp(
            raw: *const ArkBarContext,
            out_buf: *mut c_char,
            max_len: usize,
            ud: *mut c_void,
        ) -> usize {
            if raw.is_null() || out_buf.is_null() || max_len == 0 || ud.is_null() {
                return 0;
            }
            let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| unsafe {
                let b = &mut *(ud as *mut BarBox);
                let bc = BarContext {
                    cols: (*raw).cols.max(0) as usize,
                    rows: (*raw).rows.max(0) as usize,
                    cwd: cstr_to_string((*raw).cwd),
                    git_branch: cstr_to_string((*raw).git_branch),
                    running_jobs: (*raw).running_jobs,
                    stopped_jobs: (*raw).stopped_jobs,
                    cpu_percent: (*raw).cpu_percent,
                    mem_used_gb: (*raw).mem_used_gb,
                    mem_total_gb: (*raw).mem_total_gb,
                    gpu_percent: (*raw).gpu_percent,
                    session_seconds: (*raw).session_seconds,
                    is_ssh: (*raw).is_ssh != 0,
                };
                let rendered = (b.f)(&bc);
                let bytes = rendered.as_bytes();
                let n = bytes.len().min(max_len.saturating_sub(1));
                if n > 0 {
                    ptr::copy_nonoverlapping(bytes.as_ptr(), out_buf as *mut u8, n);
                    *out_buf.add(n) = 0;
                }
                n
            }));
            res.unwrap_or(0)
        }
        let mut bx = Box::new(BarBox { f: Box::new(f) });
        let ud = &mut *bx as *mut BarBox as *mut c_void;
        self.bar_boxes.push(bx);
        if host_has_v13(self.host) {
            let reg = unsafe {
                if is_top {
                    (*self.host).set_top_bar_renderer
                } else {
                    (*self.host).set_bottom_bar_renderer
                }
            };
            if let Some(rf) = reg {
                rf(Some(tramp), ud);
            }
        }
        self
    }

    pub fn banner_renderer<F>(&mut self, f: F) -> &mut Self
    where
        F: FnMut(usize, usize) -> bool + 'static,
    {
        extern "C" fn tramp(cols: c_int, rows: c_int, ud: *mut c_void) -> c_int {
            if ud.is_null() {
                return 0;
            }
            let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| unsafe {
                let b = &mut *(ud as *mut BannerBox);
                if (b.f)(cols.max(1) as usize, rows.max(1) as usize) {
                    1
                } else {
                    0
                }
            }));
            res.unwrap_or(0)
        }
        let mut bx = Box::new(BannerBox { f: Box::new(f) });
        let ud = &mut *bx as *mut BannerBox as *mut c_void;
        self.banner_boxes.push(bx);
        if host_has_v13(self.host) {
            if let Some(rf) = unsafe { (*self.host).set_banner_renderer } {
                rf(Some(tramp), ud);
            }
        }
        self
    }

    /// Override Ark's scroll-mode indicator row ("▼ N below") with custom ANSI output (ABI v1.4+).
    pub fn scroll_bar_renderer<F>(&mut self, f: F) -> &mut Self
    where
        F: FnMut(&ScrollBarContext) -> String + 'static,
    {
        extern "C" fn tramp(
            raw: *const ArkScrollBarContext,
            out_buf: *mut c_char,
            max_len: usize,
            ud: *mut c_void,
        ) -> usize {
            if raw.is_null() || out_buf.is_null() || max_len == 0 || ud.is_null() {
                return 0;
            }
            let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| unsafe {
                let b = &mut *(ud as *mut ScrollBarBox);
                let sb = ScrollBarContext {
                    cols: (*raw).cols.max(1) as usize,
                    rows: (*raw).rows.max(1) as usize,
                    pending_below: (*raw).pending_below.max(0) as usize,
                    total_rows: (*raw).total_rows.max(0) as usize,
                    scrolled_rows: (*raw).scrolled_rows.max(0) as usize,
                    has_selection: (*raw).has_selection != 0,
                };
                let s = (b.f)(&sb);
                if s.is_empty() {
                    return 0;
                }
                let bytes = s.as_bytes();
                let n = bytes.len().min(max_len - 1);
                std::ptr::copy_nonoverlapping(bytes.as_ptr(), out_buf as *mut u8, n);
                *out_buf.add(n) = 0;
                n
            }));
            res.unwrap_or(0)
        }
        let mut bx = Box::new(ScrollBarBox { f: Box::new(f) });
        let ud = &mut *bx as *mut ScrollBarBox as *mut c_void;
        self.scroll_bar_boxes.push(bx);
        if host_has_v14(self.host) {
            if let Some(rf) = unsafe { (*self.host).set_scroll_bar_renderer } {
                rf(Some(tramp), ud);
            }
        }
        self
    }

    /// True if the running Ark host supports ABI v1.5+ transient failed-prompt replacement.
    pub fn supports_failed_prompt_renderer(&self) -> bool {
        host_has_v15(self.host) && unsafe { (*self.host).set_failed_prompt_renderer.is_some() }
    }

    /// True if the running Ark host supports ABI v1.5+ custom interactive Tab-completion menus.
    pub fn supports_completion_menu_renderer(&self) -> bool {
        host_has_v15(self.host) && unsafe { (*self.host).set_completion_menu_renderer.is_some() }
    }

    /// Register a transient failed-command prompt renderer (ABI v1.5+).
    /// When a command exits non-zero, Ark calls this callback and repaints THAT
    /// command's own prompt line(s) in place (and in scrollback) so the next prompt
    /// stays clean. Return an empty string to skip repainting.
    pub fn failed_prompt_renderer<F>(&mut self, f: F) -> &mut Self
    where
        F: FnMut(&FailedPromptContext) -> String + 'static,
    {
        extern "C" fn tramp(
            raw: *const ArkFailedPromptContext,
            out_buf: *mut c_char,
            max_len: usize,
            ud: *mut c_void,
        ) -> usize {
            if raw.is_null() || out_buf.is_null() || max_len == 0 || ud.is_null() {
                return 0;
            }
            let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| unsafe {
                let b = &mut *(ud as *mut FailedPromptBox);
                let fp = FailedPromptContext {
                    exit_code: (*raw).exit_code,
                    cols: (*raw).cols.max(1) as usize,
                    duration_ms: (*raw).duration_ms as i64,
                    command: cstr_to_string((*raw).command),
                    offer_name: cstr_to_string((*raw).offer_name),
                    cwd: cstr_to_string((*raw).cwd),
                    clock: cstr_to_string((*raw).clock),
                };
                let s = (b.f)(&fp);
                if s.is_empty() {
                    return 0;
                }
                let bytes = s.as_bytes();
                let n = bytes.len().min(max_len - 1);
                std::ptr::copy_nonoverlapping(bytes.as_ptr(), out_buf as *mut u8, n);
                *out_buf.add(n) = 0;
                n
            }));
            res.unwrap_or(0)
        }
        let mut bx = Box::new(FailedPromptBox { f: Box::new(f) });
        let ud = &mut *bx as *mut FailedPromptBox as *mut c_void;
        self.failed_prompt_boxes.push(bx);
        if host_has_v15(self.host) {
            if let Some(rf) = unsafe { (*self.host).set_failed_prompt_renderer } {
                rf(Some(tramp), ud);
            }
        }
        self
    }

    /// Override Ark's interactive Tab-completion menu box with custom ANSI output (ABI v1.5+).
    /// Return an empty string to fall back to Ark's built-in rounded interactive menu.
    pub fn completion_menu_renderer<F>(&mut self, f: F) -> &mut Self
    where
        F: FnMut(&CompletionMenuContext) -> String + 'static,
    {
        extern "C" fn tramp(
            raw: *const ArkCompletionMenuContext,
            out_buf: *mut c_char,
            max_len: usize,
            out_line_count: *mut c_int,
            ud: *mut c_void,
        ) -> usize {
            if raw.is_null() || out_buf.is_null() || max_len == 0 || ud.is_null() {
                return 0;
            }
            let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| unsafe {
                let b = &mut *(ud as *mut CompletionMenuBox);
                let count = (*raw).item_count.max(0) as usize;
                let mut items = Vec::with_capacity(count);
                if !(*raw).items.is_null() {
                    for i in 0..count {
                        let it = &*(*raw).items.add(i);
                        items.push(CompletionMenuItem {
                            text: cstr_to_string(it.text),
                            desc: cstr_to_string(it.desc),
                            is_dir: it.is_dir != 0,
                            is_exec: it.is_exec != 0,
                        });
                    }
                }
                let mc = CompletionMenuContext {
                    cols: (*raw).cols.max(1) as usize,
                    rows: (*raw).rows.max(1) as usize,
                    max_lines: (*raw).max_lines.max(1) as usize,
                    items,
                    selected: (*raw).selected.max(0) as usize,
                    scroll_offset: (*raw).scroll_offset.max(0) as usize,
                    filter: cstr_to_string((*raw).filter),
                    word: cstr_to_string((*raw).word),
                    is_command: (*raw).is_command != 0,
                    has_descs: (*raw).has_descs != 0,
                    grid_cols: (*raw).grid_cols.max(1) as usize,
                };
                let s = (b.f)(&mc);
                if s.is_empty() {
                    return 0;
                }
                let bytes = s.as_bytes();
                let n = bytes.len().min(max_len - 1);
                std::ptr::copy_nonoverlapping(bytes.as_ptr(), out_buf as *mut u8, n);
                *out_buf.add(n) = 0;
                if !out_line_count.is_null() {
                    let mut lines = bytes[..n].iter().filter(|&&c| c == b'\n').count() as c_int;
                    if n > 0 && bytes[n - 1] != b'\n' {
                        lines += 1;
                    }
                    *out_line_count = lines;
                }
                n
            }));
            res.unwrap_or(0)
        }
        let mut bx = Box::new(CompletionMenuBox { f: Box::new(f) });
        let ud = &mut *bx as *mut CompletionMenuBox as *mut c_void;
        self.completion_menu_boxes.push(bx);
        if host_has_v15(self.host) {
            if let Some(rf) = unsafe { (*self.host).set_completion_menu_renderer } {
                rf(Some(tramp), ud);
            }
        }
        self
    }
}

/// Export a native in-process Ark plugin (`cdylib`) from a Rust library crate.
///
/// ```no_run
/// ark_plugin_sdk::export_native_plugin!(
///     "my-native-rust",
///     "0.8.0",
///     "Fast in-process Rust plugin",
///     |p| {
///         p.command("rhi", "Say hello from native Rust", |ctx, args| {
///             let who = args.get(1).map(String::as_str).unwrap_or("ark");
///             ctx.write_stdout(format!("hello from native Rust, {who}!\n"));
///             0
///         });
///     }
/// );
/// ```
#[macro_export]
macro_rules! export_native_plugin {
    ($name:expr, $version:expr, $desc:expr, $setup:expr) => {
        static mut __ARK_NATIVE_PLUGIN_STATE: *mut $crate::native::Plugin = ::std::ptr::null_mut();

        #[no_mangle]
        pub unsafe extern "C" fn ark_plugin_init(
            host: *const $crate::native::ArkHostApi,
            info: *mut $crate::native::ArkPluginInfo,
        ) -> ::std::ffi::c_int {
            if host.is_null()
                || info.is_null()
                || (*host).abi_version != $crate::native::ARK_PLUGIN_ABI_VERSION
            {
                return -1;
            }
            let res = ::std::panic::catch_unwind(::std::panic::AssertUnwindSafe(|| {
                let mut plugin =
                    Box::new($crate::native::Plugin::new_raw(host, $name, $version, $desc));
                plugin.fill_info(&mut *info);
                let setup_fn: fn(&mut $crate::native::Plugin) = $setup;
                setup_fn(&mut plugin);
                if !__ARK_NATIVE_PLUGIN_STATE.is_null() {
                    drop(Box::from_raw(__ARK_NATIVE_PLUGIN_STATE));
                }
                __ARK_NATIVE_PLUGIN_STATE = Box::into_raw(plugin);
                0
            }));
            res.unwrap_or(-1)
        }

        #[no_mangle]
        pub unsafe extern "C" fn ark_plugin_shutdown() {
            let _ = ::std::panic::catch_unwind(::std::panic::AssertUnwindSafe(|| {
                if !__ARK_NATIVE_PLUGIN_STATE.is_null() {
                    drop(Box::from_raw(__ARK_NATIVE_PLUGIN_STATE));
                    __ARK_NATIVE_PLUGIN_STATE = ::std::ptr::null_mut();
                }
            }));
        }
    };
}
