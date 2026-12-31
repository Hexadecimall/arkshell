# `ark-plugin-sdk` (Rust)

Zero-dependency Rust SDK embedded directly inside **Ark Shell** (macOS, Linux, and Windows). Supports **both**:

1. **Crash-isolated JSON-RPC 2.0 executables** (`ark-plugin new my-app --rust`) — ideal for large multi-crate tools (`serde`, `tokio`, `git2`, `ratatui`, `rusqlite`, `reqwest`, etc.).
2. **Native in-process `cdylib` shared libraries** (`ark-plugin new my-fast --rust-native`) — compiles to `.dylib` / `.so` / `.dll` via `ark_plugin_sdk::native` & `export_native_plugin!` for nanosecond calls and direct `eval_capture`, history, `uvar`, and interactive TUI handoff.

## Capabilities

- **Custom shell commands** with args, cwd, **piped stdin**, terminal size, last exit code/duration, and per-plugin persistent `data_dir`
- **Live streaming output** (`ctx.stream.stdout` / `ctx.stream.stderr`) while a command runs
- **Structured Nushell-style tables** (`Response::table(...)` / `ctx.print_json_table(...)`)
- **Shell state mutations**: `set_env`/`unset_env`, `set_uvar`/`unset_uvar`, `set_alias`/`unset_alias`, `chdir`, `eval`, `eval_capture` (native)
- **Full-screen TUI / program handoff**: `Response::run_interactive(...)` / `ctx.run_interactive(...)`
- **Shell lifecycle hooks** (`precmd`, `preexec`, `postexec`, `chpwd`, `command_not_found`, `exit`, `ghost_provider`)
- **Custom Tab completions**, **live keybindings** with editor buffer/cursor mutations, **syntax highlight rules**, and **status-bar pills**

## Fastest Way to Start (Inside Ark)

Ark embeds this entire crate — you don't even need a clone of the Ark repo:

```sh
# Create a new Rust JSON-RPC plugin (or pass --rust-native for an in-process cdylib)
ark-plugin new my-tool --rust
ark-plugin build my-tool --load        # compile + load live into this shell
ark-plugin build my-tool --install     # install to ~/.config/ark/rpc-plugins/ (or native-plugins/)
ark-plugin rebuild my-tool             # recompile + hot-reload live without restarting Ark
```

To inspect or sync the embedded SDK path manually:

```sh
ark-plugin sdk rust-path               # prints ~/.config/ark/sdk/rust/ark-plugin-sdk
ark-plugin sdk sync --force            # re-sync embedded SDK files
```

## Example: Native In-Process Rust (`cdylib`)

```rust
use ark_plugin_sdk::native::{CompleteResult, Completion};

ark_plugin_sdk::export_native_plugin!(
    "my-fast",
    "0.8.0",
    "Fast in-process Rust plugin",
    |p| {
        p.command("my-fast", "Run native Rust inside Ark", |ctx, args| {
            let (_rc, out) = ctx.eval_capture("echo hello-from-ark");
            ctx.write_stdout(format!("cwd={} eval={out}", ctx.cwd()));
            0
        });
        p.completer("my-fast", |_ctx, _cmd, _words, _idx, _cur| {
            CompleteResult::items(vec![Completion::new("status", "Show status")])
                .suppress_files(true)
        });
    }
);
```

## Testing the SDK Crate

```sh
cargo test --manifest-path sdk/rust/ark-plugin-sdk/Cargo.toml
```
