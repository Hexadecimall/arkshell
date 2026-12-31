use ark_plugin_sdk::json::JsonValue;
use ark_plugin_sdk::{CompleteResponse, Completion, Hook, Plugin, Response};

fn main() {
    let mut cmd_count: u64 = 0;

    Plugin::builder("rust-demo", "0.1.0")
        .description("Example Ark plugin written in Rust")
        .chrome_pill("bottom-left", "rust-demo", "🦀 ready", "cyan")
        .highlight_rule("^rust-demo$", "cyan")
        .command("rust-demo", |ctx| {
            let sub = ctx.args().first().map(String::as_str).unwrap_or("hello");
            match sub {
                "table" => {
                    let mut r1 = JsonValue::object();
                    r1.set("plugin", JsonValue::from("rust-demo"));
                    r1.set("lang", JsonValue::from("Rust"));
                    r1.set("status", JsonValue::from("active"));
                    let mut r2 = JsonValue::object();
                    r2.set("plugin", JsonValue::from("ark"));
                    r2.set("lang", JsonValue::from("C++20"));
                    r2.set("status", JsonValue::from("host"));
                    Response::table(JsonValue::array(vec![r1, r2]))
                }
                "stream" => {
                    ctx.stream.stdout("streaming: step 1\n");
                    ctx.stream.stdout("streaming: step 2\n");
                    Response::text("streaming: done\n")
                }
                "env" => Response::text("set RUST_DEMO_VAR=hello_from_rust\n")
                    .set_env("RUST_DEMO_VAR", "hello_from_rust"),
                other => Response::text(format!("rust-demo: {other} (cwd={})\n", ctx.cwd())),
            }
        })
        .completer("rust-demo", |_ctx| {
            CompleteResponse::items(vec![
                Completion::new("hello", "print greeting with cwd"),
                Completion::new("table", "render a structured Nu-style table"),
                Completion::new("stream", "demonstrate live streaming stdout"),
                Completion::new("env", "export RUST_DEMO_VAR into live shell"),
            ])
            .suppress_files(true)
        })
        .hook(Hook::Postexec, move |_ctx| {
            cmd_count += 1;
            Response::ok().chrome("rust-demo", format!("🦀 {cmd_count}"))
        })
        .hook(Hook::GhostProvider, |ctx| {
            if ctx.buffer == "rust-demo " {
                Response::suggestion("table")
            } else {
                Response::ok()
            }
        })
        .keybind("alt-r", "insert_rust_demo", |_ctx| {
            Response::ok().set_buffer("rust-demo table")
        })
        .run();
}
