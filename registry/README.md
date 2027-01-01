# Ark Shell Plugin Registry

The Ark Plugin Registry is a lightweight, decentralized index of community and starter plugins installable directly from inside Ark:

```sh
ark-plugin search                  # browse available plugins
ark-plugin search rust             # search by name, tag, language, or description
ark-plugin search --lang cpp       # filter by language (ark|bash|zsh|fish|rust|rust-native|cpp|c)
ark-plugin show quick-marks        # inspect metadata, source, version, and platform support
ark-plugin install quick-marks     # download, verify/build, enable on startup, and load live
ark-plugin outdated                # check installed registry plugins for newer versions
ark-plugin update                  # upgrade all outdated plugins
ark-plugin uninstall quick-marks   # unload and remove files + manifest entries
```

## How It Works

1. **Zero central server lock-in** — The default `official` registry is `registry/plugins.json` in this repository, cached locally in `~/.config/ark/cache/registry/` with a configurable TTL (`ARK_PLUGIN_REGISTRY_TTL`, default 3600s).
2. **Instant Tab completion** — Once synced, `ark-plugin install <Tab>` and `ark-plugin show <Tab>` complete plugin names straight from the local cache with zero network latency.
3. **Automatic native builds & verified binaries** —
   - If a registry entry provides a matching `artifacts.<os>-<arch>` binary (e.g. `macos-arm64`, `linux-x86_64`, `windows-x86_64`), Ark downloads it directly and verifies its **SHA-256** digest using Ark's built-in pure-C++20 SHA-256 implementation before loading.
   - If a registry entry points to a Rust, C++, or C repository (`repo` + optional `subdir` and `ref`), Ark clones it, rewrites any `@ARK_SDK_RUST_PATH@` placeholder to the synced embedded SDK, compiles it automatically with `ark-plugin build`, installs the binary into `~/.config/ark/native-plugins/` or `rpc-plugins/`, and loads it live.
   - Shell plugins (`ark`, `bash`, `zsh`, `fish`) are installed into `~/.config/ark/plugins/<name>`, registered in `~/.config/ark/plugins.list`, and sourced immediately.
4. **HTTPS by default** — Plain `http://` URLs are rejected unless targeting `localhost`/`127.0.0.1` or explicitly opted in with `ARK_PLUGIN_ALLOW_INSECURE_HTTP=1`. Local `file://` registries are always supported for offline / private use.

## Custom & Private Registries

Teams and individuals can host their own `plugins.json` anywhere (GitHub, GitLab, internal HTTPS server, or local `file://` path):

```sh
ark-plugin registry list
ark-plugin registry sync
ark-plugin registry add team https://example.com/ark-plugins/plugins.json
ark-plugin search --from team
ark-plugin install my-tool --from team
ark-plugin registry remove team
```

You can also override the default registry URL (or supply a comma-separated list) via `ARK_PLUGIN_REGISTRY` in `~/.config/ark/ark.config`.

## Submitting a Plugin to the Official Registry

1. Build and test your plugin locally (`ark-plugin new --rust-native my-plugin`, `--cpp`, `--c`, `--rust`, or a `.ark`/`.zsh`/`.bash`/`.fish` script).
2. Generate a ready-to-paste registry entry from your plugin directory or single file (optionally attaching prebuilt binaries to auto-compute per-platform SHA-256 entries):
   ```sh
   ark-plugin publish ./my-plugin
   ark-plugin publish ./my-plugin --binary macos-arm64=./my-plugin.dylib --binary windows-x86_64=./my-plugin.dll
   ```
   For single-file scripts and `--binary` artifacts, `ark-plugin publish` automatically computes the `sha256` hash. Users can override prebuilt binaries at install time with `ark-plugin install <name> --from-source`.
3. Add the JSON object to [`registry/plugins.json`](plugins.json) and open a Pull Request!

### Entry Schema (`schema_version: 1`)

```json
{
  "name": "my-plugin",
  "version": "1.0.0",
  "author": "your-github-handle",
  "description": "One-line summary shown in `ark-plugin search`",
  "kind": "native-lib",
  "lang": "rust-native",
  "repo": "https://github.com/your-handle/my-plugin",
  "subdir": "",
  "ref": "v1.0.0",
  "min_ark": "0.8.0",
  "abi": "1.5",
  "homepage": "https://github.com/your-handle/my-plugin",
  "platforms": ["macos", "linux", "windows"],
  "tags": ["prompt", "rust"],
  "license": "MIT",
  "artifacts": {
    "macos-arm64": {
      "url": "https://github.com/your-handle/my-plugin/releases/download/v1.0.0/my-plugin-macos-arm64.dylib",
      "sha256": "<64-char-lowercase-hex>"
    },
    "linux-x86_64": {
      "url": "https://github.com/your-handle/my-plugin/releases/download/v1.0.0/my-plugin-linux-x86_64.so",
      "sha256": "<64-char-lowercase-hex>"
    },
    "windows-x86_64": {
      "url": "https://github.com/your-handle/my-plugin/releases/download/v1.0.0/my-plugin-windows-x86_64.dll",
      "sha256": "<64-char-lowercase-hex>"
    }
  }
}
```

- Provide **one or more** of `artifacts`, `url` (single-file script/source + optional `sha256`), or `repo` (+ optional `subdir` and `ref`).
- When `artifacts` includes the host's `<os>-<arch>` key, Ark prefers the prebuilt binary; otherwise it falls back to building from `repo`.
- Rust source plugins in the registry can specify `ark-plugin-sdk = { path = "@ARK_SDK_RUST_PATH@" }` in `Cargo.toml`; Ark automatically resolves `@ARK_SDK_RUST_PATH@` to the user's synced embedded SDK on install.
