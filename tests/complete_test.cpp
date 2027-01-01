#include "../src/complete.h"
#include "../src/arkfeatures.h"
#include "../src/platform.h"
#include "../src/win_compat.h"
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#ifndef _WIN32
#include <sys/stat.h>
#endif

static void test_word_under_cursor_simple() {
    auto [start, word] = wordUnderCursor("echo hi", 7);
    assert(start == 5 && word == "hi");
}

static void test_word_under_cursor_mid_word() {
    auto [start, word] = wordUnderCursor("echo hi", 6);
    assert(start == 5 && word == "h");
}

static void test_word_under_cursor_empty_at_start() {
    auto [start, word] = wordUnderCursor("", 0);
    assert(start == 0 && word.empty());
}

static void test_word_under_cursor_after_space() {
    auto [start, word] = wordUnderCursor("echo ", 5);
    assert(start == 5 && word.empty());
}

static void test_command_position_at_start() {
    assert(isCommandPosition("", 0) == true);
}

static void test_command_position_after_command_word() {
    // "echo hi" -- completing "hi" (wordStart=5) is NOT command position
    assert(isCommandPosition("echo hi", 5) == false);
}

static void test_command_position_after_pipe() {
    // "echo hi | gr" -- completing "gr" (wordStart=10) IS command position
    assert(isCommandPosition("echo hi | gr", 10) == true);
}

static void test_command_position_after_keyword() {
    // "if tr" -- completing "tr" (wordStart=3) IS command position (a
    // keyword doesn't consume command position, matching highlight.cpp)
    assert(isCommandPosition("if tr", 3) == true);
}

static void test_longest_common_prefix() {
    assert(longestCommonPrefix({"foo", "foobar", "foobaz"}) == "foo");
    assert(longestCommonPrefix({"abc"}) == "abc");
    assert(longestCommonPrefix({}) == "");
    assert(longestCommonPrefix({"abc", "xyz"}) == "");
}

static void test_complete_path_in_temp_dir() {
    namespace fs = std::filesystem;
    std::string base = platform::tempDir() + "/ark_complete_test_dir";
    for (char& ch : base) if (ch == '\\') ch = '/';
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base + "/sub", ec);
    std::ofstream(base + "/foo.txt").close();
    std::ofstream(base + "/foobar.txt").close();
    std::ofstream(base + "/.hidden").close();

    auto results = completePath(base + "/fo");
    std::sort(results.begin(), results.end());
    assert(results.size() == 2);
    assert(results[0] == base + "/foo.txt");
    assert(results[1] == base + "/foobar.txt");

    auto hidden = completePath(base + "/.hid");
    assert(hidden.size() == 1);
    assert(hidden[0] == base + "/.hidden");

    auto notHidden = completePath(base + "/");
    assert(std::find(notHidden.begin(), notHidden.end(),
                      base + "/.hidden") == notHidden.end());

    fs::remove_all(base, ec);
}

static void test_complete_command_finds_builtins() {
    auto results = completeCommand("ec");
    assert(std::find(results.begin(), results.end(), "echo") != results.end());
}

static void test_is_directory() {
    namespace fs = std::filesystem;
    std::string dir = platform::tempDir() + "/ark_complete_isdir_test";
    for (char& ch : dir) if (ch == '\\') ch = '/';
    std::error_code ec;
    fs::create_directories(dir, ec);
    assert(isDirectory(dir) == true);
    assert(isDirectory(dir + "_nonexistent") == false);
    fs::remove_all(dir, ec);
}

static void test_complete_in_search_dirs() {
    namespace fs = std::filesystem;
    std::string tmp = platform::tempDir();
    for (char& ch : tmp) if (ch == '\\') ch = '/';
    std::string dirA = tmp + "/ark_sd_a";
    std::string dirB = tmp + "/ark_sd_b";
    std::error_code ec;
    fs::remove_all(dirA, ec);
    fs::remove_all(dirB, ec);
    fs::create_directories(dirA, ec);
    fs::create_directories(dirB, ec);
#ifdef _WIN32
    std::string progPath = dirA + "/programfrombin.cmd";
    { std::ofstream out(progPath); out << "@echo off\r\n"; }
    std::string sep = ";";
#else
    std::string progPath = dirA + "/programfrombin";
    { std::ofstream out(progPath); out << "#!/bin/sh\n"; }
    ::chmod(progPath.c_str(), 0755);
    std::string sep = ":";
#endif
    std::ofstream(dirB + "/notes.txt").close();
    std::string spec = dirA + sep + dirB;
    setenv("ARK_SEARCH_DIRS", spec.c_str(), 1);

    // Executable match (execOnly) -> found by its command prefix, full path.
    auto execHits = completeInSearchDirs("programfro", true);
    assert(execHits.size() == 1 && execHits[0] == progPath);

    // Non-exec file is excluded when execOnly is set...
    assert(completeInSearchDirs("notes", true).empty());
    // ...but included when execOnly is false (path-arg completion).
    auto fileHits = completeInSearchDirs("notes", false);
    assert(fileHits.size() == 1 && fileHits[0] == dirB + "/notes.txt");

    // Empty prefix never dumps whole directories.
    assert(completeInSearchDirs("", false).empty());

    unsetenv("ARK_SEARCH_DIRS");
    // With no ARK_SEARCH_DIRS set, cross-dir search is a no-op.
    assert(completeInSearchDirs("programfro", true).empty());
    fs::remove_all(dirA, ec);
    fs::remove_all(dirB, ec);
}


