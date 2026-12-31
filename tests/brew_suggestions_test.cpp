#include "arkfeatures.h"
#include "pkgmgr.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <unistd.h>

namespace fs = std::filesystem;
static void writeFile(const fs::path& path, const std::string& data) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path);
    out << data;
    assert(out.good());
}

int main() {
    std::string pattern = (fs::temp_directory_path() / "ark-brew-test-XXXXXX").string();
    assert(mkdtemp(pattern.data()));
    fs::path root(pattern), home = root / "home", api = root / "cache/api";
    struct Cleanup { fs::path path; ~Cleanup() { fs::remove_all(path); } } cleanup{root};
    fs::create_directories(home);
    setenv("HOME", home.c_str(), 1);
    setenv("HOMEBREW_CACHE", (root / "cache").c_str(), 1);
    setenv("ARK_BREW_SUGGEST", "1", 1);
    setenv("BREW_TEST_EXECUTED", (root / "executed").c_str(), 1);
    fs::path brew = root / "bin/brew";
    writeFile(brew, "#!/bin/sh\n: > \"$BREW_TEST_EXECUTED\"\nexit 77\n");
    fs::permissions(brew, fs::perms::owner_all);
    setenv("ARK_PACKAGE_MANAGER", brew.c_str(), 1);
    auto pm = activePackageManager();
    assert(pm.valid() && pm.name == "brew" && pm.path == brew);
    auto start = std::chrono::steady_clock::now();

    // No metadata: no synchronous brew call and no invented package offer.
    assert(packageForCommand(pm, "fzf").empty());
    assert(!brewIsCask("fzf", pm.path));

    // Homebrew's own files work without any Ark cache, including after a
    // previous miss in the same shell session.
    writeFile(api / "formula_names.txt", "fzf\nripgrep\nshared\n");
    writeFile(api / "formula_aliases.txt", "formula-alias\n");
    writeFile(api / "cask_names.txt", "wine-stable\nshared\nvisual-studio-code");
    assert(packageForCommand(pm, "fzf") == "fzf");
    assert(packageForCommand(pm, "rg") == "ripgrep");
    assert(packageForCommand(pm, "formula-alias") == "formula-alias");
    assert(installArgv(pm, "fzf") == std::vector<std::string>({pm.path, "install", "fzf"}));
    assert(packageForCommand(pm, "wine") == "wine-stable");
    assert(installArgv(pm, "wine-stable") == std::vector<std::string>({pm.path, "install", "--cask", "wine-stable"}));
    assert(!brewIsCask("shared", pm.path));
    assert(packageForCommand(pm, "not-a-real-package").empty());
    assert(packageForCommand(pm, "bad;command").empty());

    // Replacing the metadata invalidates positive and negative lookups.
    writeFile(api / "new.txt", "new-package\n");
    fs::rename(api / "new.txt", api / "formula_names.txt");
    assert(packageForCommand(pm, "new-package") == "new-package");
    assert(packageForCommand(pm, "fzf").empty());
    fs::remove_all(root / "cache");
    assert(packageForCommand(pm, "wine").empty());

    // Expired legacy caches still provide useful offline answers.
    auto legacy = home / ".config/ark/brew_formulae.cache";
    writeFile(legacy, "fzf\n");
    fs::last_write_time(legacy, fs::file_time_type::clock::now() - std::chrono::hours(24 * 30));
    writeFile(home / ".config/ark/brew_casks.cache", "==> Casks\nwine-stable\n");
    assert(packageForCommand(pm, "fzf") == "fzf");
    assert(packageForCommand(pm, "wine") == "wine-stable");
    setenv("ARK_BREW_SUGGEST", "0", 1);
    assert(packageForCommand(pm, "fzf").empty());

    assert(!fs::exists(root / "executed"));
    auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::cout << "brew suggestions: local catalogs, refresh, aliases, casks, stale/missing caches passed ("
              << elapsed << "s; no brew execution)\n";
}
