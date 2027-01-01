// Tests for ark.config maintenance: the additive merge must never claim to
// need something the user already has, must respect a deleted suggestion, and
// must only warn about settings the user ACTIVELY sets.
#include "config_sync.h"
#include "platform.h"
#include "win_compat.h"

#include <cassert>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <vector>

static bool has(const std::vector<std::string>& v, const std::string& s) {
    for (const auto& x : v) if (x == s) return true;
    return false;
}
static bool hasSubstr(const std::vector<std::string>& v, const std::string& s) {
    for (const auto& x : v) if (x.find(s) != std::string::npos) return true;
    return false;
}

static const char* kTemplate =
    "# --- FEATURES ---\n"
    "# export ARK_GHOST_TEXT=0     # ghost text\n"
    "# export ARK_BANNER=0         # banner\n"
    "# alias la='ls -A'\n"
    "# mkcd() { mkdir -p \"$1\" && cd \"$1\"; }\n";

static void test_missing_reports_only_absent_entries() {
    std::string cfg = "# export ARK_GHOST_TEXT=0     # ghost text\n";
    auto m = arkcfg::missingEntries(kTemplate, cfg, {});
    assert(!has(m, "ARK_GHOST_TEXT"));   // already present, even though commented
    assert(has(m, "ARK_BANNER"));
    assert(has(m, "alias:la"));
    assert(has(m, "fn:mkcd"));
}

static void test_user_edited_function_is_not_re_offered() {
    // The user rewrote mkcd. The template's version must NOT be re-added --
    // that is the whole point of an additive merge.
    std::string cfg = "mkcd() { mkdir -p \"$1\" && cd \"$1\" && ls; }\n";
    auto m = arkcfg::missingEntries(kTemplate, cfg, {});
    assert(!has(m, "fn:mkcd"));
}

static void test_ledger_makes_deletion_stick() {
    std::string cfg = "";   // user deleted everything we offered
    auto m = arkcfg::missingEntries(kTemplate, cfg, {"ARK_BANNER", "fn:mkcd"});
    assert(!has(m, "ARK_BANNER"));
    assert(!has(m, "fn:mkcd"));
    assert(has(m, "ARK_GHOST_TEXT"));   // never offered, still missing
}

static void test_substring_names_do_not_collide() {
    // ARK_BANNER must not be considered "present" because ARK_BANNER_LOGO is.
    std::string cfg = "export ARK_BANNER_LOGO=ark\n";
    auto m = arkcfg::missingEntries(kTemplate, cfg, {});
    assert(has(m, "ARK_BANNER"));
}

static void test_commented_setting_never_warns() {
    // A commented-out example is not something the user set.
    auto w = arkcfg::settingWarnings("# export ARK_MADE_UP_THING=1\n");
    assert(w.empty());
}

static void test_active_unknown_setting_warns_with_suggestion() {
    auto w = arkcfg::settingWarnings("export ARK_GHOST_TEX=1\n");
    assert(w.size() == 1);
    assert(hasSubstr(w, "ARK_GHOST_TEX"));
    assert(hasSubstr(w, "did you mean ARK_GHOST_TEXT?"));
}

static void test_known_setting_never_warns() {
    auto w = arkcfg::settingWarnings("export ARK_GHOST_TEXT=0\nARK_BANNER=1\n");
    assert(w.empty());
}

static void test_warning_reports_line_number() {
    auto w = arkcfg::settingWarnings("# a comment\n\nexport ARK_NOPE_AT_ALL=1\n");
    assert(w.size() == 1);
    assert(hasSubstr(w, "ark.config:3:"));
}

static void test_each_unknown_reported_once() {
    auto w = arkcfg::settingWarnings("export ARK_NOPE_AT_ALL=1\nexport ARK_NOPE_AT_ALL=2\n");
    assert(w.size() == 1);
}

static void test_deprecated_compat_settings_warn() {
    auto w = arkcfg::settingWarnings("export ARK_COMPAT_ZSH=1\nexport ARK_COMPAT_PLUGINS=1\n");
    assert(w.size() == 2);
    assert(hasSubstr(w, "ARK_SYNTAX_ZSH"));
    assert(hasSubstr(w, "ARK_PLUGINS"));
}

static void test_backups_move_to_backups_subdir() {
    std::string tmp = platform::tempDir();
    for (char& ch : tmp) if (ch == '\\') ch = '/';
    std::string dir = tmp + "/ark_cfg_bak_test_" + std::to_string((long)getpid());
    mkdir(dir.c_str(), 0755);
    std::string cfg = dir + "/ark.config";
    std::string legacy = dir + "/ark.config.bak-20260101-000000";
    { std::ofstream o(cfg); o << "# minimal user config\n"; }
    { std::ofstream o(legacy); o << "# old backup\n"; }

    auto rep = arkcfg::syncConfig(cfg, false);
    assert(rep.wrote);
    assert(!rep.backupPath.empty());
    assert(rep.backupPath.find("/backups/ark.config.bak-") != std::string::npos);

    struct stat st{};
    assert(stat(rep.backupPath.c_str(), &st) == 0);
    assert(stat(legacy.c_str(), &st) != 0);
    std::string moved = dir + "/backups/ark.config.bak-20260101-000000";
    assert(stat(moved.c_str(), &st) == 0);

    std::remove(rep.backupPath.c_str());
    std::remove(moved.c_str());
    std::remove(cfg.c_str());
    std::remove((dir + "/.config-offered").c_str());
    rmdir((dir + "/backups").c_str());
    rmdir(dir.c_str());
}

int main() {
    test_missing_reports_only_absent_entries();
    test_user_edited_function_is_not_re_offered();
    test_ledger_makes_deletion_stick();
    test_substring_names_do_not_collide();
    test_commented_setting_never_warns();
    test_active_unknown_setting_warns_with_suggestion();
    test_known_setting_never_warns();
    test_warning_reports_line_number();
    test_each_unknown_reported_once();
    test_deprecated_compat_settings_warn();
    test_backups_move_to_backups_subdir();
    std::cout << "all config-sync tests passed\n";
    return 0;
}
