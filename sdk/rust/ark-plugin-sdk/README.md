# `ark-plugin-sdk` (Rust)

Zero-dependency Rust SDK for building native JSON-RPC 2.0 plugins for **Ark Shell** (macOS, Linux, and Windows). Bring any Rust crates you like (`serde`, `git2`, `tokio`, `reqwest`, `rusqlite`, etc.) alongside this crate.

## Usage

Add `ark-plugin-sdk` to your plugin's `Cargo.toml`:

```toml
[dependencies]
ark-plugin-sdk = { path = "/path/to/arkshell/sdk/rust/ark-plugin-sdk" }
```

Build and load your plugin into Ark:

```sh
cargo build --release --example demo_plugin
ark-plugin load ./target/release/examples/demo_plugin
rust-demo table
```

To auto-load on every shell startup, drop the compiled binary into `~/.config/ark/rpc-plugins/`.
