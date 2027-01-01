#pragma once
#include "shell_state.h"
#include <string>
#include <utility>
#include <vector>

namespace arkregistry {

struct ArtifactSpec {
    std::string url;
    std::string sha256;
};

struct RegistryPlugin {
    std::string name;
    std::string version;
    std::string author;
    std::string description;
    std::string kind;       // ark | bash | zsh | fish | native-lib | rpc | auto
    std::string lang;       // ark | bash | zsh | fish | rust | rust-native | cpp | c
    std::string repo;       // git URL or owner/repo
    std::string subdir;     // optional subdirectory inside repo
    std::string ref;        // optional branch / tag / commit
    std::string url;        // optional direct single-file URL
    std::string sha256;     // optional SHA-256 hex digest for single-file URL
    std::string minArk;     // minimum Ark version, e.g. "0.8.0"
    std::string abi;        // optional ABI version string, e.g. "1.5"
    std::string homepage;
    std::string license;
    std::vector<std::string> platforms; // macos, linux, windows (empty = all)
    std::vector<std::string> tags;
    std::vector<std::pair<std::string, ArtifactSpec>> artifacts; // platform-arch -> spec
    std::string registryName;
};

struct RegistrySource {
    std::string name;
    std::string url;
    bool builtin = false;
};

struct InstalledRecord {
    std::string name;
    std::string version;
    std::string registry;
    std::string source;
    std::string kind;
    std::string lang;
    std::string installedPath;
    std::string sourceDir;
    std::string sha256;
    std::string installedAt;
};

// Pure-C++20 cryptographic SHA-256 (lowercase 64-char hex).
std::string sha256Hex(const uint8_t* data, size_t len);
std::string sha256Hex(const std::string& data);
std::string sha256File(const std::string& path);

// Semver comparison: returns <0 if a<b, 0 if a==b, >0 if a>b.
int compareSemver(const std::string& a, const std::string& b);
bool satisfiesMinVersion(const std::string& current, const std::string& minReq);

// Host platform helpers ("macos"|"linux"|"windows", "arm64"|"x86_64", "macos-arm64").
std::string hostOs();
std::string hostArch();
std::string hostPlatformKey();

// Default official registry URL (overridable via $ARK_PLUGIN_REGISTRY).
std::string defaultRegistryUrl();

// URL safety check (allows https://, file://, local paths, localhost/127.0.0.1,
// or http:// only when ARK_PLUGIN_ALLOW_INSECURE_HTTP=1).
bool isAllowedRegistryUrl(const std::string& url);

// Parse a registry JSON payload into entries. Returns false if malformed.
bool parseRegistryJson(const std::string& jsonText,
                       const std::string& registryName,
                       std::vector<RegistryPlugin>& outPlugins,
                       std::string& errOut);

// Score a plugin against a search query (0 = no match, higher = better match).
int scorePluginMatch(const RegistryPlugin& p, const std::string& query);

// Configured registries (official + ~/.config/ark/registries.list).
std::vector<RegistrySource> listRegistries();

// Fetch/load all configured registries (uses TTL cache unless forceRefresh).
std::vector<RegistryPlugin> loadCatalog(bool forceRefresh = false,
                                        const std::string& onlyRegistry = "",
                                        bool quiet = false);

// Installed registry records (~/.config/ark/registry-installed.json).
std::vector<InstalledRecord> loadInstalledRecords();
bool saveInstalledRecords(const std::vector<InstalledRecord>& records);
void upsertInstalledRecord(const InstalledRecord& rec);
void removeInstalledRecord(const std::string& name);

// Fast cache-only lookups for interactive Tab completions (never blocks on network).
std::vector<std::pair<std::string, std::string>> cachedRegistryCompletions();
std::vector<std::pair<std::string, std::string>> installedPluginCompletions();

// Subcommand handlers delegated from `ark-plugin`:
int cmdSearch(const std::vector<std::string>& args);
int cmdShow(const std::vector<std::string>& args);
bool showPluginCard(const std::string& name, bool forceRefresh = false);
int installFromRegistry(const std::string& pluginName,
                        const std::string& overrideName,
                        const std::string& mode,
                        const std::string& onlyRegistry,
                        bool force,
                        ShellState& state,
                        bool fromSource = false);
int cmdUninstall(const std::vector<std::string>& args, ShellState& state);
int cmdUpdate(const std::vector<std::string>& args, ShellState& state);
int cmdOutdated(const std::vector<std::string>& args);
int cmdRegistry(const std::vector<std::string>& args);
int cmdPublish(const std::vector<std::string>& args, ShellState& state);

} // namespace arkregistry
