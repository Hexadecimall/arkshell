#include "../src/history.h"
#include "../src/platform.h"
#include "../src/win_compat.h"
#include <cassert>
#include <fstream>
#include <iostream>
#include <cstdio>
#ifndef _WIN32
#include <unistd.h>
#endif

int main() {
    std::string tmp = platform::tempDir();
    for (char& ch : tmp) if (ch == '\\') ch = '/';
    std::string path = tmp + "/ark_history_test.txt";
    ::unlink(path.c_str());

    History h1;
    h1.load(path); // file doesn't exist yet
    assert(h1.lines().empty());
    h1.append(path, "echo one");
    h1.append(path, "echo two");
    assert(h1.lines().size() == 2);

    History h2;
    h2.load(path); // fresh instance, should read what h1 wrote
    assert(h2.lines().size() == 2);
    assert(h2.lines()[0] == "echo one");
    assert(h2.lines()[1] == "echo two");

    // Windows CRLF lines and Zsh extended_history entries must load cleanly without '\r'
    {
        std::ofstream crlf(path, std::ios::binary | std::ios::trunc);
        crlf << "git status\r\n"
             << "cargo build --release\r\n"
             << ": 1700000000:0;ls -la\r\n";
    }
    History h3;
    h3.load(path);
    assert(h3.lines().size() == 3);
    assert(h3.lines()[0] == "git status");
    assert(h3.lines()[1] == "cargo build --release");
    assert(h3.lines()[2] == "ls -la");

    ::unlink(path.c_str());
    std::cout << "all history tests passed\n";
}
