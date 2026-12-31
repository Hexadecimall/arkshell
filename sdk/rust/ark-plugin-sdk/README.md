# `ark-plugin-sdk` (Rust)

Zero-dependency Rust SDK for building crash-isolated **JSON-RPC 2.0** plugins for **Ark Shell** (macOS, Linux, and Windows). Because the SDK has zero external dependencies of its own, you can freely bring any crates from crates.io (`serde`, `git2`, `tokio`, `reqwest`, `rusqlite`, `ratatui`, etc.) into your plugin.

## Capabilities

- **Custom shell commands** with parsed args, stdin, cwd, env, and exit codes
- **Live streaming output** (`ctx.stream_stdout` / `ctx.stream_stderr`) while a command is still running
- **Structured Nushell-style tables** (`CommandResult::table(...)`) and typed JSON values
- **Shell state mutations** (`set_env`, `unset_env`, `set_cwd`, `eval`)
- **Shell lifecycle hooks** (`precmd`, `preexec`, `chpwd`, `zshexit`)
- **Custom Tab completions** (with descriptions and kinds)
- **Live keybindings** with direct line-editor buffer/cursor inspection and mutations
- **Live syntax highlight rules** & **ghost-text autosuggestion providers**
- **Custom status-bar pills** (`chrome_pill` + live `ctx.set_chrome_pill`)

## Quick Start

Add `ark-plugin-sdk` to your plugin's `Cargo.toml`:

```toml
[dependencies]
ark-plugin-sdk = { path = "/path/to/arkshell/sdk/rust/ark-plugin-sdk" }
```

Write `src/main.rs`:

```rust
use ark_plugin_sdk::{CommandResult, CompletionItem, Plugin, Table};

fn main() {
    Plugin::builder("my-plugin", "0.8.0")
        .description("Example Rust plugin for Ark Shell")
        .command("hello-ark", "Greet or render a structured table", |ctx| {
            if ctx.args.first().map(|s| s.as_str()) == Some("table") {
                let t = Table::new(&["key", "value"])
                    .row(&["sdk", "ark-plugin-sdk"])
                    .row(&["cwd", &ctx.cwd]);
                return CommandResult::table(t);
            }
            ctx.stream_stdout("working...\n");
            CommandResult::ok(format!("hello {}!\n", ctx.args.join(" ")))
        })
        .completer("hello-ark", |_ctx| vec![
            CompletionItem::new("table").desc("Render a Nushell-style table"),
        ])
        .chrome_pill("my-pill", || Some("🦀 ready".into()))
        .run();
}
```

## Build, Test & Load

```sh
# Run SDK unit tests
cargo test --manifest-path sdk/rust/ark-plugin-sdk/Cargo.toml

# Build and run the full bundled example (commands, streaming, tables, completions, Alt-R keybind)
cargo build --release --example demo_plugin --manifest-path sdk/rust/ark-plugin-sdk/Cargo.toml
ark-plugin load ./target/release/examples/demo_plugin
rust-demo table
ark-plugin info rust-demo
ark-plugin unload rust-demo
```

To **auto-load** your compiled plugin on every Ark startup, copy the executable into:

```text
~/.config/ark/rpc-plugins/
```