static void test_unquote_word() {
    assert(unquoteWord("plain") == "plain");
    assert(unquoteWord("'My Docs'") == "My Docs");
    assert(unquoteWord("\"it's\"") == "it's");
    assert(unquoteWord("'My Doc") == "My Doc");          // unterminated: normal mid-typing
    assert(unquoteWord("'My Docs/'Inn") == "My Docs/Inn"); // typed past a closing quote
}

static void test_quote_completion() {
    // nothing special -> untouched
    assert(quoteCompletion("plain.txt") == "plain.txt");
    // a space -> single quotes
    assert(quoteCompletion("My Documents") == "'My Documents'");
    // a literal ' can't live in single quotes -> double, with escapes
    assert(quoteCompletion("it's weird.txt") == "\"it's weird.txt\"");
    // a double quote needs no escaping inside SINGLE quotes
    assert(quoteCompletion("a\"b c") == "'a\"b c'");
    // both quote styles present -> double quotes, escaping the double
    assert(quoteCompletion("it's \"x\"") == "\"it's \\\"x\\\"\"");
    assert(quoteCompletion("cost $5 x") == "'cost $5 x'");
    // leading ~/ stays OUTSIDE the quotes so tilde expansion still happens
    assert(quoteCompletion("~/My Docs") == "~/'My Docs'");
    assert(quoteCompletion("~/plain") == "~/plain");
}

static void test_word_under_cursor_quoted() {
    // whitespace inside quotes does NOT start a new word
    std::string b = "ls 'My Doc";
    auto [start, w] = wordUnderCursor(b, b.size());
    assert(start == 3);
    assert(w == "'My Doc");
    std::string b2 = "cat \"a b\" c";
    auto [s2, w2] = wordUnderCursor(b2, b2.size());
    assert(w2 == "c");
}


static void test_quote_completion_as() {
    // keeps the style the user opened with, even when not strictly needed
    assert(quoteCompletionAs("alpha.txt", '\'') == "'alpha.txt'");
    assert(quoteCompletionAs("alpha.txt", '"')  == "\"alpha.txt\"");
    // still quotes correctly when the text DOES need it
    assert(quoteCompletionAs("gamma file.txt", '\'') == "'gamma file.txt'");
    // single quotes can't hold a literal ' -> falls back to double
    assert(quoteCompletionAs("it's", '\'') == "\"it's\"");
    // ~/ stays outside the quotes
    assert(quoteCompletionAs("~/alpha.txt", '\'') == "~/'alpha.txt'");
    // unknown style defers to the automatic chooser
    assert(quoteCompletionAs("alpha.txt", 0) == "alpha.txt");
}

static void test_manpage_and_help_flag_completion() {
    // Ark built-in CLI flags (instant, cross-platform)
    auto arkFlags = manPageFlagsWithDesc("ark", "--syn");
    assert(!arkFlags.empty());
    bool foundPwsh = false;
    for (const auto& f : arkFlags) if (f.flag == "--syntax-pwsh=") foundPwsh = true;
    assert(foundPwsh);

    // PowerShell cmdlet flags (case-insensitive, cross-platform including Windows)
    auto gciFlags = manPageFlagsWithDesc("Get-ChildItem", "-rec");
    assert(gciFlags.size() == 1 && gciFlags[0].flag == "-Recurse" && !gciFlags[0].desc.empty());

    // Man-page / --help scraping for `ls` must find real flags and NOT BSD synopsis clusters
    auto lsFlags = manPageFlagsWithDesc("ls", "-");
    assert(!lsFlags.empty());
    bool hasL = false;
    for (const auto& f : lsFlags) {
        if (f.flag == "-l") hasL = true;
        // GNU long flags like `--dereference-command-line-symlink-to-dir` are valid,
        // while single-dash BSD synopsis clusters `-ABCFGHILOPRSTUW...` must never leak.
        if (f.flag.size() >= 2 && f.flag[0] == '-' && f.flag[1] != '-') {
            assert(f.flag.size() < 12);
        }
        assert(f.flag.size() < 64);
    }
    assert(hasL);

    // Windows path unquote preserves backslashes cleanly
    assert(unquoteWord("C:\\Users\\demo") == "C:\\Users\\demo");
}

int main() {
    test_word_under_cursor_simple();
    test_word_under_cursor_mid_word();
    test_word_under_cursor_empty_at_start();
    test_word_under_cursor_after_space();
    test_command_position_at_start();
    test_command_position_after_command_word();
    test_command_position_after_pipe();
    test_command_position_after_keyword();
    test_longest_common_prefix();
    test_complete_path_in_temp_dir();
    test_complete_command_finds_builtins();
    test_is_directory();
    test_complete_in_search_dirs();
    test_unquote_word();
    test_quote_completion();
    test_quote_completion_as();
    test_word_under_cursor_quoted();
    test_manpage_and_help_flag_completion();
    std::cout << "all complete word/position tests passed\n";
}
