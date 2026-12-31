#include "../src/chrome.h"
#include "../src/nucapture.h"
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <iostream>

static void test_hwstats_plausible_ranges() {
    HwStats hw = getHwStats();
    assert(hw.load1 >= 0.0);
    assert(hw.memTotalGB > 0.0);       // every real Mac has nonzero total RAM
    assert(hw.memUsedGB >= 0.0);
    assert(hw.memUsedGB <= hw.memTotalGB + 1.0); // +1 slack for rounding
    assert(hw.cpuPercent >= 0.0 && hw.cpuPercent <= 100.0);
}

static void test_cpu_percent_uses_delta_between_calls() {
    // First call in the process has no prior sample -- verified by the
    // ranges test above already returning a valid (possibly 0) value.
    // Two back-to-back calls should each still land in [0, 100]; this is
    // mostly a smoke test that repeated sampling doesn't corrupt the static
    // previous-sample state (e.g. counter underflow from bad delta math).
    HwStats a = getHwStats();
    HwStats b = getHwStats();
    assert(a.cpuPercent >= 0.0 && a.cpuPercent <= 100.0);
    assert(b.cpuPercent >= 0.0 && b.cpuPercent <= 100.0);
}

static void test_find_git_branch_in_real_repo() {
    system("rm -rf /tmp/ark_chrome_test_repo");
    system("mkdir -p /tmp/ark_chrome_test_repo");
    system("cd /tmp/ark_chrome_test_repo && git init -q -b main "
           "&& git -c user.email=t@t.com -c user.name=t commit -q --allow-empty -m init");
    std::string branch = findGitBranch("/tmp/ark_chrome_test_repo");
    assert(branch == "main");
    system("rm -rf /tmp/ark_chrome_test_repo");
}

static void test_find_git_branch_from_subdirectory() {
    system("rm -rf /tmp/ark_chrome_test_repo2");
    system("mkdir -p /tmp/ark_chrome_test_repo2/sub/deeper");
    system("cd /tmp/ark_chrome_test_repo2 && git init -q -b feature-x "
           "&& git -c user.email=t@t.com -c user.name=t commit -q --allow-empty -m init");
    std::string branch = findGitBranch("/tmp/ark_chrome_test_repo2/sub/deeper");
    assert(branch == "feature-x"); // walks up parent directories to find .git
    system("rm -rf /tmp/ark_chrome_test_repo2");
}

static void test_find_git_branch_not_a_repo() {
    std::string branch = findGitBranch("/tmp");
    assert(branch.empty());
}

static void test_chrome_display_width_and_utf8() {
    assert(chromeDisplayWidth("hello") == 5);
    assert(chromeDisplayWidth("\x1b[38;2;122;162;247mhello\x1b[0m") == 5);
    // ⚡ (U+26A1) is 2 cells; Nerd Font icons & rounded caps are 1 cell
    assert(chromeDisplayWidth("\xe2\x9a\xa1") == 2);
    assert(chromeDisplayWidth("\xee\x82\xb6 \xef\x80\x87 a \xee\x82\xb4") == 7);
    // Combining acute accent (U+0301) is 0 cells
    assert(chromeDisplayWidth("e\xcc\x81") == 1);
}

static void test_chrome_bottom_bar_exact_flush_scaling() {
    HwStats hw{};
    hw.cpuPercent = 42.0;
    hw.memUsedGB = 12.4;
    hw.memTotalGB = 32.0;
    hw.gpuPercent = 15.0;

    int widths[] = {16, 24, 32, 40, 48, 55, 60, 79, 80, 81, 99, 100, 101, 120, 159, 200};
    for (int cols : widths) {
        ChromeBarLayout lay = chromeBottomBarLayout("alice@workstation", "12m34s", hw, false, cols);
        assert(lay.leftWidth == chromeDisplayWidth(lay.leftAnsi));
        assert(lay.rightWidth == chromeDisplayWidth(lay.rightAnsi));
        assert(lay.leftWidth <= cols);
        assert(lay.rightWidth <= cols);
        if (!lay.rightAnsi.empty()) {
            // Right pill must land FLUSH on column `cols` with ZERO right-edge gap!
            assert(lay.rightCol >= 1);
            assert(lay.rightCol + lay.rightWidth - 1 == cols);
            if (!lay.leftAnsi.empty()) {
                assert(lay.leftWidth < lay.rightCol); // at least 1 cell gap, zero overlap
            }
        }
    }

    // GPU danger banner (contains 2-cell ⚡) must also align flush on exact `cols`
    hw.gpuPercent = 96.0;
    for (int cols : {79, 80, 81, 100, 120}) {
        ChromeBarLayout lay = chromeBottomBarLayout("alice@host", "5s", hw, true, cols);
        assert(lay.rightWidth == chromeDisplayWidth(lay.rightAnsi));
        if (!lay.rightAnsi.empty()) {
            assert(lay.rightCol + lay.rightWidth - 1 == cols);
            assert(lay.leftWidth < lay.rightCol);
        }
    }
}

static void test_chrome_top_bar_reserves_jobs_width() {
    int reservedRight = 9; // e.g. jobs pill (8 cols) + 1 gap
    int widths[] = {20, 30, 40, 55, 79, 80, 81, 100, 120};
    std::string longCwd = "/Users/example/projects/very-long-workspace-name/subdir/deep";
    for (int cols : widths) {
        std::string bar = chromeTopBarForWidth(longCwd, "feature/responsive-chrome", cols, reservedRight);
        int vis = chromeDisplayWidth(bar);
        assert(vis <= cols - reservedRight);
    }
}

static void test_nested_shells_are_interactive() {
    assert(nucapture::isInteractiveCommand("ark"));
    assert(nucapture::isInteractiveCommand("/usr/local/bin/ark"));
    assert(nucapture::isInteractiveCommand("bash"));
    assert(nucapture::isInteractiveCommand("zsh"));
    assert(nucapture::isInteractiveCommand("fish"));
    assert(nucapture::isInteractiveCommand("pwsh"));
    assert(nucapture::isInteractiveCommand("powershell"));
    assert(nucapture::isInteractiveCommand("cmd"));
    assert(nucapture::needsFullScreenDirectly("ark"));
    assert(!nucapture::isInteractiveCommand("ls"));
    assert(!nucapture::isInteractiveCommand("git"));
}

int main() {
    test_hwstats_plausible_ranges();
    test_cpu_percent_uses_delta_between_calls();
    test_find_git_branch_in_real_repo();
    test_find_git_branch_from_subdirectory();
    test_find_git_branch_not_a_repo();
    test_chrome_display_width_and_utf8();
    test_chrome_bottom_bar_exact_flush_scaling();
    test_chrome_top_bar_reserves_jobs_width();
    test_nested_shells_are_interactive();
    std::cout << "all chrome hwstats + layout tests passed\n";
}
